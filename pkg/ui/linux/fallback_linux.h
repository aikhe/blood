// Font fallback shared by text_linux.c and wgpu_linux.c, so that a run measures as wide as it draws
// (header-only so wgpu_linux.c need not link text_linux.c). A character the run's own face lacks comes
// from the first of these that has it: the base fallback face, then the installed fonts in Fontconfig's
// order for the user's locale. An emoji comes from the colour emoji font, whichever face has it.
#ifndef BLOOD_UI_FALLBACK_LINUX_H
#define BLOOD_UI_FALLBACK_LINUX_H

#include <fontconfig/fontconfig.h>
#include <fontconfig/fcfreetype.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "fc_linux.h"
#include "ui_linux.h"
#include "../ui_ime.h"

// Face slots past the registrable ones: the base fallback face, the colour emoji font, and then
// every font of the sorted list. Slot 0 stands for the run's own face.
#define UI_FB_BASE_SLOT   UI_FACE_SLOTS
#define UI_FB_EMOJI_SLOT  (UI_FACE_SLOTS + 1u)
#define UI_FB_SORTED_SLOT (UI_FACE_SLOTS + 2u)
#define UI_FB_SORTED_MAX  4096u
#define UI_FB_CACHE_BITS  10u
#define UI_FB_MISSING     0xFFFFu

typedef struct {
    bool        inited;
    FT_Library  ft;
    FcPattern  *base;        // what the base fallback file covers (loaded lazily)
    bool        base_tried;
    char        base_path[1024];
    int         base_index;
    FcPattern  *emoji;       // NULL when no installed font draws colour emoji (loaded lazily)
    bool        emoji_tried;
    FcFontSet  *sorted;      // made at the first character the base face lacks
    bool        sort_tried;
    // Direct-mapped by character; slot 0 is a character no installed font has.
    struct { uint32_t cp; uint16_t slot; bool used; } cache[1u << UI_FB_CACHE_BITS];
    // The slot each byte of the text being shaped draws from.
    uint16_t   *seg;
    uint32_t    seg_cap;
} UiFallback;

static inline bool ui_fb_pattern_has(FcPattern *p, uint32_t cp) {
    FcCharSet *cs = NULL;
    return p && FcPatternGetCharSet(p, FC_CHARSET, 0, &cs) == FcResultMatch && cs && FcCharSetHasChar(cs, cp) == FcTrue;
}

static inline bool ui_fb_pattern_bool(FcPattern *p, const char *object) {
    FcBool v = FcFalse;
    return FcPatternGetBool(p, object, 0, &v) == FcResultMatch && v == FcTrue;
}

static inline bool ui_fb_pattern_file(FcPattern *p, const char **path, int *index) {
    FcChar8 *file = NULL;
    int ix = 0;
    if (!p || FcPatternGetString(p, FC_FILE, 0, &file) != FcResultMatch || !file) return false;
    if (FcPatternGetInteger(p, FC_INDEX, 0, &ix) != FcResultMatch) ix = 0;
    if (ix < 0) return false;
    *path = (const char *)file;
    *index = ix;
    return true;
}

// Sizes 'face' to px_q4 quarter pixels an em. A fixed-size colour font (Noto Color Emoji) has strikes
// instead: it takes the smallest one no smaller than the em, and *zoom is what that strike is drawn at.
static inline bool ui_fb_size_face(FT_Face face, uint32_t px_q4, float *zoom) {
    *zoom = 1.0f;
    if (!(FT_HAS_COLOR(face) && FT_HAS_FIXED_SIZES(face))) {
        return FT_Set_Char_Size(face, 0, (FT_F26Dot6)(px_q4 * 16u), 72, 72) == 0;
    }
    int best = 0;
    for (int i = 1; i < face->num_fixed_sizes; i++) {
        FT_Pos have = face->available_sizes[best].y_ppem, next = face->available_sizes[i].y_ppem;
        FT_Pos want = (FT_Pos)(px_q4 * 16u);
        if (have < want ? next > have : (next >= want && next < have)) best = i;
    }
    if (FT_Select_Size(face, best) != 0 || face->size->metrics.y_ppem == 0u) return false;
    *zoom = (float)px_q4 / 4.0f / (float)face->size->metrics.y_ppem;
    return true;
}

// Whether FreeType draws colour emoji from this font: COLRv1 and SVG glyphs load blank or grey.
static inline bool ui_fb_draws_emoji(FT_Library ft, FcPattern *p) {
    const char *path = NULL;
    int index = 0;
    FT_Face face = NULL;
    if (!ui_fb_pattern_has(p, 0x1F600u) || !ui_fb_pattern_file(p, &path, &index)) return false;
    if (FT_New_Face(ft, path, index, &face) != 0) return false;
    float zoom = 1.0f;
    FT_UInt gid = FT_Get_Char_Index(face, 0x1F600u);
    bool ok = gid != 0u && ui_fb_size_face(face, 64u, &zoom) &&
              FT_Load_Glyph(face, gid, FT_LOAD_DEFAULT | FT_LOAD_COLOR) == 0 &&
              FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) == 0 &&
              face->glyph->bitmap.pixel_mode == FT_PIXEL_MODE_BGRA && face->glyph->bitmap.width > 0u;
    FT_Done_Face(face);
    return ok;
}

static inline FcFontSet *ui_fb_sort(const char *family) {
    FcPattern *pat = FcPatternBuild(NULL, FC_FAMILY, FcTypeString, (const FcChar8 *)family,
                                    FC_WEIGHT, FcTypeInteger, FC_WEIGHT_REGULAR, (char *)NULL);
    if (!pat) return NULL;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    // Trimmed: a font whose characters the ones before it all have is left out.
    FcFontSet *set = FcFontSort(NULL, pat, FcTrue, NULL, &res);
    FcPatternDestroy(pat);
    return set;
}

// The font the user's Fontconfig rules put first for "emoji", among those FreeType draws in colour.
// The caller owns the pattern. Tries a single FcFontMatch before falling back to a full FcFontSort.
static inline FcPattern *ui_fb_find_emoji(FT_Library ft) {
    FcPattern *pat = FcPatternBuild(NULL,
        FC_FAMILY, FcTypeString, (const FcChar8 *)"emoji",
        FC_COLOR, FcTypeBool, FcTrue,
        (char *)NULL);
    if (pat) {
        FcConfigSubstitute(NULL, pat, FcMatchPattern);
        FcDefaultSubstitute(pat);
        FcResult res = FcResultNoMatch;
        FcPattern *m = FcFontMatch(NULL, pat, &res);
        FcPatternDestroy(pat);
        if (res == FcResultMatch && m != NULL) {
            if (ui_fb_pattern_bool(m, FC_COLOR) && ui_fb_draws_emoji(ft, m)) {
                return m;
            }
            FcPatternDestroy(m);
        }
    }
    FcFontSet *set = ui_fb_sort("emoji");
    FcPattern *found = NULL;
    for (int i = 0; set && i < set->nfont && !found; i++) {
        if (!ui_fb_pattern_bool(set->fonts[i], FC_COLOR) || !ui_fb_draws_emoji(ft, set->fonts[i])) continue;
        found = set->fonts[i];
        FcPatternReference(found);
    }
    if (set) FcFontSetDestroy(set);
    return found;
}

static inline void ui_fb_init(UiFallback *fb, FT_Library ft, const char *base_path, int base_index) {
    memset(fb, 0, sizeof(*fb));
    fb->inited = true;
    fb->ft = ft;
    if (base_path && base_path[0] != '\0') {
        size_t n = strlen(base_path);
        if (n < sizeof(fb->base_path)) {
            memcpy(fb->base_path, base_path, n + 1u);
            fb->base_index = base_index;
        }
    }
}

static inline FcPattern *ui_fb_ensure_base(UiFallback *fb) {
    if (!fb || !fb->inited) return NULL;
    if (!fb->base_tried) {
        fb->base_tried = true;
        if (fb->base_path[0] == '\0') {
            if (!ui_fc_find_family("DejaVu Sans", FC_WEIGHT_REGULAR, true,
                                   fb->base_path, sizeof(fb->base_path), &fb->base_index, NULL)) {
                (void)ui_fc_find_family("Noto Sans", FC_WEIGHT_REGULAR, true,
                                        fb->base_path, sizeof(fb->base_path), &fb->base_index, NULL);
            }
        }
        if (fb->base_path[0] != '\0') {
            int faces = 0;
            fb->base = FcFreeTypeQuery((const FcChar8 *)fb->base_path, (unsigned int)fb->base_index, NULL, &faces);
        }
    }
    return fb->base;
}

static inline FcPattern *ui_fb_ensure_emoji(UiFallback *fb) {
    if (!fb || !fb->inited) return NULL;
    if (!fb->emoji_tried) {
        fb->emoji_tried = true;
        if (fb->ft) fb->emoji = ui_fb_find_emoji(fb->ft);
    }
    return fb->emoji;
}

static inline void ui_fb_done(UiFallback *fb) {
    if (fb->base) FcPatternDestroy(fb->base);
    if (fb->emoji) FcPatternDestroy(fb->emoji);
    if (fb->sorted) FcFontSetDestroy(fb->sorted);
    free(fb->seg);
    memset(fb, 0, sizeof(*fb));
}

// The file of a slot from UI_FB_EMOJI_SLOT on. The path lives as long as 'fb'.
static inline bool ui_fb_file(const UiFallback *fb, uint32_t slot, const char **path, int *index) {
    if (slot == UI_FB_EMOJI_SLOT) return ui_fb_pattern_file(fb->emoji, path, index);
    if (slot < UI_FB_SORTED_SLOT || !fb->sorted || slot - UI_FB_SORTED_SLOT >= (uint32_t)fb->sorted->nfont) return false;
    return ui_fb_pattern_file(fb->sorted->fonts[slot - UI_FB_SORTED_SLOT], path, index);
}

static inline FcPattern *ui_fb_pattern(const UiFallback *fb, uint32_t slot) {
    if (slot == UI_FB_BASE_SLOT) return fb->base;
    if (slot == UI_FB_EMOJI_SLOT) return fb->emoji;
    if (slot < UI_FB_SORTED_SLOT || !fb->sorted || slot - UI_FB_SORTED_SLOT >= (uint32_t)fb->sorted->nfont) return NULL;
    return fb->sorted->fonts[slot - UI_FB_SORTED_SLOT];
}

// Characters that change the ones around them and draw nothing: no face is chosen for their sake.
static inline bool ui_fb_ignorable(uint32_t cp) {
    return cp == 0x200Cu || cp == 0x200Du || cp == 0x034Fu || cp == 0x200Eu || cp == 0x200Fu || cp == 0x061Cu ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu) || (cp >= 0xE0000u && cp <= 0xE0FFFu) || cp == 0x2060u || cp == 0xFEFFu;
}

// The slot that has 'cp', or 0. The answer depends on the installed fonts alone, never on what was
// asked before, so the drawn and the measured text choose alike.
static inline uint16_t ui_fb_slot(UiFallback *fb, uint32_t cp) {
    uint32_t ix = (cp * 0x9E3779B1u) >> (32u - UI_FB_CACHE_BITS);
    if (fb->cache[ix].used && fb->cache[ix].cp == cp) return fb->cache[ix].slot;
    uint32_t slot = 0u;
    if (ui_fb_pattern_has(ui_fb_ensure_base(fb), cp)) {
        slot = UI_FB_BASE_SLOT;
    } else {
        if (!fb->sort_tried) {
            fb->sort_tried = true;
            fb->sorted = ui_fb_sort("monospace");
        }
        uint32_t n = fb->sorted ? (uint32_t)fb->sorted->nfont : 0u;
        if (n > UI_FB_SORTED_MAX) n = UI_FB_SORTED_MAX;
        for (uint32_t i = 0; i < n && slot == 0u; i++) {
            FcPattern *p = fb->sorted->fonts[i];
            if (ui_fb_pattern_bool(p, FC_SCALABLE) && !ui_fb_pattern_bool(p, FC_COLOR) && ui_fb_pattern_has(p, cp)) {
                slot = UI_FB_SORTED_SLOT + i;
            }
        }
        // Colour only when nothing else has it: a character that is not an emoji takes the text's ink.
        if (slot == 0u && ui_fb_pattern_has(ui_fb_ensure_emoji(fb), cp)) slot = UI_FB_EMOJI_SLOT;
    }
    fb->cache[ix].cp = cp;
    fb->cache[ix].slot = (uint16_t)slot;
    fb->cache[ix].used = true;
    return (uint16_t)slot;
}

static inline bool ui_fb_in_ranges(uint32_t cp, const uint32_t (*r)[2], size_t n) {
    size_t lo = 0u, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (cp < r[mid][0]) hi = mid;
        else if (cp > r[mid][1]) lo = mid + 1u;
        else return true;
    }
    return false;
}

// Unicode Emoji_Presentation: drawn as emoji unless U+FE0E follows.
static inline bool ui_fb_emoji_by_default(uint32_t cp) {
    static const uint32_t k_ranges[][2] = {
        { 0x231A, 0x231B }, { 0x23E9, 0x23EC }, { 0x23F0, 0x23F0 }, { 0x23F3, 0x23F3 }, { 0x25FD, 0x25FE },
        { 0x2614, 0x2615 }, { 0x2648, 0x2653 }, { 0x267F, 0x267F }, { 0x2693, 0x2693 }, { 0x26A1, 0x26A1 },
        { 0x26AA, 0x26AB }, { 0x26BD, 0x26BE }, { 0x26C4, 0x26C5 }, { 0x26CE, 0x26CE }, { 0x26D4, 0x26D4 },
        { 0x26EA, 0x26EA }, { 0x26F2, 0x26F3 }, { 0x26F5, 0x26F5 }, { 0x26FA, 0x26FA }, { 0x26FD, 0x26FD },
        { 0x2705, 0x2705 }, { 0x270A, 0x270B }, { 0x2728, 0x2728 }, { 0x274C, 0x274C }, { 0x274E, 0x274E },
        { 0x2753, 0x2755 }, { 0x2757, 0x2757 }, { 0x2795, 0x2797 }, { 0x27B0, 0x27B0 }, { 0x27BF, 0x27BF },
        { 0x2B1B, 0x2B1C }, { 0x2B50, 0x2B50 }, { 0x2B55, 0x2B55 }, { 0x1F004, 0x1F004 }, { 0x1F0CF, 0x1F0CF },
        { 0x1F18E, 0x1F18E }, { 0x1F191, 0x1F19A }, { 0x1F1E6, 0x1F1FF }, { 0x1F201, 0x1F201 }, { 0x1F21A, 0x1F21A },
        { 0x1F22F, 0x1F22F }, { 0x1F232, 0x1F236 }, { 0x1F238, 0x1F23A }, { 0x1F250, 0x1F251 }, { 0x1F300, 0x1F320 },
        { 0x1F32D, 0x1F335 }, { 0x1F337, 0x1F37C }, { 0x1F37E, 0x1F393 }, { 0x1F3A0, 0x1F3CA }, { 0x1F3CF, 0x1F3D3 },
        { 0x1F3E0, 0x1F3F0 }, { 0x1F3F4, 0x1F3F4 }, { 0x1F3F8, 0x1F43E }, { 0x1F440, 0x1F440 }, { 0x1F442, 0x1F4FC },
        { 0x1F4FF, 0x1F53D }, { 0x1F54B, 0x1F54E }, { 0x1F550, 0x1F567 }, { 0x1F57A, 0x1F57A }, { 0x1F595, 0x1F596 },
        { 0x1F5A4, 0x1F5A4 }, { 0x1F5FB, 0x1F64F }, { 0x1F680, 0x1F6C5 }, { 0x1F6CC, 0x1F6CC }, { 0x1F6D0, 0x1F6D2 },
        { 0x1F6D5, 0x1F6D7 }, { 0x1F6DC, 0x1F6DF }, { 0x1F6EB, 0x1F6EC }, { 0x1F6F4, 0x1F6FC }, { 0x1F7E0, 0x1F7EB },
        { 0x1F7F0, 0x1F7F0 }, { 0x1F90C, 0x1F93A }, { 0x1F93C, 0x1F945 }, { 0x1F947, 0x1F9FF }, { 0x1FA70, 0x1FA7C },
        { 0x1FA80, 0x1FA89 }, { 0x1FA8F, 0x1FAC6 }, { 0x1FACE, 0x1FADC }, { 0x1FADF, 0x1FAE9 }, { 0x1FAF0, 0x1FAF8 },
    };
    return cp >= 0x231Au && ui_fb_in_ranges(cp, k_ranges, sizeof(k_ranges) / sizeof(k_ranges[0]));
}

// The other emoji: text, unless U+FE0F or a joined sequence makes them emoji.
static inline bool ui_fb_emoji_on_request(uint32_t cp) {
    static const uint32_t k_ranges[][2] = {
        { 0x23, 0x23 }, { 0x2A, 0x2A }, { 0x30, 0x39 }, { 0xA9, 0xA9 }, { 0xAE, 0xAE },
        { 0x203C, 0x203C }, { 0x2049, 0x2049 }, { 0x2122, 0x2122 }, { 0x2139, 0x2139 }, { 0x2194, 0x2199 },
        { 0x21A9, 0x21AA }, { 0x2328, 0x2328 }, { 0x23CF, 0x23CF }, { 0x23ED, 0x23EF }, { 0x23F1, 0x23F2 },
        { 0x23F8, 0x23FA }, { 0x24C2, 0x24C2 }, { 0x25AA, 0x25AB }, { 0x25B6, 0x25B6 }, { 0x25C0, 0x25C0 },
        { 0x25FB, 0x25FC }, { 0x2600, 0x2604 }, { 0x260E, 0x260E }, { 0x2611, 0x2611 }, { 0x2618, 0x2618 },
        { 0x261D, 0x261D }, { 0x2620, 0x2620 }, { 0x2622, 0x2623 }, { 0x2626, 0x2626 }, { 0x262A, 0x262A },
        { 0x262E, 0x262F }, { 0x2638, 0x263A }, { 0x2640, 0x2640 }, { 0x2642, 0x2642 }, { 0x265F, 0x2660 },
        { 0x2663, 0x2663 }, { 0x2665, 0x2666 }, { 0x2668, 0x2668 }, { 0x267B, 0x267B }, { 0x267E, 0x267E },
        { 0x2692, 0x2692 }, { 0x2694, 0x2697 }, { 0x2699, 0x2699 }, { 0x269B, 0x269C }, { 0x26A0, 0x26A0 },
        { 0x26A7, 0x26A7 }, { 0x26B0, 0x26B1 }, { 0x26C8, 0x26C8 }, { 0x26CF, 0x26CF }, { 0x26D1, 0x26D1 },
        { 0x26D3, 0x26D3 }, { 0x26E9, 0x26E9 }, { 0x26F0, 0x26F1 }, { 0x26F4, 0x26F4 }, { 0x26F7, 0x26F9 },
        { 0x2702, 0x2702 }, { 0x2708, 0x2709 }, { 0x270C, 0x270D }, { 0x270F, 0x270F }, { 0x2712, 0x2712 },
        { 0x2714, 0x2714 }, { 0x2716, 0x2716 }, { 0x271D, 0x271D }, { 0x2721, 0x2721 }, { 0x2733, 0x2734 },
        { 0x2744, 0x2744 }, { 0x2747, 0x2747 }, { 0x2763, 0x2764 }, { 0x27A1, 0x27A1 }, { 0x2934, 0x2935 },
        { 0x2B05, 0x2B07 }, { 0x3030, 0x3030 }, { 0x303D, 0x303D }, { 0x3297, 0x3297 }, { 0x3299, 0x3299 },
        { 0x1F170, 0x1F171 }, { 0x1F17E, 0x1F17F }, { 0x1F202, 0x1F202 }, { 0x1F237, 0x1F237 }, { 0x1F321, 0x1F321 },
        { 0x1F324, 0x1F32C }, { 0x1F336, 0x1F336 }, { 0x1F37D, 0x1F37D }, { 0x1F396, 0x1F397 }, { 0x1F399, 0x1F39B },
        { 0x1F39E, 0x1F39F }, { 0x1F3CB, 0x1F3CE }, { 0x1F3D4, 0x1F3DF }, { 0x1F3F3, 0x1F3F3 }, { 0x1F3F5, 0x1F3F5 },
        { 0x1F3F7, 0x1F3F7 }, { 0x1F43F, 0x1F43F }, { 0x1F441, 0x1F441 }, { 0x1F4FD, 0x1F4FD }, { 0x1F549, 0x1F54A },
        { 0x1F56F, 0x1F570 }, { 0x1F573, 0x1F579 }, { 0x1F587, 0x1F587 }, { 0x1F58A, 0x1F58D }, { 0x1F590, 0x1F590 },
        { 0x1F5A5, 0x1F5A5 }, { 0x1F5A8, 0x1F5A8 }, { 0x1F5B1, 0x1F5B2 }, { 0x1F5BC, 0x1F5BC }, { 0x1F5C2, 0x1F5C4 },
        { 0x1F5D1, 0x1F5D3 }, { 0x1F5DC, 0x1F5DE }, { 0x1F5E1, 0x1F5E1 }, { 0x1F5E3, 0x1F5E3 }, { 0x1F5E8, 0x1F5E8 },
        { 0x1F5EF, 0x1F5EF }, { 0x1F5F3, 0x1F5F3 }, { 0x1F5FA, 0x1F5FA }, { 0x1F6CB, 0x1F6CB }, { 0x1F6CD, 0x1F6CF },
        { 0x1F6E0, 0x1F6E5 }, { 0x1F6E9, 0x1F6E9 }, { 0x1F6F0, 0x1F6F0 }, { 0x1F6F3, 0x1F6F3 },
    };
    return ui_fb_in_ranges(cp, k_ranges, sizeof(k_ranges) / sizeof(k_ranges[0]));
}

static inline bool ui_fb_regional(uint32_t cp) { return cp >= 0x1F1E6u && cp <= 0x1F1FFu; }

static inline uint32_t ui_fb_scalar_len(const uint8_t *s, uint32_t len, uint32_t at) {
    uint32_t n = 1u;
    while (at + n < len && n < 4u && (s[at + n] & 0xC0u) == 0x80u) n++;
    return n;
}

static inline bool ui_fb_extends(uint32_t cp) {
    if (cp < 0x300u) return false;
    if (ui_fb_ignorable(cp) || (cp >= 0x1F3FBu && cp <= 0x1F3FFu)) return true;
    hb_unicode_general_category_t gc = hb_unicode_general_category(hb_unicode_funcs_get_default(), cp);
    return gc == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK || gc == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK ||
           gc == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK;
}

// The end of the cluster that starts at 'at': one character with its marks, selectors and skin tone,
// everything an emoji joins with U+200D, or the two letters of a flag. *is_emoji answers whether the
// cluster is drawn in colour, by the rule the terminal grid uses (rn_is_color_emoji in
// pkg/ui/terminal/render.blood).
static inline uint32_t ui_fb_cluster_end(const uint8_t *s, uint32_t len, uint32_t at, bool *is_emoji) {
    uint32_t first = ui_utf8_scalar_at(s, len, at), prev = first;
    uint32_t end = at + ui_fb_scalar_len(s, len, at);
    bool text_style = false, emoji_style = false, joined = false, keycap = false;
    bool pictograph = ui_fb_emoji_by_default(first) || ui_fb_emoji_on_request(first);
    bool flag = false;
    if (ui_fb_regional(first) && end < len && ui_fb_regional(ui_utf8_scalar_at(s, len, end))) {
        flag = true;
        end += ui_fb_scalar_len(s, len, end);
    }
    while (end < len) {
        uint32_t cp = ui_utf8_scalar_at(s, len, end);
        bool after_join = prev == 0x200Du && pictograph && (ui_fb_emoji_by_default(cp) || ui_fb_emoji_on_request(cp));
        if (!after_join && !ui_fb_extends(cp)) break;
        if (cp == 0xFE0Eu) text_style = true;
        else if (cp == 0xFE0Fu) emoji_style = true;
        else if (cp == 0x20E3u) keycap = true;
        else if (after_join) joined = true;
        prev = cp;
        end += ui_fb_scalar_len(s, len, end);
    }
    bool digit = first < 0x80u;
    *is_emoji = !text_style && (digit ? pictograph && emoji_style && keycap
        : ui_fb_regional(first) ? flag
        : pictograph && (emoji_style || joined || ui_fb_emoji_by_default(first)));
    return end;
}

static inline bool ui_fb_covers(FcPattern *p, const uint8_t *s, uint32_t len, uint32_t lo, uint32_t hi) {
    for (uint32_t i = lo; i < hi; i += ui_fb_scalar_len(s, len, i)) {
        uint32_t cp = ui_utf8_scalar_at(s, len, i);
        if (!ui_fb_ignorable(cp) && !ui_fb_pattern_has(p, cp)) return false;
    }
    return true;
}

static inline void ui_fb_fill(uint16_t *seg, uint32_t lo, uint32_t hi, uint16_t slot) {
    for (uint32_t i = lo; i < hi; i++) seg[i] = slot;
}

// Whether an emoji can be in these bytes at all: none is below U+203C but the keycaps, which end in
// U+20E3, and (c) and (r), which take a U+FE0F.
static inline bool ui_fb_may_have_emoji(const uint8_t *s, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        if (s[i] == 0xE2u || s[i] == 0xE3u || s[i] == 0xEFu || s[i] == 0xF0u) return true;
    }
    return false;
}

// Decides which slot each byte of s[0..len] draws from, given the glyphs its own face shaped it to.
// Answers NULL when the run's own face draws all of it.
static inline const uint16_t *ui_fb_segment(
    UiFallback *fb, const uint8_t *s, uint32_t len, const hb_glyph_info_t *info, unsigned int count
) {
    if (!fb->inited) return NULL;
    bool missing = false;
    for (unsigned int i = 0; i < count && !missing; i++) {
        missing = info[i].codepoint == 0u && info[i].cluster < len && s[info[i].cluster] >= 0x20u;
    }
    bool may_emoji = ui_fb_may_have_emoji(s, len);
    if (!missing && !may_emoji) return NULL;
    FcPattern *emoji = may_emoji ? ui_fb_ensure_emoji(fb) : NULL;
    if (!missing && !emoji) return NULL;
    if (len > fb->seg_cap) {
        uint16_t *grown = realloc(fb->seg, (size_t)len * sizeof(uint16_t));
        if (!grown) return NULL;
        fb->seg = grown;
        fb->seg_cap = len;
    }
    uint16_t *seg = fb->seg;
    memset(seg, 0, (size_t)len * sizeof(uint16_t));
    for (unsigned int i = 0; i < count; i++) {
        if (info[i].codepoint == 0u && info[i].cluster < len) seg[info[i].cluster] = UI_FB_MISSING;
    }
    bool any = false;
    for (uint32_t lo = 0, hi = 0; lo < len; lo = hi) {
        bool is_emoji = false;
        hi = ui_fb_cluster_end(s, len, lo, &is_emoji);
        uint32_t first = ui_utf8_scalar_at(s, len, lo);
        if (is_emoji && emoji && ui_fb_pattern_has(emoji, first)) {
            ui_fb_fill(seg, lo, hi, (uint16_t)UI_FB_EMOJI_SLOT);
            any = true;
            continue;
        }
        bool lacks = false;
        for (uint32_t i = lo; i < hi && !lacks; i++) lacks = seg[i] == UI_FB_MISSING;
        if (!lacks || first < 0x20u) {
            ui_fb_fill(seg, lo, hi, 0u);
            continue;
        }
        // One face for the whole cluster, so that its marks sit where that face puts them.
        uint16_t slot = ui_fb_slot(fb, first);
        if (slot != 0u && ui_fb_covers(ui_fb_pattern(fb, slot), s, len, lo, hi)) {
            ui_fb_fill(seg, lo, hi, slot);
            any = true;
            continue;
        }
        for (uint32_t i = lo, n = 0; i < hi; i += n) {
            n = ui_fb_scalar_len(s, len, i);
            uint32_t cp = ui_utf8_scalar_at(s, len, i);
            slot = seg[i] == UI_FB_MISSING && !ui_fb_ignorable(cp) ? ui_fb_slot(fb, cp) : 0u;
            ui_fb_fill(seg, i, i + n, slot);
            any = any || slot != 0u;
        }
    }
    return any ? seg : NULL;
}

// The next stretch of bytes [*lo, *hi) with one slot, in drawing order: from the front of the text,
// or from its end when the glyphs run right to left. Start with *lo == *hi == (rtl ? len : 0).
static inline bool ui_fb_next_run(const uint16_t *seg, uint32_t len, bool rtl, uint32_t *lo, uint32_t *hi) {
    if (rtl) {
        if (*lo == 0u) return false;
        *hi = *lo;
        do { (*lo)--; } while (*lo > 0u && seg[*lo - 1u] == seg[*hi - 1u]);
        return true;
    }
    if (*hi >= len) return false;
    *lo = *hi;
    do { (*hi)++; } while (*hi < len && seg[*hi] == seg[*lo]);
    return true;
}

// The advance in pixels of glyph 'gid' of a colour strike drawn at 'zoom', from FreeType: HarfBuzz
// has no scale to give for a font without outlines.
static inline float ui_fb_strike_advance(FT_Face face, uint32_t gid, float zoom) {
    if (FT_Load_Glyph(face, gid, FT_LOAD_DEFAULT | FT_LOAD_COLOR) != 0) return 0.0f;
    return (float)face->glyph->advance.x / 64.0f * zoom;
}

#endif
