#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise pending CMD18 transfers through the SDHCI MMIO interface."""

import argparse
import hashlib
import json
from pathlib import Path
import socket
import struct
import subprocess
import uuid


BLOCK = 512
CAPACITY = 64 * 1024 * 1024
PATTERN = bytes((i * 29 + i // BLOCK * 17) & 255 for i in range(12 * BLOCK))
REPLACEMENT = bytes(value ^ 0x5a for value in PATTERN)
EDGE = bytes((i * 19 + 7) & 255 for i in range(BLOCK))


def listener():
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    sock.listen(1)
    sock.settimeout(10)
    return sock


def endpoint(sock):
    return f"tcp:127.0.0.1:{sock.getsockname()[1]},server=off"


class Machine:
    def __init__(self, qt, qmp, sd):
        self.qt = qt
        self.qmp = qmp
        self.sd = sd
        self.base, self.table, self.buffer = (
            (0xe0100000, 0x1000000, 0x2000000) if sd
            else (0x7c4000, 0x41000000, 0x42000000))
        self.irq_edges = []
        self.qmp.readline()
        self.monitor("qmp_capabilities")

    def monitor(self, command, **args):
        self.qmp.write(json.dumps({"execute": command, "arguments": args}).encode() + b"\n")
        while True:
            line = self.qmp.readline()
            if not line:
                raise EOFError(command)
            reply = json.loads(line)
            if "return" in reply:
                return reply["return"]
            if "error" in reply:
                raise RuntimeError(reply["error"])

    def hmp(self, line):
        output = self.monitor("human-monitor-command", **{"command-line": line})
        assert not output.strip(), output

    def query(self, command):
        self.qt.write(command.encode() + b"\n")
        while True:
            reply = self.qt.readline().decode().strip()
            if reply.startswith("IRQ "):
                self.irq_edges.append(reply)
            elif reply.startswith("OK"):
                return reply[2:].strip()
            else:
                raise RuntimeError((command, reply))

    def write(self, width, reg, value):
        self.query(f"write{width} {self.base + reg:#x} {value:#x}")

    def read(self, width, reg):
        return int(self.query(f"read{width} {self.base + reg:#x}"), 0)

    def store(self, address, payload):
        self.query(f"write {address:#x} {len(payload):#x} 0x{payload.hex()}")

    def payload(self, length):
        return bytes.fromhex(self.query(f"read {self.buffer:#x} {length:#x}")[2:])

    def cmd(self, number, arg=0, flags=2):
        self.write("l", 8, arg)
        self.write("w", 14, (number << 8) | flags)
        status = self.read("w", 0x30)
        assert status & 1 and not status & 0x8000, (number, status)
        self.write("w", 0x30, 1)
        return self.read("l", 0x10)

    def reset(self):
        self.write("b", 0x2f, 1)
        self.write("w", 0x2c, 5)
        for reg in (0x34, 0x36, 0x38, 0x3a):
            self.write("w", reg, 0xffff)

    def bring_up(self):
        self.reset()
        self.cmd(0, flags=0)
        if self.sd:
            assert self.cmd(8, 0x1aa) & 0xfff == 0x1aa
        for _ in range(30):
            self.query("clock_step 1000000")
            if self.sd:
                self.cmd(55)
                self.ocr = self.cmd(41, 0x40ff8000)
            else:
                self.ocr = self.cmd(1, 0x40ff8080)
            if self.ocr & (1 << 31):
                break
        else:
            raise RuntimeError("Card did not become ready")
        self.cmd(2, flags=1)
        if self.sd:
            self.rca = self.cmd(3) & 0xffff0000
        else:
            self.rca = 1 << 16
            self.cmd(3, self.rca)
            self.cmd(5, self.rca | (1 << 15), 3)
            assert (self.cmd(5, self.rca, 3) >> 9) & 15 == 10
        assert (self.cmd(13, self.rca) >> 9) & 15 == 3
        self.cmd(7, self.rca, 3)
        assert (self.cmd(13, self.rca) >> 9) & 15 == 4
        self.cmd(16, BLOCK)

    def begin(self, reading, sizes, offset=0, counted=False, invalid=False):
        self.write("w", 0x30, 0xffff)
        self.write("w", 0x32, 0xffff)
        addr = self.buffer
        table = bytearray()
        for i, length in enumerate(sizes):
            attr = 0x21 | (2 if i == len(sizes) - 1 else 0)
            if invalid and i == 0:
                attr &= ~1
            table += struct.pack("<II", (length << 16) | attr, addr)
            addr += length
        self.store(self.table, table)
        self.write("b", 0x28, 0x10)
        self.write("l", 0x58, self.table)
        self.write("l", 4, BLOCK | ((sum(sizes) // BLOCK) << 16))
        self.write("w", 0x0c, 0x23 | (0x10 if reading else 0))
        if counted:
            self.cmd(23, sum(sizes) // BLOCK)
        self.write("l", 8, offset // BLOCK if self.ocr & (1 << 30) else offset)
        self.write("w", 14, 0x1222 if reading else 0x1922)

    def finish(self, invalid=False):
        for step in range(100):
            status = self.read("w", 0x30)
            if status & (0x8000 if invalid else 2):
                assert status & 1, hex(status)
                assert bool(status & 0x8000) == invalid, hex(status)
                if invalid:
                    assert self.read("w", 0x32) & (1 << 9)
                self.write("w", 0x30, 0xffff)
                self.write("w", 0x32, 0xffff)
                return step
            self.query("clock_step 100")
        raise RuntimeError("ADMA did not complete")

    def transfer(self, reading, sizes, offset=0, counted=False):
        self.begin(reading, sizes, offset, counted)
        return self.finish()


def check(machine, mode):
    machine.bring_up()
    read_steps = machine.transfer(True, [BLOCK] * 12)
    assert machine.payload(len(PATTERN)) == PATTERN
    machine.store(machine.buffer, REPLACEMENT)
    write_steps = machine.transfer(False, [BLOCK] * 12)
    partial_steps = machine.transfer(True, [256, 256] + [BLOCK] * 11)
    assert machine.payload(len(PATTERN)) == REPLACEMENT
    machine.transfer(True, [BLOCK, BLOCK], counted=True)
    assert machine.payload(BLOCK * 2) == REPLACEMENT[:BLOCK * 2]
    assert (machine.cmd(13, machine.rca) >> 9) & 15 == 4
    machine.transfer(True, [BLOCK, BLOCK], offset=30 * BLOCK)
    expected = EDGE if mode == "fault" else bytes(x ^ 0xff for x in EDGE)
    assert machine.payload(BLOCK * 2) == EDGE + expected
    machine.transfer(True, [BLOCK, BLOCK], offset=CAPACITY - BLOCK)
    assert machine.payload(BLOCK * 2) == EDGE + bytes(BLOCK)
    invalid_address = CAPACITY // BLOCK if machine.ocr & (1 << 30) else CAPACITY
    assert machine.cmd(18, invalid_address) & (1 << 30)

    sentinel = bytes([0xcc]) * len(PATTERN)
    machine.store(machine.buffer, sentinel)
    machine.begin(True, [BLOCK] * 4 + [256, 256] + [BLOCK] * 7)
    split = 4 * BLOCK + 256
    pending = REPLACEMENT[:split] + sentinel[split:]
    assert machine.payload(len(PATTERN)) == pending
    if mode == "snapshot":
        machine.hmp("savevm partial-cmd18")
        machine.finish()
        assert machine.payload(len(PATTERN)) == REPLACEMENT
        machine.hmp("loadvm partial-cmd18")
        assert machine.payload(len(PATTERN)) == pending
        machine.finish()
        assert machine.payload(len(PATTERN)) == REPLACEMENT
    elif mode == "trace":
        for event in ("sdbus_read", "sdcard_read_data"):
            machine.monitor("trace-event-set-state", name=event, enable=True)
        machine.finish()
        assert machine.payload(len(PATTERN)) == REPLACEMENT
        for event in ("sdbus_read", "sdcard_read_data"):
            machine.monitor("trace-event-set-state", name=event, enable=False)
    elif mode == "medium":
        backend = next(row for row in machine.monitor("query-block") if row["device"] == "cmd18")
        drive = backend["qdev"]
        machine.monitor("blockdev-remove-medium", id=drive)
        machine.finish()
        # The controller has already filled one slot of its FIFO.
        assert machine.payload(len(PATTERN)) == REPLACEMENT[:5 * BLOCK] + bytes(7 * BLOCK)
        machine.monitor("blockdev-add", **{"node-name": "replacement", "driver": "raw",
                        "file": {"driver": "file", "filename": "replacement.raw"}})
        machine.monitor("blockdev-insert-medium", id=drive, **{"node-name": "replacement"})
        machine.bring_up()
        machine.transfer(True, [BLOCK, BLOCK], counted=True)
        assert machine.payload(2 * BLOCK) == EDGE * 2
    else:
        machine.reset()
        after_reset = machine.payload(len(PATTERN))
        assert after_reset.endswith(sentinel[-BLOCK:])
        machine.query("clock_step 10000")
        assert machine.payload(len(PATTERN)) == after_reset
        assert machine.read("w", 0x30) == machine.read("w", 0x32) == 0
        machine.cmd(12, flags=3)
    machine.begin(True, [BLOCK] * 12, invalid=True)
    machine.finish(invalid=True)
    machine.reset()
    assert machine.read("w", 0x30) == machine.read("w", 0x32) == 0
    return {"completion_steps": [read_steps, write_steps, partial_steps],
            "controller_irq_edges": machine.irq_edges}


def run(args, tmp):
    image = tmp / "card.raw"
    with image.open("wb") as handle:
        handle.write(PATTERN)
        handle.truncate(CAPACITY)
        handle.seek(CAPACITY - BLOCK)
        handle.write(EDGE)
        handle.seek(30 * BLOCK)
        handle.write(EDGE + bytes(x ^ 0xff for x in EDGE))
    disk, fmt = image.name, "raw"
    if args.mode == "fault":
        (tmp / "fault.conf").write_text('[inject-error]\nevent = "read_aio"\nerrno = "5"\n'
                                        'sector = "31"\nimmediately = "on"\n')
        disk = "blkdebug:fault.conf:card.raw"
    elif args.mode == "snapshot":
        disk, fmt = "card.qcow2", "qcow2"
        subprocess.run([args.qemu_img, "create", "-q", "-f", fmt, "-F", "raw",
                        "-b", image, disk], cwd=tmp, check=True)
    elif args.mode == "medium":
        with (tmp / "replacement.raw").open("wb") as replacement:
            replacement.write(EDGE * 2)
            replacement.truncate(CAPACITY)
    machine_args = (["-M", "xilinx-zynq-a9"] if args.card == "sd" else
                    ["-M", "virt,gic-version=3", "-cpu", "cortex-a55"])
    log_path = tmp / "qemu.log"
    trace_args = ["-D", "sd-trace.log"] if args.mode == "trace" else []
    with listener() as qt_listener, listener() as qmp_listener, log_path.open("wb") as log:
        process = subprocess.Popen([args.qemu, *machine_args, "-m", "128", "-nodefaults",
            "-display", "none", "-accel", "qtest", "-S", *trace_args, "-qtest", endpoint(qt_listener),
            "-qmp", endpoint(qmp_listener), "-qtest-log", "none",
            "-drive", f"file={disk},format={fmt},if=sd,id=cmd18,cache=writeback"],
            cwd=tmp, stdout=log, stderr=log)
        try:
            qt_sock = qt_listener.accept()[0]
            qmp_sock = qmp_listener.accept()[0]
            with qt_sock, qmp_sock, qt_sock.makefile("rwb", buffering=0) as qt, \
                 qmp_sock.makefile("rwb", buffering=0) as qmp:
                qt_sock.settimeout(10)
                qmp_sock.settimeout(10)
                machine = Machine(qt, qmp, args.card == "sd")
                if args.card == "emmc":
                    devices = machine.monitor("qom-list", path="/machine/unattached")
                    ctrl = next(d["name"] for d in devices if d["type"] == "child<qcom-sdhci-msm>")
                    machine.query(f"irq_intercept_out /machine/unattached/{ctrl} sysbus-irq")
                result = check(machine, args.mode)
                assert result["completion_steps"] == [1, 1, 1], result
                if args.card == "emmc":
                    expected_pulses = {"medium": 24, "trace": 16}.get(args.mode, 17)
                    assert result["controller_irq_edges"] == (
                        ["IRQ raise 0", "IRQ lower 0"] * expected_pulses
                    ), result
                machine.monitor("quit")
            assert process.wait(10) == 0
            if args.mode != "snapshot":
                with image.open("rb") as raw:
                    assert raw.read(len(REPLACEMENT)) == REPLACEMENT
            if args.mode == "fault":
                assert b"sd_blk_read: read error on host side" in log_path.read_bytes()
            if args.mode == "trace":
                lines = (tmp / "sd-trace.log").read_bytes().splitlines()
                for name, prefix in (("bus", b"sdbus_read "), ("card", b"sdcard_read_data ")):
                    events = [line for line in lines if line.startswith(prefix)]
                    assert len(events) == 7 * BLOCK, (name, len(events))
                    result[f"{name}_trace_sha256"] = hashlib.sha256(b"\n".join(events)).hexdigest()
            print(json.dumps(result))
        except Exception:
            print(log_path.read_text(errors="replace")[-4000:])
            raise
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", required=True)
    parser.add_argument("--qemu-img", required=True)
    parser.add_argument("--card", choices=("sd", "emmc"), required=True)
    parser.add_argument("--mode", choices=("normal", "fault", "snapshot", "medium", "trace"), required=True)
    opts = parser.parse_args()
    opts.qemu = str(Path(opts.qemu).resolve())
    opts.qemu_img = str(Path(opts.qemu_img).resolve())
    tmp = Path.cwd() / f"qemu-cmd18-{uuid.uuid4().hex}"
    tmp.mkdir()
    try:
        run(opts, tmp)
    finally:
        for name in ("card.raw", "card.qcow2", "fault.conf", "qemu.log", "replacement.raw", "sd-trace.log"):
            (tmp / name).unlink(missing_ok=True)
        tmp.rmdir()
