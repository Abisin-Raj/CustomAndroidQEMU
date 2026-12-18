#ifndef UI_SHARED_FRAME_WIN32_H
#define UI_SHARED_FRAME_WIN32_H

#include <stdbool.h>
#include <stdint.h>
#include "ui/console.h"

#define QEMU_SHM_DISPLAY_MAGIC          0x5153484DU /* 'QSHM' */
#define QEMU_SHM_DISPLAY_VERSION        2U
#define QEMU_SHM_DISPLAY_MODE_BGRA      0U
#define QEMU_SHM_DISPLAY_MODE_D3D11     1U
#define QEMU_SHM_DISPLAY_PIXEL_OFFSET   4096U
#define QEMU_SHM_DISPLAY_MAX_PIXELS     (32U * 1024U * 1024U)
#define QEMU_SHM_DISPLAY_TOTAL_BYTES    (QEMU_SHM_DISPLAY_PIXEL_OFFSET + QEMU_SHM_DISPLAY_MAX_PIXELS)

typedef struct QemuSharedFrameHeader {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t seq;
    uint32_t mode;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t front_index;
    uint32_t flip_y;
    volatile uint32_t disable_2d_readback;
    uint32_t adapter_luid_low;
    int32_t adapter_luid_high;
    uint64_t generation;
    uint64_t d3d_handles[2];
    uint64_t timestamp_us;
} QemuSharedFrameHeader;

typedef struct QemuSharedFrameState QemuSharedFrameState;

QemuSharedFrameState *qemu_shared_frame_init(void);
void qemu_shared_frame_cleanup(QemuSharedFrameState *s);
bool qemu_shared_frame_is_active(const QemuSharedFrameState *s);
bool qemu_shared_frame_wants_2d_readback(const QemuSharedFrameState *s);
void qemu_shared_frame_publish_surface(QemuSharedFrameState *s,
                                       DisplaySurface *ds);
bool qemu_shared_frame_publish_gl(QemuSharedFrameState *s,
                                  uint32_t guest_tex,
                                  uint32_t cursor_tex,
                                  uint32_t cursor_w,
                                  uint32_t cursor_h,
                                  uint32_t pos_x,
                                  uint32_t pos_y,
                                  uint32_t width,
                                  uint32_t height,
                                  bool y_0_top);

#endif /* UI_SHARED_FRAME_WIN32_H */
