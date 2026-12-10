/*
 * Qualcomm Snapdragon Display Engine (SDE) MDP stub device for QEMU.
 *
 * This device emulates the Qualcomm SDE MDSS top-level register region
 * at 0x0ae00000 (mdp_phys).
 * It models the MDP hardware revision readout register (offset 0x0)
 * required for sde_kms_hw_init() and _sde_hardware_pre_caps().
 *
 * Copyright (c) 2026 CustomAndroidEmulator project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/misc/qcom-sde-regdma.h"
#include "ui/console.h"
#include "qom/object.h"

#define TYPE_QCOM_SDE_MDP "qcom-sde-mdp"
OBJECT_DECLARE_SIMPLE_TYPE(QcomSdeMdpState, QCOM_SDE_MDP)

/* SDE MDP register space size: 0x85000 (532 KB) */
#define SDE_MDP_SIZE 0x85000

/* Default SDE hardware revision: 0x50000000 (SDE 5.0.0) */
#define SDE_MDP_DEFAULT_HW_REV 0x50000000U

/* Frame interval: 3,050,432 clocks @ 183.025 MHz = 16,666,423 ns (~60.0003 Hz) */
#define VSYNC_INTERVAL_NS 16666423ULL

struct QcomSdeMdpState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *vsync_timer;
    uint32_t hw_rev;
    /* Backing store for registers */
    uint8_t regs[SDE_MDP_SIZE];
    uint64_t commit_count;
    uint64_t refresh_count;
};

static QcomSdeMdpState *s_sde_mdp = NULL;

static void G_GNUC_PRINTF(1, 2) sde_mdp_log(const char *fmt, ...)
{
    static FILE *f = NULL;
    if (!f) {
        f = fopen("Z:\\Projects\\qemu_work\\sde_regdma.log", "a");
    }
    if (f) {
        int64_t now_us = g_get_real_time();
        va_list ap;
        fprintf(f, "[%lld us] ", (long long)now_us);
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fflush(f);
    }
}

static void qcom_sde_mdp_notify_commit(QcomSdeMdpState *s, const char *trigger_name, uint64_t val)
{
    s->commit_count++;

    FILE *f_commit = fopen("Z:\\Projects\\qemu_work\\phase18_commit.log", "a");
    if (f_commit) {
        int64_t now_us = g_get_real_time();
        fprintf(f_commit, "[%lld us] SDE COMMIT #%" PRIu64 " detected via %s (val=0x%08" PRIx64 ")\n",
                (long long)now_us, s->commit_count, trigger_name, val);
    }

    sde_mdp_log("SDE COMMIT #%" PRIu64 " detected via %s (val=0x%08" PRIx64 ")\n",
                s->commit_count, trigger_name, val);

    /* Trigger display refresh through QEMU console presenter */
    QemuConsole *con = qemu_console_lookup_by_index(0);
    if (con) {
        graphic_hw_update(con);
        s->refresh_count++;
        if (f_commit) {
            fprintf(f_commit, "  -> DISPLAY REFRESH #%" PRIu64 " triggered (console=%p)\n",
                    s->refresh_count, (void *)con);
        }
        sde_mdp_log("  -> DISPLAY REFRESH #%" PRIu64 " triggered (console=%p)\n",
                    s->refresh_count, (void *)con);
    } else {
        if (f_commit) {
            fprintf(f_commit, "  -> WARNING: Console 0 not found, refresh skipped\n");
        }
    }

    if (f_commit) {
        fflush(f_commit);
        fclose(f_commit);
    }
}

void qcom_sde_mdp_trigger_frame_commit(void)
{
    if (s_sde_mdp) {
        qcom_sde_mdp_notify_commit(s_sde_mdp, "API_TRIGGER", 1);
    }
}

static bool qcom_sde_mdp_get_trigger_commit(Object *obj, Error **errp)
{
    return false;
}

static void qcom_sde_mdp_set_trigger_commit(Object *obj, bool val, Error **errp)
{
    QcomSdeMdpState *s = QCOM_SDE_MDP(obj);
    if (val) {
        qcom_sde_mdp_notify_commit(s, "QOM_TRIGGER (trigger-commit)", 1);
    }
}

static void qcom_sde_mdp_vsync_tick(void *opaque)
{
    QcomSdeMdpState *s = opaque;

    /* 1. Increment INTF_FRAME_COUNT at offset 0x6b8ac */
    uint32_t *frame_cnt = (uint32_t *)&s->regs[0x6b8ac];
    (*frame_cnt)++;

    /* 2. Set INTF_STATUS at offset 0x6ba6c (bit 0 = is_en) */
    uint32_t *intf_status = (uint32_t *)&s->regs[0x6ba6c];
    *intf_status |= 1U;

    /* 3. Set MDP INTR_STATUS bit 27 (INTF_1_VSYNC) at offset 0x1014 */
    uint32_t *intr_status = (uint32_t *)&s->regs[0x1014];
    *intr_status |= (1U << 27);

    /* 4. Propagate through HW_INTR_STATUS and IRQ if INTR_EN has bit 27 */
    uint32_t intr_en = *(uint32_t *)&s->regs[0x1010];
    if (intr_en & (1U << 27)) {
        uint32_t *hw_intr_status = (uint32_t *)&s->regs[0x0010];
        *hw_intr_status |= 1U; /* IRQ_SOURCE_MDP */

        sde_mdp_log("VSYNC TICK: frame=%u, SDE IRQ pulsed (INTR_STATUS[27]=1, HW_INTR_STATUS[0]=1)\n",
                    *frame_cnt);
        qemu_irq_pulse(s->irq);
    } else {
        sde_mdp_log("VSYNC TICK: frame=%u, INTR_EN[27]=0 (no IRQ)\n", *frame_cnt);
    }

    /* 5. Reschedule timer if TIMING_ENGINE_EN is still set */
    uint32_t timing_en = *(uint32_t *)&s->regs[0x6b800];
    if (timing_en & 1U) {
        timer_mod(s->vsync_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VSYNC_INTERVAL_NS);
    }
}

static uint64_t qcom_sde_mdp_read(void *opaque, hwaddr offset, unsigned size)
{
    QcomSdeMdpState *s = opaque;
    uint32_t val = 0;

    if (offset + size > SDE_MDP_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "qcom-sde-mdp: read out of range: offset=0x%" HWADDR_PRIx " size=%u\n",
                      offset, size);
        return 0;
    }

    if (offset == 0x0) {
        val = s->hw_rev;
    } else if (offset == 0x0010) {
        /* HW_INTR_STATUS: bit 0 is IRQ_SOURCE_MDP if any enabled MDP interrupt is active */
        uint32_t mdp_status = *(uint32_t *)&s->regs[0x1014];
        uint32_t mdp_en = *(uint32_t *)&s->regs[0x1010];
        val = 0;
        if (mdp_status & mdp_en) {
            val |= 1U; /* IRQ_SOURCE_MDP */
        }
        memcpy(&s->regs[0x0010], &val, sizeof(val));
    } else {
        memcpy(&val, &s->regs[offset], size);
    }

    if (offset == 0x0010) {
        sde_mdp_log("READ  MDSS   [0x0ae00010] (HW_INTR_STATUS) -> 0x%08x (IRQ_SOURCE_MDP_bit0=%u)\n",
                    val, val & 1);
    } else if (offset == 0x1014) {
        sde_mdp_log("READ  MDP    [0x0ae01014] (INTR_STATUS) -> 0x%08x (INTF_1_VSYNC_bit27=%u)\n",
                    val, (val >> 27) & 1);
    } else if (offset == 0x1010) {
        sde_mdp_log("READ  MDP    [0x0ae01010] (INTR_EN) -> 0x%08x\n", val);
    }

    qemu_log_mask(LOG_UNIMP,
                  "qcom-sde-mdp: read offset=0x%" HWADDR_PRIx " size=%u val=0x%08x\n",
                  offset, size, val);

    return val;
}

static void qcom_sde_mdp_write(void *opaque, hwaddr offset, uint64_t val, unsigned size)
{
    QcomSdeMdpState *s = opaque;

    if (offset + size > SDE_MDP_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "qcom-sde-mdp: write out of range: offset=0x%" HWADDR_PRIx " size=%u\n",
                      offset, size);
        return;
    }

    if (offset >= 0x2000 && offset < 0x2200) {
        if (offset == 0x20d4) {
            sde_mdp_log("WRITE CTL0   [0x0ae020d4] (CTL0_QUEUE_TRIGGER) size=%u <- 0x%08llx\n",
                        size, (unsigned long long)val);
            if (val & 0x1) {
                qcom_sde_regdma_trigger(0, 0);
                qcom_sde_mdp_notify_commit(s, "CTL0_QUEUE_TRIGGER (0x20d4)", val);
            }
        } else if (offset == 0x2018) {
            sde_mdp_log("WRITE CTL0   [0x0ae02018] (CTL0_FLUSH) size=%u <- 0x%08llx\n",
                        size, (unsigned long long)val);
            if (val != 0) {
                qcom_sde_mdp_notify_commit(s, "CTL0_FLUSH (0x2018)", val);
            }
        } else if (offset == 0x201c) {
            sde_mdp_log("WRITE CTL0   [0x0ae0201c] (CTL0_START) size=%u <- 0x%08llx\n",
                        size, (unsigned long long)val);
            if (val != 0) {
                qcom_sde_mdp_notify_commit(s, "CTL0_START (0x201c)", val);
            }
        } else if (offset == 0x2000) {
            sde_mdp_log("WRITE CTL0   [0x0ae02000] (CTL0_LAYER_0) size=%u <- 0x%08llx\n",
                        size, (unsigned long long)val);
            if (val != 0) {
                qcom_sde_mdp_notify_commit(s, "CTL0_LAYER_0 (0x2000)", val);
            }
        } else if (offset == 0x20d0) {
            sde_mdp_log("WRITE CTL0   [0x0ae020d0] (CTL0_PREPARE) size=%u <- 0x%08llx\n",
                        size, (unsigned long long)val);
        } else {
            sde_mdp_log("WRITE CTL0   [0x0ae0%04lx] size=%u <- 0x%08llx\n",
                        (unsigned long)offset, size, (unsigned long long)val);
        }
    } else if (offset == 0x1010) {
        sde_mdp_log("WRITE MDP    [0x0ae01010] (INTR_EN) size=%u <- 0x%08llx (INTF_1_VSYNC_bit27=%llu)\n",
                    size, (unsigned long long)val, ((unsigned long long)val >> 27) & 1);
    } else if (offset == 0x1018) {
        sde_mdp_log("WRITE MDP    [0x0ae01018] (INTR_CLEAR) size=%u <- 0x%08llx (INTF_1_VSYNC_bit27=%llu)\n",
                    size, (unsigned long long)val, ((unsigned long long)val >> 27) & 1);
        uint32_t *status = (uint32_t *)&s->regs[0x1014];
        *status &= ~(uint32_t)val;
        uint32_t intr_en = *(uint32_t *)&s->regs[0x1010];
        uint32_t *hw_intr_status = (uint32_t *)&s->regs[0x0010];
        if (!(*status & intr_en)) {
            *hw_intr_status &= ~1U;
        }
    } else if (offset == 0x6b800) {
        uint32_t prev = *(uint32_t *)&s->regs[0x6b800];
        bool was_en = (prev & 1U);
        bool now_en = (val & 1U);

        sde_mdp_log("WRITE INTF_1 [0x0ae6b800] (TIMING_ENGINE_EN) size=%u <- 0x%08llx (%s -> %s)\n",
                    size, (unsigned long long)val, was_en ? "EN" : "DIS", now_en ? "EN" : "DIS");

        if (!was_en && now_en) {
            /* 0 -> 1 transition: schedule first tick after 1 frame period (~16.666 ms) */
            timer_mod(s->vsync_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VSYNC_INTERVAL_NS);
            sde_mdp_log("  -> VSYNC timer started (interval=%llu ns)\n", (unsigned long long)VSYNC_INTERVAL_NS);
        } else if (was_en && !now_en) {
            /* 1 -> 0 transition: stop timer */
            timer_del(s->vsync_timer);
            sde_mdp_log("  -> VSYNC timer stopped\n");
        }
    } else if (offset >= 0x6b800 && offset < 0x6b900) {
        sde_mdp_log("WRITE INTF_1 [0x0ae%05lx] (+0x%lx) size=%u <- 0x%08llx\n",
                    (unsigned long)offset, (unsigned long)(offset - 0x6b800), size, (unsigned long long)val);
    }

    qemu_log_mask(LOG_UNIMP,
                  "qcom-sde-mdp: write offset=0x%" HWADDR_PRIx " size=%u val=0x%08" PRIx64 "\n",
                  offset, size, val);

    memcpy(&s->regs[offset], &val, size);
}

static const MemoryRegionOps qcom_sde_mdp_ops = {
    .read = qcom_sde_mdp_read,
    .write = qcom_sde_mdp_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void qcom_sde_mdp_reset(DeviceState *dev)
{
    QcomSdeMdpState *s = QCOM_SDE_MDP(dev);

    if (s->vsync_timer) {
        timer_del(s->vsync_timer);
    }
    memset(s->regs, 0, sizeof(s->regs));
    *(uint32_t *)&s->regs[0] = s->hw_rev;
    s->commit_count = 0;
    s->refresh_count = 0;
}

static void qcom_sde_mdp_realize(DeviceState *dev, Error **errp)
{
    QcomSdeMdpState *s = QCOM_SDE_MDP(dev);

    memory_region_init_io(&s->mmio, OBJECT(s), &qcom_sde_mdp_ops, s,
                          "qcom-sde-mdp", SDE_MDP_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);

    s->vsync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, qcom_sde_mdp_vsync_tick, s);

    *(uint32_t *)&s->regs[0] = s->hw_rev;

    s_sde_mdp = s;
    s->commit_count = 0;
    s->refresh_count = 0;

    object_property_add_uint64_ptr(OBJECT(s), "commit-count", &s->commit_count, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(OBJECT(s), "refresh-count", &s->refresh_count, OBJ_PROP_FLAG_READ);
    object_property_add_bool(OBJECT(s), "trigger-commit",
                             qcom_sde_mdp_get_trigger_commit,
                             qcom_sde_mdp_set_trigger_commit);
}

static Property qcom_sde_mdp_properties[] = {
    DEFINE_PROP_UINT32("hw-rev", QcomSdeMdpState, hw_rev, SDE_MDP_DEFAULT_HW_REV),
    DEFINE_PROP_END_OF_LIST(),
};

static void qcom_sde_mdp_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = qcom_sde_mdp_realize;
    dc->reset = qcom_sde_mdp_reset;
    dc->desc = "Qualcomm Snapdragon SDE MDP controller";
    device_class_set_props(dc, qcom_sde_mdp_properties);
}

static const TypeInfo qcom_sde_mdp_info = {
    .name = TYPE_QCOM_SDE_MDP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomSdeMdpState),
    .class_init = qcom_sde_mdp_class_init,
};

static void qcom_sde_mdp_register_types(void)
{
    type_register_static(&qcom_sde_mdp_info);
}

type_init(qcom_sde_mdp_register_types)
