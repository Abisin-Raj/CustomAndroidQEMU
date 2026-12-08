/*
 * Qualcomm Generic Interface (GENI) Serial Engine UART Emulation
 *
 * Implements minimal GENI UART for earlycon and ttyMSM console.
 */

#include "qemu/osdep.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "chardev/char-fe.h"
#include "exec/address-spaces.h"
#include "sysemu/dma.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "qemu/log.h"
#include "qom/object.h"

#define TYPE_QCOM_GENI_SERIAL "qcom-geni-serial"
OBJECT_DECLARE_SIMPLE_TYPE(QcomGeniSerialState, QCOM_GENI_SERIAL)

#define GENI_STATUS             0x040
#define GENI_SER_M_CLK_CFG      0x048
#define GENI_SER_S_CLK_CFG      0x04c
#define GENI_FW_REVISION_RO     0x068
#define GENI_S_FW_REVISION_RO   0x06c
#define SE_GENI_DMA_MODE_EN     0x258
#define SE_UART_TX_TRANS_LEN    0x270
#define GENI_M_CMD0             0x600
#define GENI_M_CMD_CTRL_REG     0x604
#define GENI_M_IRQ_STATUS       0x610
#define GENI_M_IRQ_EN           0x614
#define GENI_M_IRQ_CLEAR        0x618
#define GENI_S_CMD0             0x630
#define GENI_S_CMD_CTRL_REG     0x634
#define GENI_S_IRQ_STATUS       0x640
#define GENI_S_IRQ_EN           0x644
#define GENI_S_IRQ_CLEAR        0x648
#define GENI_TX_FIFOn           0x700
#define GENI_RX_FIFOn           0x780
#define GENI_TX_FIFO_STATUS     0x800
#define GENI_RX_FIFO_STATUS     0x804
#define SE_DMA_TX_PTR_L         0xc30
#define SE_DMA_TX_PTR_H         0xc34
#define SE_DMA_TX_ATTR          0xc38
#define SE_DMA_TX_LEN           0xc3c
#define SE_DMA_TX_IRQ_STAT      0xc40
#define SE_DMA_TX_IRQ_CLR       0xc44
#define SE_DMA_TX_IRQ_EN        0xc48
#define SE_DMA_TX_IRQ_EN_SET    0xc4c
#define SE_DMA_TX_IRQ_EN_CLR    0xc50
#define SE_DMA_TX_FSM_RST       0xc58
#define SE_DMA_RX_PTR_L         0xd30
#define SE_DMA_RX_PTR_H         0xd34
#define SE_DMA_RX_ATTR          0xd38
#define SE_DMA_RX_LEN           0xd3c
#define SE_DMA_RX_IRQ_STAT      0xd40
#define SE_DMA_RX_IRQ_CLR       0xd44
#define SE_DMA_RX_IRQ_EN        0xd48
#define SE_DMA_RX_IRQ_EN_SET    0xd4c
#define SE_DMA_RX_IRQ_EN_CLR    0xd50
#define SE_DMA_RX_LEN_IN        0xd54
#define SE_DMA_RX_FSM_RST       0xd58
#define SE_HW_PARAM_0           0xe24
#define SE_HW_PARAM_1           0xe28

#define GENI_STATUS_S_CMD_ACTIVE (1U << 12)
#define DMA_TX_DONE             (1U << 0)
#define DMA_RX_DONE             (1U << 0)
#define DMA_RX_EOT              (1U << 1)

#define M_CMD_DONE_EN           (1U << 0)
#define M_CMD_CANCEL_EN         (1U << 2)
#define M_CMD_ABORT_EN          (1U << 5)
#define M_TX_FIFO_WATERMARK_EN  (1U << 30)

#define S_CMD_DONE_EN           (1U << 0)
#define S_CMD_CANCEL_EN         (1U << 2)
#define S_CMD_ABORT_EN          (1U << 5)
#define S_RX_FIFO_WATERMARK_EN  (1U << 26)
#define S_RX_FIFO_LAST_EN       (1U << 27)

#define QUP_HW_VER_REG          0x004

#define GENI_RX_BUF_SIZE        1024

struct QcomGeniSerialState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    MemoryRegion wrapper_mmio;
    qemu_irq irq;
    CharBackend chr;

    uint32_t geni_status;
    uint32_t m_cmd0;
    uint32_t m_irq_status;
    uint32_t m_irq_en;
    uint32_t s_cmd0;
    uint32_t s_irq_status;
    uint32_t s_irq_en;
    uint32_t tx_trans_len;
    uint32_t tx_word_count;
    uint32_t tx_bytes_remaining;
    uint32_t dma_mode_en;

    uint8_t rx_buf[GENI_RX_BUF_SIZE];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_count;

    uint32_t dma_tx_ptr_l;
    uint32_t dma_tx_ptr_h;
    uint32_t dma_tx_irq_stat;
    uint32_t dma_tx_irq_en;
    uint32_t dma_rx_ptr_l;
    uint32_t dma_rx_ptr_h;
    uint32_t dma_rx_max_len;
    uint32_t dma_rx_len_in;
    uint32_t dma_rx_irq_stat;
    uint32_t dma_rx_irq_en;
    bool dma_rx_armed;
};

static void qcom_geni_update_irq(QcomGeniSerialState *s)
{
    bool level = ((s->m_irq_status & s->m_irq_en) != 0) ||
                 ((s->s_irq_status & s->s_irq_en) != 0) ||
                 ((s->dma_tx_irq_stat & s->dma_tx_irq_en) != 0) ||
                 ((s->dma_rx_irq_stat & s->dma_rx_irq_en) != 0);
    qemu_set_irq(s->irq, level ? 1 : 0);
}

static void qcom_geni_flush_dma_rx(QcomGeniSerialState *s)
{
    if (!s->dma_rx_armed || s->rx_count == 0 || s->dma_rx_max_len == 0) {
        return;
    }
    uint64_t addr = ((uint64_t)s->dma_rx_ptr_h << 32) | s->dma_rx_ptr_l;
    if (addr == 0) {
        return;
    }
    uint32_t n = s->rx_count;
    if (n > s->dma_rx_max_len) {
        n = s->dma_rx_max_len;
    }
    uint8_t tmp[GENI_RX_BUF_SIZE];
    for (uint32_t i = 0; i < n; i++) {
        tmp[i] = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1) % GENI_RX_BUF_SIZE;
        s->rx_count--;
    }
    dma_memory_write_relaxed(&address_space_memory, addr, tmp, n);
    s->dma_rx_len_in = n;
    s->dma_rx_armed = false;
    s->dma_rx_irq_stat |= (DMA_RX_DONE | DMA_RX_EOT);
    qemu_chr_fe_accept_input(&s->chr);
    qcom_geni_update_irq(s);
}

static uint32_t qcom_geni_rx_fifo_status(const QcomGeniSerialState *s)
{
    if (s->rx_count == 0) {
        return 0;
    }
    uint32_t count = s->rx_count;
    bool is_last = true;
    if (count > 64) {
        count = 64;
        is_last = false;
    }
    uint32_t wc = (count + 3) / 4;
    uint32_t rem = count % 4;
    uint32_t status = wc & 0x1FFFFFFU;
    if (is_last) {
        status |= (1U << 31) | ((rem & 0x7U) << 28);
    }
    return status;
}

static uint32_t qcom_geni_pop_rx_word(QcomGeniSerialState *s)
{
    uint32_t word = 0;
    uint32_t n = s->rx_count < 4 ? s->rx_count : 4;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1) % GENI_RX_BUF_SIZE;
        s->rx_count--;
        word |= ((uint32_t)b) << (8 * i);
    }
    if (s->rx_count > 0) {
        s->s_irq_status |= S_RX_FIFO_LAST_EN;
        if (s->rx_count >= 4) {
            s->s_irq_status |= S_RX_FIFO_WATERMARK_EN;
        }
    }
    qemu_chr_fe_accept_input(&s->chr);
    qcom_geni_update_irq(s);
    return word;
}

static int qcom_geni_chr_can_receive(void *opaque)
{
    QcomGeniSerialState *s = opaque;
    return (int)(GENI_RX_BUF_SIZE - s->rx_count);
}

static void qcom_geni_chr_receive(void *opaque, const uint8_t *buf, int size)
{
    QcomGeniSerialState *s = opaque;
    int pushed = 0;
    for (int i = 0; i < size && s->rx_count < GENI_RX_BUF_SIZE; i++) {
        s->rx_buf[s->rx_tail] = buf[i];
        s->rx_tail = (s->rx_tail + 1) % GENI_RX_BUF_SIZE;
        s->rx_count++;
        pushed++;
    }
    if (pushed > 0) {
        if (s->dma_rx_armed) {
            qcom_geni_flush_dma_rx(s);
        } else {
            s->s_irq_status |= S_RX_FIFO_LAST_EN;
            if (s->rx_count >= 4) {
                s->s_irq_status |= S_RX_FIFO_WATERMARK_EN;
            }
            qcom_geni_update_irq(s);
        }
    }
}

static uint64_t qcom_geni_wrapper_read(void *opaque, hwaddr offset, unsigned size)
{
    (void)opaque;
    (void)size;
    if (offset == QUP_HW_VER_REG) {
        return 0x20010000U; /* QUPv3 v2.1 */
    }
    return 0;
}

static void qcom_geni_wrapper_write(void *opaque, hwaddr offset, uint64_t val, unsigned size)
{
    (void)opaque;
    (void)offset;
    (void)val;
    (void)size;
}

static const MemoryRegionOps qcom_geni_wrapper_ops = {
    .read = qcom_geni_wrapper_read,
    .write = qcom_geni_wrapper_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint64_t qcom_geni_read(void *opaque, hwaddr offset, unsigned size)
{
    QcomGeniSerialState *s = opaque;
    uint64_t ret = 0;
    (void)size;

    switch (offset) {
    case 0x00: /* QUP_HW_VER */
        ret = 0x02000000;
        break;
    case GENI_STATUS:
        ret = (s->dma_rx_armed || (s->dma_rx_irq_stat & (DMA_RX_DONE | DMA_RX_EOT)) != 0 ||
               s->rx_count > 0) ? GENI_STATUS_S_CMD_ACTIVE : 0;
        break;
    case GENI_FW_REVISION_RO:
    case GENI_S_FW_REVISION_RO:
        ret = 0x00000210; /* Protocol UART (0x2 << 8), version 0x10 */
        break;
    case SE_GENI_DMA_MODE_EN:
        ret = s->dma_mode_en;
        break;
    case SE_UART_TX_TRANS_LEN:
        ret = s->tx_trans_len;
        break;
    case GENI_M_CMD0:
        ret = s->m_cmd0;
        break;
    case GENI_M_CMD_CTRL_REG:
        ret = 0;
        break;
    case GENI_M_IRQ_STATUS:
        ret = s->m_irq_status | M_TX_FIFO_WATERMARK_EN | M_CMD_DONE_EN;
        if (s->m_irq_en != 0) {
            /* When Linux enables IRQ mode, report latched IRQ bits so ISR can clear cleanly */
            ret = s->m_irq_status;
        }
        break;
    case GENI_M_IRQ_EN:
        ret = s->m_irq_en;
        break;
    case GENI_S_CMD0:
        ret = s->s_cmd0;
        break;
    case GENI_S_CMD_CTRL_REG:
        ret = 0;
        break;
    case GENI_S_IRQ_STATUS:
        ret = s->s_irq_status;
        break;
    case GENI_S_IRQ_EN:
        ret = s->s_irq_en;
        break;
    case GENI_RX_FIFOn ... (GENI_RX_FIFOn + 0x7c):
        ret = qcom_geni_pop_rx_word(s);
        break;
    case GENI_TX_FIFO_STATUS:
        ret = 0; /* TX FIFO completely drained */
        break;
    case GENI_RX_FIFO_STATUS:
        ret = qcom_geni_rx_fifo_status(s);
        break;
    case SE_DMA_TX_PTR_L:
        ret = s->dma_tx_ptr_l;
        break;
    case SE_DMA_TX_PTR_H:
        ret = s->dma_tx_ptr_h;
        break;
    case SE_DMA_TX_IRQ_STAT:
        ret = s->dma_tx_irq_stat;
        break;
    case SE_DMA_TX_IRQ_EN:
        ret = s->dma_tx_irq_en;
        break;
    case SE_DMA_RX_PTR_L:
        ret = s->dma_rx_ptr_l;
        break;
    case SE_DMA_RX_PTR_H:
        ret = s->dma_rx_ptr_h;
        break;
    case SE_DMA_RX_LEN:
        ret = s->dma_rx_max_len;
        break;
    case SE_DMA_RX_IRQ_STAT:
        ret = s->dma_rx_irq_stat;
        break;
    case SE_DMA_RX_IRQ_EN:
        ret = s->dma_rx_irq_en;
        break;
    case SE_DMA_RX_LEN_IN:
        ret = s->dma_rx_len_in;
        break;
    case SE_DMA_TX_FSM_RST:
    case SE_DMA_RX_FSM_RST:
        ret = 0;
        break;
    case SE_HW_PARAM_0:
    case SE_HW_PARAM_1:
        ret = 0x20100000; /* FIFO width = 32 bits, depth = 16 words */
        break;
    case GENI_SER_M_CLK_CFG:
    case GENI_SER_S_CLK_CFG:
        ret = 0x11;
        break;
    default:
        ret = 0;
        break;
    }
    return ret;
}

static void qcom_geni_write(void *opaque, hwaddr offset, uint64_t val, unsigned size)
{
    QcomGeniSerialState *s = opaque;
    (void)size;

    switch (offset) {
    case SE_GENI_DMA_MODE_EN:
        s->dma_mode_en = (uint32_t)val & 1U;
        break;
    case SE_UART_TX_TRANS_LEN:
        s->tx_trans_len = (uint32_t)val & 0xFFFFFFU;
        break;
    case GENI_M_CMD0:
        s->m_cmd0 = (uint32_t)val;
        if ((val >> 27) == 1) {
            uint32_t len = (uint32_t)(val & 0xFFFFFFU);
            if (len == 0) {
                len = s->tx_trans_len;
            }
            if (len == 0) {
                len = 4;
            }
            s->tx_bytes_remaining = len;
            s->m_irq_status |= M_TX_FIFO_WATERMARK_EN;
            qcom_geni_update_irq(s);
        }
        break;
    case GENI_M_CMD_CTRL_REG:
        if (val & 0x7U) {
            s->tx_bytes_remaining = 0;
            s->m_irq_status |= M_CMD_CANCEL_EN | M_CMD_ABORT_EN | M_CMD_DONE_EN;
            qcom_geni_update_irq(s);
        }
        break;
    case GENI_M_IRQ_CLEAR:
        s->m_irq_status &= ~(uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case GENI_M_IRQ_EN:
        s->m_irq_en = (uint32_t)val;
        if (s->m_irq_en & M_TX_FIFO_WATERMARK_EN) {
            s->m_irq_status |= M_TX_FIFO_WATERMARK_EN;
        }
        qcom_geni_update_irq(s);
        break;
    case GENI_S_CMD0:
        s->s_cmd0 = (uint32_t)val;
        break;
    case GENI_S_CMD_CTRL_REG:
        if (val & 0x7U) {
            s->s_irq_status |= S_CMD_CANCEL_EN | S_CMD_ABORT_EN | S_CMD_DONE_EN;
            qcom_geni_update_irq(s);
        }
        break;
    case GENI_S_IRQ_CLEAR:
        s->s_irq_status &= ~(uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case GENI_S_IRQ_EN:
        s->s_irq_en = (uint32_t)val;
        if ((s->s_irq_en & (S_RX_FIFO_WATERMARK_EN | S_RX_FIFO_LAST_EN)) && s->rx_count > 0) {
            s->s_irq_status |= S_RX_FIFO_LAST_EN;
            if (s->rx_count >= 4) {
                s->s_irq_status |= S_RX_FIFO_WATERMARK_EN;
            }
        }
        qcom_geni_update_irq(s);
        break;
    case GENI_TX_FIFOn ... (GENI_TX_FIFOn + 0x7c):
    {
        uint32_t word = (uint32_t)val;
        uint8_t bytes[4];
        bytes[0] = word & 0xFF;
        bytes[1] = (word >> 8) & 0xFF;
        bytes[2] = (word >> 16) & 0xFF;
        bytes[3] = (word >> 24) & 0xFF;

        int to_write = 4;
        if (s->tx_bytes_remaining > 0 && s->tx_bytes_remaining < 4) {
            to_write = (int)s->tx_bytes_remaining;
            s->tx_bytes_remaining = 0;
        } else if (s->tx_bytes_remaining >= 4) {
            s->tx_bytes_remaining -= 4;
        }

        for (int i = 0; i < to_write; i++) {
            if (qemu_chr_fe_backend_connected(&s->chr)) {
                qemu_chr_fe_write_all(&s->chr, &bytes[i], 1);
            } else {
                putchar(bytes[i]);
                fflush(stdout);
            }
        }
        if (s->tx_bytes_remaining > 0) {
            s->m_irq_status |= M_TX_FIFO_WATERMARK_EN;
        } else {
            s->m_irq_status &= ~M_TX_FIFO_WATERMARK_EN;
            s->m_irq_status |= M_CMD_DONE_EN;
        }
        qcom_geni_update_irq(s);
        break;
    }
    case SE_DMA_TX_PTR_L:
        s->dma_tx_ptr_l = (uint32_t)val;
        break;
    case SE_DMA_TX_PTR_H:
        s->dma_tx_ptr_h = (uint32_t)val;
        break;
    case SE_DMA_TX_LEN:
    {
        uint32_t len = (uint32_t)val;
        uint64_t addr = ((uint64_t)s->dma_tx_ptr_h << 32) | s->dma_tx_ptr_l;
        if (len > 0 && addr != 0) {
            uint8_t tmp[512];
            uint32_t off = 0;
            while (off < len) {
                uint32_t chunk = (len - off) > sizeof(tmp) ? sizeof(tmp) : (len - off);
                dma_memory_read_relaxed(&address_space_memory, addr + off, tmp, chunk);
                if (qemu_chr_fe_backend_connected(&s->chr)) {
                    qemu_chr_fe_write_all(&s->chr, tmp, (int)chunk);
                } else {
                    fwrite(tmp, 1, chunk, stdout);
                    fflush(stdout);
                }
                off += chunk;
            }
        }
        s->dma_tx_irq_stat |= DMA_TX_DONE;
        qcom_geni_update_irq(s);
        break;
    }
    case SE_DMA_TX_IRQ_CLR:
        s->dma_tx_irq_stat &= ~(uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_TX_IRQ_EN:
        s->dma_tx_irq_en = (uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_TX_IRQ_EN_SET:
        s->dma_tx_irq_en |= (uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_TX_IRQ_EN_CLR:
        s->dma_tx_irq_en &= ~(uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_RX_PTR_L:
        s->dma_rx_ptr_l = (uint32_t)val;
        break;
    case SE_DMA_RX_PTR_H:
        s->dma_rx_ptr_h = (uint32_t)val;
        break;
    case SE_DMA_RX_LEN:
        s->dma_rx_max_len = (uint32_t)val;
        s->dma_rx_armed = (s->dma_rx_max_len > 0);
        qcom_geni_flush_dma_rx(s);
        break;
    case SE_DMA_RX_IRQ_CLR:
        s->dma_rx_irq_stat &= ~(uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_RX_IRQ_EN:
        s->dma_rx_irq_en = (uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_RX_IRQ_EN_SET:
        s->dma_rx_irq_en |= (uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_RX_IRQ_EN_CLR:
        s->dma_rx_irq_en &= ~(uint32_t)val;
        qcom_geni_update_irq(s);
        break;
    case SE_DMA_RX_FSM_RST:
        s->dma_rx_armed = false;
        s->dma_rx_irq_stat |= (1U << 3); /* RX_RESET_DONE */
        qcom_geni_update_irq(s);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps qcom_geni_ops = {
    .read = qcom_geni_read,
    .write = qcom_geni_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void qcom_geni_serial_init(Object *obj)
{
    QcomGeniSerialState *s = QCOM_GENI_SERIAL(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &qcom_geni_ops, s,
                          "qcom-geni-serial", 0x4000);
    sysbus_init_mmio(sbd, &s->mmio);

    memory_region_init_io(&s->wrapper_mmio, obj, &qcom_geni_wrapper_ops, s,
                          "qcom-geni-wrapper", 0x4000);
    sysbus_init_mmio(sbd, &s->wrapper_mmio);

    sysbus_init_irq(sbd, &s->irq);
}

static void qcom_geni_serial_realize(DeviceState *dev, Error **errp)
{
    QcomGeniSerialState *s = QCOM_GENI_SERIAL(dev);
    (void)errp;
    if (qemu_chr_fe_backend_connected(&s->chr)) {
        qemu_chr_fe_set_handlers(&s->chr, qcom_geni_chr_can_receive,
                                 qcom_geni_chr_receive, NULL, NULL,
                                 s, NULL, true);
    }
}

static Property qcom_geni_serial_properties[] = {
    DEFINE_PROP_CHR("chardev", QcomGeniSerialState, chr),
    DEFINE_PROP_END_OF_LIST(),
};

static void qcom_geni_serial_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = qcom_geni_serial_realize;
    device_class_set_props(dc, qcom_geni_serial_properties);
}

static const TypeInfo qcom_geni_serial_info = {
    .name = TYPE_QCOM_GENI_SERIAL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomGeniSerialState),
    .instance_init = qcom_geni_serial_init,
    .class_init = qcom_geni_serial_class_init,
};

static void qcom_geni_serial_register_types(void)
{
    type_register_static(&qcom_geni_serial_info);
}

type_init(qcom_geni_serial_register_types)
