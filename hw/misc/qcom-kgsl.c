/*
 * Qualcomm KGSL (Kernel Graphics Support Layer) / Adreno 612 Virtual Device
 *
 * Emulates the Qualcomm KGSL hardware and ABI interface for Adreno 612 (A6xx)
 * on Snapdragon 675 (SM6150).
 *
 * Provides:
 *  - Adreno 6xx MMIO registers at 0x05090000 (size 0x10000)
 *  - GX and GMU interrupt lines (SPI 300, SPI 304)
 *  - KGSL ioctl dispatcher (GETPROPERTY, GPUOBJ_ALLOC, DRAWCTXT, GPU_COMMAND, etc.)
 *  - Shared memstore timestamp shadow page
 *  - GPU memory object manager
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
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "exec/address-spaces.h"

#define TYPE_QCOM_KGSL "qcom-kgsl"
OBJECT_DECLARE_SIMPLE_TYPE(QcomKgslState, QCOM_KGSL)

/* Address and Window Definitions */
#define KGSL_MMIO_SIZE          0x10000     /* 64 KB (0x05090000 - 0x050A0000) */
#define KGSL_MEMSTORE_SIZE      0x1000      /* 4 KB (1 page) */
#define KGSL_MAX_CONTEXTS       64
#define KGSL_MAX_GPUOBJS        512

/* Adreno 612 Hardware Identifiers (empirically decoded from libgsl.so / ROM) */
#define ADRENO_CHIPID_A612      0x06010200U /* Core 6, Major 1, Minor 2, Patch 0 */
#define ADRENO_GPUID_A612       612U        /* Adreno 612 */
#define ADRENO_GMEM_SIZE_A612   0x100000U   /* 1 MB GMEM */
#define ADRENO_GMEM_BASE_A612   0x100000ULL /* Base address for GMEM in UCHE */
#define ADRENO_MEMSTORE_GPUVA   0x00010000ULL /* Default GPU VA for memstore shadow */

/* A6XX Register Offsets (Byte offsets = dwords * 4) */
#define A6XX_RBBM_STATUS_BYTE        (0x210 * 4)  /* 0x840 */
#define A6XX_RBBM_CLOCK_CNTL_BYTE    (0x0ae * 4)  /* 0x2b8 */
#define A6XX_CP_HW_FAULT_BYTE        (0x821 * 4)  /* 0x2084 */
#define A6XX_CP_INT_STATUS_BYTE      (0x823 * 4)  /* 0x208c */
#define A6XX_CP_PROTECT_STATUS_BYTE  (0x824 * 4)  /* 0x2090 */
#define A6XX_CP_SQE_STAT_DATA_BYTE   (0x909 * 4)  /* 0x2424 */
#define A6XX_UCHE_CLIENT_PF_BYTE     (0xe19 * 4)  /* 0x3864 */

/* A6XX CP Ringbuffer Register Indices and Offsets */
#define A6XX_CP_RB_BASE_IDX          0x800
#define A6XX_CP_RB_BASE_HI_IDX       0x801
#define A6XX_CP_RB_CNTL_IDX          0x802
#define A6XX_CP_RB_RPTR_ADDR_LO_IDX  0x804
#define A6XX_CP_RB_RPTR_ADDR_HI_IDX  0x805
#define A6XX_CP_RB_RPTR_IDX          0x806
#define A6XX_CP_RB_WPTR_IDX          0x807

#define A6XX_CP_RB_WPTR_BYTE         (A6XX_CP_RB_WPTR_IDX * 4)  /* 0x201c */

/* A6XX Interrupt Control Register Indices and Offsets */
#define A6XX_RBBM_INT_0_STATUS_IDX   0x201
#define A6XX_RBBM_INT_CLEAR_CMD_IDX  0x037
#define A6XX_RBBM_INT_0_MASK_IDX     0x038

#define A6XX_RBBM_INT_0_STATUS_BYTE  (A6XX_RBBM_INT_0_STATUS_IDX * 4)  /* 0x0804 */
#define A6XX_RBBM_INT_CLEAR_CMD_BYTE (A6XX_RBBM_INT_CLEAR_CMD_IDX * 4) /* 0x00dc */
#define A6XX_RBBM_INT_0_MASK_BYTE    (A6XX_RBBM_INT_0_MASK_IDX * 4)    /* 0x00e0 */

#define A6XX_INT_CP_CACHE_FLUSH_TS_MASK (1U << 20) /* Bit 20: 0x00100000 */

/* Dispatch Mailbox Registers (Offset 0x4000) */
#define KGSL_REG_MAGIC               0x4000
#define KGSL_REG_CMD                 0x4004
#define KGSL_REG_ARG_GPA_LO          0x4008
#define KGSL_REG_ARG_GPA_HI          0x400c
#define KGSL_REG_ARG_SIZE            0x4010
#define KGSL_REG_EXECUTE             0x4014
#define KGSL_REG_STATUS              0x4018
#define KGSL_REG_MEMSTORE_GPA_LO     0x4020
#define KGSL_REG_MEMSTORE_GPA_HI     0x4024

#define KGSL_MAGIC_VAL               0x4b47534cU /* "KGSL" */

/* KGSL Ioctl Numbers (_IOC_TYPE = 0x09) */
#define IOCTL_KGSL_DEVICE_GETPROPERTY               0xc0180902U
#define IOCTL_KGSL_DEVICE_WAITTIMESTAMP             0x40080906U
#define IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID      0x400c0907U
#define IOCTL_KGSL_RINGBUFFER_ISSUEIBCMDS           0xc0280910U
#define IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_OLD      0xc0080911U
#define IOCTL_KGSL_DRAWCTXT_CREATE                  0xc0080913U
#define IOCTL_KGSL_DRAWCTXT_DESTROY                 0x40040914U
#define IOCTL_KGSL_MAP_USER_MEM                     0xc0300915U
#define IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID   0xc00c0916U
#define IOCTL_KGSL_CMDSTREAM_FREEMEMONTIMESTAMP_CTXTID 0x40180917U
#define IOCTL_KGSL_SHAREDMEM_FREE                   0x40080921U
#define IOCTL_KGSL_SHAREDMEM_FLUSH_CACHE            0x40080924U
#define IOCTL_KGSL_SETPROPERTY                      0x40080925U
#define IOCTL_KGSL_TIMESTAMP_EVENT                  0xc0200933U
#define IOCTL_KGSL_GPUMEM_ALLOC_ID                  0xc0300934U
#define IOCTL_KGSL_GPUMEM_FREE_ID                   0xc0080935U
#define IOCTL_KGSL_GPUMEM_GET_INFO                  0xc0480936U
#define IOCTL_KGSL_GPUMEM_SYNC_CACHE                0x40200937U
#define IOCTL_KGSL_SUBMIT_COMMANDS                  0xc028093dU
#define IOCTL_KGSL_SYNCSOURCE_CREATE                0xc0100940U
#define IOCTL_KGSL_SYNCSOURCE_DESTROY               0xc0100941U
#define IOCTL_KGSL_SYNCSOURCE_CREATE_FENCE          0xc0180942U
#define IOCTL_KGSL_SYNCSOURCE_SIGNAL_FENCE          0xc0180943U
#define IOCTL_KGSL_GPUOBJ_ALLOC                     0xc0300945U
#define IOCTL_KGSL_GPUOBJ_FREE                      0x40200946U
#define IOCTL_KGSL_GPUOBJ_INFO                      0xc0300947U
#define IOCTL_KGSL_GPUOBJ_IMPORT                    0xc0200948U
#define IOCTL_KGSL_GPUOBJ_SYNC                      0x40100949U
#define IOCTL_KGSL_GPU_COMMAND                      0xc040094aU
#define IOCTL_KGSL_GPUOBJ_SET_INFO                  0x4020094cU

/* KGSL Property Enums */
#define KGSL_PROP_DEVICE_INFO                       0x01
#define KGSL_PROP_DEVICE_SHADOW                     0x02
#define KGSL_PROP_VERSION                           0x08
#define KGSL_PROP_UCHE_GMEM_VADDR                   0x13
#define KGSL_PROP_UCODE_VERSION                     0x15
#define KGSL_PROP_HIGHEST_BANK_BIT                  0x17
#define KGSL_PROP_DEVICE_BITNESS                    0x18
#define KGSL_PROP_DEVICE_QDSS_STM                   0x19
#define KGSL_PROP_MIN_ACCESS_LENGTH                 0x1A
#define KGSL_PROP_UBWC_MODE                         0x1B
#define KGSL_PROP_DEVICE_QTIMER                     0x20
#define KGSL_PROP_SECURE_BUFFER_ALIGNMENT           0x23
#define KGSL_PROP_SECURE_CTXT_SUPPORT               0x24
#define KGSL_PROP_SPEED_BIN                         0x25
#define KGSL_PROP_GAMING_BIN                        0x26

/* Structures matching Linux ARM64 64-bit ABI */
struct QEMU_PACKED kgsl_devmemstore {
    uint32_t soptimestamp;
    uint32_t sbz;
    uint32_t eoptimestamp;
    uint32_t sbz2;
    uint32_t preempted;
    uint32_t sbz3;
};

struct QEMU_PACKED kgsl_device_getproperty {
    uint32_t type;
    uint32_t __pad;
    uint64_t value;
    uint64_t sizebytes;
};

struct QEMU_PACKED kgsl_devinfo {
    uint32_t device_id;
    uint32_t chip_id;
    uint32_t mmu_enabled;
    uint32_t __pad;
    uint64_t gmem_gpubaseaddr;
    uint32_t gpu_id;
    uint32_t __pad2;
    uint64_t gmem_sizebytes;
};

struct QEMU_PACKED kgsl_shadowprop {
    uint64_t gpuaddr;
    uint64_t size;
    uint32_t flags;
    uint32_t __pad;
};

struct QEMU_PACKED kgsl_version {
    uint32_t drv_major;
    uint32_t drv_minor;
    uint32_t dev_major;
    uint32_t dev_minor;
};

struct QEMU_PACKED kgsl_ucode_version {
    uint32_t pfp;
    uint32_t pm4;
};

struct QEMU_PACKED kgsl_qdss_stm_prop {
    uint64_t gpuaddr;
    uint64_t size;
};

struct QEMU_PACKED kgsl_qtimer_prop {
    uint64_t gpuaddr;
    uint64_t size;
};

struct QEMU_PACKED kgsl_drawctxt_create {
    uint32_t flags;
    uint32_t drawctxt_id;
};

struct QEMU_PACKED kgsl_drawctxt_destroy {
    uint32_t drawctxt_id;
};

struct QEMU_PACKED kgsl_gpuobj_alloc {
    uint64_t size;
    uint64_t flags;
    uint64_t va_len;
    uint64_t mmapsize;
    uint32_t id;
    uint32_t metadata_len;
    uint64_t metadata;
};

struct QEMU_PACKED kgsl_gpuobj_free {
    uint64_t flags;
    uint64_t priv;
    uint32_t id;
    uint32_t type;
    uint32_t len;
};

struct QEMU_PACKED kgsl_gpuobj_info {
    uint64_t gpuaddr;
    uint64_t flags;
    uint64_t size;
    uint64_t va_len;
    uint64_t va_addr;
    uint32_t id;
};

struct QEMU_PACKED kgsl_gpuobj_import {
    uint64_t priv;
    uint64_t priv_len;
    uint64_t flags;
    uint32_t type;
    uint32_t id;
};

struct QEMU_PACKED kgsl_command_object {
    uint64_t gpuaddr;
    uint64_t size;
    uint32_t flags;
    uint32_t id;
};

struct QEMU_PACKED kgsl_gpu_command {
    uint64_t flags;
    uint64_t cmdlist;
    uint32_t cmdsize;
    uint32_t numcmds;
    uint64_t objlist;
    uint32_t objsize;
    uint32_t numobjs;
    uint64_t synclist;
    uint32_t syncsize;
    uint32_t numsyncs;
    uint32_t context_id;
    uint32_t timestamp;
};

struct QEMU_PACKED kgsl_device_waittimestamp_ctxtid {
    uint32_t context_id;
    uint32_t timestamp;
    uint32_t timeout;
};

struct QEMU_PACKED kgsl_cmdstream_readtimestamp_ctxtid {
    uint32_t context_id;
    uint32_t type;
    uint32_t timestamp;
};

/* Context and GPU Memory Management */
struct QcomKgslContext {
    bool active;
    uint32_t id;
    uint32_t flags;
    uint32_t timestamp;
};

struct QcomKgslGpuObj {
    bool active;
    uint32_t id;
    uint64_t size;
    uint64_t flags;
    uint64_t gpuaddr;
    uint64_t mmapsize;
    void *host_ptr;
    bool is_imported;
};

struct QcomKgslState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    MemoryRegion memstore_mr;

    qemu_irq gx_irq;
    qemu_irq gmu_irq;

    /* MMIO Register array */
    uint32_t regs[KGSL_MMIO_SIZE / 4];

    /* Mailbox registers */
    uint32_t mb_cmd;
    uint64_t mb_arg_gpa;
    uint32_t mb_arg_size;
    int32_t  mb_status;

    /* Contexts & GPU Object tables */
    struct QcomKgslContext contexts[KGSL_MAX_CONTEXTS];
    struct QcomKgslGpuObj gpu_objs[KGSL_MAX_GPUOBJS];

    uint32_t next_context_id;
    uint32_t next_obj_id;
    uint64_t next_gpu_va;
    uint32_t global_timestamp;

    /* Properties */
    bool retire;
    bool retire_rptr;
    bool retire_irq;
};

/* Forward declaration */
static int qcom_kgsl_execute_ioctl(QcomKgslState *s);

/* Memstore Management: Updates completion timestamp for a context */
static void qcom_kgsl_update_memstore(QcomKgslState *s, uint32_t context_id, uint32_t timestamp)
{
    if (context_id >= KGSL_MAX_CONTEXTS) {
        return;
    }

    struct kgsl_devmemstore *store = (struct kgsl_devmemstore *)memory_region_get_ram_ptr(&s->memstore_mr);
    if (store) {
        store[context_id].eoptimestamp = timestamp;
    }
}

/* Property Query Handler (IOCTL_KGSL_DEVICE_GETPROPERTY) */
static int qcom_kgsl_getproperty(QcomKgslState *s, uint32_t type, void *out_buf, size_t sizebytes)
{
    if (!out_buf || sizebytes == 0) {
        return -EINVAL;
    }

    switch (type) {
    case KGSL_PROP_DEVICE_INFO: {
        struct kgsl_devinfo info;
        memset(&info, 0, sizeof(info));
        info.device_id = 0;
        info.chip_id = ADRENO_CHIPID_A612;
        info.mmu_enabled = 1;
        info.gmem_gpubaseaddr = ADRENO_GMEM_BASE_A612;
        info.gpu_id = ADRENO_GPUID_A612;
        info.gmem_sizebytes = ADRENO_GMEM_SIZE_A612;
        memcpy(out_buf, &info, MIN(sizebytes, sizeof(info)));
        return 0;
    }
    case KGSL_PROP_DEVICE_SHADOW: {
        struct kgsl_shadowprop shadow;
        memset(&shadow, 0, sizeof(shadow));
        shadow.gpuaddr = ADRENO_MEMSTORE_GPUVA;
        shadow.size = KGSL_MEMSTORE_SIZE;
        shadow.flags = 0x01; /* KGSL_FLAGS_INITIALIZED */
        memcpy(out_buf, &shadow, MIN(sizebytes, sizeof(shadow)));
        return 0;
    }
    case KGSL_PROP_VERSION: {
        struct kgsl_version ver;
        ver.drv_major = 3;
        ver.drv_minor = 1;
        ver.dev_major = 3;
        ver.dev_minor = 1;
        memcpy(out_buf, &ver, MIN(sizebytes, sizeof(ver)));
        return 0;
    }
    case KGSL_PROP_UCHE_GMEM_VADDR: {
        uint64_t gmem_vaddr = ADRENO_GMEM_BASE_A612;
        memcpy(out_buf, &gmem_vaddr, MIN(sizebytes, sizeof(gmem_vaddr)));
        return 0;
    }
    case KGSL_PROP_UCODE_VERSION: {
        struct kgsl_ucode_version ucode;
        ucode.pfp = 1;
        ucode.pm4 = 1;
        memcpy(out_buf, &ucode, MIN(sizebytes, sizeof(ucode)));
        return 0;
    }
    case KGSL_PROP_HIGHEST_BANK_BIT: {
        uint32_t bank_bit = 15; /* LPDDR4x DRAM bank bit */
        memcpy(out_buf, &bank_bit, MIN(sizebytes, sizeof(bank_bit)));
        return 0;
    }
    case KGSL_PROP_DEVICE_BITNESS: {
        uint32_t bitness = 64; /* 64-bit GPU virtual address architecture */
        memcpy(out_buf, &bitness, MIN(sizebytes, sizeof(bitness)));
        return 0;
    }
    case KGSL_PROP_DEVICE_QDSS_STM: {
        struct kgsl_qdss_stm_prop qdss;
        memset(&qdss, 0, sizeof(qdss));
        memcpy(out_buf, &qdss, MIN(sizebytes, sizeof(qdss)));
        return 0;
    }
    case KGSL_PROP_MIN_ACCESS_LENGTH: {
        uint32_t min_len = 32;
        memcpy(out_buf, &min_len, MIN(sizebytes, sizeof(min_len)));
        return 0;
    }
    case KGSL_PROP_UBWC_MODE: {
        uint32_t ubwc = 2; /* UBWC 2.0 */
        memcpy(out_buf, &ubwc, MIN(sizebytes, sizeof(ubwc)));
        return 0;
    }
    case KGSL_PROP_DEVICE_QTIMER: {
        struct kgsl_qtimer_prop qtimer;
        qtimer.gpuaddr = 0x20000;
        qtimer.size = 4096;
        memcpy(out_buf, &qtimer, MIN(sizebytes, sizeof(qtimer)));
        return 0;
    }
    case KGSL_PROP_SECURE_BUFFER_ALIGNMENT: {
        uint32_t align = 0x100000; /* 1 MB */
        memcpy(out_buf, &align, MIN(sizebytes, sizeof(align)));
        return 0;
    }
    case KGSL_PROP_SECURE_CTXT_SUPPORT: {
        uint32_t sec = 1;
        memcpy(out_buf, &sec, MIN(sizebytes, sizeof(sec)));
        return 0;
    }
    case KGSL_PROP_SPEED_BIN: {
        uint32_t bin = 0;
        memcpy(out_buf, &bin, MIN(sizebytes, sizeof(bin)));
        return 0;
    }
    case KGSL_PROP_GAMING_BIN: {
        uint32_t gbin = 0;
        memcpy(out_buf, &gbin, MIN(sizebytes, sizeof(gbin)));
        return 0;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-kgsl: unhandled property query type=0x%x\n", type);
        return -EINVAL;
    }
}

/* MMIO Access Handlers */
static uint64_t qcom_kgsl_mmio_read(void *opaque, hwaddr offset, unsigned size)
{
    QcomKgslState *s = opaque;
    uint32_t idx = offset / 4;
    uint64_t val = 0;

    if (offset >= KGSL_MMIO_SIZE) {
        return 0;
    }

    /* Mailbox registers */
    switch (offset) {
    case KGSL_REG_MAGIC:
        val = KGSL_MAGIC_VAL;
        break;
    case KGSL_REG_CMD:
        val = s->mb_cmd;
        break;
    case KGSL_REG_ARG_GPA_LO:
        val = (uint32_t)(s->mb_arg_gpa & 0xffffffff);
        break;
    case KGSL_REG_ARG_GPA_HI:
        val = (uint32_t)(s->mb_arg_gpa >> 32);
        break;
    case KGSL_REG_ARG_SIZE:
        val = s->mb_arg_size;
        break;
    case KGSL_REG_STATUS:
        val = (uint32_t)s->mb_status;
        break;
    case KGSL_REG_MEMSTORE_GPA_LO:
        val = 0x050a0000U;
        break;
    case KGSL_REG_MEMSTORE_GPA_HI:
        val = 0;
        break;

    /* A6xx GPU status registers */
    case A6XX_RBBM_CLOCK_CNTL_BYTE:
    case A6XX_CP_HW_FAULT_BYTE:
    case A6XX_CP_INT_STATUS_BYTE:
    case A6XX_CP_PROTECT_STATUS_BYTE:
    case A6XX_CP_SQE_STAT_DATA_BYTE:
    case A6XX_UCHE_CLIENT_PF_BYTE:
    case A6XX_RBBM_STATUS_BYTE:
        val = 0; /* Hardware status registers: 0 indicates idle and healthy */
        break;
    default:
        val = s->regs[idx];
        break;
    }

    static const bool kgsl_debug_mmio = false;
    if (kgsl_debug_mmio) {
        static int read_log_count = 0;
        if (read_log_count < 100) {
            read_log_count++;
            FILE *f = fopen("Z:\\Projects\\qemu_work\\phase18_9_kgsl_mmio.log", "a");
            if (f) {
                fprintf(f, "[MMIO_READ #%d] off=0x%05x val=0x%08" PRIx64 " size=%u\n",
                        read_log_count, (unsigned)offset, val, size);
                fclose(f);
            }
        }
    }
    return val;
}

static FILE *qcom_kgsl_open_decoder_log(void)
{
    const char *env_path = getenv("KGSL_DECODER_LOG");
    if (env_path && *env_path) {
        return fopen(env_path, "a");
    }
    FILE *f = fopen("Z:\\Projects\\qemu_work\\phase19_rb_decode.log", "a");
    if (!f) {
        f = fopen("phase19_rb_decode.log", "a");
    }
    return f;
}

typedef struct {
    uint64_t target_gpa;
    uint32_t timestamp;
    uint32_t event_type;
} KgslRetireStage;

static void qcom_kgsl_update_irq(QcomKgslState *s)
{
    if (!s->retire_irq) {
        qemu_set_irq(s->gx_irq, 0);
        return;
    }

    uint32_t status = s->regs[A6XX_RBBM_INT_0_STATUS_IDX];
    uint32_t mask   = s->regs[A6XX_RBBM_INT_0_MASK_IDX];
    int level = ((status & mask) != 0) ? 1 : 0;
    qemu_set_irq(s->gx_irq, level);
}

/*
 * Phase 4 Diagnostic Ringbuffer Decoder and Command Retirement Engine
 * - Two-Pass Staged Transaction Semantics (zero partial side effects):
 *     Pass 1: Decodes PM4 packets between RPTR and WPTR, validates full span and destinations,
 *             and stages retirement candidates in stack buffer without modifying guest memory.
 *     Pass 2: Commits staged memstore timestamps, shadow RPTR, hardware RPTR, and level-triggered
 *             IRQ assertion only when the entire transaction is accepted.
 * - Property Gates:
 *     `retire`: commits memstore timestamps.
 *     `retire-rptr`: advances hardware RPTR and writes shadow RPTR in scratch memory [0xff048000, 0xff049000).
 *     `retire-irq`: asserts bit 20 (CP_CACHE_FLUSH_TS) on level-triggered s->gx_irq (GIC SPI 220).
 * - If unsupported packets or malformed data exist, discards staging buffer, holds RPTR, and reports blocker.
 * - Preserves mailbox and rendering invariants; vmstate_qcom_kgsl remains untouched.
 */
static void qcom_kgsl_decode_ringbuffer_diagnostic(QcomKgslState *s, uint32_t new_wptr)
{
    static int s_total_logged_packets = 0;
    static int s_wptr_event_count = 0;

    uint64_t rb_base = ((uint64_t)s->regs[A6XX_CP_RB_BASE_HI_IDX] << 32) |
                        s->regs[A6XX_CP_RB_BASE_IDX];
    uint32_t cntl = s->regs[A6XX_CP_RB_CNTL_IDX];
    uint32_t rptr = s->regs[A6XX_CP_RB_RPTR_IDX];

    /* Calculate ringbuffer size from CNTL register: 2^((cntl & 0x3f) + 1) dwords */
    uint32_t rb_size_dwords = 2U << (cntl & 0x3f);
    if (rb_size_dwords < 512 || rb_size_dwords > 0x20000) {
        rb_size_dwords = 8192; /* Fallback to 32 KB standard size */
    }

    /* Wrap pointer indices within ringbuffer boundary */
    rptr %= rb_size_dwords;
    uint32_t wptr = new_wptr % rb_size_dwords;

    if (rptr == wptr || cpu_physical_memory_is_io(rb_base)) {
        return;
    }

    uint32_t avail_dwords = (wptr >= rptr) ? (wptr - rptr) : (rb_size_dwords - rptr + wptr);
    if (avail_dwords == 0) {
        return;
    }

    s_wptr_event_count++;
    FILE *f = qcom_kgsl_open_decoder_log();
    bool logging_enabled = (f != NULL && s_total_logged_packets < 1000);

    if (logging_enabled) {
        fprintf(f, "[%lld ms] [RB_DECODE #%d] rb_base=0x%016" PRIx64 " rptr=%u wptr=%u (avail=%u dwords, rb_sz=%u)\n",
                (long long)(g_get_monotonic_time() / 1000),
                s_wptr_event_count, rb_base, rptr, wptr, avail_dwords, rb_size_dwords);
    }

    /* Pass 1: Staging buffer for atomic transaction semantics (Detail 1) */
    KgslRetireStage staged[16];
    uint32_t staged_count = 0;

    uint32_t cur = rptr;
    uint32_t dwords_processed = 0;
    uint32_t packet_count = 0;
    bool span_valid = true;
    const char *blocker_reason = NULL;

    while (cur != wptr && dwords_processed < avail_dwords && packet_count < 512) {
        packet_count++;
        hwaddr pkt_addr = rb_base + cur * 4;
        uint32_t header = 0;
        cpu_physical_memory_read(pkt_addr, &header, sizeof(header));

        /* Guard against reading uninitialized or invalid ringbuffer fill */
        if (header == 0xaaaaaaaa || header == 0 || header == 0xffffffff) {
            span_valid = false;
            blocker_reason = "uninitialized / filler dwords encountered in unread span";
            if (logging_enabled) {
                fprintf(f, "  [pkt #%u @ %u] end-of-stream / filler header: 0x%08x\n",
                        packet_count, cur, header);
            }
            break;
        }

        uint32_t pkt_type = (header >> 28) & 0xf;
        uint32_t payload_len = 0;
        bool is_event_write = false;

        if (pkt_type == 7) {
            payload_len = header & 0x7fff;
            uint32_t opcode = (header >> 16) & 0x7f;

            if (opcode == 0) {
                span_valid = false;
                blocker_reason = "invalid Type 7 opcode (0)";
                if (logging_enabled) {
                    fprintf(f, "  [pkt #%u @ %u] INVALID Type 7 opcode=0 (stopping parse)\n",
                            packet_count, cur);
                }
                break;
            }

            if (opcode == 70 /* CP_EVENT_WRITE */ && payload_len >= 4) {
                is_event_write = true;
            }

            if (logging_enabled) {
                fprintf(f, "  [pkt #%u @ %u] TYPE 7: header=0x%08x opcode=%u len=%u%s\n",
                        packet_count, cur, header, opcode, payload_len,
                        is_event_write ? " (CP_EVENT_WRITE)" : "");
                if (payload_len > 0) {
                    fprintf(f, "    -> payload (%u dwords):", payload_len);
                    for (uint32_t pi = 0; pi < payload_len && pi < 16; pi++) {
                        uint32_t pval = 0;
                        hwaddr paddr = rb_base + ((cur + 1 + pi) % rb_size_dwords) * 4;
                        cpu_physical_memory_read(paddr, &pval, sizeof(pval));
                        fprintf(f, " 0x%08x", pval);
                    }
                    if (payload_len > 16) {
                        fprintf(f, " ...");
                    }
                    fprintf(f, "\n");
                    fflush(f);
                }
            }
        } else if (pkt_type == 4) {
            payload_len = header & 0x7f;
            uint32_t reg = (header >> 8) & 0x3ffff;
            if (logging_enabled) {
                fprintf(f, "  [pkt #%u @ %u] TYPE 4: header=0x%08x reg=0x%05x len=%u\n",
                        packet_count, cur, header, reg, payload_len);
            }
        } else if ((header >> 30) == 3) {
            payload_len = (header >> 16) & 0x3fff;
            uint32_t opcode = (header >> 8) & 0xff;
            if (logging_enabled) {
                fprintf(f, "  [pkt #%u @ %u] TYPE 3: header=0x%08x opcode=%u len=%u\n",
                        packet_count, cur, header, opcode, payload_len);
            }
        } else {
            span_valid = false;
            blocker_reason = "unknown packet header type";
            if (logging_enabled) {
                fprintf(f, "  [pkt #%u @ %u] UNKNOWN HEADER: 0x%08x (stopping parse)\n",
                        packet_count, cur, header);
            }
            break;
        }

        /* Check that packet fits within available unread span */
        if (1 + payload_len > (avail_dwords - dwords_processed)) {
            span_valid = false;
            blocker_reason = "partial packet span (packet length exceeds remaining dwords)";
            if (logging_enabled) {
                fprintf(f, "  [pkt #%u @ %u] MALFORMED: len %u > remaining %u dwords\n",
                        packet_count, cur, 1 + payload_len, avail_dwords - dwords_processed);
            }
            break;
        }

        if (is_event_write) {
            uint32_t payload[4];
            for (uint32_t i = 0; i < 4; i++) {
                hwaddr waddr = rb_base + ((cur + 1 + i) % rb_size_dwords) * 4;
                cpu_physical_memory_read(waddr, &payload[i], sizeof(uint32_t));
            }
            uint32_t event_type = payload[0];
            uint64_t target_gpa = ((uint64_t)payload[2] << 32) | payload[1];
            uint32_t timestamp = payload[3];
            if (logging_enabled) {
                fprintf(f, "    -> CP_EVENT_WRITE: event=0x%08x target_gpa=0x%016" PRIx64 " ts=%u\n",
                        event_type, target_gpa, timestamp);
            }

            /*
             * Memstore timestamp retirement validation:
             * 1. Event selector must have bit 31 set (interrupt/fence completion signal).
             * 2. Target GPA must lie strictly within confirmed memstore allocation [0xff040000, 0xff048000).
             * 3. Target GPA must be 4-byte aligned and correspond to a 40-byte slot's eoptimestamp (+8).
             * 4. Full 4-byte destination must reside in guest RAM before writing.
             */
            bool valid_event = (event_type & 0x80000000U) != 0;
            bool in_memstore = (target_gpa >= 0xff040000ULL && (target_gpa + 4) <= 0xff048000ULL);
            bool valid_slot  = in_memstore && ((target_gpa & 3) == 0) &&
                               (((target_gpa - 0xff040000ULL) % 40) == 8);
            bool is_ram      = valid_slot &&
                               !cpu_physical_memory_is_io(target_gpa) &&
                               !cpu_physical_memory_is_io(target_gpa + 3);

            if (valid_event && in_memstore && valid_slot && is_ram) {
                if (staged_count < 16) {
                    staged[staged_count].target_gpa = target_gpa;
                    staged[staged_count].timestamp = timestamp;
                    staged[staged_count].event_type = event_type;
                    staged_count++;
                    if (logging_enabled) {
                        fprintf(f, "    -> [STAGE] staged ts=%u to GPA 0x%016" PRIx64 " (slot #%u)\n",
                                timestamp, target_gpa, staged_count - 1);
                    }
                } else {
                    span_valid = false;
                    blocker_reason = "staging buffer overflow (>16 retirements in batch)";
                    break;
                }
            } else {
                span_valid = false;
                blocker_reason = "CP_EVENT_WRITE retirement validation failed";
                if (logging_enabled) {
                    fprintf(f, "    -> [RETIRE_REJECT] event=0x%08x (valid=%d) gpa=0x%016" PRIx64 " in_memstore=%d slot=%d ram=%d\n",
                            event_type, (int)valid_event, target_gpa, (int)in_memstore, (int)valid_slot, (int)is_ram);
                }
                break;
            }
        }

        s_total_logged_packets++;
        dwords_processed += 1 + payload_len;
        cur = (cur + 1 + payload_len) % rb_size_dwords;
    }

    /* Verify that the full span was consumed to target WPTR */
    if (span_valid && dwords_processed != avail_dwords) {
        span_valid = false;
        blocker_reason = "span length mismatch (dwords_processed != avail_dwords)";
    }

    /* Validate shadow RPTR destination prior to any commits (Detail 1) */
    uint64_t shadow_gpa = 0;
    if (span_valid && s->retire_rptr) {
        shadow_gpa = ((uint64_t)s->regs[A6XX_CP_RB_RPTR_ADDR_HI_IDX] << 32) |
                      s->regs[A6XX_CP_RB_RPTR_ADDR_LO_IDX];
        bool shadow_aligned = ((shadow_gpa & 3) == 0) && (shadow_gpa != 0);
        bool shadow_in_scratch = (shadow_gpa >= 0xff048000ULL && (shadow_gpa + 4) <= 0xff049000ULL);
        bool shadow_is_ram = shadow_aligned && shadow_in_scratch &&
                             !cpu_physical_memory_is_io(shadow_gpa) &&
                             !cpu_physical_memory_is_io(shadow_gpa + 3);

        if (!shadow_is_ram) {
            span_valid = false;
            blocker_reason = "shadow RPTR destination validation failed";
            if (logging_enabled) {
                fprintf(f, "    -> [RPTR_HOLD_BLOCKER] shadow address invalid (GPA 0x%016" PRIx64 ", aligned=%d in_scratch=%d ram=%d)\n",
                        shadow_gpa, (int)shadow_aligned, (int)shadow_in_scratch, (int)shadow_is_ram);
            }
        }
    }

    /* Pass 2: Atomic commit of accepted retirements, RPTR advance, and IRQ assertion */
    if (span_valid) {
        /* 1. Commit memstore timestamps if retire is enabled */
        if (s->retire) {
            for (uint32_t i = 0; i < staged_count; i++) {
                uint32_t ts_le = cpu_to_le32(staged[i].timestamp);
                cpu_physical_memory_write(staged[i].target_gpa, &ts_le, sizeof(ts_le));
                if (logging_enabled) {
                    fprintf(f, "    -> [RETIRE_COMMIT] wrote ts=%u to GPA 0x%016" PRIx64 "\n",
                            staged[i].timestamp, staged[i].target_gpa);
                }
            }
        }

        /* 2. Advance shadow RPTR and hardware RPTR if retire_rptr is enabled */
        if (s->retire_rptr) {
            uint32_t rptr_le = cpu_to_le32(wptr);
            cpu_physical_memory_write(shadow_gpa, &rptr_le, sizeof(rptr_le));
            s->regs[A6XX_CP_RB_RPTR_IDX] = wptr;
            if (logging_enabled) {
                fprintf(f, "    -> [RPTR_ADVANCE] hardware RPTR=%u, shadow RPTR written to GPA 0x%016" PRIx64 " (val=%u)\n",
                        wptr, shadow_gpa, wptr);
            }

            /* 3. Phase 4: Signal level-triggered IRQ if retire_irq is enabled (Detail 2) */
            if (s->retire_irq && staged_count > 0) {
                bool trigger_irq = false;
                for (uint32_t i = 0; i < staged_count; i++) {
                    if (staged[i].event_type & 0x80000000U) {
                        trigger_irq = true;
                        break;
                    }
                }
                if (trigger_irq) {
                    s->regs[A6XX_RBBM_INT_0_STATUS_IDX] |= A6XX_INT_CP_CACHE_FLUSH_TS_MASK;
                    qcom_kgsl_update_irq(s);
                    if (logging_enabled) {
                        fprintf(f, "    -> [IRQ_ASSERT] bit 20 asserted in INT_0_STATUS (status=0x%08x, mask=0x%08x)\n",
                                s->regs[A6XX_RBBM_INT_0_STATUS_IDX], s->regs[A6XX_RBBM_INT_0_MASK_IDX]);
                    }
                }
            }
        }
    } else {
        /* Abort / Blocker: zero mutations occurred to guest memstore or hardware RPTR */
        if (logging_enabled) {
            fprintf(f, "    -> [RETIRE_HOLD_BLOCKER] RPTR held at %u (staged=%u discarded, blocker='%s')\n",
                    rptr, staged_count, blocker_reason ? blocker_reason : "validation failed");
        }
    }

    if (f) {
        fflush(f);
        fclose(f);
    }
}

static void qcom_kgsl_mmio_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    QcomKgslState *s = opaque;
    uint32_t idx = offset / 4;

    if (offset >= KGSL_MMIO_SIZE) {
        return;
    }

    static const bool kgsl_debug_mmio = false;
    if (kgsl_debug_mmio) {
        static int write_log_count = 0;
        if (write_log_count < 500) {
            write_log_count++;
            FILE *f = fopen("Z:\\Projects\\qemu_work\\phase3_mmio.log", "a");
            if (f) {
                fprintf(f, "[MMIO_WRITE #%d] off=0x%05x val=0x%08" PRIx64 " size=%u\n",
                        write_log_count, (unsigned)offset, value, size);
                fclose(f);
            }
        }
    }

    switch (offset) {
    case KGSL_REG_CMD:
        s->mb_cmd = (uint32_t)value;
        break;
    case KGSL_REG_ARG_GPA_LO:
        s->mb_arg_gpa = (s->mb_arg_gpa & 0xffffffff00000000ULL) | (uint32_t)value;
        break;
    case KGSL_REG_ARG_GPA_HI:
        s->mb_arg_gpa = (s->mb_arg_gpa & 0x00000000ffffffffULL) | (((uint64_t)value) << 32);
        break;
    case KGSL_REG_ARG_SIZE:
        s->mb_arg_size = (uint32_t)value;
        break;
    case KGSL_REG_EXECUTE:
        if (value == 1) {
            s->mb_status = qcom_kgsl_execute_ioctl(s);
        }
        break;
    case A6XX_CP_RB_WPTR_BYTE:
        s->regs[idx] = (uint32_t)value;
        qcom_kgsl_decode_ringbuffer_diagnostic(s, (uint32_t)value);
        break;
    case A6XX_RBBM_INT_CLEAR_CMD_BYTE:
        /* Write-1-to-clear command: clear acknowledged bits in status register */
        s->regs[A6XX_RBBM_INT_0_STATUS_IDX] &= ~(uint32_t)value;
        qcom_kgsl_update_irq(s);
        break;
    case A6XX_RBBM_INT_0_MASK_BYTE:
        s->regs[idx] = (uint32_t)value;
        qcom_kgsl_update_irq(s);
        break;
    case 0x02000: /* A6XX_CP_RB_BASE */
    case 0x02004: /* A6XX_CP_RB_BASE_HI */
        s->regs[idx] = (uint32_t)value;
        s->regs[A6XX_CP_RB_RPTR_IDX] = 0;
        break;
    default:
        s->regs[idx] = (uint32_t)value;
        break;
    }
}

static const MemoryRegionOps qcom_kgsl_mmio_ops = {
    .read = qcom_kgsl_mmio_read,
    .write = qcom_kgsl_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* Unified Ioctl Execution Engine */
static int qcom_kgsl_execute_ioctl(QcomKgslState *s)
{
    uint32_t cmd = s->mb_cmd;
    hwaddr gpa = s->mb_arg_gpa;
    uint32_t size = s->mb_arg_size;

    if (!gpa || size == 0) {
        return -EINVAL;
    }

    hwaddr len = size;
    void *buf = cpu_physical_memory_map(gpa, &len, true);
    if (!buf || len < size) {
        if (buf) cpu_physical_memory_unmap(buf, len, true, 0);
        return -EFAULT;
    }

    int ret = 0;
    static FILE *flog = NULL;
    static bool log_checked = false;
    if (!log_checked) {
        flog = fopen("Z:\\Projects\\qemu_work\\phase18_8_kgsl_trace.log", "w");
        log_checked = true;
    }

    switch (cmd) {
    case IOCTL_KGSL_DEVICE_GETPROPERTY: {
        struct kgsl_device_getproperty *req = (struct kgsl_device_getproperty *)buf;
        if (req->value && req->sizebytes > 0) {
            hwaddr val_len = req->sizebytes;
            void *val_buf = cpu_physical_memory_map(req->value, &val_len, true);
            if (val_buf) {
                ret = qcom_kgsl_getproperty(s, req->type, val_buf, req->sizebytes);
                cpu_physical_memory_unmap(val_buf, val_len, true, val_len);
            } else {
                ret = -EFAULT;
            }
        } else {
            ret = -EINVAL;
        }
        break;
    }

    case IOCTL_KGSL_DRAWCTXT_CREATE: {
        struct kgsl_drawctxt_create *req = (struct kgsl_drawctxt_create *)buf;
        uint32_t id = s->next_context_id++;
        if (id >= KGSL_MAX_CONTEXTS) {
            ret = -ENOMEM;
            break;
        }
        s->contexts[id].active = true;
        s->contexts[id].id = id;
        s->contexts[id].flags = req->flags;
        s->contexts[id].timestamp = 0;
        req->drawctxt_id = id;
        qcom_kgsl_update_memstore(s, id, 0);
        ret = 0;
        break;
    }

    case IOCTL_KGSL_DRAWCTXT_DESTROY: {
        struct kgsl_drawctxt_destroy *req = (struct kgsl_drawctxt_destroy *)buf;
        uint32_t id = req->drawctxt_id;
        if (id < KGSL_MAX_CONTEXTS) {
            s->contexts[id].active = false;
        }
        ret = 0;
        break;
    }

    case IOCTL_KGSL_GPUOBJ_ALLOC: {
        struct kgsl_gpuobj_alloc *alloc = (struct kgsl_gpuobj_alloc *)buf;
        uint32_t id = s->next_obj_id++;
        if (id >= KGSL_MAX_GPUOBJS) {
            ret = -ENOMEM;
            break;
        }
        uint64_t aligned_sz = QEMU_ALIGN_UP(alloc->size, 4096);
        s->gpu_objs[id].active = true;
        s->gpu_objs[id].id = id;
        s->gpu_objs[id].size = alloc->size;
        s->gpu_objs[id].flags = alloc->flags;
        s->gpu_objs[id].gpuaddr = s->next_gpu_va;
        s->gpu_objs[id].mmapsize = aligned_sz;
        s->gpu_objs[id].host_ptr = g_malloc0(aligned_sz);
        s->gpu_objs[id].is_imported = false;

        s->next_gpu_va += aligned_sz;

        alloc->id = id;
        alloc->mmapsize = aligned_sz;
        ret = 0;

        if (flog) {
            fprintf(flog, "[ALLOC #%u] size=%" PRIu64 " (0x%" PRIx64 ") flags=0x%" PRIx64 " va=0x%" PRIx64 " mmapsize=%" PRIu64 "\n",
                    id, (uint64_t)alloc->size, (uint64_t)alloc->size, (uint64_t)alloc->flags,
                    (uint64_t)s->gpu_objs[id].gpuaddr, (uint64_t)alloc->mmapsize);
            fflush(flog);
        }
        break;
    }

    case IOCTL_KGSL_GPUOBJ_FREE: {
        struct kgsl_gpuobj_free *free_req = (struct kgsl_gpuobj_free *)buf;
        uint32_t id = free_req->id;
        if (id < KGSL_MAX_GPUOBJS && s->gpu_objs[id].active) {
            s->gpu_objs[id].active = false;
            if (s->gpu_objs[id].host_ptr && !s->gpu_objs[id].is_imported) {
                g_free(s->gpu_objs[id].host_ptr);
                s->gpu_objs[id].host_ptr = NULL;
            }
        }
        ret = 0;
        break;
    }

    case IOCTL_KGSL_GPUOBJ_INFO: {
        struct kgsl_gpuobj_info *info = (struct kgsl_gpuobj_info *)buf;
        uint32_t id = info->id;
        if (id < KGSL_MAX_GPUOBJS && s->gpu_objs[id].active) {
            info->gpuaddr = s->gpu_objs[id].gpuaddr;
            info->size = s->gpu_objs[id].size;
            info->flags = s->gpu_objs[id].flags;
            info->va_len = s->gpu_objs[id].mmapsize;
            ret = 0;
        } else {
            ret = -EINVAL;
        }
        break;
    }

    case IOCTL_KGSL_GPUOBJ_IMPORT: {
        struct kgsl_gpuobj_import *imp = (struct kgsl_gpuobj_import *)buf;
        uint32_t id = s->next_obj_id++;
        if (id >= KGSL_MAX_GPUOBJS) {
            ret = -ENOMEM;
            break;
        }
        s->gpu_objs[id].active = true;
        s->gpu_objs[id].id = id;
        s->gpu_objs[id].size = 4096; /* Default page if not specified */
        s->gpu_objs[id].flags = imp->flags;
        s->gpu_objs[id].gpuaddr = s->next_gpu_va;
        s->gpu_objs[id].is_imported = true;
        s->next_gpu_va += 0x100000; /* Reserve 1MB span for imported buffer */

        imp->id = id;
        ret = 0;

        if (flog) {
            fprintf(flog, "[IMPORT #%u] type=%u flags=0x%" PRIx64 " priv=0x%" PRIx64 " priv_len=%" PRIu64 " va=0x%" PRIx64 "\n",
                    id, imp->type, (uint64_t)imp->flags, (uint64_t)imp->priv, (uint64_t)imp->priv_len, (uint64_t)s->gpu_objs[id].gpuaddr);
            fflush(flog);
        }
        break;
    }

    case IOCTL_KGSL_GPU_COMMAND: {
        struct kgsl_gpu_command *cmd_req = (struct kgsl_gpu_command *)buf;
        uint32_t ctx_id = cmd_req->context_id;
        uint32_t ts;
        if (ctx_id < KGSL_MAX_CONTEXTS && s->contexts[ctx_id].active) {
            s->contexts[ctx_id].timestamp++;
            ts = s->contexts[ctx_id].timestamp;
        } else {
            s->global_timestamp++;
            ts = s->global_timestamp;
        }
        qcom_kgsl_update_memstore(s, ctx_id, ts);
        cmd_req->timestamp = ts;
        ret = 0;

        if (flog) {
            fprintf(flog, "[GPU_COMMAND] ctx=%u ts=%u flags=0x%" PRIx64 " numcmds=%u (cmdlist=0x%" PRIx64 ") numobjs=%u (objlist=0x%" PRIx64 ") numsyncs=%u\n",
                    ctx_id, ts, (uint64_t)cmd_req->flags, cmd_req->numcmds, (uint64_t)cmd_req->cmdlist,
                    cmd_req->numobjs, (uint64_t)cmd_req->objlist, cmd_req->numsyncs);

            /* Check if any GPU objects in heap contain non-zero data */
            size_t nonzero_heap_bytes = 0;
            for (uint32_t oi = 0; oi < s->next_obj_id && oi < KGSL_MAX_GPUOBJS; oi++) {
                if (s->gpu_objs[oi].active && s->gpu_objs[oi].host_ptr) {
                    const uint32_t *pw = (const uint32_t *)s->gpu_objs[oi].host_ptr;
                    size_t nw = s->gpu_objs[oi].mmapsize / 4;
                    for (size_t wi = 0; wi < nw; wi++) {
                        if (pw[wi] != 0) {
                            nonzero_heap_bytes += 4;
                        }
                    }
                }
            }
            fprintf(flog, "  -> Active GPU objs: %u | Non-zero bytes in host_ptr: %zu\n",
                    s->next_obj_id, nonzero_heap_bytes);
            fflush(flog);
        }
        break;
    }

    case IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID:
    case IOCTL_KGSL_DEVICE_WAITTIMESTAMP: {
        /* Virtual GPU executes commands synchronously; always retired */
        ret = 0;
        break;
    }

    case IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID: {
        struct kgsl_cmdstream_readtimestamp_ctxtid *rt = (struct kgsl_cmdstream_readtimestamp_ctxtid *)buf;
        uint32_t ctx_id = rt->context_id;
        if (ctx_id < KGSL_MAX_CONTEXTS && s->contexts[ctx_id].active) {
            rt->timestamp = s->contexts[ctx_id].timestamp;
        } else {
            rt->timestamp = s->global_timestamp;
        }
        ret = 0;
        break;
    }

    case IOCTL_KGSL_SYNCSOURCE_CREATE:
    case IOCTL_KGSL_SYNCSOURCE_DESTROY:
    case IOCTL_KGSL_SYNCSOURCE_CREATE_FENCE:
    case IOCTL_KGSL_SYNCSOURCE_SIGNAL_FENCE:
    case IOCTL_KGSL_TIMESTAMP_EVENT:
    case IOCTL_KGSL_SETPROPERTY:
    case IOCTL_KGSL_GPUOBJ_SET_INFO:
    case IOCTL_KGSL_GPUOBJ_SYNC:
    case IOCTL_KGSL_SHAREDMEM_FLUSH_CACHE:
        /* Successfully handled stub operations */
        ret = 0;
        break;

    default:
        qemu_log_mask(LOG_UNIMP, "qcom-kgsl: unhandled ioctl cmd=0x%08x\n", cmd);
        ret = 0; /* Return success to allow userspace to proceed */
        break;
    }

    cpu_physical_memory_unmap(buf, len, true, len);
    return ret;
}

/* Device Realization */
static void qcom_kgsl_realize(DeviceState *dev, Error **errp)
{
    QcomKgslState *s = QCOM_KGSL(dev);

    /* Initialize Primary MMIO Window at 0x05090000 */
    memory_region_init_io(&s->mmio, OBJECT(s), &qcom_kgsl_mmio_ops, s,
                          "qcom-kgsl-mmio", KGSL_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);

    /* Initialize Memstore Shadow Page */
    memory_region_init_ram(&s->memstore_mr, OBJECT(s),
                           "qcom-kgsl-memstore", KGSL_MEMSTORE_SIZE, &error_fatal);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->memstore_mr);

    /* Initialize GX and GMU IRQ lines */
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->gx_irq);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->gmu_irq);

    /* Initialize state counters */
    s->next_context_id = 1;
    s->next_obj_id = 1;
    s->next_gpu_va = 0x10000000ULL; /* Start dynamic GPU VA at 256MB */
    s->global_timestamp = 1;

    /* Global context 0 initialized in memstore */
    qcom_kgsl_update_memstore(s, 0, 0);

    qemu_log_mask(LOG_GUEST_ERROR, "qcom-kgsl: Virtual Qualcomm KGSL (Adreno 612) initialized\n");
}

/* Device Reset */
static void qcom_kgsl_reset(DeviceState *dev)
{
    QcomKgslState *s = QCOM_KGSL(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->contexts, 0, sizeof(s->contexts));
    memset(s->gpu_objs, 0, sizeof(s->gpu_objs));

    s->next_context_id = 1;
    s->next_obj_id = 1;
    s->next_gpu_va = 0x10000000ULL;
    s->global_timestamp = 1;
    s->mb_cmd = 0;
    s->mb_arg_gpa = 0;
    s->mb_arg_size = 0;
    s->mb_status = 0;

    qcom_kgsl_update_memstore(s, 0, 0);
    qcom_kgsl_update_irq(s);
}

/* VMState for Checkpointing & Snapshotting */
static const VMStateDescription vmstate_qcom_kgsl = {
    .name = "qcom-kgsl",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomKgslState, KGSL_MMIO_SIZE / 4),
        VMSTATE_UINT32(mb_cmd, QcomKgslState),
        VMSTATE_UINT64(mb_arg_gpa, QcomKgslState),
        VMSTATE_UINT32(mb_arg_size, QcomKgslState),
        VMSTATE_INT32(mb_status, QcomKgslState),
        VMSTATE_UINT32(next_context_id, QcomKgslState),
        VMSTATE_UINT32(next_obj_id, QcomKgslState),
        VMSTATE_UINT64(next_gpu_va, QcomKgslState),
        VMSTATE_UINT32(global_timestamp, QcomKgslState),
        VMSTATE_END_OF_LIST()
    }
};

static Property qcom_kgsl_properties[] = {
    DEFINE_PROP_BOOL("retire", QcomKgslState, retire, false),
    DEFINE_PROP_BOOL("retire-rptr", QcomKgslState, retire_rptr, false),
    DEFINE_PROP_BOOL("retire-irq", QcomKgslState, retire_irq, false),
    DEFINE_PROP_END_OF_LIST(),
};

static void qcom_kgsl_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = qcom_kgsl_realize;
    dc->reset = qcom_kgsl_reset;
    dc->vmsd = &vmstate_qcom_kgsl;
    dc->desc = "Qualcomm KGSL / Adreno 612 Virtual GPU Device";
    device_class_set_props(dc, qcom_kgsl_properties);
}

static const TypeInfo qcom_kgsl_info = {
    .name          = TYPE_QCOM_KGSL,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomKgslState),
    .class_init    = qcom_kgsl_class_init,
};

static void qcom_kgsl_register_types(void)
{
    type_register_static(&qcom_kgsl_info);
}

type_init(qcom_kgsl_register_types)
