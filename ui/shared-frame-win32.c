#define COBJMACROS
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "ui/egl-helpers.h"
#include "ui/shader.h"
#include "ui/shared-frame-win32.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#ifndef EGL_D3D_TEXTURE_ANGLE
#define EGL_D3D_TEXTURE_ANGLE 0x33A3
#endif
#ifndef EGL_D3D11_DEVICE_ANGLE
#define EGL_D3D11_DEVICE_ANGLE 0x33A1
#endif
#ifndef EGL_DEVICE_EXT
#define EGL_DEVICE_EXT 0x322C
#endif

typedef EGLBoolean (EGLAPIENTRY *PFN_EGL_QUERY_DPY_ATTRIB_EXT)(
    EGLDisplay dpy, EGLint attribute, EGLAttrib *value);
typedef EGLBoolean (EGLAPIENTRY *PFN_EGL_QUERY_DEV_ATTRIB_EXT)(
    EGLDeviceEXT device, EGLint attribute, EGLAttrib *value);

struct QemuSharedFrameState {
    HANDLE mapping;
    HANDLE event;
    QemuSharedFrameHeader *hdr;
    uint8_t *pixel_base;

    bool d3d_probed;
    bool d3d_available;
    ID3D11Device *d3d_dev;
    ID3D11DeviceContext *d3d_ctx;
    uint32_t adapter_luid_low;
    int32_t adapter_luid_high;

    EGLConfig pbuf_cfg;
    EGLContext pbuf_ctx;
    QemuGLShader *gls;
    GLuint read_fbo;

    ID3D11Texture2D *tex[2];
    EGLSurface surf[2];
    uint64_t kmt_handles[2];
    uint32_t tex_w;
    uint32_t tex_h;
    uint32_t back_idx;
    uint64_t generation;
};

static void destroy_d3d_buffers(QemuSharedFrameState *s)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (s->surf[i] != EGL_NO_SURFACE) {
            eglDestroySurface(qemu_egl_display, s->surf[i]);
            s->surf[i] = EGL_NO_SURFACE;
        }
        if (s->tex[i]) {
            ID3D11Texture2D_Release(s->tex[i]);
            s->tex[i] = NULL;
        }
        s->kmt_handles[i] = 0;
    }
    s->tex_w = 0;
    s->tex_h = 0;
    s->back_idx = 0;
}

static bool probe_angle_d3d11(QemuSharedFrameState *s)
{
    PFN_EGL_QUERY_DPY_ATTRIB_EXT qda;
    PFN_EGL_QUERY_DEV_ATTRIB_EXT qdeva;
    EGLAttrib egl_dev = 0;
    EGLAttrib d3d_attr = 0;
    ID3D11Device *dev = NULL;
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    DXGI_ADAPTER_DESC desc;
    static const EGLint pbuf_cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    static const EGLint ctx_es3_attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };
    static const EGLint ctx_es2_attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE,
    };
    EGLint ncfg = 0;

    if (s->d3d_probed) {
        return s->d3d_available;
    }
    s->d3d_probed = true;
    s->d3d_available = false;

    if (!qemu_egl_angle_d3d || qemu_egl_display == EGL_NO_DISPLAY ||
        !qemu_egl_rn_ctx) {
        return false;
    }

    qda = (PFN_EGL_QUERY_DPY_ATTRIB_EXT)eglGetProcAddress(
        "eglQueryDisplayAttribEXT");
    qdeva = (PFN_EGL_QUERY_DEV_ATTRIB_EXT)eglGetProcAddress(
        "eglQueryDeviceAttribEXT");
    if (!qda || !qdeva) {
        return false;
    }

    if (!qda(qemu_egl_display, EGL_DEVICE_EXT, &egl_dev) || !egl_dev) {
        return false;
    }
    if (!qdeva((EGLDeviceEXT)egl_dev, EGL_D3D11_DEVICE_ANGLE, &d3d_attr) ||
        !d3d_attr) {
        return false;
    }

    dev = (ID3D11Device *)(uintptr_t)d3d_attr;
    ID3D11Device_AddRef(dev);
    s->d3d_dev = dev;
    ID3D11Device_GetImmediateContext(dev, &s->d3d_ctx);

    memset(&desc, 0, sizeof(desc));
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice,
                                              (void **)&dxgi_dev))) {
        if (SUCCEEDED(IDXGIDevice_GetAdapter(dxgi_dev, &adapter))) {
            if (SUCCEEDED(IDXGIAdapter_GetDesc(adapter, &desc))) {
                s->adapter_luid_low = (uint32_t)desc.AdapterLuid.LowPart;
                s->adapter_luid_high = (int32_t)desc.AdapterLuid.HighPart;
            }
            IDXGIAdapter_Release(adapter);
        }
        IDXGIDevice_Release(dxgi_dev);
    }

    if (!eglChooseConfig(qemu_egl_display, pbuf_cfg_attrs,
                         &s->pbuf_cfg, 1, &ncfg) || ncfg != 1) {
        warn_report("shared-frame-win32: eglChooseConfig for pbuffer failed");
        return false;
    }

    s->pbuf_ctx = eglCreateContext(qemu_egl_display, s->pbuf_cfg,
                                   qemu_egl_rn_ctx, ctx_es3_attrs);
    if (s->pbuf_ctx == EGL_NO_CONTEXT) {
        s->pbuf_ctx = eglCreateContext(qemu_egl_display, s->pbuf_cfg,
                                       qemu_egl_rn_ctx, ctx_es2_attrs);
    }
    if (s->pbuf_ctx == EGL_NO_CONTEXT) {
        warn_report("shared-frame-win32: eglCreateContext for pbuffer failed: %s",
                    qemu_egl_get_error_string());
        return false;
    }

    s->hdr->adapter_luid_low = s->adapter_luid_low;
    s->hdr->adapter_luid_high = s->adapter_luid_high;
    s->d3d_available = true;
    return true;
}

static bool ensure_d3d_buffers(QemuSharedFrameState *s,
                               uint32_t width, uint32_t height)
{
    D3D11_TEXTURE2D_DESC desc;
    int i;

    if (!probe_angle_d3d11(s)) {
        return false;
    }

    if (s->tex_w == width && s->tex_h == height &&
        s->tex[0] && s->tex[1] &&
        s->surf[0] != EGL_NO_SURFACE && s->surf[1] != EGL_NO_SURFACE) {
        return true;
    }

    destroy_d3d_buffers(s);

    memset(&desc, 0, sizeof(desc));
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    for (i = 0; i < 2; i++) {
        IDXGIResource *dxgi_res = NULL;
        HANDLE shared_h = NULL;
        const EGLint pb_attrs[] = {
            EGL_WIDTH, (EGLint)width,
            EGL_HEIGHT, (EGLint)height,
            EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA,
            EGL_TEXTURE_TARGET, EGL_TEXTURE_2D,
            EGL_NONE,
        };
        HRESULT hr;

        hr = ID3D11Device_CreateTexture2D(s->d3d_dev, &desc, NULL, &s->tex[i]);
        if (FAILED(hr) || !s->tex[i]) {
            warn_report("shared-frame-win32: CreateTexture2D(%ux%u) failed: 0x%08lx",
                        width, height, (unsigned long)hr);
            destroy_d3d_buffers(s);
            return false;
        }

        hr = ID3D11Texture2D_QueryInterface(s->tex[i], &IID_IDXGIResource,
                                            (void **)&dxgi_res);
        if (FAILED(hr) || !dxgi_res) {
            destroy_d3d_buffers(s);
            return false;
        }
        hr = IDXGIResource_GetSharedHandle(dxgi_res, &shared_h);
        IDXGIResource_Release(dxgi_res);
        if (FAILED(hr) || !shared_h) {
            destroy_d3d_buffers(s);
            return false;
        }

        s->surf[i] = eglCreatePbufferFromClientBuffer(
            qemu_egl_display, EGL_D3D_TEXTURE_ANGLE,
            (EGLClientBuffer)s->tex[i], s->pbuf_cfg, pb_attrs);
        if (s->surf[i] == EGL_NO_SURFACE) {
            warn_report("shared-frame-win32: eglCreatePbufferFromClientBuffer failed: %s",
                        qemu_egl_get_error_string());
            destroy_d3d_buffers(s);
            return false;
        }
        s->kmt_handles[i] = (uint64_t)(uintptr_t)shared_h;
    }

    s->tex_w = width;
    s->tex_h = height;
    s->back_idx = 0;
    s->generation++;
    return true;
}

QemuSharedFrameState *qemu_shared_frame_init(void)
{
    const char *env_name = g_getenv("CUSTOM_ANDROID_SHM_DISPLAY");
    QemuSharedFrameState *s;
    g_autofree char *evt_name = NULL;
    g_autofree wchar_t *map_w = NULL;
    g_autofree wchar_t *evt_w = NULL;
    void *view = NULL;

    if (!env_name || !*env_name) {
        return NULL;
    }

    evt_name = g_strdup_printf("%s_evt", env_name);
    map_w = g_utf8_to_utf16(env_name, -1, NULL, NULL, NULL);
    evt_w = g_utf8_to_utf16(evt_name, -1, NULL, NULL, NULL);
    if (!map_w || !evt_w) {
        return NULL;
    }

    s = g_new0(QemuSharedFrameState, 1);
    s->surf[0] = EGL_NO_SURFACE;
    s->surf[1] = EGL_NO_SURFACE;
    s->pbuf_ctx = EGL_NO_CONTEXT;

    s->mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                    0, QEMU_SHM_DISPLAY_TOTAL_BYTES, map_w);
    if (!s->mapping) {
        warn_report("shared-frame-win32: CreateFileMappingW failed (%lu)",
                    GetLastError());
        g_free(s);
        return NULL;
    }

    view = MapViewOfFile(s->mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                         QEMU_SHM_DISPLAY_TOTAL_BYTES);
    if (!view) {
        warn_report("shared-frame-win32: MapViewOfFile failed (%lu)",
                    GetLastError());
        CloseHandle(s->mapping);
        g_free(s);
        return NULL;
    }

    s->event = CreateEventW(NULL, FALSE, FALSE, evt_w);
    s->hdr = (QemuSharedFrameHeader *)view;
    s->pixel_base = (uint8_t *)view + QEMU_SHM_DISPLAY_PIXEL_OFFSET;

    /* Preserve consumer disable_2d_readback if consumer created the mapping. */
    uint32_t existing_readback = s->hdr->disable_2d_readback;
    memset(s->hdr, 0, sizeof(*s->hdr));
    s->hdr->magic = QEMU_SHM_DISPLAY_MAGIC;
    s->hdr->version = QEMU_SHM_DISPLAY_VERSION;
    s->hdr->mode = QEMU_SHM_DISPLAY_MODE_BGRA;
    s->hdr->disable_2d_readback = existing_readback;
    MemoryBarrier();

    return s;
}

void qemu_shared_frame_cleanup(QemuSharedFrameState *s)
{
    if (!s) {
        return;
    }
    if (s->pbuf_ctx != EGL_NO_CONTEXT && qemu_egl_display != EGL_NO_DISPLAY) {
        if (eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           s->pbuf_ctx)) {
            if (s->read_fbo) {
                glDeleteFramebuffers(1, &s->read_fbo);
                s->read_fbo = 0;
            }
            if (s->gls) {
                qemu_gl_fini_shader(s->gls);
                s->gls = NULL;
            }
        }
        eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
    }
    destroy_d3d_buffers(s);
    if (s->pbuf_ctx != EGL_NO_CONTEXT && qemu_egl_display != EGL_NO_DISPLAY) {
        eglDestroyContext(qemu_egl_display, s->pbuf_ctx);
        s->pbuf_ctx = EGL_NO_CONTEXT;
    }
    if (s->d3d_ctx) {
        ID3D11DeviceContext_Release(s->d3d_ctx);
        s->d3d_ctx = NULL;
    }
    if (s->d3d_dev) {
        ID3D11Device_Release(s->d3d_dev);
        s->d3d_dev = NULL;
    }
    if (s->hdr) {
        UnmapViewOfFile(s->hdr);
        s->hdr = NULL;
        s->pixel_base = NULL;
    }
    if (s->mapping) {
        CloseHandle(s->mapping);
        s->mapping = NULL;
    }
    if (s->event) {
        CloseHandle(s->event);
        s->event = NULL;
    }
    g_free(s);
}

bool qemu_shared_frame_is_active(const QemuSharedFrameState *s)
{
    return s && s->hdr != NULL;
}

bool qemu_shared_frame_wants_2d_readback(const QemuSharedFrameState *s)
{
    if (!s || !s->hdr) {
        return true;
    }
    return __atomic_load_n(&s->hdr->disable_2d_readback, __ATOMIC_ACQUIRE) == 0;
}

void qemu_shared_frame_publish_surface(QemuSharedFrameState *s,
                                       DisplaySurface *ds)
{
    int w, h, src_stride, dst_stride;
    size_t total_bytes;
    const uint8_t *src;

    if (!s || !s->hdr || !ds) {
        return;
    }
    if (surface_bits_per_pixel(ds) != 32) {
        return;
    }

    w = surface_width(ds);
    h = surface_height(ds);
    src_stride = surface_stride(ds);
    if (w <= 0 || h <= 0 || src_stride <= 0) {
        return;
    }

    dst_stride = w * 4;
    total_bytes = (size_t)dst_stride * (size_t)h;
    if (total_bytes > QEMU_SHM_DISPLAY_MAX_PIXELS) {
        return;
    }

    src = (const uint8_t *)surface_data(ds);
    if (!src) {
        return;
    }

    if (src_stride == dst_stride) {
        memcpy(s->pixel_base, src, total_bytes);
    } else {
        int y;
        for (y = 0; y < h; y++) {
            memcpy(s->pixel_base + (size_t)y * dst_stride,
                   src + (size_t)y * src_stride, (size_t)dst_stride);
        }
    }

    s->hdr->mode = QEMU_SHM_DISPLAY_MODE_BGRA;
    s->hdr->width = (uint32_t)w;
    s->hdr->height = (uint32_t)h;
    s->hdr->stride = (uint32_t)dst_stride;
    s->hdr->flip_y = 0;
    s->hdr->timestamp_us = (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_REALTIME) / 1000LL);
    MemoryBarrier();
    __atomic_fetch_add(&s->hdr->seq, 1U, __ATOMIC_RELEASE);
    if (s->event) {
        SetEvent(s->event);
    }
}

bool qemu_shared_frame_publish_gl(QemuSharedFrameState *s,
                                  uint32_t guest_tex,
                                  uint32_t cursor_tex,
                                  uint32_t cursor_w,
                                  uint32_t cursor_h,
                                  uint32_t pos_x,
                                  uint32_t pos_y,
                                  uint32_t width,
                                  uint32_t height,
                                  bool y_0_top)
{
    uint32_t back;

    if (!s || !s->hdr || !guest_tex || !width || !height) {
        return false;
    }

    /* Flush any queued GL draws on caller's current context before blitting. */
    glFlush();

    if (!ensure_d3d_buffers(s, width, height)) {
        return false;
    }

    back = s->back_idx;
    if (!eglMakeCurrent(qemu_egl_display, s->surf[back], s->surf[back],
                        s->pbuf_ctx)) {
        warn_report("shared-frame-win32: eglMakeCurrent(pbuf) failed: %s",
                    qemu_egl_get_error_string());
        return false;
    }

    if (cursor_tex && cursor_w && cursor_h) {
        egl_fb src_fb = EGL_FB_INIT;
        egl_fb cur_fb = EGL_FB_INIT;
        egl_fb dst_fb = EGL_FB_INIT;

        if (!s->gls) {
            s->gls = qemu_gl_init_shader();
        }
        src_fb.width = (int)width;
        src_fb.height = (int)height;
        src_fb.texture = guest_tex;
        cur_fb.width = (int)cursor_w;
        cur_fb.height = (int)cursor_h;
        cur_fb.texture = cursor_tex;
        egl_fb_setup_default(&dst_fb, (int)width, (int)height);

        if (s->gls) {
            egl_texture_blit(s->gls, &dst_fb, &src_fb, !y_0_top);
            egl_texture_blend(s->gls, &dst_fb, &cur_fb, !y_0_top,
                              (int)pos_x, (int)pos_y, 1.0, 1.0);
        } else {
            warn_report("shared-frame-win32: qemu_gl_init_shader() failed; falling back");
            eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           EGL_NO_CONTEXT);
            return false;
        }
    } else {
        GLint y1 = y_0_top ? (GLint)height : 0;
        GLint y2 = y_0_top ? 0 : (GLint)height;

        if (!s->read_fbo) {
            glGenFramebuffers(1, &s->read_fbo);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, s->read_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, guest_tex, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glViewport(0, 0, (GLsizei)width, (GLsizei)height);
        glBlitFramebuffer(0, y1, (GLint)width, y2,
                          0, 0, (GLint)width, (GLint)height,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }

    glFlush();
    if (s->d3d_ctx) {
        ID3D11DeviceContext_Flush(s->d3d_ctx);
    }

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);

    s->hdr->mode = QEMU_SHM_DISPLAY_MODE_D3D11;
    s->hdr->width = width;
    s->hdr->height = height;
    s->hdr->stride = width * 4U;
    s->hdr->front_index = back;
    s->hdr->flip_y = 0;
    s->hdr->adapter_luid_low = s->adapter_luid_low;
    s->hdr->adapter_luid_high = s->adapter_luid_high;
    s->hdr->d3d_handles[0] = s->kmt_handles[0];
    s->hdr->d3d_handles[1] = s->kmt_handles[1];
    s->hdr->generation = s->generation;
    s->hdr->timestamp_us = (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_REALTIME) / 1000LL);
    MemoryBarrier();
    __atomic_fetch_add(&s->hdr->seq, 1U, __ATOMIC_RELEASE);
    if (s->event) {
        SetEvent(s->event);
    }

    s->back_idx = back ^ 1U;
    return true;
}
