// Finds which part of a window changed since the last frame, so the renderer redraws and presents
// only that. The window is a grid of tiles. Each tile keeps a running hash of every primitive that
// touches it, in draw order. A tile whose hash differs from the last frame has changed.
#pragma once
#include "ui_win.h"
#include "../ui_clips.h"
#include <stdlib.h>

#define UI_DAMAGE_TILE_W 64u
#define UI_DAMAGE_TILE_H 16u
// A primitive over more tiles than this hashes once for the whole window instead of per tile.
#define UI_DAMAGE_WIDE   512u
// The `stale` bit for tiles the current frame changed. Lower bits belong to swapchain buffers.
#define UI_DAMAGE_CHANGED 0x80u

typedef struct UiDamageRect { int32_t x0, y0, x1, y1; } UiDamageRect;

typedef struct UiDamage {
    uint64_t *now;
    uint64_t *prev;
    uint8_t  *stale;    // Bit i: swapchain buffer i still shows an old version of the tile.
    uint32_t  cols, rows, cap;
    uint32_t  px_w, px_h;
    float     scale;
    uint64_t  wide, prev_wide;
    UiDamageRect changed; // What the current frame changed.
    bool      valid;    // prev describes the last presented frame.
} UiDamage;

static inline uint64_t ui_damage_mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9E3779B97F4A7C15uLL;
    return h ^ (h >> 29u);
}

static inline uint64_t ui_damage_bytes(uint64_t h, const void *p, size_t len) {
    const uint8_t *b = (const uint8_t *)p;
    for (; len >= 8u; b += 8u, len -= 8u) {
        uint64_t w;
        memcpy(&w, b, 8u);
        h = ui_damage_mix(h, w);
    }
    if (len > 0u) {
        uint64_t w = 0uLL;
        memcpy(&w, b, len);
        h = ui_damage_mix(h, w);
    }
    return h;
}

static inline void ui_damage_free(UiDamage *d) {
    free(d->now);
    free(d->prev);
    free(d->stale);
    memset(d, 0, sizeof(*d));
}

// Starts a frame. `seed` covers inputs outside the primitives, such as atlas and image contents.
static inline bool ui_damage_begin(UiDamage *d, uint32_t px_w, uint32_t px_h, float scale, uint64_t seed) {
    uint32_t cols = (px_w + UI_DAMAGE_TILE_W - 1u) / UI_DAMAGE_TILE_W;
    uint32_t rows = (px_h + UI_DAMAGE_TILE_H - 1u) / UI_DAMAGE_TILE_H;
    uint32_t n = cols * rows;
    if (n > d->cap) {
        ui_damage_free(d);
        d->now = calloc(n, sizeof(uint64_t));
        d->prev = calloc(n, sizeof(uint64_t));
        d->stale = calloc(n, 1u);
        if (!d->now || !d->prev || !d->stale) {
            ui_damage_free(d);
            return false;
        }
        d->cap = n;
    }
    if (px_w != d->px_w || px_h != d->px_h || scale != d->scale) d->valid = false;
    d->cols = cols;
    d->rows = rows;
    d->px_w = px_w;
    d->px_h = px_h;
    d->scale = scale;
    d->wide = seed;
    memset(d->now, 0, (size_t)n * sizeof(uint64_t));
    return true;
}

// Adds a primitive with bounds in points, plus a pixel on each side for rounding.
static inline void ui_damage_add(UiDamage *d, float x0, float y0, float x1, float y1, uint64_t h) {
    float s = d->scale;
    x0 = x0 * s - 1.0f; y0 = y0 * s - 1.0f; x1 = x1 * s + 1.0f; y1 = y1 * s + 1.0f;
    if (!(isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1))) {
        d->wide = ui_damage_mix(d->wide, h);
        return;
    }
    if (x1 <= 0.0f || y1 <= 0.0f || x0 >= (float)d->px_w || y0 >= (float)d->px_h || x1 <= x0 || y1 <= y0) return;
    uint32_t c0 = x0 > 0.0f ? (uint32_t)x0 / UI_DAMAGE_TILE_W : 0u;
    uint32_t r0 = y0 > 0.0f ? (uint32_t)y0 / UI_DAMAGE_TILE_H : 0u;
    uint32_t c1 = x1 < (float)d->px_w ? (uint32_t)x1 / UI_DAMAGE_TILE_W : d->cols - 1u;
    uint32_t r1 = y1 < (float)d->px_h ? (uint32_t)y1 / UI_DAMAGE_TILE_H : d->rows - 1u;
    if ((c1 - c0 + 1u) * (r1 - r0 + 1u) > UI_DAMAGE_WIDE) {
        d->wide = ui_damage_mix(d->wide, h);
        return;
    }
    h ^= d->wide; // Keeps the order between this primitive and the wide ones below it.
    for (uint32_t r = r0; r <= r1; r++) {
        uint64_t *row = d->now + (size_t)r * d->cols;
        for (uint32_t c = c0; c <= c1; c++) row[c] = ui_damage_mix(row[c], h);
    }
}

static inline uint64_t ui_damage_clip(uint64_t h, const ClipRect *clips, uint32_t n, uint32_t slot) {
    return slot < n ? ui_damage_bytes(h, &clips[slot], sizeof(ClipRect)) : ui_damage_mix(h, UI_NO_CLIP);
}

// Bounds below match the vertex shaders in shaders.hlsl.
static inline void ui_damage_quads(UiDamage *d, const QuadInst *q, uint32_t n, const ClipRect *clips, uint32_t clip_n) {
    for (uint32_t i = 0u; i < n; i++) {
        QuadInst k = q[i];
        uint64_t h = 1uLL;
        if ((k.flags & UI_FLAG_CLIP_INDEX) != 0u) {
            h = ui_damage_clip(h, clips, clip_n, k.flags >> 16u);
            k.flags &= 0xFFFFu;
        }
        h = ui_damage_bytes(h, &k, sizeof(k));
        float blur = ui_f16_lane(&k.shadow, 0u);
        bool casts = k.kind == 0u && blur > 0.01f && ui_f16_lane(&k.shadow, 3u) > 0.001f;
        float pad = casts ? blur * 2.4f + fabsf(ui_f16_lane(&k.shadow, 1u)) + 2.0f : 1.5f;
        ui_damage_add(d, k.rect[0] - pad, k.rect[1] - pad, k.rect[0] + k.rect[2] + pad, k.rect[1] + k.rect[3] + pad, h);
    }
}

static inline void ui_damage_tris(UiDamage *d, const TriInst *t, uint32_t n, const ClipRect *clips, uint32_t clip_n) {
    for (uint32_t i = 0u; i < n; i++) {
        TriInst k = t[i];
        uint64_t h = ui_damage_clip(2uLL, clips, clip_n, k.meta[0]);
        k.meta[0] = 0u;
        h = ui_damage_bytes(h, &k, sizeof(k));
        ui_damage_add(
            d,
            fminf(k.a[0], fminf(k.b[0], k.c[0])) - 1.5f, fminf(k.a[1], fminf(k.b[1], k.c[1])) - 1.5f,
            fmaxf(k.a[0], fmaxf(k.b[0], k.c[0])) + 1.5f, fmaxf(k.a[1], fmaxf(k.b[1], k.c[1])) + 1.5f, h
        );
    }
}

static inline void ui_damage_strokes(UiDamage *d, const StrokeInst *s, uint32_t n, const ClipRect *clips, uint32_t clip_n) {
    for (uint32_t i = 0u; i < n; i++) {
        StrokeInst k = s[i];
        uint64_t h = ui_damage_clip(3uLL, clips, clip_n, k.meta[0]);
        k.meta[0] = 0u;
        h = ui_damage_bytes(h, &k, sizeof(k));
        float pad = k.end_w[2] + 2.0f;
        if (k.meta[3] == 2u) {
            float r = k.end_w[0] + pad;
            ui_damage_add(d, k.ctrl[0] - r, k.ctrl[1] - r, k.ctrl[0] + r, k.ctrl[1] + r, h);
        } else {
            ui_damage_add(
                d,
                fminf(k.ctrl[0], fminf(k.ctrl[2], k.end_w[0])) - pad, fminf(k.ctrl[1], fminf(k.ctrl[3], k.end_w[1])) - pad,
                fmaxf(k.ctrl[0], fmaxf(k.ctrl[2], k.end_w[0])) + pad, fmaxf(k.ctrl[1], fmaxf(k.ctrl[3], k.end_w[1])) + pad, h
            );
        }
    }
}

// `frame` differs every frame: an external texture can change without its primitive changing.
static inline void ui_damage_images(UiDamage *d, const ImageInst *m, uint32_t n, const ClipRect *clips, uint32_t clip_n, uint64_t frame) {
    for (uint32_t i = 0u; i < n; i++) {
        ImageInst k = m[i];
        uint64_t h = (k.image & UI_IMAGE_EXTERNAL) != 0u ? ui_damage_mix(4uLL, frame) : 4uLL;
        if ((k.flags & UI_FLAG_CLIP_INDEX) != 0u) {
            h = ui_damage_clip(h, clips, clip_n, k.flags >> 16u);
            k.flags &= 0xFFFFu;
        }
        h = ui_damage_bytes(h, &k, sizeof(k));
        ui_damage_add(d, k.rect[0], k.rect[1], k.rect[0] + k.rect[2], k.rect[1] + k.rect[3], h);
    }
}

// `tag` tells layers and draw bands apart. Glyph positions are in pixels.
static inline void ui_damage_glyphs(UiDamage *d, const GlyphInst *g, uint32_t n, const ClipRect *clips, uint32_t clip_n, uint64_t tag) {
    float inv = 1.0f / d->scale;
    for (uint32_t i = 0u; i < n; i++) {
        GlyphInst k = g[i];
        uint64_t h = ui_damage_clip(ui_damage_mix(5uLL, tag), clips, clip_n, k.clip_ix & 0xFFFFu);
        k.clip_ix >>= 16u;
        h = ui_damage_bytes(h, &k, sizeof(k));
        float w = ui_f16_lane(&k.size, 0u), t = ui_f16_lane(&k.size, 1u);
        ui_damage_add(d, k.pos[0] * inv, k.pos[1] * inv, (k.pos[0] + w + 1.0f) * inv, (k.pos[1] + t + 1.0f) * inv, h);
    }
}

// The pixel box around the tiles whose `stale` byte has one of `bits`. Clears those bits.
static inline UiDamageRect ui_damage_box(UiDamage *d, uint8_t bits) {
    uint32_t c0 = d->cols, r0 = d->rows, c1 = 0u, r1 = 0u;
    for (uint32_t r = 0u; r < d->rows; r++) {
        uint8_t *row = d->stale + (size_t)r * d->cols;
        for (uint32_t c = 0u; c < d->cols; c++) {
            if ((row[c] & bits) == 0u) continue;
            row[c] &= (uint8_t)~bits;
            if (c < c0) c0 = c;
            if (c > c1) c1 = c;
            if (r < r0) r0 = r;
            r1 = r;
        }
    }
    if (c0 == d->cols) return (UiDamageRect){ 0, 0, 0, 0 };
    uint32_t x1 = (c1 + 1u) * UI_DAMAGE_TILE_W, y1 = (r1 + 1u) * UI_DAMAGE_TILE_H;
    return (UiDamageRect){
        (int32_t)(c0 * UI_DAMAGE_TILE_W), (int32_t)(r0 * UI_DAMAGE_TILE_H),
        (int32_t)(x1 < d->px_w ? x1 : d->px_w), (int32_t)(y1 < d->px_h ? y1 : d->px_h),
    };
}

// Ends a frame and sets `changed`. Returns false when nothing changed.
static inline bool ui_damage_end(UiDamage *d) {
    uint32_t n = d->cols * d->rows;
    bool all = !d->valid || d->wide != d->prev_wide;
    if (all) {
        memset(d->stale, 0xFF, n);
    } else {
        for (uint32_t i = 0u; i < n; i++) {
            if (d->now[i] != d->prev[i]) d->stale[i] = 0xFFu;
        }
    }
    d->changed = ui_damage_box(d, UI_DAMAGE_CHANGED);
    uint64_t *t = d->prev;
    d->prev = d->now;
    d->now = t;
    d->prev_wide = d->wide;
    d->valid = true;
    return d->changed.x1 > 0;
}

// Returns the box in which swapchain buffer `buf` is out of date, and marks it up to date.
static inline UiDamageRect ui_damage_take(UiDamage *d, uint32_t buf) {
    return ui_damage_box(d, (uint8_t)(1u << buf));
}
