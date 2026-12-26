// Checks partial redraws (damage.h): after many small random edits, every presented frame must
// equal a full redraw of the same scene, pixel for pixel.
// Usage: smoke_damage [frames] [seed] [scale] [--warp]
#include "d3d11_win.c"

#define QUAD_N   72u
#define TRI_N    8u
#define RUN_N    40u
#define RUN_LEN  80u
#define STROKE_N 10u
#define IMAGE_N  4u
#define CLIP_N   4u

typedef struct Scene {
    QuadInst   quads[QUAD_N];
    TriInst    tris[TRI_N];
    TextRun    runs[RUN_N];
    StrokeInst strokes[STROKE_N];
    ImageInst  images[IMAGE_N];
    ClipRect   clips[CLIP_N];
    uint8_t    text[RUN_N * RUN_LEN];
    uint32_t   w, h, image;
} Scene;

static uint32_t rng = 1u;

static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13u;
    rng ^= rng >> 17u;
    rng ^= rng << 5u;
    return rng % n;
}

static float unit(void) { return (float)rnd(101u) / 100.0f; }

static blood_f16x4 ink(void) { return ui_f16x4(unit(), unit(), unit(), rnd(3u) ? 1.0f : 0.5f); }

static uint32_t clip_slot(void) { return rnd(3u) ? UI_NO_CLIP : rnd(CLIP_N); }

static void new_clip(Scene *s, uint32_t i) {
    float r = (float)rnd(12u);
    s->clips[i].rect = (blood_f32x4){ (float)rnd(s->w / 2u), (float)rnd(s->h / 2u), (float)(80u + rnd(300u)), (float)(60u + rnd(200u)) };
    s->clips[i].radii = (blood_f32x4){ r, r, 0.0f, r };
}

static void new_quad(Scene *s, uint32_t i) {
    QuadInst *q = &s->quads[i];
    memset(q, 0, sizeof(*q));
    q->rect = (blood_f32x4){ (float)rnd(s->w), (float)rnd(s->h), (float)(8u + rnd(120u)), (float)(6u + rnd(60u)) };
    float r = (float)rnd(14u);
    q->radii = ui_f16x4(r, r, r, r);
    q->fill = ink();
    if (rnd(4u) == 0u) q->shadow = ui_f16x4((float)(2u + rnd(16u)), (float)rnd(8u), 0.0f, 0.5f);
    if (rnd(5u) == 0u) q->flags = UI_FLAG_CLIP_INDEX | rnd(CLIP_N) << 16u;
    if (rnd(12u) == 0u) q->flags |= UI_FLAG_OVERLAY;
}

static void new_tri(Scene *s, uint32_t i) {
    TriInst *t = &s->tris[i];
    memset(t, 0, sizeof(*t));
    float x = (float)rnd(s->w), y = (float)rnd(s->h);
    t->a = (blood_f32x2){ x, y };
    t->b = (blood_f32x2){ x + (float)rnd(90u), y + 10.0f };
    t->c = (blood_f32x2){ x + 20.0f, y + (float)(20u + rnd(60u)) };
    t->ink_a = ink();
    t->ink_b = ink();
    t->ink_c = ink();
    t->meta[0] = clip_slot();
}

static void new_stroke(Scene *s, uint32_t i) {
    StrokeInst *k = &s->strokes[i];
    memset(k, 0, sizeof(*k));
    float x = (float)rnd(s->w), y = (float)rnd(s->h), width = (float)(1u + rnd(5u));
    bool circle = rnd(2u) == 0u;
    if (circle) {
        k->ctrl = (blood_f32x4){ x, y, 0.0f, 3.14159f };
        k->end_w = (blood_f32x4){ (float)(8u + rnd(30u)), 0.0f, width, 100.0f };
    } else {
        k->ctrl = (blood_f32x4){ x, y, x + (float)rnd(80u), y - (float)rnd(60u) };
        k->end_w = (blood_f32x4){ x + (float)rnd(140u), y + (float)rnd(40u), width, 150.0f };
    }
    k->arc = ui_f16x4(0.0f, 1.0f, 0.0f, 0.0f);
    k->ink = ink();
    k->meta = (blood_u32x4){ clip_slot(), 255u, 0u, circle ? 2u : 1u };
}

static void new_image(Scene *s, uint32_t i) {
    ImageInst *m = &s->images[i];
    memset(m, 0, sizeof(*m));
    m->rect = (blood_f32x4){ (float)rnd(s->w), (float)rnd(s->h), (float)(10u + rnd(80u)), (float)(10u + rnd(60u)) };
    m->uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
    m->tint = ui_f16x4(1.0f, 1.0f, 1.0f, 1.0f);
    m->image = s->image;
}

static void new_run(Scene *s, uint32_t i) {
    TextRun *r = &s->runs[i];
    memset(r, 0, sizeof(*r));
    for (uint32_t k = 0u; k < RUN_LEN; k++) s->text[i * RUN_LEN + k] = rnd(8u) ? (uint8_t)(33u + rnd(90u)) : (uint8_t)' ';
    r->rect = (blood_f32x4){ (float)rnd(s->w / 2u), (float)rnd(s->h), (float)(s->w / 2u), 16.0f };
    r->byte_off = i * RUN_LEN;
    r->byte_len = 5u + rnd(RUN_LEN - 5u);
    r->size_milli = (uint16_t)((11u + rnd(4u)) * 16u);
    r->face = (uint8_t)UI_FACE_MONO;
    for (uint32_t k = 0u; k < 3u; k++) r->rgba[k] = (uint8_t)rnd(256u);
    r->rgba[3] = 255u;
    if (i + 3u > RUN_N) r->align |= UI_RUN_OVERLAY;
}

// Mostly what a terminal does: one letter changes. Sometimes a few lines, or everything.
static void edit(Scene *s) {
    uint32_t k = rnd(24u);
    if (k == 0u) {
        for (uint32_t i = 0u; i < RUN_N; i++) new_run(s, i);
    } else if (k < 4u) {
        for (uint32_t i = 0u; i < 10u; i++) new_run(s, rnd(RUN_N));
    } else if (k < 8u) {
        new_quad(s, rnd(QUAD_N));
    } else if (k == 8u) {
        new_tri(s, rnd(TRI_N));
    } else if (k == 9u) {
        new_stroke(s, rnd(STROKE_N));
    } else if (k == 10u) {
        new_image(s, rnd(IMAGE_N));
    } else if (k == 11u) {
        new_clip(s, rnd(CLIP_N));
    } else if (k < 22u) {
        uint32_t i = rnd(RUN_N);
        s->text[i * RUN_LEN + rnd(s->runs[i].byte_len)] = (uint8_t)(33u + rnd(90u));
    }
}

static uint64_t draw(UiGpu *g, const Scene *s, uint64_t flags) {
    return ui_gpu_render(
        g, s->quads, QUAD_N, s->tris, TRI_N, s->runs, RUN_N, s->text, sizeof(s->text),
        s->strokes, STROKE_N, s->images, IMAGE_N, s->clips, CLIP_N, 0.0f, flags
    );
}

// Reads the buffer presented last.
static bool read_window(UiGpu *g, uint8_t *dst) {
    ID3D11Texture2D *last = NULL;
    (void)IDXGISwapChain3_GetBuffer(g->swapchain, SWAPCHAIN_BUFFERS - 1u, &IID_ID3D11Texture2D, (void **)&last);
    ID3D11Texture2D *copy = create_tex2d(
        g->shared->device, g->px_w, g->px_h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_STAGING, 0u, NULL
    );
    D3D11_MAPPED_SUBRESOURCE m = { 0 };
    bool ok = last && copy;
    if (ok) {
        ID3D11DeviceContext1_CopyResource(g->shared->ctx, (ID3D11Resource *)copy, (ID3D11Resource *)last);
        ok = SUCCEEDED(ID3D11DeviceContext1_Map(g->shared->ctx, (ID3D11Resource *)copy, 0u, D3D11_MAP_READ, 0u, &m));
    }
    if (ok) {
        for (uint32_t y = 0u; y < g->px_h; y++) {
            memcpy(dst + (size_t)y * g->px_w * 4u, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)g->px_w * 4u);
        }
        ID3D11DeviceContext1_Unmap(g->shared->ctx, (ID3D11Resource *)copy, 0u);
    }
    COM_RELEASE(copy);
    COM_RELEASE(last);
    return ok;
}

int main(int argc, char **argv) {
    uint32_t frames = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 10) : 400u;
    if (argc > 2) rng = (uint32_t)strtoul(argv[2], NULL, 10) | 1u;
    float scale = argc > 3 ? strtof(argv[3], NULL) : 1.0f;
    bool warp = argc > 4 && strcmp(argv[4], "--warp") == 0;

    static Scene s;
    s.w = 900u;
    s.h = 560u;
    WNDCLASSW wc = { .lpfnWndProc = DefWindowProcW, .lpszClassName = L"ui_smoke_damage" };
    (void)RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
        0, 0, (int)s.w, (int)s.h, NULL, NULL, NULL, NULL
    );
    UiWinSurface surf = { .kind = UI_WIN_SURFACE_HWND, .hwnd = hwnd, .prefer_warp = warp };
    UiGpu *g = ui_gpu_create(&surf, s.w, s.h, scale);
    size_t cap = (size_t)4096u * 4096u * 4u;
    uint8_t *shown = malloc(cap), *full = malloc(cap);
    uint8_t checker[16 * 16 * 4];
    for (uint32_t i = 0u; i < sizeof(checker); i++) checker[i] = (i & 3u) == 3u ? 255u : (uint8_t)(i * 7u);
    if (!g || !shown || !full) return 2;
    s.image = ui_gpu_upload_image(g, 0u, checker, sizeof(checker), 16u, 16u);
    for (uint32_t i = 0u; i < CLIP_N; i++) new_clip(&s, i);
    for (uint32_t i = 0u; i < QUAD_N; i++) new_quad(&s, i);
    for (uint32_t i = 0u; i < TRI_N; i++) new_tri(&s, i);
    for (uint32_t i = 0u; i < RUN_N; i++) new_run(&s, i);
    for (uint32_t i = 0u; i < STROKE_N; i++) new_stroke(&s, i);
    for (uint32_t i = 0u; i < IMAGE_N; i++) new_image(&s, i);

    uint32_t partial = 0u, wrong = 0u;
    for (uint32_t f = 0u; f < frames; f++) {
        edit(&s);
        if (rnd(100u) == 0u) {
            s.w = 500u + rnd(500u);
            s.h = 300u + rnd(400u);
            ui_gpu_resize(g, s.w, s.h, scale);
        }
        if (draw(g, &s, 0uLL) == 0uLL || !read_window(g, shown)) return 3;
        UiDamageRect d = g->damage.changed;
        if ((uint32_t)((d.x1 - d.x0) * (d.y1 - d.y0)) < g->px_w * g->px_h / 2u) partial++;
        if (draw(g, &s, UI_PRESENT_OFFSCREEN) == 0uLL || ui_gpu_read_pixels(g, full, cap) == 0uLL) return 4;
        uint32_t bad = 0u;
        for (size_t i = 0u; i < (size_t)g->px_w * g->px_h * 4u; i += 4u) bad += memcmp(shown + i, full + i, 4u) != 0;
        if (bad > 0u && wrong++ < 5u) printf("frame %u: %u wrong pixels\n", f, bad);
    }
    uint64_t errs = ui_gpu_debug_error_count(g);
    bool ok = wrong == 0u && errs == 0uLL && partial > frames / 4u;
    printf("smoke_damage: frames=%u partial=%u wrong=%u d3d11_errs=%llu -> %s\n",
        frames, partial, wrong, (unsigned long long)errs, ok ? "ok" : "FAIL");
    ui_gpu_destroy(g);
    free(shown);
    free(full);
    (void)DestroyWindow(hwnd);
    return ok ? 0 : 1;
}
