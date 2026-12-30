// Owned D3D11 renderer for ui on Windows (pkg/ui/win/d3d11_win.c):
// - 1 shared ID3D11Device across windows on the minimum-power adapter, with a WARP fallback for
//   headless CI. A D3D11 device costs a few MB of driver memory where a D3D12 one costs about 20.
// - 6 fixed instanced pipelines (quad, vibrancy, tri, glyph, stroke, image) from offline-compiled
//   Shader Model 5.0 bytecode, fed by structured buffers that grow with what a window draws.
// - Frames redraw only the part that changed (damage.h).
// - Tight BGRA readback, compressed PNG export, swapchain hooks (DirectComposition + HWND), and
//   DXGI_ERROR_DEVICE_REMOVED recovery.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "ui_win.h"
#include "../ui_clips.h"
#include "damage.h"
#include "shaders_dxbc.inc"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SWAPCHAIN_BUFFERS     3u
#define SWAPCHAIN_MAX_LATENCY 1u
#define FRAME_LATENCY_WAIT_MS 100u
#define MAX_QUADS          4096u
#define MAX_TRIS           4096u
#define MAX_GLYPHS         32768u
#define MAX_CLIPS          16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
#define MAX_STROKES        4096u
#define MAX_IMAGE_INSTS    1024u
#define MAX_IMAGES         256u
#define MAX_IMAGE_DIM      16384u
#define ATLAS_MIN_ROWS     128u // A power of two, so scaled glyph coordinates stay exact

#define COM_RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static uint64_t now_us(void) {
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart <= 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER ctr = { 0 };
    if (!QueryPerformanceCounter(&ctr) || freq.QuadPart <= 0 || ctr.QuadPart <= 0) return 0uLL;
    uint64_t ticks = (uint64_t)ctr.QuadPart;
    uint64_t f = (uint64_t)freq.QuadPart;
    return (ticks / f) * 1000000uLL + ((ticks % f) * 1000000uLL) / f;
}

// -----------------------------------------------------------------------------
// Process-wide refcounted generation-based ID3D11Device + fixed pipeline state
// -----------------------------------------------------------------------------
typedef struct UiPipe {
    ID3D11VertexShader *vs;
    ID3D11PixelShader  *ps;
} UiPipe;

typedef struct UiWinShared {
    IDXGIFactory6           *factory;
    ID3D11Device            *device;
    ID3D11Device4           *dev4; // NULL without ID3D11Device4 support
    HANDLE                   removed_event;
    DWORD                    removed_cookie;
    ID3D11DeviceContext1    *ctx;
    ID3D11DeviceContext4    *ctx4; // NULL without ID3D11Fence support
    SRWLOCK                  ctx_lock; // Windows on other threads share the immediate context
    UiPipe                   quad_ps;
    UiPipe                   vibrancy_ps;
    UiPipe                   tri_ps;
    UiPipe                   glyph_ps;
    UiPipe                   glyph_ct_ps;
    UiPipe                   glyph_color_ps;
    UiPipe                   stroke_ps;
    UiPipe                   image_ps;
    ID3D11BlendState        *blend_over;
    ID3D11BlendState        *blend_punch;
    ID3D11BlendState        *blend_ct;
    ID3D11RasterizerState   *raster;
    ID3D11DepthStencilState *depth_off;
    ID3D11SamplerState      *samplers[2]; // s0 nearest for atlas texels, s1 bilinear for images
    bool                     is_warp;
    bool                     can_clear_view;
    bool                     factory_can_check_current;
    uint32_t                 ref_count;  // Live UiGpu owners; guarded by g_dev_lock
    uint64_t                 generation; // Monotonic generation ID (> 0)
} UiWinShared;

static SRWLOCK      g_dev_lock = SRWLOCK_INIT;
static UiWinShared *g_current[2] = { NULL, NULL }; // [0] = default (min-power HW -> WARP), [1] = forced WARP
static uint64_t     g_next_gen[2] = { 1uLL, 1uLL };

#ifndef FE_FONTSMOOTHINGCLEARTYPE
#define FE_FONTSMOOTHINGCLEARTYPE      0x0002u
#endif
#ifndef FE_FONTSMOOTHINGORIENTATIONBGR
#define FE_FONTSMOOTHINGORIENTATIONBGR 0x0000u
#endif
#ifndef FE_FONTSMOOTHINGORIENTATIONRGB
#define FE_FONTSMOOTHINGORIENTATIONRGB 0x0001u
#endif

typedef struct UiClearTypeCfg {
    bool     bgr;
    uint32_t contrast; // 1000..2200 (gamma = contrast * 0.001f; default 1400)
    int      env_mode; // -1 = unset (grayscale default on D3D11), 0 = off, 1 = opt-in ClearType 3x1
} UiClearTypeCfg;

static SRWLOCK        g_ct_lock = SRWLOCK_INIT;
static UiClearTypeCfg g_ct_cfg = { .contrast = 1400u, .env_mode = -1 };

static uint32_t clamp_ct_contrast(uint32_t fsc) {
    if (fsc == 0u) return 1400u;
    if (fsc < 1000u) return 1000u;
    if (fsc > 2200u) return 2200u;
    return fsc;
}

void ui_gpu_refresh_cleartype(void) {
    UINT fsc = 1400u;
    UINT fso = FE_FONTSMOOTHINGORIENTATIONRGB;
    if (!SystemParametersInfoW(SPI_GETFONTSMOOTHINGCONTRAST, 0u, &fsc, 0u)) fsc = 1400u;
    if (!SystemParametersInfoW(SPI_GETFONTSMOOTHINGORIENTATION, 0u, &fso, 0u)) {
        fso = FE_FONTSMOOTHINGORIENTATIONRGB;
    }
    char buf[8];
    DWORD en = GetEnvironmentVariableA("BLOOD_UI_CLEARTYPE", buf, (DWORD)sizeof(buf));
    int env_mode = -1;
    if (en == 1u && buf[0] == '0') env_mode = 0;
    else if (en == 1u && buf[0] == '1') env_mode = 1;

    AcquireSRWLockExclusive(&g_ct_lock);
    g_ct_cfg.bgr = (fso == FE_FONTSMOOTHINGORIENTATIONBGR);
    g_ct_cfg.contrast = clamp_ct_contrast((uint32_t)fsc);
    g_ct_cfg.env_mode = env_mode;
    ReleaseSRWLockExclusive(&g_ct_lock);
}

static void ct_read_cfg(bool *out_opt_in, uint32_t *out_params) {
    AcquireSRWLockShared(&g_ct_lock);
    bool opt_in = (g_ct_cfg.env_mode == 1);
    uint32_t params = (g_ct_cfg.contrast & 0xFFFu)
                    | (32u << 12u)
                    | (255u << 20u)
                    | (g_ct_cfg.bgr ? 0x10000000u : 0u);
    ReleaseSRWLockShared(&g_ct_lock);
    *out_opt_in = opt_in;
    *out_params = params;
}

static void pipe_release(UiPipe *p) {
    COM_RELEASE(p->vs);
    COM_RELEASE(p->ps);
}

static void shared_destroy(UiWinShared *s) {
    if (!s) return;
    for (uint32_t i = 0u; i < 2u; i++) COM_RELEASE(s->samplers[i]);
    COM_RELEASE(s->depth_off);
    COM_RELEASE(s->raster);
    COM_RELEASE(s->blend_ct);
    COM_RELEASE(s->blend_punch);
    COM_RELEASE(s->blend_over);
    pipe_release(&s->image_ps);
    pipe_release(&s->stroke_ps);
    pipe_release(&s->glyph_color_ps);
    pipe_release(&s->glyph_ct_ps);
    pipe_release(&s->glyph_ps);
    pipe_release(&s->tri_ps);
    pipe_release(&s->vibrancy_ps);
    pipe_release(&s->quad_ps);
    if (s->dev4 && s->removed_event) {
        ID3D11Device4_UnregisterDeviceRemoved(s->dev4, s->removed_cookie);
    }
    if (s->removed_event) {
        CloseHandle(s->removed_event);
        s->removed_event = NULL;
    }
    COM_RELEASE(s->dev4);
    COM_RELEASE(s->ctx4);
    COM_RELEASE(s->ctx);
    COM_RELEASE(s->device);
    COM_RELEASE(s->factory);
    free(s);
}

static bool make_pipe(ID3D11Device *dev, const uint8_t *vs, size_t vs_len, const uint8_t *ps, size_t ps_len, UiPipe *out) {
    HRESULT hr = ID3D11Device_CreateVertexShader(dev, vs, vs_len, NULL, &out->vs);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreatePixelShader(dev, ps, ps_len, NULL, &out->ps);
    if (FAILED(hr)) fprintf(stderr, "ui d3d11: creating a shader failed (0x%08lx)\n", (unsigned long)hr);
    return SUCCEEDED(hr);
}

static ID3D11BlendState *make_blend(ID3D11Device *dev, D3D11_BLEND src) {
    D3D11_BLEND_DESC d;
    memset(&d, 0, sizeof(d));
    d.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){
        .BlendEnable = TRUE,
        .SrcBlend = src,
        .DestBlend = D3D11_BLEND_INV_SRC_ALPHA,
        .BlendOp = D3D11_BLEND_OP_ADD,
        .SrcBlendAlpha = src,
        .DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA,
        .BlendOpAlpha = D3D11_BLEND_OP_ADD,
        .RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL,
    };
    ID3D11BlendState *b = NULL;
    return SUCCEEDED(ID3D11Device_CreateBlendState(dev, &d, &b)) ? b : NULL;
}

static ID3D11BlendState *make_ct_blend(ID3D11Device *dev) {
    D3D11_BLEND_DESC d;
    memset(&d, 0, sizeof(d));
    d.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){
        .BlendEnable = TRUE,
        .SrcBlend = D3D11_BLEND_ONE,
        .DestBlend = D3D11_BLEND_INV_SRC1_COLOR,
        .BlendOp = D3D11_BLEND_OP_ADD,
        .SrcBlendAlpha = D3D11_BLEND_ZERO,
        .DestBlendAlpha = D3D11_BLEND_ONE,
        .BlendOpAlpha = D3D11_BLEND_OP_ADD,
        .RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL,
    };
    ID3D11BlendState *b = NULL;
    return SUCCEEDED(ID3D11Device_CreateBlendState(dev, &d, &b)) ? b : NULL;
}

static bool shared_create_pipelines(UiWinShared *s) {
    ID3D11Device *dev = s->device;
#define PIPE(name, vs, ps) make_pipe(dev, ui_dxbc_##vs, sizeof(ui_dxbc_##vs), ui_dxbc_##ps, sizeof(ui_dxbc_##ps), &s->name)
    if (!PIPE(quad_ps, quad_vs, quad_fs) || !PIPE(vibrancy_ps, quad_vs, vibrancy_fs) || !PIPE(tri_ps, tri_vs, tri_fs)
        || !PIPE(glyph_ps, glyph_vs, glyph_fs) || !PIPE(glyph_ct_ps, glyph_ct_vs, glyph_ct_fs)
        || !PIPE(glyph_color_ps, glyph_color_vs, glyph_color_fs)
        || !PIPE(stroke_ps, stroke_vs, stroke_fs) || !PIPE(image_ps, image_vs, image_fs)) {
        return false;
    }
#undef PIPE
    s->blend_over = make_blend(dev, D3D11_BLEND_ONE);
    s->blend_punch = make_blend(dev, D3D11_BLEND_ZERO);
    s->blend_ct = make_ct_blend(dev);
    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = TRUE;
    (void)ID3D11Device_CreateRasterizerState(dev, &rd, &s->raster);
    D3D11_DEPTH_STENCIL_DESC dd;
    memset(&dd, 0, sizeof(dd));
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.FrontFace = dd.BackFace = (D3D11_DEPTH_STENCILOP_DESC){
        D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS
    };
    (void)ID3D11Device_CreateDepthStencilState(dev, &dd, &s->depth_off);
    for (uint32_t i = 0u; i < 2u; i++) {
        D3D11_SAMPLER_DESC sd;
        memset(&sd, 0, sizeof(sd));
        sd.Filter = i == 0u ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        (void)ID3D11Device_CreateSamplerState(dev, &sd, &s->samplers[i]);
    }
    return s->blend_over && s->blend_punch && s->blend_ct && s->raster && s->depth_off && s->samplers[0] && s->samplers[1];
}

static bool env_is_one(const char *name) {
    char buf[8];
    DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)sizeof(buf));
    return n > 0u && n < (DWORD)sizeof(buf) && buf[0] == '1';
}

static bool create_device(UiWinShared *s, IDXGIAdapter1 *adapter) {
    static const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    ID3D11DeviceContext *ctx = NULL;
    HRESULT hr = E_FAIL;
    if (env_is_one("BLOOD_UI_D3D11_DEBUG")) {
        hr = D3D11CreateDevice(
            (IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, flags | D3D11_CREATE_DEVICE_DEBUG,
            &level, 1u, D3D11_SDK_VERSION, &s->device, NULL, &ctx
        );
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            (IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, flags,
            &level, 1u, D3D11_SDK_VERSION, &s->device, NULL, &ctx
        );
    }
    if (SUCCEEDED(hr)) hr = ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11DeviceContext1, (void **)&s->ctx);
    if (SUCCEEDED(hr)) (void)ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11DeviceContext4, (void **)&s->ctx4);
    COM_RELEASE(ctx);
    if (FAILED(hr)) {
        COM_RELEASE(s->ctx4);
        COM_RELEASE(s->ctx);
        COM_RELEASE(s->device);
        return false;
    }
    // Enable D3D11 multithread protection so Present1/ResizeBuffers on one thread can safely
    // share the immediate context with rendering on another thread without holding ctx_lock across VSync.
    ID3D11Multithread *mt = NULL;
    if (SUCCEEDED(ID3D11DeviceContext1_QueryInterface(s->ctx, &IID_ID3D11Multithread, (void **)&mt)) && mt) {
        (void)ID3D11Multithread_SetMultithreadProtected(mt, TRUE);
        COM_RELEASE(mt);
    }
    D3D11_FEATURE_DATA_D3D11_OPTIONS opts;
    memset(&opts, 0, sizeof(opts));
    if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(s->device, D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts)))) {
        s->can_clear_view = opts.ClearView != FALSE;
    }
    if (SUCCEEDED(ID3D11Device_QueryInterface(s->device, &IID_ID3D11Device4, (void **)&s->dev4)) && s->dev4) {
        s->removed_event = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (s->removed_event) {
            if (FAILED(ID3D11Device4_RegisterDeviceRemovedEvent(s->dev4, s->removed_event, &s->removed_cookie))) {
                CloseHandle(s->removed_event);
                s->removed_event = NULL;
                COM_RELEASE(s->dev4);
            }
        } else {
            COM_RELEASE(s->dev4);
        }
    }
    return true;
}

static UiWinShared *shared_create_new(bool prefer_warp, uint64_t generation) {
    UiWinShared *s = calloc(1u, sizeof(UiWinShared));
    if (!s) return NULL;
    s->generation = generation;
    s->ref_count = 1u;
    InitializeSRWLock(&s->ctx_lock);
    if (env_is_one("BLOOD_UI_FORCE_WARP")) prefer_warp = true;

    HRESULT hr = CreateDXGIFactory2(0u, &IID_IDXGIFactory6, (void **)&s->factory);
    if (FAILED(hr) || !s->factory) {
        shared_destroy(s);
        return NULL;
    }
    s->factory_can_check_current = IDXGIFactory6_IsCurrent(s->factory) != FALSE;

    if (!prefer_warp) {
        // Select minimum-power adapter and inspect GetDesc1 BEFORE D3D11CreateDevice so Optimus
        // dGPUs are never woken by enumeration or device creation.
        for (UINT idx = 0u;; idx++) {
            IDXGIAdapter1 *adapter = NULL;
            hr = IDXGIFactory6_EnumAdapterByGpuPreference(
                s->factory, idx, DXGI_GPU_PREFERENCE_MINIMUM_POWER,
                &IID_IDXGIAdapter1, (void **)&adapter
            );
            if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || !adapter) break;
            DXGI_ADAPTER_DESC1 desc;
            memset(&desc, 0, sizeof(desc));
            HRESULT hd = IDXGIAdapter1_GetDesc1(adapter, &desc);
            // Skip Microsoft Basic Render Driver (0x1414:0x008c) even when Windows omits
            // DXGI_ADAPTER_FLAG_SOFTWARE on a display-only primary proxy (whose ResizeBuffers
            // leaks 6 Event handles per resize), falling through to EnumWarpAdapter.
            bool is_basic_render = (desc.VendorId == 0x1414u && desc.DeviceId == 0x008cu);
            bool skip = FAILED(hd) || ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) || is_basic_render;
            if (!skip && create_device(s, adapter)) {
                COM_RELEASE(adapter);
                break;
            }
            COM_RELEASE(adapter);
        }
    }

    if (!s->device) {
        // Headless CI / software fallback: WARP adapter via IDXGIFactory4::EnumWarpAdapter.
        IDXGIAdapter1 *warp = NULL;
        hr = IDXGIFactory6_EnumWarpAdapter(s->factory, &IID_IDXGIAdapter1, (void **)&warp);
        s->is_warp = SUCCEEDED(hr) && warp && create_device(s, warp);
        COM_RELEASE(warp);
    }
    if (!s->device || !shared_create_pipelines(s)) {
        shared_destroy(s);
        return NULL;
    }
    return s;
}

static bool shared_is_usable(const UiWinShared *s, bool prefer_warp) {
    if (!s || !s->device) return false;
    if (ID3D11Device_GetDeviceRemovedReason(s->device) != S_OK) return false;
    if (!prefer_warp && s->factory && s->factory_can_check_current
        && !IDXGIFactory6_IsCurrent(s->factory)) {
        return false;
    }
    return true;
}

static UiWinShared *shared_acquire(bool prefer_warp) {
    uint32_t idx = prefer_warp ? 1u : 0u;
    AcquireSRWLockExclusive(&g_dev_lock);
    UiWinShared *s = g_current[idx];
    if (!shared_is_usable(s, prefer_warp)) {
        uint64_t gen = g_next_gen[idx]++;
        UiWinShared *fresh = shared_create_new(prefer_warp, gen);
        if (fresh) {
            g_current[idx] = fresh;
            s = fresh;
        } else if (!s || !s->device || ID3D11Device_GetDeviceRemovedReason(s->device) != S_OK) {
            ReleaseSRWLockExclusive(&g_dev_lock);
            return NULL;
        } else {
            s->ref_count++;
        }
    } else {
        s->ref_count++;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    return s;
}

// Atomically acquires a shared generation strictly newer than 'stale_gen' (reusing one another
// window already created, or allocating a brand-new UiWinShared without mutating the old one).
static UiWinShared *shared_acquire_next(uint64_t stale_gen, bool prefer_warp) {
    uint32_t idx = prefer_warp ? 1u : 0u;
    AcquireSRWLockExclusive(&g_dev_lock);
    UiWinShared *cur = g_current[idx];
    if (cur && cur->generation > stale_gen && shared_is_usable(cur, prefer_warp)) {
        cur->ref_count++;
        ReleaseSRWLockExclusive(&g_dev_lock);
        return cur;
    }
    uint64_t gen = g_next_gen[idx]++;
    UiWinShared *fresh = shared_create_new(prefer_warp, gen);
    if (fresh) {
        g_current[idx] = fresh;
    } else if (cur && cur->generation == stale_gen) {
        // Clear dead current slot so subsequent retry attempts allocate cleanly.
        g_current[idx] = NULL;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    return fresh;
}

static bool shared_has_newer_gen(uint64_t dev_gen, bool prefer_warp) {
    uint32_t idx = prefer_warp ? 1u : 0u;
    AcquireSRWLockShared(&g_dev_lock);
    bool newer = g_current[idx] && g_current[idx]->generation > dev_gen;
    ReleaseSRWLockShared(&g_dev_lock);
    return newer;
}

static void shared_release(UiWinShared *s, bool prefer_warp) {
    if (!s) return;
    uint32_t idx = prefer_warp ? 1u : 0u;
    bool destroy_now = false;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (s->ref_count > 0u) s->ref_count--;
    if (s->ref_count == 0u) {
        if (g_current[idx] == s) g_current[idx] = NULL;
        destroy_now = true;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    if (destroy_now) {
        shared_destroy(s);
    }
}

// -----------------------------------------------------------------------------
// Per-window D3D11 Renderer State
// -----------------------------------------------------------------------------
typedef struct TexSlot {
    ID3D11ShaderResourceView *srv;
    uint8_t                  *pixels; // CPU backup kept so uploaded images survive device loss.
    uint32_t                  w, h, row_bytes;
    DXGI_FORMAT               fmt;
    bool                      premul;
} TexSlot;

typedef struct UiGlyphBand {
    uint32_t band;
    uint32_t first;
    uint32_t count;
} UiGlyphBand;

// Metadata for the last staged frame so idle device recovery and unocclusion can redraw it.
typedef struct UiSavedFrame {
    bool        valid;
    bool        ct_ready;
    bool        color_ready;
    uint32_t    ct_params;
    uint32_t    qn, base_q, ov_q;
    uint32_t    tn, base_t, ov_t;
    uint32_t    in_n, base_i, ov_i;
    uint32_t    sn, base_s, ov_s;
    uint32_t    gn, base_g, ov_g, base_ig, ov_ig;
    uint32_t    cn;
    uint32_t    base_max_band, ov_max_band;
    uint32_t    base_mask[UI_BAND_MASK_WORDS];
    uint32_t    ov_mask[UI_BAND_MASK_WORDS];
    UiGlyphBand base_g_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_g_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand base_ig_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_ig_bands[UI_MAX_DRAW_BAND + 1u];
    uint32_t    base_g_band_n, ov_g_band_n, base_ig_band_n, ov_ig_band_n;
} UiSavedFrame;

// A structured buffer rewritten every frame.
typedef struct UiStream {
    ID3D11Buffer             *buf;
    ID3D11ShaderResourceView *srv;
    uint32_t                  cap;
} UiStream;

// Shader registers t0..t5.
enum { STREAM_QUADS, STREAM_TRIS, STREAM_GLYPHS, STREAM_CLIPS, STREAM_STROKES, STREAM_IMAGES, STREAM_COUNT };

struct UiGpu {
    UiWinShared                *shared;
    uint64_t                    dev_gen;
    UiWinSurface                surf;
    bool                        headless;
    uint32_t                    width_pt, height_pt;
    uint32_t                    px_w, px_h;
    float                       scale;
    uint32_t                    frame_ix;
    uint64_t                    device_removed_count;
    uint64_t                    next_recover_us;
    uint64_t                    recover_backoff_us;
    uint32_t                    healthy_presents;
    bool                        device_lost;
    bool                        occluded;
    bool                        missed_frame;
    uint64_t                    swapchain_gen;

    ID3D11Buffer               *frame_cb; // b0
    ID3D11Buffer               *draw_cb;  // b1
    UiStream                    streams[STREAM_COUNT];
    ID3D11Texture2D            *atlas_tex;
    ID3D11ShaderResourceView   *atlas_srv; // t6
    uint32_t                    atlas_rows;
    ID3D11Texture2D            *atlas_ct_tex;
    ID3D11ShaderResourceView   *atlas_ct_srv; // t8 (lazy: NULL when ClearType is off)
    uint32_t                    atlas_ct_rows;
    ID3D11Texture2D            *atlas_color_tex;
    ID3D11ShaderResourceView   *atlas_color_srv; // t7 (lazy: NULL until first color emoji)
    uint32_t                    atlas_color_rows;
    ID3D11Fence                *fence;
    uint64_t                    fence_next;

    // Uploaded & external image slots (t7).
    TexSlot                     images[MAX_IMAGES];
    TexSlot                     externals[UI_MAX_EXTERNAL];

    // Render targets: offscreen target and/or swapchain back buffer.
    ID3D11Texture2D            *target_tex;
    ID3D11RenderTargetView     *target_rtv;
    IDXGISwapChain3            *swapchain;
    ID3D11RenderTargetView     *sc_rtv;
    uint32_t                    sc_ix; // Which back buffer the next frame draws into
    HANDLE                      frame_waitable;
    bool                        swapchain_waitable;
    bool                        frame_latency_ready;
    UiDamage                    damage;
    uint64_t                    image_epoch; // Changes when an image slot gets new contents.

    // CPU staging buffers (grown to fit each frame) + DirectWrite text engine.
    UiText                     *text;
    QuadInst                   *quads;
    TriInst                    *tris;
    GlyphInst                  *glyphs;
    uint32_t                   *glyph_ct_bits;    // Lazy bitset (NULL when ClearType is off)
    uint32_t                    glyph_ct_words;
    uint32_t                   *glyph_color_bits; // Bitset flagging glyphs from atlas_color_tex
    uint32_t                    glyph_color_words;
    ClipRect                   *clips;
    StrokeInst                 *strokes;
    ImageInst                  *imgs;
    uint32_t                    quad_cap, tri_cap, glyph_cap, clip_cap, img_cap;
    uint32_t                    icon_run_prefix;
    UiSavedFrame                last_frame;
};

uint64_t ui_gpu_pending_fence(UiGpu *g, uint64_t token) {
    if (!g || !g->fence || g->device_lost) return 0;
    if (!token) token = g->fence_next;
    return ID3D11Fence_GetCompletedValue(g->fence) < token ? token : 0;
}

// Makes room for `need` items without keeping the old ones. False when `max` or memory runs out.
static bool grow_items(void **items, uint32_t *cap, uint64_t need, uint32_t max, size_t size) {
    if (need > max) need = max;
    if (need <= *cap) return true;
    uint64_t n = *cap > 0u ? *cap : 64u;
    while (n < need) n *= 2u;
    if (n > max) n = max;
    free(*items);
    *items = malloc((size_t)n * size);
    *cap = *items ? (uint32_t)n : 0u;
    return *items != NULL;
}

static void stream_release(UiStream *st) {
    COM_RELEASE(st->srv);
    COM_RELEASE(st->buf);
    st->cap = 0u;
}

static bool stream_write(UiGpu *g, uint32_t slot, const void *items, uint32_t n, uint32_t stride) {
    if (n == 0u) return true;
    UiStream *st = &g->streams[slot];
    ID3D11Device *dev = g->shared->device;
    if (n > st->cap) {
        uint32_t cap = st->cap > 0u ? st->cap : 64u;
        while (cap < n) cap *= 2u;
        stream_release(st);
        D3D11_BUFFER_DESC bd = {
            .ByteWidth = cap * stride,
            .Usage = D3D11_USAGE_DYNAMIC,
            .BindFlags = D3D11_BIND_SHADER_RESOURCE,
            .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
            .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
            .StructureByteStride = stride,
        };
        if (FAILED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &st->buf))) return false;
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)st->buf, NULL, &st->srv))) {
            stream_release(st);
            return false;
        }
        st->cap = cap;
    }
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)st->buf, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) return false;
    memcpy(m.pData, items, (size_t)n * stride);
    ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)st->buf, 0u);
    return true;
}

static ID3D11Buffer *create_cb(ID3D11Device *dev, uint32_t bytes) {
    D3D11_BUFFER_DESC bd = {
        .ByteWidth = bytes,
        .Usage = D3D11_USAGE_DYNAMIC,
        .BindFlags = D3D11_BIND_CONSTANT_BUFFER,
        .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
    };
    ID3D11Buffer *buf = NULL;
    return SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &buf)) ? buf : NULL;
}

static void write_cb(ID3D11DeviceContext1 *ctx, ID3D11Buffer *cb, const void *data, size_t len) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)cb, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) return;
    memcpy(m.pData, data, len);
    ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)cb, 0u);
}

static ID3D11Texture2D *create_tex2d(
    ID3D11Device *dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D11_USAGE usage, UINT bind,
    const D3D11_SUBRESOURCE_DATA *init
) {
    D3D11_TEXTURE2D_DESC td = {
        .Width = w,
        .Height = h,
        .MipLevels = 1u,
        .ArraySize = 1u,
        .Format = fmt,
        .SampleDesc = { 1u, 0u },
        .Usage = usage,
        .BindFlags = bind,
        .CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE : 0u,
    };
    ID3D11Texture2D *tex = NULL;
    return SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, init, &tex)) ? tex : NULL;
}

static ID3D11RenderTargetView *create_rtv(ID3D11Device *dev, ID3D11Texture2D *tex) {
    D3D11_RENDER_TARGET_VIEW_DESC d;
    memset(&d, 0, sizeof(d));
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11RenderTargetView *rtv = NULL;
    return SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tex, &d, &rtv)) ? rtv : NULL;
}

static void drop_targets_locked(UiGpu *g) {
    COM_RELEASE(g->sc_rtv);
    COM_RELEASE(g->target_rtv);
    COM_RELEASE(g->target_tex);
    g->sc_ix = 0u;
    g->damage.valid = false;
    if (g->shared && g->shared->ctx) {
        // DXGI refuses to resize or replace a swapchain whose buffers are still bound.
        ID3D11DeviceContext1_ClearState(g->shared->ctx);
        ID3D11DeviceContext1_Flush(g->shared->ctx);
    }
}

static void drop_targets(UiGpu *g) {
    if (g->shared && g->shared->ctx) {
        AcquireSRWLockExclusive(&g->shared->ctx_lock);
        drop_targets_locked(g);
        ReleaseSRWLockExclusive(&g->shared->ctx_lock);
    } else {
        drop_targets_locked(g);
    }
}

static void release_swapchain(UiGpu *g) {
    if (!g) return;
    if (g->frame_waitable) {
        CloseHandle(g->frame_waitable);
        g->frame_waitable = NULL;
    }
    g->swapchain_waitable = false;
    g->frame_latency_ready = false;
    COM_RELEASE(g->swapchain);
}

static HRESULT create_swapchain_with_flags(
    UiGpu *g, const DXGI_SWAP_CHAIN_DESC1 *scd, IDXGISwapChain1 **out_sc1
) {
    *out_sc1 = NULL;
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP) {
        return IDXGIFactory6_CreateSwapChainForComposition(
            g->shared->factory, (IUnknown *)g->shared->device, scd, NULL, out_sc1
        );
    }
    if (g->surf.kind == UI_WIN_SURFACE_HWND && g->surf.hwnd) {
        return IDXGIFactory6_CreateSwapChainForHwnd(
            g->shared->factory, (IUnknown *)g->shared->device, (HWND)g->surf.hwnd,
            scd, NULL, NULL, out_sc1
        );
    }
    return E_FAIL;
}

// Consumes one token from the DXGI frame-latency semaphore before starting an onscreen frame so
// waiting for VSync sleeps in the kernel instead of spin-waiting inside IDXGISwapChain3::Present.
// Bounded timeout ensures occluded, minimized, or unbound composition swapchains cannot hang.
static void wait_frame_latency(UiGpu *g, DWORD timeout_ms) {
    if (!g || !g->frame_waitable || g->frame_latency_ready) return;
    if (WaitForSingleObject(g->frame_waitable, timeout_ms) == WAIT_OBJECT_0) {
        g->frame_latency_ready = true;
    }
}

static bool ensure_offscreen(UiGpu *g) {
    if (g->target_rtv) return true;
    ID3D11Device *dev = g->shared->device;
    g->target_tex = create_tex2d(
        dev, g->px_w, g->px_h, DXGI_FORMAT_B8G8R8A8_TYPELESS, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, NULL
    );
    if (g->target_tex) g->target_rtv = create_rtv(dev, g->target_tex);
    if (!g->target_rtv) COM_RELEASE(g->target_tex);
    return g->target_rtv != NULL;
}

static bool configure_targets(UiGpu *g) {
    uint32_t pw = (uint32_t)lroundf((float)g->width_pt * g->scale);
    uint32_t ph = (uint32_t)lroundf((float)g->height_pt * g->scale);
    if (pw == 0u) pw = 1u;
    if (ph == 0u) ph = 1u;
    if (pw > MAX_IMAGE_DIM) pw = MAX_IMAGE_DIM;
    if (ph > MAX_IMAGE_DIM) ph = MAX_IMAGE_DIM;

    bool have_target = g->headless ? (g->target_rtv != NULL) : (g->sc_rtv != NULL);
    if (have_target && g->px_w == pw && g->px_h == ph) return true;

    if (!g->shared || !g->shared->device) {
        drop_targets(g);
        return false;
    }

    if (g->headless) {
        drop_targets(g);
        g->px_w = pw;
        g->px_h = ph;
        return ensure_offscreen(g);
    }

    // Hold ctx_lock across ClearState + swapchain creation/ResizeBuffers so another window's
    // thread cannot touch the shared immediate context while DXGI mutates the swapchain.
    AcquireSRWLockExclusive(&g->shared->ctx_lock);
    drop_targets_locked(g);
    g->px_w = pw;
    g->px_h = ph;

    // Swapchain path (DirectComposition or HWND).
    bool sc_ok = true;
    HRESULT sc_hr = S_OK;
    if (!g->swapchain) {
        DXGI_SWAP_CHAIN_DESC1 scd;
        memset(&scd, 0, sizeof(scd));
        scd.Width = pw;
        scd.Height = ph;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1u;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = SWAPCHAIN_BUFFERS;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; // Keeps old contents, so a frame can redraw one part.
        scd.AlphaMode = (g->surf.kind == UI_WIN_SURFACE_DCOMP)
            ? DXGI_ALPHA_MODE_PREMULTIPLIED
            : DXGI_ALPHA_MODE_IGNORE;

        if (g->surf.kind != UI_WIN_SURFACE_DCOMP && !(g->surf.kind == UI_WIN_SURFACE_HWND && g->surf.hwnd)) {
            sc_ok = false;
        } else {
            scd.Flags = (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            bool waitable = true;
            IDXGISwapChain1 *sc1 = NULL;
            sc_hr = create_swapchain_with_flags(g, &scd, &sc1);
            if (FAILED(sc_hr) || !sc1) {
                COM_RELEASE(sc1);
                scd.Flags = 0u;
                waitable = false;
                sc_hr = create_swapchain_with_flags(g, &scd, &sc1);
            }
            if (FAILED(sc_hr) || !sc1) {
                COM_RELEASE(sc1);
                sc_ok = false;
            } else {
                sc_hr = IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&g->swapchain);
                COM_RELEASE(sc1);
                if (FAILED(sc_hr) || !g->swapchain) {
                    sc_ok = false;
                } else {
                    // Record the creation flag even if querying the handle fails: DXGI requires ResizeBuffers
                    // to pass the exact same DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT bit.
                    g->swapchain_waitable = waitable;
                    g->frame_latency_ready = false;
                    if (waitable) {
                        HRESULT lhr = IDXGISwapChain3_SetMaximumFrameLatency(g->swapchain, SWAPCHAIN_MAX_LATENCY);
                        if (SUCCEEDED(lhr)) {
                            HANDLE fh = IDXGISwapChain3_GetFrameLatencyWaitableObject(g->swapchain);
                            if (fh != NULL && fh != INVALID_HANDLE_VALUE) {
                                g->frame_waitable = fh;
                            }
                        }
                    }
                    g->swapchain_gen++;
                }
            }
        }
    } else {
        UINT sc_flags = g->swapchain_waitable ? (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;
        sc_hr = IDXGISwapChain3_ResizeBuffers(
            g->swapchain, SWAPCHAIN_BUFFERS, pw, ph, DXGI_FORMAT_B8G8R8A8_UNORM, sc_flags
        );
        if (FAILED(sc_hr)) sc_ok = false;
    }

    if (sc_ok) {
        // Buffer 0 is always the one the next frame draws into.
        ID3D11Texture2D *bb = NULL;
        if (SUCCEEDED(IDXGISwapChain3_GetBuffer(g->swapchain, 0u, &IID_ID3D11Texture2D, (void **)&bb)) && bb) {
            g->sc_rtv = create_rtv(g->shared->device, bb);
            COM_RELEASE(bb);
        }
        sc_ok = g->sc_rtv != NULL;
    }
    ReleaseSRWLockExclusive(&g->shared->ctx_lock);
    if (!sc_ok && (sc_hr == DXGI_ERROR_DEVICE_REMOVED || sc_hr == DXGI_ERROR_DEVICE_RESET)) {
        g->device_lost = true;
    }
    return sc_ok;
}

static ID3D11ShaderResourceView *upload_rgba(
    UiGpu *g, const uint8_t *pixels, uint32_t w, uint32_t h, uint32_t row_bytes, DXGI_FORMAT fmt
) {
    if (!g->shared || !g->shared->device) return NULL;
    D3D11_SUBRESOURCE_DATA init = { .pSysMem = pixels, .SysMemPitch = row_bytes };
    ID3D11Texture2D *tex = create_tex2d(g->shared->device, w, h, fmt, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, &init);
    if (!tex) return NULL;
    ID3D11ShaderResourceView *srv = NULL;
    (void)ID3D11Device_CreateShaderResourceView(g->shared->device, (ID3D11Resource *)tex, NULL, &srv);
    COM_RELEASE(tex);
    return srv;
}

static void tex_slot_free(TexSlot *slot) {
    COM_RELEASE(slot->srv);
    free(slot->pixels);
    memset(slot, 0, sizeof(*slot));
}

static void restore_tex_slots(UiGpu *g, TexSlot *slots, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        if (slots[i].pixels && !slots[i].srv) {
            slots[i].srv = upload_rgba(g, slots[i].pixels, slots[i].w, slots[i].h, slots[i].row_bytes, slots[i].fmt);
            g->image_epoch++;
        }
    }
}

static void release_gpu_objects(UiGpu *g) {
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) COM_RELEASE(g->images[i].srv);
    for (uint32_t i = 0u; i < UI_MAX_EXTERNAL; i++) COM_RELEASE(g->externals[i].srv);
    COM_RELEASE(g->atlas_color_srv);
    COM_RELEASE(g->atlas_color_tex);
    g->atlas_color_rows = 0u;
    COM_RELEASE(g->atlas_ct_srv);
    COM_RELEASE(g->atlas_ct_tex);
    g->atlas_ct_rows = 0u;
    COM_RELEASE(g->atlas_srv);
    COM_RELEASE(g->atlas_tex);
    g->atlas_rows = 0u;
    for (uint32_t i = 0u; i < STREAM_COUNT; i++) stream_release(&g->streams[i]);
    COM_RELEASE(g->draw_cb);
    COM_RELEASE(g->frame_cb);
    COM_RELEASE(g->fence);
    release_swapchain(g);
    drop_targets(g);
}

// Makes the atlas texture tall enough for the rows in use, doubling it as fonts fill it.
static bool fit_atlas(UiGpu *g) {
    uint32_t need = ui_text_atlas_rows(g->text);
    if (g->atlas_srv && need <= g->atlas_rows) return true;
    uint32_t rows = g->atlas_rows > 0u ? g->atlas_rows : ATLAS_MIN_ROWS;
    while (rows < need) rows *= 2u;
    ID3D11Device *dev = g->shared->device;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11Texture2D *tex = create_tex2d(dev, UI_ATLAS_DIM, rows, DXGI_FORMAT_R8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, NULL);
    if (tex) (void)ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);
    if (!srv) {
        COM_RELEASE(tex);
        return false;
    }
    COM_RELEASE(g->atlas_srv);
    COM_RELEASE(g->atlas_tex);
    g->atlas_tex = tex;
    g->atlas_srv = srv;
    g->atlas_rows = rows;
    ui_text_mark_all_dirty(g->text);
    return true;
}

// Copies atlas rows through a short-lived staging texture. UpdateSubresource would make the driver
// keep megabytes of upload memory for the few glyphs a terminal adds.
static void upload_atlas_rows(UiGpu *g, uint32_t y0, uint32_t y1) {
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    ID3D11Resource *atlas = (ID3D11Resource *)g->atlas_tex;
    const uint8_t *src = ui_text_atlas(g->text) + (size_t)y0 * UI_ATLAS_DIM;
    ID3D11Texture2D *tmp = create_tex2d(g->shared->device, UI_ATLAS_DIM, y1 - y0, DXGI_FORMAT_R8_UNORM, D3D11_USAGE_STAGING, 0u, NULL);
    D3D11_MAPPED_SUBRESOURCE m;
    if (tmp && SUCCEEDED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)tmp, 0u, D3D11_MAP_WRITE, 0u, &m))) {
        for (uint32_t y = 0u; y < y1 - y0; y++)
            memcpy((uint8_t *)m.pData + (size_t)y * m.RowPitch, src + (size_t)y * UI_ATLAS_DIM, UI_ATLAS_DIM);
        ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)tmp, 0u);
        ID3D11DeviceContext1_CopySubresourceRegion(ctx, atlas, 0u, 0u, y0, 0u, (ID3D11Resource *)tmp, 0u, NULL);
    } else {
        D3D11_BOX box = { 0u, y0, 0u, UI_ATLAS_DIM, y1, 1u };
        ID3D11DeviceContext1_UpdateSubresource(ctx, atlas, 0u, &box, src, UI_ATLAS_DIM, 0u);
    }
    COM_RELEASE(tmp);
}

static bool fit_atlas_ct(UiGpu *g) {
    uint32_t need = ui_text_atlas_rgba_rows(g->text);
    if (need == 0u) return true;
    if (g->atlas_ct_srv && need <= g->atlas_ct_rows) return true;
    uint32_t rows = g->atlas_ct_rows > 0u ? g->atlas_ct_rows : ATLAS_MIN_ROWS;
    while (rows < need) rows *= 2u;
    if (rows > UI_ATLAS_DIM) rows = UI_ATLAS_DIM;
    ID3D11Device *dev = g->shared->device;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11Texture2D *tex = create_tex2d(dev, UI_ATLAS_DIM, rows, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, NULL);
    if (tex) (void)ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);
    if (!srv) {
        COM_RELEASE(tex);
        return false;
    }
    COM_RELEASE(g->atlas_ct_srv);
    COM_RELEASE(g->atlas_ct_tex);
    g->atlas_ct_tex = tex;
    g->atlas_ct_srv = srv;
    g->atlas_ct_rows = rows;
    ui_text_mark_dirty_rgba_range(g->text, 0u, need);
    return true;
}

static void upload_atlas_ct_rows(UiGpu *g, uint32_t y0, uint32_t y1) {
    if (!g->atlas_ct_tex || !ui_text_atlas_rgba(g->text)) return;
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    ID3D11Resource *atlas = (ID3D11Resource *)g->atlas_ct_tex;
    const uint32_t row_bytes = UI_ATLAS_DIM * 4u;
    const uint8_t *src = ui_text_atlas_rgba(g->text) + (size_t)y0 * row_bytes;
    ID3D11Texture2D *tmp = create_tex2d(g->shared->device, UI_ATLAS_DIM, y1 - y0, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0u, NULL);
    D3D11_MAPPED_SUBRESOURCE m;
    if (tmp && SUCCEEDED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)tmp, 0u, D3D11_MAP_WRITE, 0u, &m))) {
        for (uint32_t y = 0u; y < y1 - y0; y++)
            memcpy((uint8_t *)m.pData + (size_t)y * m.RowPitch, src + (size_t)y * row_bytes, row_bytes);
        ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)tmp, 0u);
        ID3D11DeviceContext1_CopySubresourceRegion(ctx, atlas, 0u, 0u, y0, 0u, (ID3D11Resource *)tmp, 0u, NULL);
    } else {
        D3D11_BOX box = { 0u, y0, 0u, UI_ATLAS_DIM, y1, 1u };
        ID3D11DeviceContext1_UpdateSubresource(ctx, atlas, 0u, &box, src, row_bytes, 0u);
    }
    COM_RELEASE(tmp);
}

static bool fit_atlas_color(UiGpu *g) {
    uint32_t need = ui_text_atlas_color_rows(g->text);
    if (need == 0u) return true;
    if (g->atlas_color_srv && need <= g->atlas_color_rows) return true;
    uint32_t rows = g->atlas_color_rows > 0u ? g->atlas_color_rows : ATLAS_MIN_ROWS;
    while (rows < need) rows *= 2u;
    if (rows > UI_ATLAS_DIM) rows = UI_ATLAS_DIM;
    ID3D11Device *dev = g->shared->device;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11Texture2D *tex = create_tex2d(dev, UI_ATLAS_DIM, rows, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, NULL);
    if (tex) (void)ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);
    if (!srv) {
        COM_RELEASE(tex);
        return false;
    }
    COM_RELEASE(g->atlas_color_srv);
    COM_RELEASE(g->atlas_color_tex);
    g->atlas_color_tex = tex;
    g->atlas_color_srv = srv;
    g->atlas_color_rows = rows;
    ui_text_mark_dirty_color_range(g->text, 0u, need);
    return true;
}

static void upload_atlas_color_rows(UiGpu *g, uint32_t y0, uint32_t y1) {
    if (!g->atlas_color_tex || !ui_text_atlas_color(g->text)) return;
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    ID3D11Resource *atlas = (ID3D11Resource *)g->atlas_color_tex;
    const uint32_t row_bytes = UI_ATLAS_DIM * 4u;
    const uint8_t *src = ui_text_atlas_color(g->text) + (size_t)y0 * row_bytes;
    ID3D11Texture2D *tmp = create_tex2d(g->shared->device, UI_ATLAS_DIM, y1 - y0, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_STAGING, 0u, NULL);
    D3D11_MAPPED_SUBRESOURCE m;
    if (tmp && SUCCEEDED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)tmp, 0u, D3D11_MAP_WRITE, 0u, &m))) {
        for (uint32_t y = 0u; y < y1 - y0; y++)
            memcpy((uint8_t *)m.pData + (size_t)y * m.RowPitch, src + (size_t)y * row_bytes, row_bytes);
        ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)tmp, 0u);
        ID3D11DeviceContext1_CopySubresourceRegion(ctx, atlas, 0u, 0u, y0, 0u, (ID3D11Resource *)tmp, 0u, NULL);
    } else {
        D3D11_BOX box = { 0u, y0, 0u, UI_ATLAS_DIM, y1, 1u };
        ID3D11DeviceContext1_UpdateSubresource(ctx, atlas, 0u, &box, src, row_bytes, 0u);
    }
    COM_RELEASE(tmp);
}

static bool create_gpu_objects(UiGpu *g) {
    ID3D11Device *dev = g->shared->device;
    g->dev_gen = g->shared->generation;
    g->fence_next = 0uLL;
    ID3D11Device5 *dev5 = NULL;
    if (g->shared->ctx4 && SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device5, (void **)&dev5))) {
        (void)ID3D11Device5_CreateFence(dev5, 0uLL, D3D11_FENCE_FLAG_NONE, &IID_ID3D11Fence, (void **)&g->fence);
        COM_RELEASE(dev5);
    }
    g->frame_cb = create_cb(dev, 16u);
    g->draw_cb = create_cb(dev, 16u);
    if (!g->frame_cb || !g->draw_cb || !fit_atlas(g) || !configure_targets(g)) return false;
    restore_tex_slots(g, g->images, MAX_IMAGES);
    restore_tex_slots(g, g->externals, UI_MAX_EXTERNAL);
    return true;
}

void ui_gpu_set_theme(UiGpu *g, bool light) {
    if (!g) return;
    if (g->surf.theme_light != light) {
        g->surf.theme_light = light;
        g->damage.valid = false;
        g->last_frame.valid = false;
    }
}

void ui_gpu_set_shader_ready_cb(UiGpu *g, void (*cb)(void *), void *ctx) {
    (void)g; (void)cb; (void)ctx;
}

bool ui_gpu_reload_shaders_async(UiGpu *g, const uint8_t *hlsl_src, uint64_t len) {
    (void)g; (void)hlsl_src; (void)len;
    return false;
}

uint64_t ui_gpu_shader_reload_status(UiGpu *g, uint8_t *msg_out, uint64_t msg_cap) {
    (void)g; (void)msg_out; (void)msg_cap;
    return 0uLL;
}

UiGpu *ui_gpu_create(const UiWinSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    UiGpu *g = calloc(1, sizeof(UiGpu));
    if (!g) return NULL;
    if (surf) g->surf = *surf;
    ui_gpu_refresh_cleartype();
    g->headless = (!surf || surf->kind == UI_WIN_SURFACE_HEADLESS);
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    g->scale = (isfinite(scale) && scale >= 0.5f) ? scale : 1.0f;
    g->text = ui_text_create(g->scale);
    g->shared = shared_acquire(g->surf.prefer_warp);
    if (!g->text || !g->shared || !create_gpu_objects(g)) {
        ui_gpu_destroy(g);
        return NULL;
    }
    return g;
}

void ui_gpu_destroy(UiGpu *g) {
    if (!g) return;
    release_gpu_objects(g);
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) tex_slot_free(&g->images[i]);
    for (uint32_t i = 0u; i < UI_MAX_EXTERNAL; i++) tex_slot_free(&g->externals[i]);
    if (g->shared) {
        shared_release(g->shared, g->surf.prefer_warp);
        g->shared = NULL;
    }
    if (g->text) {
        ui_text_destroy(g->text);
        g->text = NULL;
    }
    ui_damage_free(&g->damage);
    free(g->strokes);
    free(g->imgs);
    free(g->clips);
    free(g->glyph_color_bits);
    free(g->glyph_ct_bits);
    free(g->glyphs);
    free(g->tris);
    free(g->quads);
    free(g);
}

bool ui_gpu_resize(UiGpu *g, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!g) return false;
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    if (isfinite(scale) && scale >= 0.5f) {
        g->scale = scale;
        ui_text_set_scale(g->text, scale);
    }
    return configure_targets(g);
}

#define RECOVER_BACKOFF_MIN_US   50000uLL   // 50 ms
#define RECOVER_BACKOFF_MAX_US   2000000uLL // 2000 ms
#define RECOVER_HEALTHY_PRESENTS 4u

#ifdef UI_WIN_TEST
static bool    g_test_force_recover_fail = false;
static HRESULT g_test_present_hr = S_OK;
void ui_gpu_test_force_recover_fail(bool enable) { g_test_force_recover_fail = enable; }
void ui_gpu_test_inject_present_hr(HRESULT hr) { g_test_present_hr = hr; }
void ui_gpu_test_signal_device_removed(UiGpu *g) {
    if (!g) return;
    g->device_lost = true;
    if (g->shared && g->shared->removed_event) (void)SetEvent(g->shared->removed_event);
}
void ui_gpu_test_set_can_clear_view(UiGpu *g, bool enable) {
    if (g && g->shared) g->shared->can_clear_view = enable;
}
#endif

static void note_recover_failed(UiGpu *g) {
    uint64_t next_bo = (g->recover_backoff_us == 0uLL)
        ? RECOVER_BACKOFF_MIN_US
        : g->recover_backoff_us * 2uLL;
    if (next_bo > RECOVER_BACKOFF_MAX_US) next_bo = RECOVER_BACKOFF_MAX_US;
    g->recover_backoff_us = next_bo;
    g->next_recover_us = now_us() + next_bo;
    g->healthy_presents = 0u;
}

bool ui_gpu_recover_device_removed(UiGpu *g) {
    if (!g) return false;
    g->device_removed_count++;
    g->healthy_presents = 0u;
    UiWinShared *old_shared = g->shared;
    uint64_t stale_gen = g->dev_gen;
    // Release per-window objects while old_shared is still ref-held.
    release_gpu_objects(g);

    // Acquire or create a brand-new refcounted generation without mutating old_shared for other windows.
    UiWinShared *fresh = NULL;
#ifdef UI_WIN_TEST
    if (!g_test_force_recover_fail) {
        fresh = shared_acquire_next(stale_gen, g->surf.prefer_warp);
    }
#else
    fresh = shared_acquire_next(stale_gen, g->surf.prefer_warp);
#endif
    g->shared = fresh;
    g->dev_gen = fresh ? fresh->generation : stale_gen;

    // Drop this window's ref on old_shared AFTER releasing its per-window resources.
    if (old_shared) {
        shared_release(old_shared, g->surf.prefer_warp);
    }
    if (!g->shared) {
        g->device_lost = true;
        note_recover_failed(g);
        return false;
    }

    if (!create_gpu_objects(g)) {
        release_gpu_objects(g);
        shared_release(g->shared, g->surf.prefer_warp);
        g->shared = NULL;
        g->device_lost = true;
        note_recover_failed(g);
        return false;
    }
    // Keep recover_backoff_us armed until RECOVER_HEALTHY_PRESENTS consecutive frames present
    // and signal cleanly so persistent immediate device removal backs off instead of spinning.
    g->device_lost = false;
    g->occluded = false;
    g->next_recover_us = 0uLL;
    g->healthy_presents = 0u;
    ui_text_mark_all_dirty(g->text);
    return true;
}

static bool device_needs_recover(const UiGpu *g) {
    if (!g) return false;
    if (g->device_lost || !shared_is_usable(g->shared, g->surf.prefer_warp)) return true;
    if (shared_has_newer_gen(g->dev_gen, g->surf.prefer_warp)) return true;
    return false;
}

static bool check_device_ok(UiGpu *g) {
    if (!g) return false;
    if (!device_needs_recover(g)) return true;
    uint64_t now = now_us();
    if (g->next_recover_us != 0uLL && now < g->next_recover_us) {
        return false;
    }
    return ui_gpu_recover_device_removed(g);
}

void *ui_gpu_device_removed_handle(const UiGpu *g) {
    if (!g || g->headless || g->device_lost || g->next_recover_us != 0uLL || !g->shared) return NULL;
    return (void *)g->shared->removed_event;
}

bool ui_gpu_needs_recovery(UiGpu *g, uint32_t *wait_ms_out) {
    if (wait_ms_out) *wait_ms_out = 0u;
    if (!device_needs_recover(g)) return false;
    uint64_t now = now_us();
    if (g->next_recover_us != 0uLL && now < g->next_recover_us) {
        if (wait_ms_out) {
            uint64_t ms = (g->next_recover_us - now + 999uLL) / 1000uLL;
            *wait_ms_out = ms > 2000uLL ? 2000u : (uint32_t)ms;
        }
    }
    return true;
}

// -----------------------------------------------------------------------------
// Draw helpers (6 fixed instanced pipelines, DrawInstanced(6, count))
// -----------------------------------------------------------------------------
static inline bool glyph_ct_get(const uint32_t *bits, uint32_t i) {
    return bits && (bits[i >> 5u] & (1u << (i & 31u))) != 0u;
}

static inline void glyph_ct_clear(uint32_t *bits, uint32_t i) {
    if (bits) bits[i >> 5u] &= ~(1u << (i & 31u));
}

static void draw_range_pad(UiGpu *g, const UiPipe *pipe, uint32_t first, uint32_t count, uint32_t clip_cnt, uint32_t img_flags, uint32_t pad) {
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    uint32_t vals[4] = { first, clip_cnt, img_flags, pad };
    write_cb(ctx, g->draw_cb, vals, sizeof(vals));
    ID3D11DeviceContext1_VSSetShader(ctx, pipe->vs, NULL, 0u);
    ID3D11DeviceContext1_PSSetShader(ctx, pipe->ps, NULL, 0u);
    ID3D11DeviceContext1_DrawInstanced(ctx, 6u, count, 0u, 0u);
}

static void draw_range(UiGpu *g, const UiPipe *pipe, uint32_t first, uint32_t count, uint32_t clip_cnt, uint32_t img_flags) {
    draw_range_pad(g, pipe, first, count, clip_cnt, img_flags, 0u);
}

static void draw_glyphs(
    UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt,
    bool use_ct, uint32_t ct_params, bool use_color
) {
    if (count == 0u) return;
    bool ct_ok = use_ct && g->atlas_ct_srv && g->glyph_ct_bits;
    bool color_ok = use_color && g->atlas_color_srv && g->glyph_color_bits;
    if (!ct_ok && !color_ok) {
        draw_range(g, &g->shared->glyph_ps, first, count, clip_cnt, 0u);
        return;
    }
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    uint32_t i = first, end = first + count;
    bool using_ct_blend = false;
    bool bound_color = false;
    while (i < end) {
        uint32_t mode = (color_ok && glyph_ct_get(g->glyph_color_bits, i)) ? 2u
                      : ((ct_ok && glyph_ct_get(g->glyph_ct_bits, i)) ? 1u : 0u);
        uint32_t j = i + 1u;
        while (j < end) {
            uint32_t m2 = (color_ok && glyph_ct_get(g->glyph_color_bits, j)) ? 2u
                        : ((ct_ok && glyph_ct_get(g->glyph_ct_bits, j)) ? 1u : 0u);
            if (m2 != mode) break;
            j++;
        }
        bool want_ct = (mode == 1u);
        if (want_ct != using_ct_blend) {
            ID3D11DeviceContext1_OMSetBlendState(ctx, want_ct ? g->shared->blend_ct : g->shared->blend_over, NULL, UINT_MAX);
            using_ct_blend = want_ct;
        }
        if (mode == 2u) {
            if (!bound_color) {
                ID3D11DeviceContext1_PSSetShaderResources(ctx, 7u, 1u, &g->atlas_color_srv);
                bound_color = true;
            }
            draw_range_pad(g, &g->shared->glyph_color_ps, i, j - i, clip_cnt, 0u, g->atlas_color_rows);
        } else if (mode == 1u) {
            draw_range_pad(g, &g->shared->glyph_ct_ps, i, j - i, clip_cnt, 0u, ct_params);
        } else {
            draw_range(g, &g->shared->glyph_ps, i, j - i, clip_cnt, 0u);
        }
        i = j;
    }
    if (using_ct_blend) {
        ID3D11DeviceContext1_OMSetBlendState(ctx, g->shared->blend_over, NULL, UINT_MAX);
    }
}

static void draw_quads(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    uint32_t i = first, end = first + count;
    while (i < end) {
        bool is_vib = (g->quads[i].kind == 1u);
        uint32_t j = i + 1u;
        while (j < end && (g->quads[j].kind == 1u) == is_vib) j++;
        if (is_vib) ID3D11DeviceContext1_OMSetBlendState(ctx, g->shared->blend_punch, NULL, UINT_MAX);
        draw_range(g, is_vib ? &g->shared->vibrancy_ps : &g->shared->quad_ps, i, j - i, clip_cnt, 0u);
        if (is_vib) ID3D11DeviceContext1_OMSetBlendState(ctx, g->shared->blend_over, NULL, UINT_MAX);
        i = j;
    }
}

static void draw_simple(UiGpu *g, const UiPipe *pipe, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    if (count > 0u) draw_range(g, pipe, first, count, clip_cnt, 0u);
}

static void draw_images(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint32_t raw = g->imgs[i].image;
        uint32_t j = i + 1u;
        while (j < end && g->imgs[j].image == raw) j++;
        uint32_t ix = (raw & ~UI_IMAGE_EXTERNAL) - 1u; // Slot 0 wraps out of range.
        const TexSlot *slot = NULL;
        if ((raw & UI_IMAGE_EXTERNAL) != 0u) {
            if (ix < UI_MAX_EXTERNAL) slot = &g->externals[ix];
        } else if (ix < MAX_IMAGES) {
            slot = &g->images[ix];
        }
        if (slot && slot->srv) {
            ID3D11DeviceContext1_PSSetShaderResources(g->shared->ctx, 7u, 1u, &slot->srv);
            draw_range(g, &g->shared->image_ps, i, j - i, clip_cnt, slot->premul ? 1u : 0u);
        }
        i = j;
    }
}

// Whether strokes[0..sn) can upload directly without partitioning: base before overlay, every clip
// slot valid, no overlay stroke cut off past cap, and non-decreasing draw bands within each layer.
static bool strokes_direct_banded(
    const StrokeInst *strokes, uint32_t sn, uint64_t stroke_count, uint32_t cap, uint32_t fb_cn,
    uint32_t *out_base, uint32_t *out_base_max_band, uint32_t base_mask[UI_BAND_MASK_WORDS],
    uint32_t *out_ov_max_band, uint32_t ov_mask[UI_BAND_MASK_WORDS]
) {
    uint32_t bm[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t om[UI_BAND_MASK_WORDS] = { 0 };
    bool seen_ov = false;
    uint32_t base = 0u, base_max = 0u, ov_max = 0u, prev_b = 0u;
    for (uint32_t i = 0u; i < sn; i++) {
        if (!clip_ok(strokes[i].meta[0], fb_cn)) return false;
        uint32_t b = ui_stroke_band(&strokes[i]);
        if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u) {
            if (!seen_ov) {
                seen_ov = true;
                prev_b = 0u;
            }
            if (b < prev_b) return false;
            prev_b = b;
            if (b > ov_max) ov_max = b;
            ui_band_mask_set(om, b);
        } else if (seen_ov) {
            return false;
        } else {
            if (b < prev_b) return false;
            prev_b = b;
            if (b > base_max) base_max = b;
            ui_band_mask_set(bm, b);
            base++;
        }
    }
    if (seen_ov && stroke_count > cap) return false;
    memcpy(base_mask, bm, sizeof(bm));
    memcpy(ov_mask, om, sizeof(om));
    *out_base = base;
    *out_base_max_band = base_max;
    *out_ov_max_band = ov_max;
    return true;
}

static uint32_t shape_layer_glyphs(
    UiText *text,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t max_band, const uint32_t run_mask[UI_BAND_MASK_WORDS],
    GlyphInst *glyphs, uint32_t start, uint32_t glyph_cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t fb_cn,
    UiGlyphBand *out_bands, uint32_t *out_band_n
) {
    *out_band_n = 0u;
    if (max_band == 0u) {
        return ui_text_shape(
            text, runs, run_count, text_bytes, text_len, overlay,
            glyphs, start, glyph_cap, clips, clip_count, clip_cap, fb_cn
        );
    }
    uint32_t cur = start;
    uint32_t bn = 0u;
    for (uint32_t b = ui_band_mask_next(run_mask, 0u); b <= max_band; b = ui_band_mask_next(run_mask, b + 1u)) {
        if (cur >= glyph_cap) break;
        uint32_t n = ui_text_shape_band(
            text, runs, run_count, text_bytes, text_len, overlay, b,
            glyphs, cur, glyph_cap, clips, clip_count, clip_cap, fb_cn
        );
        if (n > 0u) {
            out_bands[bn++] = (UiGlyphBand){ .band = b, .first = cur, .count = n };
            cur += n;
        }
    }
    *out_band_n = bn;
    return cur - start;
}

static void damage_layer_glyphs(
    UiDamage *d, const GlyphInst *glyphs, uint32_t first, uint32_t count,
    const UiGlyphBand *bands, uint32_t band_n, const ClipRect *clips, uint32_t clip_n, uint64_t layer
) {
    if (band_n == 0u) {
        ui_damage_glyphs(d, glyphs + first, count, clips, clip_n, layer);
        return;
    }
    for (uint32_t i = 0u; i < band_n; i++) {
        ui_damage_glyphs(d, glyphs + bands[i].first, bands[i].count, clips, clip_n, layer | (uint64_t)bands[i].band << 2u);
    }
}

static void draw_layer(
    UiGpu *g,
    uint32_t max_band, const uint32_t mask[UI_BAND_MASK_WORDS],
    uint32_t q_first, uint32_t q_count,
    uint32_t t_first, uint32_t t_count,
    uint32_t i_first, uint32_t i_count,
    const StrokeInst *s_src, uint32_t s_first, uint32_t s_count,
    uint32_t ig_first, uint32_t ig_count,
    const UiGlyphBand *ig_bands, uint32_t ig_band_n,
    uint32_t g_first, uint32_t g_count,
    const UiGlyphBand *g_bands, uint32_t g_band_n,
    uint32_t clip_cnt, bool use_ct, uint32_t ct_params, bool use_color
) {
    if (max_band == 0u) {
        draw_quads(g, q_first, q_count, clip_cnt);
        draw_simple(g, &g->shared->tri_ps, t_first, t_count, clip_cnt);
        draw_images(g, i_first, i_count, clip_cnt);
        draw_simple(g, &g->shared->stroke_ps, s_first, s_count, clip_cnt);
        draw_glyphs(g, ig_first, ig_count, clip_cnt, false, 0u, use_color);
        draw_glyphs(g, g_first, g_count, clip_cnt, use_ct, ct_params, use_color);
        return;
    }
    uint32_t qi = q_first, qe = q_first + q_count;
    uint32_t ti = t_first, te = t_first + t_count;
    uint32_t ii = i_first, ie = i_first + i_count;
    uint32_t si = s_first, se = s_first + s_count;
    uint32_t igi = 0u, gi = 0u;
    for (uint32_t b = ui_band_mask_next(mask, 0u); b <= max_band; b = ui_band_mask_next(mask, b + 1u)) {
        if (qi < qe && ui_draw_band(g->quads[qi].flags) == b) {
            uint32_t q_end = ui_quad_band_end(g->quads, qi, qe, b);
            draw_quads(g, qi, q_end - qi, clip_cnt);
            qi = q_end;
        }
        if (ti < te && ui_tri_band(&g->tris[ti]) == b) {
            uint32_t t_end = ui_tri_band_end(g->tris, ti, te, b);
            draw_simple(g, &g->shared->tri_ps, ti, t_end - ti, clip_cnt);
            ti = t_end;
        }
        if (ii < ie && ui_draw_band(g->imgs[ii].flags) == b) {
            uint32_t i_end = ui_image_band_end(g->imgs, ii, ie, b);
            draw_images(g, ii, i_end - ii, clip_cnt);
            ii = i_end;
        }
        if (si < se && ui_stroke_band(&s_src[si]) == b) {
            uint32_t s_end = ui_stroke_band_end(s_src, si, se, b);
            draw_simple(g, &g->shared->stroke_ps, si, s_end - si, clip_cnt);
            si = s_end;
        }
        if (igi < ig_band_n && ig_bands[igi].band == b) {
            draw_glyphs(g, ig_bands[igi].first, ig_bands[igi].count, clip_cnt, false, 0u, use_color);
            igi++;
        }
        if (gi < g_band_n && g_bands[gi].band == b) {
            draw_glyphs(g, g_bands[gi].first, g_bands[gi].count, clip_cnt, use_ct, ct_params, use_color);
            gi++;
        }
    }
}

void ui_gpu_set_icon_run_prefix(UiGpu *g, uint32_t count) {
    if (g) g->icon_run_prefix = count;
}

// Brings `dirty` in the back buffer up to date from the frame presented last, so only this frame's
// own changes, `drawn`, need drawing. Returns false when they must be drawn instead.
static bool copy_last_frame(UiGpu *g, D3D11_RECT dirty, D3D11_RECT drawn) {
    int64_t dirty_px = (int64_t)(dirty.right - dirty.left) * (dirty.bottom - dirty.top);
    int64_t drawn_px = (int64_t)(drawn.right - drawn.left) * (drawn.bottom - drawn.top);
    if (drawn_px > dirty_px / 4) return false; // Drawing all of it costs less than copying and drawing.
    ID3D11Texture2D *last = NULL, *back = NULL;
    (void)IDXGISwapChain3_GetBuffer(g->swapchain, SWAPCHAIN_BUFFERS - 1u, &IID_ID3D11Texture2D, (void **)&last);
    (void)IDXGISwapChain3_GetBuffer(g->swapchain, 0u, &IID_ID3D11Texture2D, (void **)&back);
    if (last && back) {
        D3D11_BOX box = { (UINT)dirty.left, (UINT)dirty.top, 0u, (UINT)dirty.right, (UINT)dirty.bottom, 1u };
        ID3D11DeviceContext1_CopySubresourceRegion(
            g->shared->ctx, (ID3D11Resource *)back, 0u, box.left, box.top, 0u, (ID3D11Resource *)last, 0u, &box
        );
    }
    bool copied = last && back;
    COM_RELEASE(last);
    COM_RELEASE(back);
    return copied;
}

// Uploads the staged `g->last_frame` buffers, renders both layers, and presents (without holding
// ctx_lock across VSync). Returns false if uploading/target setup failed before present.
static bool submit_frame(
    UiGpu *g, bool use_offscreen, bool tracked,
    D3D11_RECT dirty, D3D11_RECT scissor, uint64_t flags, HRESULT *out_phr
) {
    *out_phr = S_OK;
    if (!fit_atlas(g)) return false;
    ID3D11RenderTargetView *rtv = NULL;
    if (use_offscreen) {
        if (!ensure_offscreen(g)) return false;
        rtv = g->target_rtv;
    } else {
        if (!g->swapchain || !g->sc_rtv) return false;
        rtv = g->sc_rtv;
    }

    const UiSavedFrame *sf = &g->last_frame;
    if (sf->ct_ready && !fit_atlas_ct(g)) return false;
    if (sf->color_ready && !fit_atlas_color(g)) return false;
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    AcquireSRWLockExclusive(&g->shared->ctx_lock);
    FrameUniforms u = {
        .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
        .scale = g->scale,
        .frame_ix = g->frame_ix++,
    };
    write_cb(ctx, g->frame_cb, &u, sizeof(u));
    bool wrote = stream_write(g, STREAM_QUADS, g->quads, sf->qn, sizeof(QuadInst))
        && stream_write(g, STREAM_TRIS, g->tris, sf->tn, sizeof(TriInst))
        && stream_write(g, STREAM_GLYPHS, g->glyphs, sf->gn, sizeof(GlyphInst))
        && stream_write(g, STREAM_CLIPS, g->clips, sf->cn, sizeof(ClipRect))
        && stream_write(g, STREAM_STROKES, g->strokes, sf->sn, sizeof(StrokeInst))
        && stream_write(g, STREAM_IMAGES, g->imgs, sf->in_n, sizeof(ImageInst));
    if (!wrote) {
        ReleaseSRWLockExclusive(&g->shared->ctx_lock);
        return false;
    }
    uint32_t dy0 = 0u, dy1 = 0u;
    if (ui_text_take_dirty(g->text, &dy0, &dy1) && dy1 > dy0) {
        upload_atlas_rows(g, dy0, dy1);
    }
    uint32_t cy0 = 0u, cy1 = 0u;
    if (sf->ct_ready && ui_text_take_dirty_rgba(g->text, &cy0, &cy1) && cy1 > cy0) {
        upload_atlas_ct_rows(g, cy0, cy1);
    }
    uint32_t ky0 = 0u, ky1 = 0u;
    if (sf->color_ready && ui_text_take_dirty_color(g->text, &ky0, &ky1) && ky1 > ky0) {
        upload_atlas_color_rows(g, ky0, ky1);
    }

    // Clear target: opaque theme backing in headless/HWND mode, transparent alpha=0 for DComp.
    float clear_rgba[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (g->surf.kind != UI_WIN_SURFACE_DCOMP || use_offscreen) {
        if (g->surf.theme_light) {
            float v = ui_win_srgb_to_lin(236u);
            clear_rgba[0] = v;
            clear_rgba[1] = v;
            clear_rgba[2] = v;
            clear_rgba[3] = 1.0f;
        } else {
            clear_rgba[0] = ui_win_srgb_to_lin(22u);
            clear_rgba[1] = ui_win_srgb_to_lin(22u);
            clear_rgba[2] = ui_win_srgb_to_lin(24u);
            clear_rgba[3] = 1.0f;
        }
    }
    if (g->shared->can_clear_view) {
        if (!use_offscreen && tracked && !copy_last_frame(g, dirty, scissor)) scissor = dirty;
        ID3D11DeviceContext1_ClearView(ctx, (ID3D11View *)rtv, clear_rgba, &scissor, 1u);
    } else {
        scissor = (D3D11_RECT){ 0, 0, (LONG)g->px_w, (LONG)g->px_h };
        dirty = scissor;
        ID3D11DeviceContext1_ClearRenderTargetView(ctx, rtv, clear_rgba);
    }

    ID3D11ShaderResourceView *srvs[7];
    for (uint32_t i = 0u; i < STREAM_COUNT; i++) srvs[i] = g->streams[i].srv;
    srvs[6] = g->atlas_srv;
    ID3D11Buffer *cbs[2] = { g->frame_cb, g->draw_cb };
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g->px_w, (float)g->px_h, 0.0f, 1.0f };
    ID3D11DeviceContext1_OMSetRenderTargets(ctx, 1u, &rtv, NULL);
    ID3D11DeviceContext1_OMSetBlendState(ctx, g->shared->blend_over, NULL, UINT_MAX);
    ID3D11DeviceContext1_OMSetDepthStencilState(ctx, g->shared->depth_off, 0u);
    ID3D11DeviceContext1_RSSetState(ctx, g->shared->raster);
    ID3D11DeviceContext1_RSSetViewports(ctx, 1u, &vp);
    ID3D11DeviceContext1_RSSetScissorRects(ctx, 1u, &scissor);
    ID3D11DeviceContext1_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext1_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext1_VSSetConstantBuffers(ctx, 0u, 2u, cbs);
    ID3D11DeviceContext1_PSSetConstantBuffers(ctx, 0u, 2u, cbs);
    ID3D11DeviceContext1_VSSetShaderResources(ctx, 0u, 7u, srvs);
    ID3D11DeviceContext1_PSSetShaderResources(ctx, 0u, 7u, srvs);
    if (sf->ct_ready && g->atlas_ct_srv) {
        ID3D11DeviceContext1_VSSetShaderResources(ctx, 8u, 1u, &g->atlas_ct_srv);
        ID3D11DeviceContext1_PSSetShaderResources(ctx, 8u, 1u, &g->atlas_ct_srv);
    }
    ID3D11DeviceContext1_PSSetSamplers(ctx, 0u, 2u, g->shared->samplers);

    // Base layer, then modal overlay layer: quads -> tris -> images -> strokes -> glyphs per band.
    draw_layer(
        g, sf->base_max_band, sf->base_mask,
        0u, sf->base_q, 0u, sf->base_t, 0u, sf->base_i, g->strokes, 0u, sf->base_s,
        sf->base_g + sf->ov_g, sf->base_ig, sf->base_ig_bands, sf->base_ig_band_n,
        0u, sf->base_g, sf->base_g_bands, sf->base_g_band_n, sf->cn, sf->ct_ready, sf->ct_params, sf->color_ready
    );
    draw_layer(
        g, sf->ov_max_band, sf->ov_mask,
        sf->base_q, sf->ov_q, sf->base_t, sf->ov_t, sf->base_i, sf->ov_i, g->strokes, sf->base_s, sf->ov_s,
        sf->base_g + sf->ov_g + sf->base_ig, sf->ov_ig, sf->ov_ig_bands, sf->ov_ig_band_n,
        sf->base_g, sf->ov_g, sf->ov_g_bands, sf->ov_g_band_n, sf->cn, false, 0u, sf->color_ready
    );

    HRESULT phr = S_OK;
    if (use_offscreen) {
        if (g->fence) {
            phr = ID3D11DeviceContext4_Signal(g->shared->ctx4, g->fence, ++g->fence_next);
        }
        ID3D11DeviceContext1_Flush(ctx);
        ReleaseSRWLockExclusive(&g->shared->ctx_lock);
        *out_phr = phr;
        return true;
    }

    // Unbind our RTV and drop ctx_lock before Present1 so VSync never stalls windows on other threads.
    ID3D11DeviceContext1_OMSetRenderTargets(ctx, 0u, NULL, NULL);
    ReleaseSRWLockExclusive(&g->shared->ctx_lock);

    // The dirty box covers the changes of the last SWAPCHAIN_BUFFERS frames, so it is still
    // right when the compositor skips one. Only an animation waits for the refresh: a single
    // frame may replace a queued one, so typed text never waits behind other output.
    bool partial = dirty.left != 0 || dirty.top != 0
        || dirty.right != (LONG)g->px_w || dirty.bottom != (LONG)g->px_h;
    DXGI_PRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.DirtyRectsCount = partial ? 1u : 0u;
    pp.pDirtyRects = partial ? &dirty : NULL;
    phr = IDXGISwapChain3_Present1(g->swapchain, (flags & 1uLL) != 0uLL ? 1u : 0u, 0u, &pp);
#ifdef UI_WIN_TEST
    if (g_test_present_hr != S_OK) {
        phr = g_test_present_hr;
        g_test_present_hr = S_OK;
    }
#endif
    if (phr == S_OK) {
        g->frame_latency_ready = false;
        g->occluded = false;
        g->damage.valid = tracked;
        g->sc_ix = (g->sc_ix + 1u) % SWAPCHAIN_BUFFERS;
        if (g->fence) {
            AcquireSRWLockExclusive(&g->shared->ctx_lock);
            phr = ID3D11DeviceContext4_Signal(g->shared->ctx4, g->fence, ++g->fence_next);
            ReleaseSRWLockExclusive(&g->shared->ctx_lock);
        }
    } else if (phr == DXGI_STATUS_OCCLUDED) {
        g->occluded = true;
    }
    *out_phr = phr;
    return true;
}

bool ui_gpu_recover_and_redraw(UiGpu *g, bool *missed_frame_out) {
    if (missed_frame_out) *missed_frame_out = false;
    if (!g) return false;
    if (!check_device_ok(g)) return false;
    bool ok = configure_targets(g);
    if (ok && !g->headless && g->last_frame.valid) {
        D3D11_RECT full = { 0, 0, (LONG)g->px_w, (LONG)g->px_h };
        HRESULT phr = S_OK;
        ok = submit_frame(g, false, false, full, full, 0uLL, &phr)
            && phr != DXGI_ERROR_DEVICE_REMOVED && phr != DXGI_ERROR_DEVICE_RESET;
    }
    if (!ok) {
        // Back off before the next try, so a device that keeps failing doesn't keep a core busy.
        g->frame_latency_ready = false;
        g->device_lost = true;
        note_recover_failed(g);
        return false;
    }
    if (missed_frame_out) *missed_frame_out = g->missed_frame;
    g->missed_frame = false;
    return true;
}

bool ui_gpu_try_unocclude(UiGpu *g) {
    if (!g || g->headless || !g->occluded || g->device_lost || !g->swapchain || !g->last_frame.valid) {
        return false;
    }
    DXGI_PRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    HRESULT hr = IDXGISwapChain3_Present1(g->swapchain, 0u, DXGI_PRESENT_TEST, &pp);
    if (hr == DXGI_STATUS_OCCLUDED) return false;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        g->device_lost = true;
        g->occluded = false;
        return false;
    }
    if (hr != S_OK) return false;
    g->occluded = false;
    g->damage.valid = false;
    D3D11_RECT full = { 0, 0, (LONG)g->px_w, (LONG)g->px_h };
    HRESULT phr = S_OK;
    if (!submit_frame(g, false, false, full, full, 0uLL, &phr)) return false;
    if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
        g->frame_latency_ready = false;
        g->device_lost = true;
        note_recover_failed(g);
        return false;
    }
    return phr == S_OK;
}

uint64_t ui_gpu_render(
    UiGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const TriInst *tris, uint32_t tri_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt,
    uint64_t flags
) {
    if (!g) return 0uLL;
    uint32_t ic_prefix = g->icon_run_prefix;
    g->icon_run_prefix = 0u;
    if (ic_prefix > run_count) ic_prefix = run_count;
    bool use_offscreen = g->headless || ((flags & UI_PRESENT_OFFSCREEN) != 0u);
    if (!check_device_ok(g) || !configure_targets(g)) {
        if (!use_offscreen) g->missed_frame = true;
        return 0uLL;
    }
    if (!use_offscreen) {
        wait_frame_latency(g, FRAME_LATENCY_WAIT_MS);
    }
    // Upper bounds: one clip per run, and one glyph per drawn byte with room for marks and
    // ellipses. Runs may share bytes, so this counts what they draw and not `text_len`.
    uint64_t want_glyphs = 0uLL;
    for (uint32_t i = 0u; runs && i < run_count; i++) want_glyphs += (uint64_t)runs[i].byte_len * 2u + 4u;
    if (!grow_items((void **)&g->quads, &g->quad_cap, (uint64_t)quad_count + 1u, MAX_QUADS, sizeof(QuadInst))
        || !grow_items((void **)&g->tris, &g->tri_cap, tri_count, MAX_TRIS, sizeof(TriInst))
        || !grow_items((void **)&g->imgs, &g->img_cap, image_count, MAX_IMAGE_INSTS, sizeof(ImageInst))
        || !grow_items((void **)&g->clips, &g->clip_cap, (uint64_t)clip_count + run_count, MAX_CLIPS, sizeof(ClipRect))
        || !grow_items((void **)&g->glyphs, &g->glyph_cap, want_glyphs, MAX_GLYPHS, sizeof(GlyphInst))) {
        return 0uLL;
    }
    ui_text_begin_frame(g->text);

    // 1. Partition quads (base then overlay, band-sorted), prepending opaque sidebar backing if requested.
    uint32_t qn = 0u;
    if (isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f) {
        QuadInst bg;
        memset(&bg, 0, sizeof(bg));
        bg.rect = (blood_f32x4){ 0.0f, 0.0f, sidebar_w_pt, (float)g->height_pt };
        bg.fill = ui_f16x4(ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(26u), 1.0f);
        g->quads[qn++] = bg;
    }
    // Copy frame clips into slots 0..fb_cn first (text shaping appends after fb_cn).
    uint32_t fb_cn = clips ? (clip_count < g->clip_cap ? clip_count : g->clip_cap) : 0u;
    if (fb_cn > 0u) memcpy(g->clips, clips, (size_t)fb_cn * sizeof(ClipRect));

    UiSavedFrame *sf = &g->last_frame;
    uint32_t part_base_m[UI_BAND_MASK_WORDS], part_ov_m[UI_BAND_MASK_WORDS];
    uint32_t part_base_q = 0u, base_q_max = 0u, ov_q = 0u, ov_q_max = 0u;
    uint32_t q_cap = (g->quad_cap > qn) ? (g->quad_cap - qn) : 0u;
    ui_partition_quads_banded(quads, quad_count, fb_cn, g->quads + qn, q_cap,
        &part_base_q, &base_q_max, sf->base_mask, &ov_q, &ov_q_max, sf->ov_mask);
    if (qn > 0u) ui_band_mask_set(sf->base_mask, 0u);
    uint32_t base_q = qn + part_base_q;
    qn = base_q + ov_q;

    // 2. Partition images (base then overlay, band-sorted).
    uint32_t base_i = 0u, base_i_max = 0u, ov_i = 0u, ov_i_max = 0u;
    ui_partition_images_banded(images, image_count, fb_cn, g->imgs, g->img_cap,
        &base_i, &base_i_max, part_base_m, &ov_i, &ov_i_max, part_ov_m);
    ui_band_mask_or(sf->base_mask, part_base_m);
    ui_band_mask_or(sf->ov_mask, part_ov_m);
    uint32_t in_n = base_i + ov_i;

    // 3. Partition triangles (base then overlay, band-sorted, dropping out-of-range clip slots).
    uint32_t base_t = 0u, base_t_max = 0u, ov_t = 0u, ov_t_max = 0u;
    ui_partition_tris_banded(tris, tri_count, fb_cn, g->tris, g->tri_cap,
        &base_t, &base_t_max, part_base_m, &ov_t, &ov_t_max, part_ov_m);
    ui_band_mask_or(sf->base_mask, part_base_m);
    ui_band_mask_or(sf->ov_mask, part_ov_m);
    uint32_t tn = base_t + ov_t;

    // 4. Partition strokes into g->strokes (allocated lazily only when strokes are present).
    uint32_t sn = strokes ? (stroke_count < MAX_STROKES ? stroke_count : MAX_STROKES) : 0u;
    uint32_t base_s = 0u, base_s_max = 0u, ov_s = 0u, ov_s_max = 0u;
    if (sn > 0u) {
        bool strokes_sorted = strokes_direct_banded(strokes, sn, stroke_count, MAX_STROKES, fb_cn,
            &base_s, &base_s_max, part_base_m, &ov_s_max, part_ov_m);
        if (!g->strokes) g->strokes = calloc(MAX_STROKES, sizeof(StrokeInst));
        if (g->strokes) {
            if (strokes_sorted) {
                memcpy(g->strokes, strokes, (size_t)sn * sizeof(StrokeInst));
                ov_s = sn - base_s;
            } else {
                ui_partition_strokes_banded(strokes, stroke_count, fb_cn, g->strokes, MAX_STROKES,
                    &base_s, &base_s_max, part_base_m, &ov_s, &ov_s_max, part_ov_m);
                sn = base_s + ov_s;
            }
            ui_band_mask_or(sf->base_mask, part_base_m);
            ui_band_mask_or(sf->ov_mask, part_ov_m);
        } else {
            sn = 0u;
            base_s = 0u;
            ov_s = 0u;
        }
    }

    // 5. Pre-scan text runs to populate per-layer band masks and compute max bands.
    uint32_t base_r_mask[UI_BAND_MASK_WORDS] = { 0 }, ov_r_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t base_r_max = 0u, ov_r_max = 0u;
    if (runs && text_bytes) {
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            if (tr->size_milli == 0u || tr->byte_len == 0u || tr->rgba[3] == 0u) continue;
            uint32_t rb = ui_run_band(tr);
            if ((tr->align & UI_RUN_OVERLAY) != 0u) {
                ui_band_mask_set(ov_r_mask, rb);
                if (rb > ov_r_max) ov_r_max = rb;
            } else {
                ui_band_mask_set(base_r_mask, rb);
                if (rb > base_r_max) base_r_max = rb;
            }
        }
        ui_band_mask_or(sf->base_mask, base_r_mask);
        ui_band_mask_or(sf->ov_mask, ov_r_mask);
    }

    uint32_t base_max_band = base_q_max;
    if (base_i_max > base_max_band) base_max_band = base_i_max;
    if (base_t_max > base_max_band) base_max_band = base_t_max;
    if (base_s_max > base_max_band) base_max_band = base_s_max;
    if (base_r_max > base_max_band) base_max_band = base_r_max;

    uint32_t ov_max_band = ov_q_max;
    if (ov_i_max > ov_max_band) ov_max_band = ov_i_max;
    if (ov_t_max > ov_max_band) ov_max_band = ov_t_max;
    if (ov_s_max > ov_max_band) ov_max_band = ov_s_max;
    if (ov_r_max > ov_max_band) ov_max_band = ov_r_max;

    // 6. Shape DirectWrite text runs into base + overlay glyphs (ascending by band when banded).
    // ClearType 3x1 on D3D11 is lazy/opt-in via BLOOD_UI_CLEARTYPE=1 so idle RAM stays unchanged when off.
    bool ct_opt_in = false;
    uint32_t ct_params = 1400u;
    ct_read_cfg(&ct_opt_in, &ct_params);
    bool ct_want = ct_opt_in && !g->surf.is_overlay;
    if (ct_want) {
        uint32_t need_words = (g->glyph_cap + 31u) / 32u;
        if (need_words > g->glyph_ct_words) {
            uint32_t *nb = realloc(g->glyph_ct_bits, (size_t)need_words * sizeof(uint32_t));
            if (nb) {
                g->glyph_ct_bits = nb;
                g->glyph_ct_words = need_words;
            } else {
                ct_want = false;
            }
        }
    } else if (g->glyph_ct_bits) {
        free(g->glyph_ct_bits);
        g->glyph_ct_bits = NULL;
        g->glyph_ct_words = 0u;
        COM_RELEASE(g->atlas_ct_srv);
        COM_RELEASE(g->atlas_ct_tex);
        g->atlas_ct_rows = 0u;
    }
    ui_text_set_cleartype(g->text, ct_want);
    ui_text_set_ct_mask(g->text, ct_want ? g->glyph_ct_bits : NULL, ct_want ? g->glyph_cap : 0u);
    uint32_t need_color_words = (g->glyph_cap + 31u) / 32u;
    if (need_color_words > g->glyph_color_words) {
        uint32_t *nc = realloc(g->glyph_color_bits, (size_t)need_color_words * sizeof(uint32_t));
        if (nc) {
            g->glyph_color_bits = nc;
            g->glyph_color_words = need_color_words;
        }
    }
    ui_text_set_color_mask(g->text, g->glyph_color_bits, g->glyph_color_bits ? g->glyph_cap : 0u);

    // If the glyph atlas fills mid-frame, reset it once and re-shape this whole frame cleanly.
    uint32_t cn = fb_cn;
    uint32_t base_g = 0u, ov_g = 0u, base_ig = 0u, ov_ig = 0u;
    const TextRun *caller_runs = runs ? (runs + ic_prefix) : NULL;
    uint32_t caller_rn = run_count - ic_prefix;
    for (int pass = 0; pass < 2; pass++) {
        if (ct_want && g->glyph_ct_bits && g->glyph_ct_words > 0u) {
            memset(g->glyph_ct_bits, 0, (size_t)g->glyph_ct_words * sizeof(uint32_t));
        }
        if (g->glyph_color_bits && g->glyph_color_words > 0u) {
            memset(g->glyph_color_bits, 0, (size_t)g->glyph_color_words * sizeof(uint32_t));
        }
        cn = fb_cn;
        sf->base_g_band_n = 0u;
        sf->ov_g_band_n = 0u;
        sf->base_ig_band_n = 0u;
        sf->ov_ig_band_n = 0u;
        base_ig = 0u;
        ov_ig = 0u;
        base_g = shape_layer_glyphs(
            g->text, caller_runs, caller_rn, text_bytes, text_len, false, base_max_band, base_r_mask,
            g->glyphs, 0u, g->glyph_cap, g->clips, &cn, g->clip_cap, fb_cn, sf->base_g_bands, &sf->base_g_band_n
        );
        ov_g = shape_layer_glyphs(
            g->text, caller_runs, caller_rn, text_bytes, text_len, true, ov_max_band, ov_r_mask,
            g->glyphs, base_g, g->glyph_cap, g->clips, &cn, g->clip_cap, fb_cn, sf->ov_g_bands, &sf->ov_g_band_n
        );
        if (ic_prefix > 0u && runs) {
            base_ig = shape_layer_glyphs(
                g->text, runs, ic_prefix, text_bytes, text_len, false, base_max_band, base_r_mask,
                g->glyphs, base_g + ov_g, g->glyph_cap, g->clips, &cn, g->clip_cap, fb_cn, sf->base_ig_bands, &sf->base_ig_band_n
            );
            ov_ig = shape_layer_glyphs(
                g->text, runs, ic_prefix, text_bytes, text_len, true, ov_max_band, ov_r_mask,
                g->glyphs, base_g + ov_g + base_ig, g->glyph_cap, g->clips, &cn, g->clip_cap, fb_cn, sf->ov_ig_bands, &sf->ov_ig_band_n
            );
        }
        if (pass == 0 && ui_text_atlas_full(g->text)) {
            ui_text_begin_frame(g->text);
            continue;
        }
        break;
    }
    ui_text_set_ct_mask(g->text, NULL, 0u);
    ui_text_set_color_mask(g->text, NULL, 0u);
    bool ct_ready = false;
    if (ct_want && g->glyph_ct_bits && ui_text_atlas_rgba(g->text) != NULL) {
        for (uint32_t i = 0u; i < base_g; i++) {
            if (!glyph_ct_get(g->glyph_ct_bits, i)) continue;
            float px = g->glyphs[i].pos[0], py = g->glyphs[i].pos[1];
            if (!isfinite(px) || !isfinite(py) || px != floorf(px) || py != floorf(py)) {
                glyph_ct_clear(g->glyph_ct_bits, i);
            } else {
                ct_ready = true;
            }
        }
    }
    uint32_t gn = base_g + ov_g + base_ig + ov_ig;
    bool color_ready = false;
    if (g->glyph_color_bits && ui_text_atlas_color_rows(g->text) > 0u) {
        uint32_t nwords = (gn + 31u) / 32u;
        for (uint32_t w = 0u; w < nwords && w < g->glyph_color_words; w++) {
            if (g->glyph_color_bits[w] != 0u) { color_ready = true; break; }
        }
    }

    sf->ct_ready = ct_ready;
    sf->color_ready = color_ready;
    sf->ct_params = ct_ready ? ct_params : 0u;
    sf->qn = qn; sf->base_q = base_q; sf->ov_q = ov_q;
    sf->tn = tn; sf->base_t = base_t; sf->ov_t = ov_t;
    sf->in_n = in_n; sf->base_i = base_i; sf->ov_i = ov_i;
    sf->sn = sn; sf->base_s = base_s; sf->ov_s = ov_s;
    sf->gn = gn; sf->base_g = base_g; sf->ov_g = ov_g; sf->base_ig = base_ig; sf->ov_ig = ov_ig;
    sf->cn = cn;
    sf->base_max_band = base_max_band;
    sf->ov_max_band = ov_max_band;
    sf->valid = true;

    // Without the tracker (out of memory or no ClearView) every frame is a full one.
    uint64_t dmg_seed = ui_damage_mix(
        ui_damage_mix(ui_text_atlas_epoch(g->text), ui_text_atlas_color_epoch(g->text)),
        ui_damage_mix(
            g->image_epoch,
            ui_damage_mix(
                ((uint64_t)g->width_pt << 32) | (uint64_t)g->height_pt,
                ((uint64_t)(sf->ct_ready ? 1u : 0u) << 32) | (uint64_t)sf->ct_params
            )
        )
    );
    bool tracked = !use_offscreen && g->shared->can_clear_view && ui_damage_begin(
        &g->damage, g->px_w, g->px_h, g->scale, dmg_seed
    );
    if (tracked) {
        UiDamage *d = &g->damage;
        ui_damage_quads(d, g->quads, qn, g->clips, cn);
        ui_damage_tris(d, g->tris, tn, g->clips, cn);
        ui_damage_images(d, g->imgs, in_n, g->clips, cn, g->frame_ix);
        ui_damage_strokes(d, g->strokes, sn, g->clips, cn);
        damage_layer_glyphs(d, g->glyphs, 0u, base_g, sf->base_g_bands, sf->base_g_band_n, g->clips, cn, 0u);
        damage_layer_glyphs(d, g->glyphs, base_g, ov_g, sf->ov_g_bands, sf->ov_g_band_n, g->clips, cn, 1u);
        damage_layer_glyphs(d, g->glyphs, base_g + ov_g, base_ig, sf->base_ig_bands, sf->base_ig_band_n, g->clips, cn, 2u);
        damage_layer_glyphs(d, g->glyphs, base_g + ov_g + base_ig, ov_ig, sf->ov_ig_bands, sf->ov_ig_band_n, g->clips, cn, 3u);
        if (!ui_damage_end(d)) {
            g->missed_frame = false;
            return 1uLL; // The window already shows this frame.
        }
        d->valid = false; // Until this frame is presented.
    }

    // 7. Compute dirty/scissor rects and submit this frame.
    uint64_t t0 = now_us();
    D3D11_RECT scissor = { 0, 0, (LONG)g->px_w, (LONG)g->px_h };
    D3D11_RECT dirty = scissor;
    if (!use_offscreen && tracked) {
        UiDamageRect old = ui_damage_take(&g->damage, g->sc_ix), dr = g->damage.changed;
        dirty = (D3D11_RECT){ old.x0, old.y0, old.x1, old.y1 };
        scissor = (D3D11_RECT){ dr.x0, dr.y0, dr.x1, dr.y1 };
    }
    HRESULT phr = S_OK;
    if (!submit_frame(g, use_offscreen, tracked, dirty, scissor, flags, &phr)) {
        if (!use_offscreen && g->shared && g->shared->device
            && ID3D11Device_GetDeviceRemovedReason(g->shared->device) != S_OK) {
            g->device_lost = true;
            g->missed_frame = true;
            note_recover_failed(g);
        }
        return 0uLL;
    }
    if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
        g->frame_latency_ready = false;
        g->device_lost = true;
        // On a first device loss (no active backoff), try one immediate recovery + full redraw.
        if (g->recover_backoff_us == 0uLL && ui_gpu_recover_device_removed(g) && configure_targets(g)) {
            D3D11_RECT full = { 0, 0, (LONG)g->px_w, (LONG)g->px_h };
            if (submit_frame(g, use_offscreen, false, full, full, flags, &phr)
                && (use_offscreen || phr == S_OK)) {
                g->missed_frame = false;
                uint64_t t1 = now_us();
                return t1 >= t0 ? (t1 - t0) : 0uLL;
            }
            if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
                g->frame_latency_ready = false;
                g->device_lost = true;
                note_recover_failed(g);
            }
            return 0uLL;
        }
        note_recover_failed(g);
        return 0uLL;
    }

    if (!use_offscreen && phr == S_OK) g->missed_frame = false;
    uint64_t t1 = now_us();
    if (g->recover_backoff_us != 0uLL && (use_offscreen || phr == S_OK)) {
        g->healthy_presents++;
        if (g->healthy_presents >= RECOVER_HEALTHY_PRESENTS) {
            g->recover_backoff_us = 0uLL;
            g->next_recover_us = 0uLL;
            g->healthy_presents = 0u;
        }
    }
    return t1 >= t0 ? (t1 - t0) : 0uLL;
}

// -----------------------------------------------------------------------------
// Faces, Uploaded Images & External Textures
// -----------------------------------------------------------------------------
bool ui_gpu_register_face(UiGpu *g, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    return g ? ui_text_register_face(g->text, face, spec, spec_len, weight) : false;
}

bool ui_gpu_set_face_features(UiGpu *g, uint32_t face, const uint8_t *spec, uint64_t spec_len) {
    return g ? ui_text_set_face_features(g->text, face, spec, spec_len) : false;
}

uint64_t ui_gpu_evict_icon(UiGpu *g, const uint8_t *key, uint64_t key_len) {
    return g ? ui_text_evict_icon(g->text, key, key_len) : 0uLL;
}

uint32_t ui_gpu_upload_image(UiGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    if (!g || !rgba || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return 0u;
    uint64_t need = (uint64_t)w * (uint64_t)h * 4uLL;
    if (len < need || need > (uint64_t)SIZE_MAX) return 0u;
    uint32_t slot = 0u;
    if (image == 0u) {
        for (uint32_t i = 0u; i < MAX_IMAGES; i++) {
            if (!g->images[i].srv && !g->images[i].pixels) { slot = i + 1u; break; }
        }
        if (slot == 0u) return 0u;
    } else if (image <= MAX_IMAGES) {
        slot = image;
    } else {
        return 0u;
    }

    uint8_t *copy = malloc((size_t)need);
    if (!copy) return 0u;
    memcpy(copy, rgba, (size_t)need);
    ID3D11ShaderResourceView *srv = upload_rgba(g, copy, w, h, w * 4u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    if (!srv) {
        free(copy);
        return 0u;
    }
    tex_slot_free(&g->images[slot - 1u]);
    g->image_epoch++;
    g->images[slot - 1u] = (TexSlot){
        .srv = srv,
        .pixels = copy,
        .w = w,
        .h = h,
        .row_bytes = w * 4u,
        .fmt = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
    };
    return slot;
}

void ui_gpu_release_image(UiGpu *g, uint32_t image) {
    if (!g || image == 0u || image > MAX_IMAGES) return;
    tex_slot_free(&g->images[image - 1u]);
    g->image_epoch++;
}

bool ui_gpu_upload_external_pixels(
    UiGpu *g, uint32_t slot,
    const uint8_t *pixels, uint64_t pixels_len,
    uint32_t w, uint32_t h, uint32_t row_bytes, uint32_t order
) {
    if (!g || slot == 0u || slot > UI_MAX_EXTERNAL || !pixels || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        return false;
    }
    uint32_t rb = row_bytes >= w * 4u ? row_bytes : w * 4u;
    uint64_t total = (uint64_t)rb * (uint64_t)h;
    if (total > pixels_len || total > (uint64_t)SIZE_MAX) return false;
    DXGI_FORMAT fmt = (order == PixelOrder_Bgra8) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    uint8_t *copy = malloc((size_t)total);
    if (!copy) return false;
    memcpy(copy, pixels, (size_t)total);
    ID3D11ShaderResourceView *srv = upload_rgba(g, copy, w, h, rb, fmt);
    if (!srv) {
        free(copy);
        return false;
    }
    tex_slot_free(&g->externals[slot - 1u]);
    g->image_epoch++;
    g->externals[slot - 1u] = (TexSlot){
        .srv = srv,
        .pixels = copy,
        .w = w,
        .h = h,
        .row_bytes = rb,
        .fmt = fmt,
    };
    return true;
}

bool ui_gpu_clear_external_texture(UiGpu *g, uint32_t slot) {
    if (!g || slot == 0u || slot > UI_MAX_EXTERNAL) return false;
    tex_slot_free(&g->externals[slot - 1u]);
    g->image_epoch++;
    return true;
}

// -----------------------------------------------------------------------------
// Tight BGRA Readback & PNG
// -----------------------------------------------------------------------------
uint64_t ui_gpu_read_pixels(UiGpu *g, uint8_t *dst, uint64_t dst_cap) {
    if (!g || g->px_w == 0u || g->px_h == 0u) return 0uLL;
    if (dst == NULL || dst_cap == 0uLL) {
        return ((uint64_t)g->px_w << 32) | (uint64_t)g->px_h;
    }
    if (!g->target_tex) return 0uLL;

    uint64_t tight_bpr = (uint64_t)g->px_w * 4uLL;
    if ((uint64_t)g->px_h > UINT64_MAX / tight_bpr) return 0uLL;
    uint64_t tight_total = tight_bpr * (uint64_t)g->px_h;
    if (dst_cap < tight_total || tight_total > (uint64_t)SIZE_MAX) return 0uLL;

    ID3D11Texture2D *stage = create_tex2d(
        g->shared->device, g->px_w, g->px_h, DXGI_FORMAT_B8G8R8A8_TYPELESS, D3D11_USAGE_STAGING, 0u, NULL
    );
    if (!stage) return 0uLL;
    ID3D11DeviceContext1 *ctx = g->shared->ctx;
    AcquireSRWLockExclusive(&g->shared->ctx_lock);
    ID3D11DeviceContext1_CopyResource(ctx, (ID3D11Resource *)stage, (ID3D11Resource *)g->target_tex);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = SUCCEEDED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)stage, 0u, D3D11_MAP_READ, 0u, &m));
    if (ok) {
        for (uint32_t y = 0u; y < g->px_h; y++) {
            memcpy(dst + (size_t)y * (size_t)tight_bpr, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)tight_bpr);
        }
        ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)stage, 0u);
    }
    ReleaseSRWLockExclusive(&g->shared->ctx_lock);
    COM_RELEASE(stage);
    return ok ? tight_total : 0uLL;
}

static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    for (size_t i = 0u; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool write_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t head[8];
    put_be32(head, len);
    memcpy(head + 4, type, 4u);
    uint32_t crc = crc32_of(crc32_of(0u, head + 4, 4u), data, len);
    uint8_t tail[4];
    put_be32(tail, crc);
    return fwrite(head, 1u, 8u, fp) == 8u && (len == 0u || fwrite(data, 1u, len, fp) == len) && fwrite(tail, 1u, 4u, fp) == 4u;
}

typedef struct {
    uint8_t *out;
    size_t   cap;
    size_t   len;
    uint32_t bits;
    uint32_t nbits;
    bool     full;
} PngBitW;

static void png_bw_put(PngBitW *bw, uint32_t val, uint32_t n) {
    if (bw->full) return;
    bw->bits |= val << bw->nbits;
    bw->nbits += n;
    while (bw->nbits >= 8u) {
        if (bw->len >= bw->cap) { bw->full = true; bw->nbits = 0u; bw->bits = 0u; return; }
        bw->out[bw->len++] = (uint8_t)bw->bits;
        bw->bits >>= 8u;
        bw->nbits -= 8u;
    }
}

static void png_bw_huff(PngBitW *bw, uint32_t code, uint32_t n) {
    uint32_t rev = 0u;
    for (uint32_t i = 0u; i < n; i++) rev = (rev << 1u) | ((code >> i) & 1u);
    png_bw_put(bw, rev, n);
}

static void png_bw_sym(PngBitW *bw, uint32_t sym) {
    if (sym <= 143u)      png_bw_huff(bw, 0x30u + sym, 8u);
    else if (sym <= 255u) png_bw_huff(bw, 0x190u + (sym - 144u), 9u);
    else if (sym <= 279u) png_bw_huff(bw, sym - 256u, 7u);
    else                  png_bw_huff(bw, 0xC0u + (sym - 280u), 8u);
}

static uint32_t adler32_of(const uint8_t *p, size_t n) {
    uint32_t a = 1u, b = 0u;
    size_t i = 0u;
    while (i < n) {
        size_t chunk = n - i;
        if (chunk > 5552u) chunk = 5552u;
        for (size_t k = 0u; k < chunk; k++) { a += p[i + k]; b += a; }
        a %= 65521u;
        b %= 65521u;
        i += chunk;
    }
    return (b << 16u) | a;
}

// Single-block RFC 1950/1951 fixed-Huffman LZ77 deflate; avoids loading WIC (which keeps DLL/COM
// handles open across the first call) and preserves zero extra SDK libs. Returns 0 if cap is hit.
static size_t zlib_deflate_fixed(const uint8_t *src, size_t n, uint8_t *out, size_t cap, uint32_t adler) {
    static const uint16_t lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    enum { HASH_BITS = 14, HASH_SIZE = 1 << HASH_BITS, HASH_MASK = HASH_SIZE - 1 };
    if (cap < 10u) return 0u;
    uint32_t *ht = calloc((size_t)HASH_SIZE, sizeof(uint32_t));
    if (!ht) return 0u;
    out[0] = 0x78u;
    out[1] = 0x01u;
    PngBitW bw = { .out = out + 2, .cap = cap - 6u };
    png_bw_put(&bw, 3u, 3u); // BFINAL=1, BTYPE=01 (fixed Huffman)
    size_t i = 0u;
    while (i < n && !bw.full) {
        size_t best_len = 0u, best_dist = 0u;
        if (i + 3u <= n) {
            uint32_t h = ((uint32_t)src[i] << 16u) | ((uint32_t)src[i + 1u] << 8u) | src[i + 2u];
            h = (h * 0x1E35A7BDu) >> (32u - HASH_BITS);
            uint32_t prev1 = ht[h & HASH_MASK];
            ht[h & HASH_MASK] = (uint32_t)(i + 1u); // 1-based so 0 marks empty; n <= 0x7FFFFFFF
            if (prev1 > 0u) {
                size_t p = (size_t)(prev1 - 1u);
                size_t dist = i - p;
                if (dist >= 1u && dist <= 32768u &&
                    src[p] == src[i] && src[p + 1u] == src[i + 1u] && src[p + 2u] == src[i + 2u]) {
                    size_t lim = n - i;
                    if (lim > 258u) lim = 258u;
                    size_t ml = 3u;
                    while (ml < lim && src[p + ml] == src[i + ml]) ml++;
                    best_len = ml;
                    best_dist = dist;
                }
            }
        }
        if (best_len >= 3u) {
            uint32_t li = 0u;
            while (li < 28u && best_len >= (size_t)lbase[li + 1u]) li++;
            png_bw_sym(&bw, 257u + li);
            if (lext[li]) png_bw_put(&bw, (uint32_t)(best_len - lbase[li]), lext[li]);
            uint32_t di = 0u;
            while (di < 29u && best_dist >= (size_t)dbase[di + 1u]) di++;
            png_bw_huff(&bw, di, 5u);
            if (dext[di]) png_bw_put(&bw, (uint32_t)(best_dist - dbase[di]), dext[di]);
            i += best_len;
        } else {
            png_bw_sym(&bw, src[i++]);
        }
    }
    free(ht);
    png_bw_sym(&bw, 256u);
    if (bw.nbits > 0u) png_bw_put(&bw, 0u, 8u - bw.nbits);
    if (bw.full) return 0u;
    size_t total = 2u + bw.len;
    put_be32(out + total, adler);
    return total + 4u;
}

static bool write_png_rgba(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || w == 0u || h == 0u || (size_t)w > (SIZE_MAX - 1u) / 4u) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wlen <= 0) return false;
    size_t bpr = (size_t)w * 4u;
    size_t row = bpr + 1u;
    if ((size_t)h > SIZE_MAX / row) return false;
    size_t raw_len = row * (size_t)h;
    if (raw_len > 0x7FFFFFFFu) return false;
    size_t blocks = (raw_len + 65534u) / 65535u;
    size_t z_cap = 2u + raw_len + blocks * 5u + 4u;
    if (z_cap > 0x7FFFFFFFu) return false;
    uint8_t *raw = malloc(raw_len);
    uint8_t *z = malloc(z_cap);
    wchar_t *wpath = malloc((size_t)wlen * sizeof(wchar_t));
    if (!raw || !z || !wpath) { free(raw); free(z); free(wpath); return false; }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wlen) <= 0) {
        free(raw); free(z); free(wpath);
        return false;
    }
    // PNG Sub filter (1): turns flat UI fills and horizontal gradients into zero runs.
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * bpr;
        dst[0] = 1u;
        for (size_t x = 0u; x < bpr; x++) dst[1u + x] = (uint8_t)(src[x] - (x >= 4u ? src[x - 4u] : 0u));
    }
    uint32_t adler = adler32_of(raw, raw_len);
    size_t o = zlib_deflate_fixed(raw, raw_len, z, z_cap, adler);
    if (o == 0u) {
        z[0] = 0x78u;
        z[1] = 0x01u;
        o = 2u;
        size_t left = raw_len, pos = 0u;
        while (left > 0u) {
            uint16_t n = (uint16_t)(left > 65535u ? 65535u : left);
            z[o++] = left <= 65535u ? 1u : 0u;
            uint16_t nn = (uint16_t)~n;
            z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8u);
            z[o++] = (uint8_t)nn; z[o++] = (uint8_t)(nn >> 8u);
            memcpy(z + o, raw + pos, n);
            o += n;
            pos += n;
            left -= n;
        }
        put_be32(z + o, adler);
        o += 4u;
    }
    free(raw);
    FILE *fp = NULL;
    (void)_wfopen_s(&fp, wpath, L"wb");
    free(wpath);
    bool ok = fp != NULL;
    if (ok) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        uint8_t ihdr[13];
        put_be32(ihdr, w);
        put_be32(ihdr + 4, h);
        ihdr[8] = 8u; ihdr[9] = 6u; ihdr[10] = 0u; ihdr[11] = 0u; ihdr[12] = 0u;
        static const uint8_t srgb_intent[1] = { 0u };
        ok = fwrite(sig, 1u, 8u, fp) == 8u && write_chunk(fp, "IHDR", ihdr, 13u) &&
             write_chunk(fp, "sRGB", srgb_intent, 1u) &&
             write_chunk(fp, "IDAT", z, (uint32_t)o) && write_chunk(fp, "IEND", NULL, 0u);
        ok = fclose(fp) == 0 && ok;
    }
    free(z);
    return ok;
}

bool ui_gpu_save_png(UiGpu *g, const char *path) {
    if (!g || !path || !g->target_tex) return false;
    uint64_t dims = ui_gpu_read_pixels(g, NULL, 0uLL);
    uint32_t w = (uint32_t)(dims >> 32), h = (uint32_t)(dims & 0xFFFFFFFFuLL);
    if (w == 0u || h == 0u) return false;
    size_t total = (size_t)w * (size_t)h * 4u;
    uint8_t *px = malloc(total);
    if (!px) return false;
    bool ok = ui_gpu_read_pixels(g, px, total) == total;
    if (ok) {
        // BGRA -> RGBA in place.
        for (size_t i = 0u; i < total; i += 4u) {
            uint8_t b = px[i + 0u];
            px[i + 0u] = px[i + 2u];
            px[i + 2u] = b;
        }
        ok = write_png_rgba(path, px, w, h);
    }
    free(px);
    return ok;
}

UiText *ui_gpu_text(UiGpu *g) { return g ? g->text : NULL; }
void   *ui_gpu_swapchain(UiGpu *g) { return g ? (void *)g->swapchain : NULL; }
uint64_t ui_gpu_swapchain_gen(const UiGpu *g) { return g ? g->swapchain_gen : 0uLL; }

void *ui_gpu_frame_latency_handle(const UiGpu *g) {
    if (!g || g->device_lost || !g->swapchain_waitable || !g->frame_waitable || g->frame_latency_ready) {
        return NULL;
    }
    return (void *)g->frame_waitable;
}

void ui_gpu_note_frame_latency_ready(UiGpu *g) {
    if (!g || g->device_lost || !g->frame_waitable) return;
    g->frame_latency_ready = true;
}
bool    ui_gpu_is_warp(const UiGpu *g) { return g && g->shared && g->shared->is_warp; }
uint64_t ui_gpu_device_removed_count(const UiGpu *g) { return g ? g->device_removed_count : 0uLL; }
uint64_t ui_gpu_recover_backoff_us(const UiGpu *g) { return g ? g->recover_backoff_us : 0uLL; }

uint64_t ui_gpu_debug_error_count(const UiGpu *g) {
    if (!g || !g->shared || !g->shared->device) return 0uLL;
    ID3D11InfoQueue *iq = NULL;
    if (FAILED(ID3D11Device_QueryInterface(g->shared->device, &IID_ID3D11InfoQueue, (void **)&iq)) || !iq) {
        return 0uLL;
    }
    UINT64 n = ID3D11InfoQueue_GetNumStoredMessages(iq);
    uint64_t bad = 0uLL;
    for (UINT64 i = 0uLL; i < n; i++) {
        SIZE_T len = 0u;
        if (FAILED(ID3D11InfoQueue_GetMessage(iq, i, NULL, &len)) || len == 0u) continue;
        D3D11_MESSAGE *msg = malloc(len);
        if (!msg) continue;
        if (SUCCEEDED(ID3D11InfoQueue_GetMessage(iq, i, msg, &len))) {
            if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR ||
                msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING) {
                bad++;
                fprintf(stderr, "d3d11_debug[%d]: %s\n", (int)msg->Severity, msg->pDescription ? msg->pDescription : "");
            }
        }
        free(msg);
    }
    ID3D11InfoQueue_ClearStoredMessages(iq);
    COM_RELEASE(iq);
    return bad;
}