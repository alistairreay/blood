// HarfBuzz + FreeType + Fontconfig text for ui on Linux (pkg/ui/linux/text_linux.c): TextRuns
// shaped into 32-byte GlyphInst against one R8 2048x2048 atlas in 4 subpixel bins, the same
// instances, clip rects and layout rules metal_mac.m makes with CoreText (single lines centred on
// their rect with an ellipsis when they overflow it, and runs taller than 2.2 lines wrapped at
// 1.0 times the face's line height with no paragraph spacing).
#define _POSIX_C_SOURCE 200809L
#include "ui_linux.h"
#include "../ui_ime.h"
#include "../ui_clips.h"
#if UI_LINUX_HAS_TEXT
UI_LINUX_DEP_LIB("harfbuzz");
UI_LINUX_DEP_LIB("fontconfig");
UI_LINUX_DEP_LIB("freetype");
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H
#include <hb.h>
#include <hb-ft.h>

// opah: 32 extra Fontconfig faces leave the current run resident in the 96-face LRU.
#define EXTRA_FACES  32u
#define LACK_CAP     1024u
#define FONT_CACHE   96u
// The glyph map is open-addressed; GLYPH_BITS sizes it, a power of two.
#define GLYPH_BITS   14u
#define GLYPH_CAP    (1u << GLYPH_BITS)
#define SHAPE_INIT_CAP 4096u
#define SHAPE_CACHE_SETS       128u
#define SHAPE_CACHE_WAYS       4u
#define SHAPE_CACHE_CAP        (SHAPE_CACHE_SETS * SHAPE_CACHE_WAYS)
#define SHAPE_CACHE_MAX_BYTES  512u
#define SHAPE_CACHE_MAX_GLYPHS 256u
_Static_assert((SHAPE_CACHE_SETS & (SHAPE_CACHE_SETS - 1u)) == 0u, "SHAPE_CACHE_SETS must be power of two");
_Static_assert(SHAPE_CACHE_MAX_GLYPHS <= SHAPE_INIT_CAP, "SHAPE_CACHE_MAX_GLYPHS must fit SHAPE_INIT_CAP");
#define PATH_CAP     1024u
// Largest glyph that fits an empty atlas with its 1 px border under `shelf + dim + 1 < UI_ATLAS_DIM`,
// so an oversized glyph is cached empty instead of triggering an atlas_full reset every frame.
#define GLYPH_MAX_PX        (UI_ATLAS_DIM - 3u)
// Above 128 px, keep one raster per glyph instead of four subpixel bins (matches metal_mac.m).
#define GLYPH_SINGLE_BIN_PX 128u
// The fallback face takes the slot after the last registrable one.
#define FALLBACK_SLOT UI_FACE_SLOTS

// Where a face slot's glyphs come from: a font file and the face inside it.
typedef struct {
    char path[PATH_CAP];
    int  index;
    bool set;
} FaceFile;

// One face at one pixel size. key is (slot << 16) | (pixel size in quarter pixels).
typedef struct {
    uint32_t   key;
    FT_Face    ft;
    hb_font_t *hb;
    float      ascent_px;
    float      descent_px;
    float      line_px;
    float      cap_px;
    uint64_t   last_use;
    bool       used;
} SizedFont;

typedef struct {
    uint64_t key;
    uint16_t x, y, w, h;
    int16_t  bx, by;
    bool     used;
} GlyphEntry;

// One shaped glyph: its id in its face (zero slot means primary), its advance and offsets in pixels.
typedef struct {
    uint32_t gid;
    uint32_t cluster;
    float    adv, dx, dy;
    uint16_t slot; // Stable across LRU eviction, unlike a SizedFont pointer.
    bool     blank;
} Shaped;

// One cached shaped run: keyed by (font_key, fb_key, byte_len, bytes[0..byte_len]).
// `buf` holds a single allocation: `glyph_count` `Shaped` records followed by `byte_len` UTF-8 bytes.
typedef struct {
    uint64_t hash;
    uint64_t last_use;
    uint32_t font_key;
    uint32_t fb_key;
    uint32_t byte_len;
    uint32_t glyph_count;
    float    width_px;
    void    *buf;
    bool     used;
} ShapeEntry;

static inline const Shaped *shape_entry_glyphs(const ShapeEntry *e) {
    return (const Shaped *)e->buf;
}

static inline const uint8_t *shape_entry_bytes(const ShapeEntry *e) {
    return (const uint8_t *)e->buf + (size_t)e->glyph_count * sizeof(Shaped);
}

struct UiText {
    FT_Library   ft;
    float        scale;
    FaceFile     faces[UI_FACE_SLOTS];
    FaceFile     fallback;
    FaceFile     extra[EXTRA_FACES];
    uint32_t     extra_count;
    uint32_t     lack[LACK_CAP];
    hb_buffer_t *part;
    uint8_t      level[SHAPE_INIT_CAP];
    SizedFont    fonts[FONT_CACHE];
    uint64_t     clock;
    GlyphEntry   glyphs[GLYPH_CAP];
    uint8_t     *atlas;
    uint32_t     shelf_x, shelf_y, shelf_h;
    uint32_t     dirty_y0, dirty_y1;
    // Set when a glyph did not fit: ui_text_begin_frame starts the atlas over.
    bool         atlas_full;
    hb_buffer_t *buf;
    Shaped      *shaped;
    uint32_t     shaped_cap;
    ShapeEntry   shapes[SHAPE_CACHE_CAP];
};

static float srgb_to_lin(uint8_t c) {
    float s = (float)c / 255.0f;
    return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}

// The Fontconfig weight of system weight w (0 regular, 1 medium, 2 semibold, 3 bold).
static int fc_weight(uint32_t w) {
    return w == 0 ? FC_WEIGHT_REGULAR : (w == 1 ? FC_WEIGHT_MEDIUM : (w == 2 ? FC_WEIGHT_SEMIBOLD : FC_WEIGHT_BOLD));
}

static bool name_matches(FcPattern *m, const char *object, const char *want) {
    FcChar8 *got = NULL;
    for (int i = 0; FcPatternGetString(m, object, i, &got) == FcResultMatch; i++) {
        if (got && strcasecmp((const char *)got, want) == 0) return true;
    }
    return false;
}

// The file Fontconfig answers for 'name' (a family, or a PostScript name when 'object' is
// FC_POSTSCRIPT_NAME) at 'weight'. With 'exact', only a face whose own name is 'name' counts:
// Fontconfig always answers something, so a substitute would otherwise pass for the family asked.
static bool fc_find(const char *object, const char *name, int weight, bool exact, FaceFile *out) {
    FcPattern *pat = FcPatternCreate();
    if (!pat) return false;
    FcPatternAddString(pat, object, (const FcChar8 *)name);
    FcPatternAddInteger(pat, FC_WEIGHT, weight);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    bool ok = false;
    if (m) {
        FcChar8 *file = NULL;
        int index = 0;
        if (FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch && file &&
            (!exact || name_matches(m, object, name))) {
            if (FcPatternGetInteger(m, FC_INDEX, 0, &index) != FcResultMatch) index = 0;
            snprintf(out->path, sizeof(out->path), "%s", (const char *)file);
            out->index = index;
            out->set = true;
            ok = true;
        }
        FcPatternDestroy(m);
    }
    FcPatternDestroy(pat);
    return ok;
}

static void forget_glyphs(UiText *t) {
    memset(t->glyphs, 0, sizeof(t->glyphs));
    memset(t->atlas, 0, (size_t)UI_ATLAS_DIM * UI_ATLAS_DIM);
    t->shelf_x = 1; t->shelf_y = 1; t->shelf_h = 0;
    t->dirty_y0 = 0; t->dirty_y1 = UI_ATLAS_DIM;
    t->atlas_full = false;
}

static void forget_shapes(UiText *t) {
    for (uint32_t i = 0; i < SHAPE_CACHE_CAP; i++) {
        free(t->shapes[i].buf);
    }
    memset(t->shapes, 0, sizeof(t->shapes));
}

static void drop_font(SizedFont *f) {
    if (f->hb) hb_font_destroy(f->hb);
    if (f->ft) FT_Done_Face(f->ft);
    memset(f, 0, sizeof(*f));
}

UiText *ui_text_create(float scale) {
    UiText *t = calloc(1, sizeof(UiText));
    if (!t) return NULL;
    t->atlas = calloc((size_t)UI_ATLAS_DIM * UI_ATLAS_DIM, 1);
    t->buf = hb_buffer_create();
    t->part = hb_buffer_create();
    if (!t->atlas || !hb_buffer_allocation_successful(t->part) || !hb_buffer_allocation_successful(t->buf) || FT_Init_FreeType(&t->ft) != 0 || !FcInit()) {
        ui_text_destroy(t);
        return NULL;
    }
    t->scale = (isfinite(scale) && scale >= 0.25f) ? scale : 1.0f;
    for (uint32_t w = 0; w < 4; w++) fc_find(FC_FAMILY, "sans-serif", fc_weight(w), false, &t->faces[w]);
    fc_find(FC_FAMILY, "monospace", FC_WEIGHT_REGULAR, false, &t->faces[UI_FACE_MONO]);
    fc_find(FC_FAMILY, "sans-serif", FC_WEIGHT_LIGHT, false, &t->faces[UI_FACE_LIGHT]);
    fc_find(FC_FAMILY, "monospace", FC_WEIGHT_REGULAR, false, &t->faces[UI_FACE_TABULAR_MONO]);
    if (!fc_find(FC_FAMILY, "DejaVu Sans", FC_WEIGHT_REGULAR, true, &t->fallback) &&
        !fc_find(FC_FAMILY, "Noto Sans", FC_WEIGHT_REGULAR, true, &t->fallback)) {
        t->fallback = t->faces[0];
    }
    if (!t->faces[0].set) {
        fprintf(stderr, "ui text: Fontconfig found no sans-serif face\n");
        ui_text_destroy(t);
        return NULL;
    }
    forget_glyphs(t);
    return t;
}

void ui_text_destroy(UiText *t) {
    if (!t) return;
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        if (t->fonts[i].used) drop_font(&t->fonts[i]);
    }
    if (t->buf) hb_buffer_destroy(t->buf);
    if (t->part) hb_buffer_destroy(t->part);
    if (t->ft) FT_Done_FreeType(t->ft);
    free(t->shaped);
    free(t->atlas);
    forget_shapes(t);
    free(t);
}

void ui_text_set_scale(UiText *t, float scale) {
    if (!t || !isfinite(scale) || scale < 0.25f || scale == t->scale) return;
    // Faces are sized in pixels, and glyphs rasterized at the old scale would draw at the wrong size.
    t->scale = scale;
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        if (t->fonts[i].used) drop_font(&t->fonts[i]);
    }
    t->atlas_full = true;
    forget_shapes(t);
}

bool ui_text_begin_frame(UiText *t) {
    if (!t || !t->atlas_full) return false;
    forget_glyphs(t);
    return true;
}

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!t || face < UI_FACE_USER || face >= UI_FACE_SLOTS || !spec || spec_len == 0 || spec_len >= PATH_CAP) return false;
    if (memchr(spec, 0, (size_t)spec_len) != NULL) return false;
    char name[PATH_CAP];
    memcpy(name, spec, (size_t)spec_len);
    name[spec_len] = 0;
    FaceFile found = { .set = false };
    if (memchr(name, '/', (size_t)spec_len)) {
        // A spec with a slash is a font file; it counts only when FreeType opens a face in it.
        FT_Face probe = NULL;
        if (FT_New_Face(t->ft, name, 0, &probe) == 0) {
            FT_Done_Face(probe);
            snprintf(found.path, sizeof(found.path), "%s", name);
            found.set = true;
        }
    } else {
        int w = fc_weight(weight > 3 ? 3 : weight);
        if (!fc_find(FC_FAMILY, name, w, true, &found)) fc_find(FC_POSTSCRIPT_NAME, name, w, true, &found);
    }
    // Whatever the slot held before, no glyph or sized face made from it is used again.
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        if (t->fonts[i].used && (t->fonts[i].key >> 16) == face) drop_font(&t->fonts[i]);
    }
    t->atlas_full = true;
    forget_shapes(t);
    t->faces[face] = found;
    return found.set;
}

// The face of 'slot' at px_q4 quarter pixels, made on first use and kept in a small LRU.
static SizedFont *get_font_px(UiText *t, uint32_t slot, uint32_t px_q4) {
    const FaceFile *ff = slot < UI_FACE_SLOTS ? &t->faces[slot]
        : (slot == FALLBACK_SLOT ? &t->fallback : &t->extra[slot - FALLBACK_SLOT - 1u]);
    uint32_t key = (slot << 16) | px_q4;
    uint32_t free_ix = FONT_CACHE, cold = FONT_CACHE;
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        SizedFont *f = &t->fonts[i];
        if (f->used && f->key == key) {
            f->last_use = ++t->clock;
            return f;
        }
        if (!f->used) {
            if (free_ix == FONT_CACHE) free_ix = i;
        } else if (cold == FONT_CACHE || f->last_use < t->fonts[cold].last_use) {
            cold = i;
        }
    }
    // Evicting a sized face leaves the atlas alone: a raster stays keyed by slot, size and glyph,
    // and the face made again for that key is the same face.
    SizedFont *f = &t->fonts[free_ix < FONT_CACHE ? free_ix : cold];
    if (f->used) drop_font(f);
    FT_Face face = NULL;
    if (FT_New_Face(t->ft, ff->path, ff->index, &face) != 0) return NULL;
    if (FT_Set_Char_Size(face, 0, (FT_F26Dot6)(px_q4 * 16u), 72, 72) != 0) {
        FT_Done_Face(face);
        return NULL;
    }
    hb_font_t *hb = hb_ft_font_create_referenced(face);
    if (!hb) {
        FT_Done_Face(face);
        return NULL;
    }
    f->key = key;
    f->ft = face;
    f->hb = hb;
    f->ascent_px = (float)face->size->metrics.ascender / 64.0f;
    f->descent_px = -(float)face->size->metrics.descender / 64.0f;
    f->line_px = fmaxf((float)face->size->metrics.height / 64.0f, f->ascent_px + f->descent_px);
    float cap_px = 0.0f;
    const TT_OS2 *os2 = (const TT_OS2 *)FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2 && os2->version >= 2u && os2->version != 0xFFFFu && os2->sCapHeight > 0 && face->units_per_EM > 0u) {
        cap_px = (float)FT_MulFix(os2->sCapHeight, face->size->metrics.y_scale) / 64.0f;
    }
    if (!(cap_px > 0.0f)) {
        FT_UInt h_gid = FT_Get_Char_Index(face, 'H');
        if (h_gid != 0u && FT_Load_Glyph(face, h_gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) == 0) {
            if (face->glyph->metrics.horiBearingY > 0) {
                cap_px = (float)face->glyph->metrics.horiBearingY / 64.0f;
            } else if (face->glyph->metrics.height > 0) {
                cap_px = (float)face->glyph->metrics.height / 64.0f;
            }
        }
    }
    f->cap_px = cap_px > 0.0f ? cap_px : 0.0f;
    f->last_use = ++t->clock;
    f->used = true;
    return f;
}

// Slot 'slot' at 'size_milli', where a slot nobody filled is the regular sans.
static SizedFont *get_font(UiText *t, uint32_t slot, uint16_t size_milli) {
    // A zero size is the invalid/non-positive sentinel: draw nothing, never clamp up to 6 pt.
    if (!t || size_milli == 0u) return NULL;
    if (slot != FALLBACK_SLOT && (slot >= UI_FACE_SLOTS || !t->faces[slot].set)) slot = 0;
    float pt = (float)size_milli / 64.0f;
    if (pt < 6.0f) pt = 6.0f;
    float q4 = roundf(pt * t->scale * 4.0f);
    uint32_t px_q4 = q4 < 24.0f ? 24u : (q4 > 65535.0f ? 65535u : (uint32_t)q4);
    return get_font_px(t, slot, px_q4);
}

// A face at the size of 'f' that has the character 'cp': one found before, or the one Fontconfig
// ranks first among those that cover it. NULL when no installed face does.
static SizedFont *face_for(UiText *t, const SizedFont *f, uint32_t cp) {
    uint32_t px_q4 = f->key & 0xFFFFu;
    if (cp == 0 || t->lack[cp % LACK_CAP] == cp) return NULL;
    for (uint32_t i = 0; i < t->extra_count; i++) {
        SizedFont *x = get_font_px(t, FALLBACK_SLOT + 1u + i, px_q4);
        if (x && FT_Get_Char_Index(x->ft, cp) != 0) return x;
    }
    SizedFont *found = NULL;
    FcPattern *pat = t->extra_count < EXTRA_FACES ? FcPatternCreate() : NULL;
    FcCharSet *want = pat ? FcCharSetCreate() : NULL;
    if (want) {
        FcCharSetAddChar(want, cp);
        FcPatternAddCharSet(pat, FC_CHARSET, want);
        FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
        FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)"sans-serif");
        FcPatternAddInteger(pat, FC_WEIGHT, FC_WEIGHT_REGULAR);
        FcConfigSubstitute(NULL, pat, FcMatchPattern);
        FcDefaultSubstitute(pat);
        FcResult res = FcResultNoMatch;
        FcPattern *m = FcFontMatch(NULL, pat, &res);
        FcChar8 *file = NULL;
        FcCharSet *has = NULL;
        if (m && FcPatternGetCharSet(m, FC_CHARSET, 0, &has) == FcResultMatch && FcCharSetHasChar(has, cp) &&
            FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch && file) {
            FaceFile *x = &t->extra[t->extra_count];
            int index = 0;
            if (FcPatternGetInteger(m, FC_INDEX, 0, &index) != FcResultMatch) index = 0;
            snprintf(x->path, sizeof(x->path), "%s", (const char *)file);
            x->index = index;
            x->set = true;
            found = get_font_px(t, FALLBACK_SLOT + 1u + t->extra_count, px_q4);
            if (found && FT_Get_Char_Index(found->ft, cp) == 0) { drop_font(found); found = NULL; }
            if (found) t->extra_count++;
        }
        if (m) FcPatternDestroy(m);
        FcCharSetDestroy(want);
    }
    if (pat) FcPatternDestroy(pat);
    if (!found) t->lack[cp % LACK_CAP] = cp;
    return found;
}

static const GlyphEntry *raster(UiText *t, SizedFont *f, uint32_t gid, uint32_t subbin) {
    // slot and size 25 bits | glyph 24 | subpixel bin 2.
    uint64_t key = ((uint64_t)f->key << 26) | ((uint64_t)(gid & 0xFFFFFFu) << 2) | (uint64_t)(subbin & 3u);
    uint32_t home = (uint32_t)((key * 0x9E3779B97F4A7C15uLL) >> (64u - GLYPH_BITS));
    uint32_t ix = GLYPH_CAP;
    for (uint32_t probe = 0; probe < 64u; probe++) {
        uint32_t i = (home + probe) & (GLYPH_CAP - 1u);
        if (!t->glyphs[i].used) { ix = i; break; }
        if (t->glyphs[i].key == key) return &t->glyphs[i];
    }
    // 64 occupied probes is a saturated map, not a missing glyph: start over.
    if (ix == GLYPH_CAP) { t->atlas_full = true; return NULL; }
    GlyphEntry *e = &t->glyphs[ix];

    FT_Vector delta = { (FT_Pos)(subbin * 16u), 0 };
    FT_Set_Transform(f->ft, NULL, &delta);
    FT_Error err = FT_Load_Glyph(f->ft, gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT);
    if (!err) err = FT_Render_Glyph(f->ft->glyph, FT_RENDER_MODE_NORMAL);
    FT_Set_Transform(f->ft, NULL, NULL);
    const FT_Bitmap *bm = &f->ft->glyph->bitmap;
    uint32_t gw = err ? 0u : bm->width;
    uint32_t gh = err ? 0u : bm->rows;
    size_t stride = bm->pitch >= 0 ? (size_t)bm->pitch : (size_t)(-(ptrdiff_t)bm->pitch);
    FT_Int bl = err ? 0 : f->ft->glyph->bitmap_left;
    FT_Int bt = err ? 0 : f->ft->glyph->bitmap_top;
    if (gw == 0 || gh == 0 || gw > GLYPH_MAX_PX || gh > GLYPH_MAX_PX ||
        bl < INT16_MIN || bl > INT16_MAX || bt < INT16_MIN || bt > INT16_MAX ||
        !bm->buffer || stride < gw || bm->pixel_mode != FT_PIXEL_MODE_GRAY) {
        // Nothing to draw (a space, a colour bitmap, or larger than the atlas): remember that, so it is not loaded again.
        *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }
    uint32_t ax = t->shelf_x, ay = t->shelf_y, sh = t->shelf_h;
    if (ax + gw + 1u >= UI_ATLAS_DIM) {
        ax = 1u;
        ay += sh + 1u;
        sh = 0u;
    }
    if (ay + gh + 1u >= UI_ATLAS_DIM) {
        // Never wipe here: glyphs this frame already placed name these texels.
        t->atlas_full = true;
        return NULL;
    }
    for (uint32_t r = 0; r < gh; r++) {
        // A negative pitch is FreeType's bottom-up flow: the buffer holds the last row first, so
        // top row r sits (gh - 1 - r) rows of |pitch| bytes past the buffer, never before it.
        size_t row = (size_t)(bm->pitch >= 0 ? r : gh - 1u - r) * stride;
        memcpy(t->atlas + (size_t)(ay + r) * UI_ATLAS_DIM + ax, bm->buffer + row, gw);
    }
    t->shelf_x = ax + gw + 1u;
    t->shelf_y = ay;
    t->shelf_h = gh > sh ? gh : sh;
    if (ay < t->dirty_y0) t->dirty_y0 = ay;
    if (ay + gh > t->dirty_y1) t->dirty_y1 = ay + gh;
    *e = (GlyphEntry){
        .key = key,
        .x = (uint16_t)ax, .y = (uint16_t)ay, .w = (uint16_t)gw, .h = (uint16_t)gh,
        .bx = (int16_t)bl, .by = (int16_t)bt,
        .used = true,
    };
    return e;
}

static uint64_t hash_shape_key(uint32_t font_key, uint32_t fb_key, const uint8_t *s, uint32_t len) {
    uint64_t h = 0xcbf29ce484222325uLL;
    uint64_t hdr = ((uint64_t)font_key << 32) | (uint64_t)fb_key;
    for (uint32_t b = 0; b < 8u; b++) {
        h = (h ^ ((hdr >> (b * 8u)) & 0xFFuLL)) * 0x00000100000001b3uLL;
    }
    for (uint32_t b = 0; b < 4u; b++) {
        h = (h ^ (((uint64_t)len >> (b * 8u)) & 0xFFuLL)) * 0x00000100000001b3uLL;
    }
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ (uint64_t)s[i]) * 0x00000100000001b3uLL;
    }
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9uLL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebuLL;
    return h ^ (h >> 31);
}

// Grows the reusable shaped-glyph scratch buffer to hold at least 'need' glyphs.
// On allocation failure or overflow, keeps the existing buffer and returns its capacity.
static uint32_t ensure_shaped(UiText *t, uint32_t need) {
    if (need <= t->shaped_cap) return need;
    if ((size_t)need > SIZE_MAX / sizeof(Shaped)) return t->shaped_cap;
    uint32_t next = t->shaped_cap ? t->shaped_cap : SHAPE_INIT_CAP;
    while (next < need) {
        if (next > UINT32_MAX / 2u) { next = need; break; }
        next *= 2u;
    }
    if ((size_t)next > SIZE_MAX / sizeof(Shaped)) next = need;
    Shaped *grown = realloc(t->shaped, (size_t)next * sizeof(Shaped));
    if (!grown) return t->shaped_cap;
    t->shaped = grown;
    t->shaped_cap = next;
    return need;
}

// opah: shape fallback spans and mixed-direction names in visual order.
// The face that has the character at byte 'at' of a run whose own face 'f' lacks it, or NULL.
static SizedFont *stand_in(UiText *t, SizedFont *f, SizedFont *fb, const uint8_t *s, uint32_t len, uint32_t at) {
    uint32_t cp = ui_utf8_scalar_at(s, len, at);
    return fb && FT_Get_Char_Index(fb->ft, cp) != 0 ? fb : face_for(t, f, cp);
}

// Bytes [from_byte, to_byte) of 's', all of one direction, shaped onto the end of the 'n' glyphs in
// t->shaped. A stretch 'f' lacks is shaped again, whole, in the fallback face or else in any
// installed face that has it, so that marks and joined letters stay right.
static uint32_t shape_span(UiText *t, SizedFont *f, SizedFont *fb, const uint8_t *s, uint32_t len, uint32_t from_byte, uint32_t to_byte, hb_direction_t way, uint32_t n, float *width_px) {
    hb_buffer_clear_contents(t->buf);
    hb_buffer_set_cluster_level(t->buf, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_CHARACTERS);
    int hb_len = (int)len;
    hb_buffer_add_utf8(t->buf, (const char *)s, hb_len, from_byte, (int)(to_byte - from_byte));
    hb_buffer_guess_segment_properties(t->buf);
    if (way == HB_DIRECTION_INVALID) way = hb_buffer_get_direction(t->buf);
    else hb_buffer_set_direction(t->buf, way);
    hb_shape(f->hb, t->buf, NULL, 0);
    unsigned int count = 0;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(t->buf, &count);
    const hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(t->buf, &count);
    if (count <= UINT32_MAX - n) (void)ensure_shaped(t, n + count);
    float w = *width_px;
    for (uint32_t i = 0; i < count && n < t->shaped_cap;) {
        uint32_t cluster = info[i].cluster;
        uint8_t ch = cluster < len ? s[cluster] : 0u;
        if (ch == '\t' || ch == '\r' || ch == '\n') {
            // Render tabs as a single blank space and suppress CR/LF so they never draw .notdef.
            float adv = 0.0f;
            if (ch == '\t') {
                hb_font_t *shb = f->hb;
                hb_codepoint_t sg = 0;
                if (!hb_font_get_nominal_glyph(shb, ' ', &sg) && fb) {
                    shb = fb->hb;
                    if (!hb_font_get_nominal_glyph(shb, ' ', &sg)) sg = 0;
                }
                if (sg != 0) adv = (float)hb_font_get_glyph_h_advance(shb, sg) / 64.0f;
            }
            t->shaped[n++] = (Shaped){ .cluster = cluster, .adv = adv, .blank = true };
            w += adv;
            i++;
            continue;
        }
        SizedFont *from = info[i].codepoint == 0 ? stand_in(t, f, fb, s, len, info[i].cluster) : NULL;
        if (!from) {
            Shaped g = {
                .gid = info[i].codepoint, .cluster = info[i].cluster,
                .adv = (float)pos[i].x_advance / 64.0f,
                .dx = (float)pos[i].x_offset / 64.0f, .dy = (float)pos[i].y_offset / 64.0f,
                .slot = 0,
            };
            t->shaped[n++] = g;
            w += g.adv;
            i++;
            continue;
        }
        uint32_t j = i + 1;
        while (j < count && info[j].codepoint == 0 &&
               (info[j].cluster == info[j - 1].cluster || stand_in(t, f, fb, s, len, info[j].cluster) == from)) j++;
        // Clusters rise along the glyphs of a left-to-right run and fall along a right-to-left one.
        bool falls = HB_DIRECTION_IS_BACKWARD(way);
        uint32_t lo = falls ? info[j - 1].cluster : info[i].cluster;
        uint32_t hi = falls ? (i > 0 ? info[i - 1].cluster : to_byte) : (j < count ? info[j].cluster : to_byte);
        hb_buffer_clear_contents(t->part);
        if (hi > lo) hb_buffer_add_utf8(t->part, (const char *)s, hb_len, lo, (int)(hi - lo));
        hb_buffer_guess_segment_properties(t->part);
        hb_buffer_set_direction(t->part, way);
        hb_shape(from->hb, t->part, NULL, 0);
        unsigned int part_count = 0;
        const hb_glyph_info_t *pi = hb_buffer_get_glyph_infos(t->part, &part_count);
        const hb_glyph_position_t *pp = hb_buffer_get_glyph_positions(t->part, &part_count);
        if (part_count <= UINT32_MAX - n) (void)ensure_shaped(t, n + part_count);
        for (uint32_t k = 0; k < part_count && n < t->shaped_cap; k++) {
            Shaped g = {
                .gid = pi[k].codepoint, .cluster = pi[k].cluster,
                .adv = (float)pp[k].x_advance / 64.0f,
                .dx = (float)pp[k].x_offset / 64.0f, .dy = (float)pp[k].y_offset / 64.0f,
                .slot = (uint16_t)(from->key >> 16),
            };
            t->shaped[n++] = g;
            w += g.adv;
        }
        i = j;
        if (count - i <= UINT32_MAX - n) (void)ensure_shaped(t, n + (count - i));
    }
    *width_px = w;
    return n;
}

typedef enum { WAY_LEFT, WAY_RIGHT, WAY_NUMBER, WAY_NONE } Way;

// How a character runs: to the right (WAY_LEFT, Latin and most others), to the left (Hebrew, Arabic
// and their kin), as a number, or like what is around it.
static Way way_of(uint32_t cp) {
    if ((cp >= '0' && cp <= '9') || (cp >= 0x0660u && cp <= 0x0669u) || (cp >= 0x06F0u && cp <= 0x06F9u)) return WAY_NUMBER;
    if ((cp >= 0x0590u && cp <= 0x08FFu) || cp == 0x200Fu || (cp >= 0xFB1Du && cp <= 0xFDFFu) ||
        (cp >= 0xFE70u && cp <= 0xFEFEu) || (cp >= 0x10800u && cp <= 0x10FFFu) || (cp >= 0x1E800u && cp <= 0x1EFFFu)) return WAY_RIGHT;
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || cp == 0x200Eu) return WAY_LEFT;
    if (cp < 0xC0u || cp == 0xD7u || cp == 0xF7u || (cp >= 0x2000u && cp <= 0x2BFFu) || (cp >= 0x3000u && cp <= 0x3020u)) return WAY_NONE;
    return WAY_LEFT;
}

static uint32_t scalar_bytes(uint8_t lead) {
    return lead < 0xC0u ? 1u : lead < 0xE0u ? 2u : lead < 0xF0u ? 3u : 4u;
}

// Whether any character of the line runs to the left. Every such character starts at 0xD6 or above.
static bool has_right_to_left(const uint8_t *s, uint32_t len) {
    for (uint32_t i = 0; i < len; i += scalar_bytes(s[i])) {
        if (s[i] >= 0xD6u && way_of(ui_utf8_scalar_at(s, len, i)) == WAY_RIGHT) return true;
    }
    return false;
}

// Fills t->level for a line with both directions in it: 0 to the right, 1 to the left, 2 to the right
// inside that. The Unicode bidirectional rules without the explicit embeddings, which names and
// labels do not have.
static void set_levels(UiText *t, const uint8_t *s, uint32_t len) {
    Way base = WAY_NONE;
    for (uint32_t i = 0; i < len && base == WAY_NONE; i += scalar_bytes(s[i])) {
        Way w = way_of(ui_utf8_scalar_at(s, len, i));
        if (w == WAY_LEFT || w == WAY_RIGHT) base = w;
    }
    // First the way of each character; a number after Latin letters is part of them.
    Way strong = base, last = WAY_NONE;
    for (uint32_t i = 0; i < len;) {
        uint32_t step = scalar_bytes(s[i]);
        Way w = way_of(ui_utf8_scalar_at(s, len, i));
        if (w == WAY_LEFT || w == WAY_RIGHT) strong = w;
        if (w == WAY_NUMBER && strong == WAY_LEFT) w = WAY_LEFT;
        // One separator between two digits, and a percent sign after one, belong to the number.
        if (w == WAY_NONE && last == WAY_NUMBER) {
            bool digit_next = i + 1u < len && way_of(ui_utf8_scalar_at(s, len, i + 1u)) == WAY_NUMBER;
            if (s[i] == '%' || (digit_next && (s[i] == '.' || s[i] == ',' || s[i] == ':' || s[i] == '/'))) w = WAY_NUMBER;
        }
        last = w;
        for (uint32_t k = 0; k < step && i < len; k++) t->level[i++] = (uint8_t)w;
    }
    // Then what has none takes that of both its sides when they agree, else that of the line.
    Way before = base;
    for (uint32_t i = 0; i < len;) {
        if (t->level[i] != WAY_NONE) {
            before = t->level[i] == WAY_LEFT ? WAY_LEFT : WAY_RIGHT;
            i++;
            continue;
        }
        uint32_t j = i;
        while (j < len && t->level[j] == WAY_NONE) j++;
        Way after = j == len ? base : t->level[j] == WAY_LEFT ? WAY_LEFT : WAY_RIGHT;
        while (i < j) t->level[i++] = (uint8_t)(before == after ? before : base);
    }
    for (uint32_t i = 0; i < len; i++) {
        t->level[i] = t->level[i] == WAY_RIGHT ? 1u : t->level[i] == WAY_LEFT && base == WAY_LEFT ? 0u : 2u;
    }
}

// Shapes 'len' bytes into t->shaped, in the order they are drawn from left to right. Answers the
// glyph count and, through width_px, their whole advance.
static uint32_t shape_line(UiText *t, SizedFont *f, SizedFont *fb, const uint8_t *s, uint32_t len, float *width_px) {
    *width_px = 0.0f;
    // HarfBuzz's UTF-8 entry points take int lengths; a run longer than int can hold is cut there.
    if (len > 0x7FFFFFFFu) len = 0x7FFFFFFFu;
    if (len > SHAPE_INIT_CAP || !has_right_to_left(s, len)) return shape_span(t, f, fb, s, len, 0, len, HB_DIRECTION_INVALID, 0, width_px);
    set_levels(t, s, len);
    bool line_right = false;
    for (uint32_t i = 0; i < len; i++) line_right = line_right || t->level[i] == 0u;
    line_right = !line_right; // no byte at level 0: the line itself runs to the left
    uint32_t n = 0;
    // A line that runs to the left is drawn from its last stretch to its first. One that runs to the
    // right is drawn forwards, except that each group above level 0 is drawn from its last stretch.
    uint32_t lo = 0;
    while (lo < len) {
        uint32_t hi = lo;
        if (line_right) hi = len;
        else if (t->level[lo] == 0u) while (hi < len && t->level[hi] == 0u) hi++;
        else while (hi < len && t->level[hi] != 0u) hi++;
        uint32_t end = hi;
        while (end > lo) {
            uint32_t start = end - 1u;
            while (start > lo && t->level[start - 1u] == t->level[end - 1u]) start--;
            n = shape_span(t, f, fb, s, len, start, end, t->level[start] == 1u ? HB_DIRECTION_RTL : HB_DIRECTION_LTR, n, width_px);
            end = start;
        }
        lo = hi;
    }
    return n;
}

// Shapes 'len' bytes; a glyph 'f' lacks comes from the fallback face. Answers the glyph count
// and, through width_px, their whole advance, and returns the glyphs in *out_glyphs.
static uint32_t shape(UiText *t, SizedFont *f, SizedFont *fb, const uint8_t *s, uint32_t len, float *width_px, const Shaped **out_glyphs) {
    if (!s || len == 0u) {
        *width_px = 0.0f;
        *out_glyphs = t->shaped;
        return 0u;
    }
    uint32_t fb_key = fb ? fb->key : 0u;
    bool cacheable = len <= SHAPE_CACHE_MAX_BYTES;
    uint64_t key_hash = 0uLL;
    ShapeEntry *victim = NULL;
    if (cacheable) {
        key_hash = hash_shape_key(f->key, fb_key, s, len);
        ShapeEntry *set = &t->shapes[(key_hash & (SHAPE_CACHE_SETS - 1u)) * SHAPE_CACHE_WAYS];
        for (uint32_t way = 0; way < SHAPE_CACHE_WAYS; way++) {
            if (set[way].used && set[way].hash == key_hash && set[way].font_key == f->key &&
                set[way].fb_key == fb_key && set[way].byte_len == len &&
                memcmp(shape_entry_bytes(&set[way]), s, (size_t)len) == 0) {
                set[way].last_use = ++t->clock;
                *width_px = set[way].width_px;
                *out_glyphs = set[way].glyph_count > 0u ? shape_entry_glyphs(&set[way]) : t->shaped;
                return set[way].glyph_count;
            }
            if (!set[way].used) {
                if (!victim || victim->used) victim = &set[way];
            } else if (!victim || (victim->used && set[way].last_use < victim->last_use)) {
                victim = &set[way];
            }
        }
    }
    float w = 0.0f;
    uint32_t n = shape_line(t, f, fb, s, len, &w);
    *width_px = w;
    if (cacheable && victim && n <= SHAPE_CACHE_MAX_GLYPHS && n > 0) {
        size_t glyph_bytes = (size_t)n * sizeof(Shaped);
        size_t total = glyph_bytes + (size_t)len;
        void *raw = malloc(total);
        if (raw) {
            if (n > 0u) memcpy(raw, t->shaped, glyph_bytes);
            memcpy((uint8_t *)raw + glyph_bytes, s, (size_t)len);
            free(victim->buf);
            *victim = (ShapeEntry){
                .hash = key_hash, .last_use = ++t->clock,
                .font_key = f->key, .fb_key = fb_key,
                .byte_len = len, .glyph_count = n, .width_px = w,
                .buf = raw, .used = true,
            };
            *out_glyphs = n > 0u ? shape_entry_glyphs(victim) : t->shaped;
            return n;
        }
    }
    *out_glyphs = t->shaped;
    return n;
}

typedef struct {
    blood_f16x4 color;
    uint32_t    clip_ix;
    GlyphInst  *out;
    uint32_t    n;
    uint32_t    cap;
    // The run's TextRun.shift in pixels and its TextRun.loose: zero for a run at rest.
    float       shift_x, shift_y, loose, zoom, zoom_y;
} Emit;

static void emit_glyph(UiText *t, Emit *em, SizedFont *f, uint32_t gid, float gx, float base_px, float dy) {
    if (em->n >= em->cap || !isfinite(gx) || !isfinite(base_px) || !isfinite(dy)) return;
    bool single_bin = (f->key & 0xFFFFu) > GLYPH_SINGLE_BIN_PX * 4u;
    float fl = single_bin ? roundf(gx) : floorf(gx);
    uint32_t subbin = single_bin ? 0u : ((uint32_t)floorf((gx - fl) * 4.0f) & 3u);
    const GlyphEntry *e = raster(t, f, gid, subbin);
    if (!e || e->w == 0 || e->h == 0) return;
    float inv = 1.0f / (float)UI_ATLAS_DIM;
    GlyphInst *g = &em->out[em->n++];
    // At rest a glyph is the raster of its quarter-pixel bin on a whole pixel, and its baseline is
    // on a whole pixel. A run in motion is that same raster moved by its shift, between pixels
    // (glyph_fs), plus the share of the rest's rounding it has let go of.
    float snap_y = roundf(base_px - dy);
    g->pos = (blood_f32x2){ fl + (float)e->bx, snap_y - (float)e->by };
    if (em->shift_x != 0.0f || em->shift_y != 0.0f || em->loose != 0.0f) {
        g->pos = (blood_f32x2){
            g->pos[0] + em->shift_x + em->loose * (gx - fl - 0.25f * (float)subbin),
            g->pos[1] + em->shift_y + em->loose * (base_px - dy - snap_y),
        };
    }
    if (em->zoom != 1.0f || em->zoom_y != 1.0f) {
        g->pos = (blood_f32x2){ g->pos[0] * em->zoom, g->pos[1] * em->zoom_y };
    }
    g->color = em->color;
    g->size = (blood_f16x2){ (_Float16)(e->w * em->zoom), (_Float16)(e->h * em->zoom_y) };
    g->uv_pos = (blood_f16x2){ (_Float16)((float)e->x * inv), (_Float16)((float)e->y * inv) };
    g->uv_size = (blood_f16x2){ (_Float16)((float)e->w * inv), (_Float16)((float)e->h * inv) };
    g->clip_ix = em->clip_ix;
}

// Shaped glyphs [i0, i1) from pen x_px on the baseline base_px.
static void emit_range(UiText *t, Emit *em, SizedFont *f, SizedFont *fb, const Shaped *shaped, uint32_t i0, uint32_t i1, float x_px, float base_px) {
    float pen = x_px;
    for (uint32_t i = i0; i < i1; i++) {
        const Shaped *g = &shaped[i];
        SizedFont *src = !g->slot ? f : g->slot == FALLBACK_SLOT ? fb : get_font_px(t, g->slot, f->key & 0xffffu);
        if (!g->blank && src) emit_glyph(t, em, src, g->gid, pen + g->dx, base_px, g->dy);
        pen += g->adv;
    }
}

// Matches ui_text_font_metrics and FontMetrics.{line_h,base} (pkg/ui/text/metrics.blood).
static void norm_line_metrics(const SizedFont *f, float *nat_px, float *nat_base) {
    float desc = f->descent_px > 0.0f ? f->descent_px : 0.0f;
    float sum = f->ascent_px + desc;
    float line = f->line_px > sum ? f->line_px : sum;
    *nat_px = line;
    *nat_base = (line + f->ascent_px - desc) * 0.5f;
}

static void emit_line(UiText *t, Emit *em, SizedFont *f, SizedFont *fb, const uint8_t *s, uint32_t len, const TextRun *tr) {
    float sc = t->scale;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float tw = 0.0f;
    const Shaped *shaped = NULL;
    uint32_t n = shape(t, f, fb, s, len, &tw, &shaped);
    uint32_t keep = n;
    uint32_t ell = 0;
    if (tw > (tr->rect[2] + 1.0f) * sc && tr->rect[2] > 20.0f) {
        // Too wide: as many glyphs as fit beside an ellipsis, then the ellipsis.
        float ell_adv = 0.0f;
        ell = FT_Get_Char_Index(f->ft, 0x2026u);
        if (ell && FT_Load_Glyph(f->ft, ell, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) == 0) ell_adv = (float)f->ft->glyph->advance.x / 64.0f;
        float w = 0.0f;
        keep = 0;
        while (keep < n && w + shaped[keep].adv <= box_w - ell_adv) w += shaped[keep++].adv;
        tw = w + ell_adv;
    }
    float ox = box_x;
    uint8_t al = tr->align & 0x03u;
    if (al == 1 && tw < box_w) ox += (box_w - tw) * 0.5f;
    else if (al == 2 && tw < box_w) ox += box_w - tw;
    bool untrimmed = false;
    float pitch_pt = ui_run_line_pitch(tr, &untrimmed);
    float nat_px = 0.0f, nat_base = 0.0f;
    if (untrimmed) norm_line_metrics(f, &nat_px, &nat_base);
    float base;
    if ((tr->align & UI_RUN_TRIM_CAP) != 0u && f->cap_px > 0.0f) {
        base = tr->rect[1] * sc + (tr->rect[3] * sc + f->cap_px) * 0.5f;
    } else if (untrimmed && nat_px > 0.0f && isfinite(nat_px)) {
        float pitch_px = pitch_pt * sc;
        float line_y = tr->rect[1] * sc + (tr->rect[3] * sc - pitch_px) * 0.5f
            + ui_line_inset(pitch_px, nat_px, nat_base);
        base = line_y + nat_base;
    } else {
        base = tr->rect[1] * sc + (tr->rect[3] * sc + f->ascent_px - f->descent_px) * 0.5f;
    }
    emit_range(t, em, f, fb, shaped, 0, keep, ox, base);
    if (keep < n && ell) {
        float pen = ox;
        for (uint32_t i = 0; i < keep; i++) pen += shaped[i].adv;
        emit_glyph(t, em, f, ell, pen, base, 0.0f);
    }
}

// A run taller than 2.2 lines: each paragraph wrapped greedily at its spaces.
// Returns the number of lines visited; when em is NULL, counts lines without rasterizing.
static uint32_t emit_wrapped(UiText *t, Emit *em, SizedFont *f, SizedFont *fb, const uint8_t *s, uint32_t len, const TextRun *tr) {
    float sc = t->scale;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float top = tr->rect[1] * sc;
    float bottom = (tr->rect[1] + tr->rect[3]) * sc;
    double rel_bottom = (double)tr->rect[3] * (double)sc + 0.5;
    bool untrimmed = false;
    float pitch_pt = ui_run_line_pitch(tr, &untrimmed);
    bool explicit_pitch = pitch_pt > 0.0f;
    float pitch = explicit_pitch ? pitch_pt * sc : f->line_px;
    float nat_px = 0.0f, nat_base = 0.0f;
    norm_line_metrics(f, &nat_px, &nat_base);
    float inset = untrimmed ? ui_line_inset(pitch, nat_px, nat_base) : 0.0f;
    float base0 = explicit_pitch
        ? (top + inset + nat_base)
        : (tr->rect[1] * sc + pitch - f->descent_px);
    float base = base0;
    uint32_t line_idx = 0u;
    uint32_t p0 = 0;
    while (p0 <= len) {
        if (line_idx == UINT32_MAX || (em && em->n >= em->cap)) return line_idx;
        uint32_t p1 = p0;
        while (p1 < len && s[p1] != '\n' && s[p1] != '\r') p1++;
        float pw = 0.0f;
        const Shaped *shaped = NULL;
        // opah: wrap logical words before reordering each mixed-direction line.
        bool rtl = p1 > p0 && p1 - p0 <= SHAPE_INIT_CAP && has_right_to_left(s + p0, p1 - p0);
        uint32_t from = p0;
        uint32_t n = !rtl && p1 > p0 ? shape(t, f, fb, s + p0, p1 - p0, &pw, &shaped) : 0u;
        uint32_t start = 0;
        do {
            if (line_idx == UINT32_MAX || (em && em->n >= em->cap)) return line_idx;
            if (explicit_pitch) {
                double rel_end = untrimmed
                    ? ((double)line_idx + 1.0) * (double)pitch
                    : (double)line_idx * (double)pitch + (double)nat_px;
                if (!(rel_end <= rel_bottom)) return line_idx;
                base = base0 + (float)line_idx * pitch;
            } else if (base + f->descent_px > bottom + 0.5f) {
                return line_idx;
            }
            if (rtl) {
                uint32_t end = from;
                while (end < p1) {
                    uint32_t word = end + (end > from ? 1u : 0u);
                    while (word < p1 && s[word] != ' ') word++;
                    if (word == from) word++;
                    (void)shape(t, f, fb, s + from, word - from, &pw, &shaped);
                    if (pw > box_w && end > from) break;
                    end = word;
                }
                n = shape(t, f, fb, s + from, end - from, &pw, &shaped);
                if (em) emit_range(t, em, f, fb, shaped, 0, n, box_x, base);
                if (!explicit_pitch) base += pitch;
                line_idx++;
                from = end < p1 ? end + 1u : end;
                continue;
            }
            float w = 0.0f;
            uint32_t i = start, brk = UINT32_MAX;
            while (i < n) {
                float a = shaped[i].adv;
                bool space = s[p0 + shaped[i].cluster] == ' ';
                if (w + a > box_w && i > start) {
                    // HostText.wrap consumes the first space if none in this run fit.
                    if (space && brk != i - 1u) brk = i;
                    break;
                }
                if (space) brk = i;
                w += a;
                i++;
            }
            uint32_t end = i, next = i;
            if (i < n && brk != UINT32_MAX && brk > start) { end = brk; next = brk + 1; }
            if (em) emit_range(t, em, f, fb, shaped, start, end, box_x, base);
            if (!explicit_pitch) base += pitch;
            line_idx++;
            start = next;
        } while (rtl ? from < p1 : start < n);
        if (p1 >= len) break;
        p0 = p1 + ((s[p1] == '\r' && p1 + 1u < len && s[p1 + 1u] == '\n') ? 2u : 1u);
    }
    return line_idx;
}

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return ui_text_shape_band(t, runs, run_count, text_bytes, text_len, overlay,
        out, start, cap, clips, clip_count, clip_cap, frame_clips, -1);
}

static inline bool clip_rect_valid(ClipRect c) {
    return c.rect[2] > 0.0f && c.rect[3] > 0.0f && c.rect[2] < 1e9f && c.rect[3] < 1e9f;
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips,
    int32_t want_band
) {
    if (!t || !runs || !text_bytes || !out || want_band > (int32_t)UI_MAX_DRAW_BAND) return 0;
    Emit em = { .out = out, .n = start, .cap = cap };
    for (uint32_t i = 0; i < run_count; i++) {
        const TextRun *tr = &runs[i];
        if (((tr->align & UI_RUN_OVERLAY) != 0) != overlay) continue;
        if (want_band >= 0 && ui_run_band(tr) != (uint32_t)want_band) continue;
        // size_milli == 0 encodes a non-positive/NaN/Inf point size: draw zero pixels.
        if (tr->size_milli == 0u) continue;
        if (tr->byte_len == 0 || (uint64_t)tr->byte_off + (uint64_t)tr->byte_len > text_len) continue;
        if (!isfinite(tr->rect[0]) || !isfinite(tr->rect[1]) || !isfinite(tr->rect[2]) || !isfinite(tr->rect[3])) continue;
        if (!(tr->rect[2] > 1.0f) || !(tr->rect[3] > 1.0f) || tr->rgba[3] == 0) continue;

        // A run in motion is drawn TextRun.shift points from its rect.
        float shift_x = isfinite(tr->shift[0]) ? tr->shift[0] : 0.0f;
        float shift_y = isfinite(tr->shift[1]) ? tr->shift[1] : 0.0f;
        em.shift_x = shift_x * t->scale;
        em.shift_y = shift_y * t->scale;
        em.loose = isfinite(tr->loose) ? fminf(fmaxf(tr->loose, 0.0f), 1.0f) : 0.0f;

        bool clip_indexed = (tr->align & UI_RUN_CLIP_INDEX) != 0u;
        bool banded = (tr->align & (UI_RUN_BANDED | UI_RUN_CLIP_INDEX)) == (UI_RUN_BANDED | UI_RUN_CLIP_INDEX);
        ClipRect ref_clip = { { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } };
        bool has_ref = false;
        bool has_clip = false;
        float parent_y = 0.0f, parent_h = 0.0f;
        bool trim_cap = (tr->align & UI_RUN_TRIM_CAP) != 0u;
        bool untrimmed = false;
        float pitch_pt = ui_run_line_pitch(tr, &untrimmed);
        // Untrimmed pitched runs can shift outside tr->rect (including zero-cap_px fonts with
        // UI_RUN_TRIM_CAP), so defer vertical culling until font metrics are loaded.
        bool defer_vclip = untrimmed && pitch_pt > 0.0f;
        // Glyphs are clipped to the run's rect, where it is drawn, cut by its clip when it has one.
        float box_y = tr->rect[1] + shift_y, box_h = tr->rect[3];
        float cx = tr->rect[0] + shift_x, cy = box_y, cw = tr->rect[2], ch = box_h;
        if (clip_indexed) {
            uint32_t ref_ix = 0u;
            memcpy(&ref_ix, &tr->clip, sizeof(ref_ix));
            if (!(banded && ref_ix == UI_NO_CLIP)) {
                if (!clips || ref_ix >= frame_clips || ref_ix >= clip_cap) continue;
                ref_clip = clips[ref_ix];
                if (!isfinite(ref_clip.rect[0]) || !isfinite(ref_clip.rect[1]) ||
                    !isfinite(ref_clip.rect[2]) || !isfinite(ref_clip.rect[3])) continue;
                if (ref_clip.rect[0] != 0.0f || ref_clip.rect[1] != 0.0f || ref_clip.rect[2] != 0.0f || ref_clip.rect[3] != 0.0f) {
                    float x0 = fmaxf(cx, ref_clip.rect[0]), y0 = fmaxf(cy, ref_clip.rect[1]);
                    float x1 = fminf(cx + cw, ref_clip.rect[0] + ref_clip.rect[2]), y1 = fminf(cy + ch, ref_clip.rect[1] + ref_clip.rect[3]);
                    cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
                    has_ref = true;
                    has_clip = true;
                    parent_y = ref_clip.rect[1];
                    parent_h = ref_clip.rect[3];
                }
            }
        } else if (tr->clip[0] != 0.0f || tr->clip[1] != 0.0f || tr->clip[2] != 0.0f || tr->clip[3] != 0.0f) {
            if (!isfinite(tr->clip[0]) || !isfinite(tr->clip[1]) ||
                !isfinite(tr->clip[2]) || !isfinite(tr->clip[3])) continue;
            float x0 = fmaxf(cx, tr->clip[0]), y0 = fmaxf(cy, tr->clip[1]);
            float x1 = fminf(cx + cw, tr->clip[0] + tr->clip[2]), y1 = fminf(cy + ch, tr->clip[1] + tr->clip[3]);
            cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
            has_clip = true;
            parent_y = tr->clip[1];
            parent_h = tr->clip[3];
        }
        if (!isfinite(cx) || !isfinite(cy) || !isfinite(box_y) || !(cw > 0.5f) ||
            (!defer_vclip && !(ch > 0.5f)) || (has_clip && !(parent_h > 0.5f))) continue;
        // Every text run requires a clip slot; fail closed (drop) when the clip table is full.
        if (!clips || !clip_count || *clip_count >= clip_cap) continue;
        if (defer_vclip && em.n >= em.cap) continue;
        SizedFont *fb = get_font(t, FALLBACK_SLOT, tr->size_milli);
        SizedFont *f = get_font(t, tr->face, tr->size_milli);
        if (!f) continue;
        // Making f may have evicted fb; the fallback is optional, so look it up once more.
        if (fb && !fb->used) fb = get_font(t, FALLBACK_SLOT, tr->size_milli);
        if (fb == f) fb = NULL;
        const uint8_t *s = text_bytes + tr->byte_off;
        em.zoom = ui_run_scale(tr);
        em.zoom_y = ui_run_scale_y(tr, em.zoom);
        TextRun natural;
        if (em.zoom != 1.0f || em.zoom_y != 1.0f) {
            natural = ui_natural_run_xy(tr, em.zoom, em.zoom_y);
            tr = &natural;
            em.loose = 1.0f;
            em.shift_x /= em.zoom;
            em.shift_y /= em.zoom_y;
        }
        float size_pt = (float)tr->size_milli / 64.0f;
        bool wrapped = !trim_cap && tr->rect[3] > size_pt * 2.2f;
        bool has_fade_rect = clip_indexed
            ? (has_ref && ref_clip.rect[2] > 0.0f && ref_clip.rect[3] > 0.0f)
            : (tr->clip[2] > 0.0f && tr->clip[3] > 0.0f);
        bool has_fade_y = isfinite(tr->fade_y) && tr->fade_y > 0.0f && has_fade_rect;
        bool single_pass_wrap = false, have_span = false;
        float nat_px = 0.0f, pitch_px = 0.0f;
        double top_inset = 0.0, ly0 = 0.0;
        if (defer_vclip) {
            float sc = t->scale;
            if (!isfinite(sc) || !(sc > 0.0f)) continue;
            float nat_base = 0.0f;
            norm_line_metrics(f, &nat_px, &nat_base);
            pitch_px = pitch_pt * sc;
            have_span = nat_px > 0.0f && isfinite(nat_px);
            double ly1 = 0.0;
            if (wrapped) {
                if (!have_span && !(ch > 0.5f)) continue;
                top_inset = (double)(tr->rect[1] * sc) +
                    (double)ui_line_inset(pitch_px, nat_px, nat_base);
                ly0 = top_inset / (double)sc;
                // (double)float * (double)float is exact, so rel_bottom matches emit_wrapped.
                double rel_bottom = (double)tr->rect[3] * (double)sc + 0.5;
                if (isfinite(rel_bottom) && isfinite(pitch_px) && pitch_px > 0.0f) {
                    double ml = floor(rel_bottom / (double)pitch_px);
                    if ((ml + 1.0) * (double)pitch_px <= rel_bottom) ml += 1.0;
                    if (ml * (double)pitch_px > rel_bottom) ml -= 1.0;
                    if (!(ml >= 1.0)) continue;
                    double max_d = fmin(ml, (double)UINT32_MAX);
                    double ply1 = (top_inset + (max_d - 1.0) * (double)pitch_px +
                                   (double)nat_px) / (double)sc;
                    float uby = box_y, ubh = box_h, ucy = 0.0f, uch = 0.0f;
                    bool upper_ok = ui_apply_run_vspan(&uby, &ubh, ly0, ply1, have_span,
                        em.zoom_y, shift_y, has_clip, parent_y, parent_h, &ucy, &uch);
                    if (has_clip && have_span && !upper_ok) continue;
                    // Skip the NULL pre-pass when drawn=1 is already visible and the upper bound
                    // fits < 1e9; ly1 is monotone in drawn, so only bottom-overhang runs pre-count.
                    if (upper_ok && cw < 1e9f && (has_fade_y ? parent_h : uch) < 1e9f) {
                        double d1_ly1 = (top_inset + (double)nat_px) / (double)sc;
                        float dby = box_y, dbh = box_h, dcy = 0.0f, dch = 0.0f;
                        if (ui_apply_run_vspan(&dby, &dbh, ly0, d1_ly1, have_span, em.zoom_y,
                                               shift_y, has_clip, parent_y, parent_h, &dcy, &dch)) {
                            cy = dcy;
                            ch = dch;
                            single_pass_wrap = true;
                        }
                    }
                }
                if (!single_pass_wrap) {
                    uint32_t drawn = emit_wrapped(t, NULL, f, fb, s, tr->byte_len, tr);
                    if (drawn == 0u) continue;
                    ly1 = (top_inset + (double)(drawn - 1u) * (double)pitch_px +
                           (double)nat_px) / (double)sc;
                }
            } else {
                have_span = have_span && !(trim_cap && f->cap_px > 0.0f);
                if (have_span) {
                    float line_y = tr->rect[1] * sc + (tr->rect[3] * sc - pitch_px) * 0.5f
                        + ui_line_inset(pitch_px, nat_px, nat_base);
                    ly0 = (double)line_y / (double)sc;
                    ly1 = ((double)line_y + (double)nat_px) / (double)sc;
                }
            }
            if (!single_pass_wrap &&
                !ui_apply_run_vspan(&box_y, &box_h, ly0, ly1, have_span, em.zoom_y, shift_y,
                                    has_clip, parent_y, parent_h, &cy, &ch)) continue;
        }
        uint32_t slot = *clip_count;
        uint32_t clip_ix = slot;
        if (has_fade_y) {
            uint32_t feather = (uint32_t)lrintf(fminf(255.0f, tr->fade_y) * 64.0f) & 0x3FFFu;
            clip_ix |= feather << 16;
        }
        float clip_y = has_fade_y ? parent_y : cy;
        float clip_h = has_fade_y ? parent_h : ch;
        ClipRect want_clip = has_ref
            ? ui_clip_intersect_aabb(ref_clip, cx, clip_y, cw, clip_h)
            : (ClipRect){
                .rect = { cx, clip_y, cw, clip_h },
                .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
            };
        if (defer_vclip && !clip_rect_valid(want_clip)) continue;
        uint32_t pol = (tr->align & UI_RUN_ON_LIGHT) ? 1u : ((tr->align & UI_RUN_ON_DARK) ? 2u : 0u);
        em.clip_ix = clip_ix | (pol << 30);
        float a = (float)tr->rgba[3] / 255.0f;
        em.color = (blood_f16x4){
            (_Float16)(srgb_to_lin(tr->rgba[0]) * a), (_Float16)(srgb_to_lin(tr->rgba[1]) * a),
            (_Float16)(srgb_to_lin(tr->rgba[2]) * a), (_Float16)a,
        };
        uint32_t g_start = em.n;
        uint32_t drawn = 0u;
        if (wrapped) drawn = emit_wrapped(t, &em, f, fb, s, tr->byte_len, tr);
        else emit_line(t, &em, f, fb, s, tr->byte_len, tr);
        if (defer_vclip && em.n == g_start) continue;
        if (single_pass_wrap && drawn != 1u) {
            double ly1 = drawn > 0u
                ? (top_inset + (double)(drawn - 1u) * (double)pitch_px +
                   (double)nat_px) / (double)t->scale
                : 0.0;
            if (drawn == 0u ||
                !ui_apply_run_vspan(&box_y, &box_h, ly0, ly1, have_span, em.zoom_y, shift_y,
                                    has_clip, parent_y, parent_h, &cy, &ch)) {
                em.n = g_start;
                continue;
            }
            if (!has_fade_y) {
                want_clip = has_ref
                    ? ui_clip_intersect_aabb(ref_clip, cx, cy, cw, ch)
                    : (ClipRect){
                        .rect = { cx, cy, cw, ch },
                        .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
                    };
                if (!clip_rect_valid(want_clip)) { em.n = g_start; continue; }
            }
        }
        clips[slot] = want_clip;
        (*clip_count)++;
    }
    return em.n - start;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    if (!t || t->dirty_y1 <= t->dirty_y0) return false;
    *y0 = t->dirty_y0;
    *y1 = t->dirty_y1 > UI_ATLAS_DIM ? UI_ATLAS_DIM : t->dirty_y1;
    t->dirty_y0 = UI_ATLAS_DIM;
    t->dirty_y1 = 0;
    return true;
}

const uint8_t *ui_text_atlas(const UiText *t) {
    return t ? t->atlas : NULL;
}

bool ui_text_advance(UiText *t, float scale, uint32_t face, uint16_t size_milli, const uint8_t *text, uint32_t len, float *px) {
    if (!t || !px || !text || scale != t->scale) return false;
    SizedFont *fb = get_font(t, FALLBACK_SLOT, size_milli);
    SizedFont *f = get_font(t, face, size_milli);
    if (!f) return false;
    if (fb && !fb->used) fb = get_font(t, FALLBACK_SLOT, size_milli);
    const Shaped *glyphs;
    (void)shape(t, f, fb == f ? NULL : fb, text, len, px, &glyphs);
    return true;
}

// Matches ui.engine.size_pt_to_milli in pkg/ui/gpu/abi.blood for finite sizes; invalid/non-finite sizes return 0.
static uint16_t ft_size_milli(float size_pt) {
    if (!(size_pt > 0.0f) || !isfinite(size_pt)) return 0u;
    if (size_pt >= 1023.984375f) return 65535u;
    long long sm = llround((double)size_pt * 64.0);
    if (sm < 1) sm = 1;
    return (uint16_t)sm;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    if (!t || !out) return false;
    uint16_t sm = ft_size_milli(size_pt);
    if (sm == 0u) return false;
    // Clamp out-of-range face slots to 0 so face == UI_FACE_SLOTS never selects FALLBACK_SLOT.
    uint32_t slot = face < UI_FACE_SLOTS ? face : 0u;
    SizedFont *f = get_font(t, slot, sm);
    if (!f) return false;
    float sc = (isfinite(t->scale) && t->scale > 0.0f) ? t->scale : 1.0f;
    float asc = f->ascent_px / sc;
    float desc = fmaxf(f->descent_px / sc, 0.0f);
    float line = fmaxf(f->line_px / sc, asc + desc);
    float lead = fmaxf(line - asc - desc, 0.0f);
    float cap = fmaxf(f->cap_px / sc, 0.0f);
    if (!isfinite(asc) || !(asc > 0.0f) || !isfinite(desc) || !isfinite(lead) || !isfinite(cap)) {
        return false;
    }
    out[0] = asc;
    out[1] = desc;
    out[2] = lead;
    out[3] = cap;
    return true;
}

#else
#include <errno.h>

UiText *ui_text_create(float scale) {
    (void)scale;
    errno = ENOSYS;
    return NULL;
}

void ui_text_destroy(UiText *t) {
    (void)t;
}

void ui_text_set_scale(UiText *t, float scale) {
    (void)t; (void)scale;
}

bool ui_text_begin_frame(UiText *t) {
    (void)t;
    return false;
}

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    (void)t; (void)face; (void)spec; (void)spec_len; (void)weight;
    errno = ENOSYS;
    return false;
}

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return ui_text_shape_band(t, runs, run_count, text_bytes, text_len, overlay,
        out, start, cap, clips, clip_count, clip_cap, frame_clips, -1);
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips,
    int32_t want_band
) {
    (void)t; (void)runs; (void)run_count; (void)text_bytes; (void)text_len;
    (void)overlay; (void)out; (void)start; (void)cap;
    (void)clips; (void)clip_count; (void)clip_cap; (void)frame_clips; (void)want_band;
    errno = ENOSYS;
    return 0;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    (void)t; (void)y0; (void)y1;
    errno = ENOSYS;
    return false;
}

const uint8_t *ui_text_atlas(const UiText *t) {
    (void)t;
    errno = ENOSYS;
    return NULL;
}

bool ui_text_advance(UiText *t, float scale, uint32_t face, uint16_t size_milli, const uint8_t *text, uint32_t len, float *px) {
    (void)t; (void)scale; (void)face; (void)size_milli; (void)text; (void)len; (void)px;
    return false;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    (void)t; (void)size_pt; (void)face; (void)out;
    errno = ENOSYS;
    return false;
}
#endif
