/*
 * Unit tests for eMMC CMD5 (SLEEP/AWAKE) state-machine transitions
 * and SD-card isolation in hw/sd/sd.c.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/qdev-core.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "sysemu/block-backend.h"

/* Minimal stubs for unit-testing sd.c without full system/chardev link */
const PropertyInfo qdev_prop_drive = { .name = "drive" };
bool qdev_prop_set_drive_err(DeviceState *dev, const char *name,
                             BlockBackend *value, Error **errp) { return true; }
const VMStateInfo vmstate_info_timer = { .name = "timer" };

#include "../../hw/sd/sd.c"

static const TypeInfo test_sd_parent_info = {
    .name = "test-sd-parent",
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(DeviceState),
};

static DeviceState *make_sd_parent(void)
{
    static bool registered;
    if (!registered) {
        type_register_static(&test_sd_parent_info);
        registered = true;
    }
    return DEVICE(object_new("test-sd-parent"));
}

static int send_cmd(SDBus *bus, uint8_t cmd, uint32_t arg, uint8_t *resp)
{
    SDRequest req = {
        .cmd = cmd,
        .arg = arg,
        .crc = 0,
    };
    memset(resp, 0, 16);
    return sdbus_do_command(bus, &req, resp);
}

static void bring_emmc_to_standby(SDBus *bus)
{
    uint8_t resp[16];
    int rlen;

    rlen = send_cmd(bus, 0, 0, resp);
    g_assert_cmpint(rlen, ==, 0);

    rlen = send_cmd(bus, 1, 0x40ff8000, resp);
    g_assert_cmpint(rlen, ==, 4);
    g_assert_true((resp[0] & 0x80) != 0);

    rlen = send_cmd(bus, 2, 0, resp);
    g_assert_cmpint(rlen, ==, 16);

    rlen = send_cmd(bus, 3, 1 << 16, resp);
    g_assert_cmpint(rlen, ==, 4);
}

static void test_emmc_cmd5_sleep_awake(void)
{
    DeviceState *parent = make_sd_parent();
    BusState *bus = qbus_new(TYPE_SD_BUS, parent, "sd-bus");
    DeviceState *dev = qdev_new(TYPE_EMMC);
    SDBus *sdbus = SD_BUS(bus);
    SDState *sd = (SDState *)dev;
    BlockBackend *blk = blk_new_open("null-co://", NULL, NULL, BDRV_O_RDWR, &error_abort);
    uint8_t resp[16];
    int rlen;

    sd->blk = blk;
    qdev_realize(dev, bus, &error_abort);
    device_cold_reset(dev);
    sd->enable = true;

    bring_emmc_to_standby(sdbus);
    g_assert_cmpint(sd->state, ==, sd_standby_state);

    /* CMD5 SLEEP (bit 15 = 1, RCA = 1): standby -> sleep, R1b (4 bytes) */
    rlen = send_cmd(sdbus, 5, (1u << 16) | (1u << 15), resp);
    g_assert_cmpint(rlen, ==, 4);
    g_assert_cmpint(sd->state, ==, sd_sleep_state);

    /* Other commands (e.g. CMD13 SEND_STATUS) must be rejected in sleep */
    rlen = send_cmd(sdbus, 13, 1u << 16, resp);
    g_assert_cmpint(rlen, ==, 0);
    g_assert_cmpint(sd->state, ==, sd_sleep_state);

    /* CMD5 AWAKE (bit 15 = 0, RCA = 1): sleep -> standby, R1b (4 bytes) */
    rlen = send_cmd(sdbus, 5, (1u << 16), resp);
    g_assert_cmpint(rlen, ==, 4);
    g_assert_cmpint(sd->state, ==, sd_standby_state);

    /* CMD13 SEND_STATUS must now succeed again in standby */
    rlen = send_cmd(sdbus, 13, 1u << 16, resp);
    g_assert_cmpint(rlen, ==, 4);

    /* Re-enter sleep, then verify CMD0 is still accepted */
    rlen = send_cmd(sdbus, 5, (1u << 16) | (1u << 15), resp);
    g_assert_cmpint(rlen, ==, 4);
    g_assert_cmpint(sd->state, ==, sd_sleep_state);
    rlen = send_cmd(sdbus, 0, 0, resp);
    g_assert_cmpint(rlen, ==, 0);
    g_assert_cmpint(sd->state, ==, sd_idle_state);

    /* Invalid-state CMD5 in idle state: sd_illegal (rlen == 0, ILLEGAL_COMMAND) */
    rlen = send_cmd(sdbus, 5, (1u << 16) | (1u << 15), resp);
    g_assert_cmpint(rlen, ==, 0);
    g_assert_true((sd->card_status & ILLEGAL_COMMAND) != 0);

    object_unparent(OBJECT(dev));
    object_unref(OBJECT(dev));
    blk_unref(blk);
    object_unref(OBJECT(parent));
}

static void test_sd_card_isolation(void)
{
    DeviceState *parent = make_sd_parent();
    BusState *bus = qbus_new(TYPE_SD_BUS, parent, "sd-bus");
    DeviceState *dev = qdev_new(TYPE_SD_CARD);
    SDBus *sdbus = SD_BUS(bus);
    SDState *sd = (SDState *)dev;
    BlockBackend *blk = blk_new_open("null-co://", NULL, NULL, BDRV_O_RDWR, &error_abort);
    uint8_t resp[16];
    int rlen;

    sd->blk = blk;
    qdev_realize(dev, bus, &error_abort);
    device_cold_reset(dev);
    sd->enable = true;

    /* CMD0 -> idle, CMD5 is not an SD card sleep/awake command */
    rlen = send_cmd(sdbus, 0, 0, resp);
    g_assert_cmpint(rlen, ==, 0);
    rlen = send_cmd(sdbus, 5, 0, resp);
    g_assert_cmpint(rlen, ==, 0);

    object_unparent(OBJECT(dev));
    object_unref(OBJECT(dev));
    blk_unref(blk);
    object_unref(OBJECT(parent));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    bdrv_init();
    qemu_init_main_loop(&error_abort);
    module_call_init(MODULE_INIT_QOM);

    g_test_add_func("/sd/emmc/cmd5_sleep_awake", test_emmc_cmd5_sleep_awake);
    g_test_add_func("/sd/sd_card/isolation", test_sd_card_isolation);

    return g_test_run();
}
