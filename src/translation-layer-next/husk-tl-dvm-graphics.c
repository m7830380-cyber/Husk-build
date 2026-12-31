/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * android.graphics for Java apps on Husk's Dalvik runtime: Bitmap, Canvas, Paint's text, Typeface and the shaders, drawn with
 * CoreGraphics and CoreText (the natives of husk.Gfx; the classes themselves are Java, in src/java-framework).
 *
 * A Bitmap is premultiplied RGBA in memory, rows top first, which is what a CGBitmapContext draws into and what GL uploads as is.
 * A Canvas is a CGContext over a bitmap, its CTM flipped once so that y grows down as Android's does. A Paint is an int[] the Java
 * side keeps current (the P_* slots below), so a draw call reads it in one go instead of calling back into Java.
 *
 * Also here: the frame the view system hands over (husk.Native.present) for the GL thread to put on screen.
 */
#define _DARWIN_C_SOURCE
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <Accelerate/Accelerate.h>
#include <ImageIO/ImageIO.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "husk-tl-dvm-internal.h"
#include "husk-tl-dvm-javaapp.h"
#include "husk-tl-internal.h"
#include "husk-tl-agsl.h"

void tl_log_line(const char *fmt, ...);

const char *tl_path_resolve(const char *path, char *buf, size_t n);

/* ================================================================== the Paint packet (android.graphics.Paint.mP) */

enum {
    P_COLOR, P_STYLE, P_STROKE, P_FLAGS, P_CAP, P_JOIN, P_TEXTSIZE, P_ALIGN, P_MITER, P_SHRAD, P_SHDX, P_SHDY, P_SHCOL,
    P_SCALEX, P_SKEWX, P_LSPACE, P_XFER, P_CFCOLOR, P_CFMODE, P_ALPHA, P_COUNT
};
enum { PF_AA = 1, PF_FILTER = 2, PF_FAKEBOLD = 4, PF_UNDERLINE = 8, PF_STRIKE = 16 };

static float pf(const int32_t *p, int i) { union { int32_t i; float f; } u = { p[i] }; return u.f; }
static const int32_t *paint_of(jobj *a)
{
    static const int32_t k_default[P_COUNT] = { (int32_t)0xFF000000, 0, 0, PF_AA, 0, 0, 0x41400000 /* 12.0f */, 0, 0x40800000, 0, 0, 0, 0,
                                                0x3F800000, 0, 0, 3, 0, -1, 255 };
    if (!a || a->kind != TL_K_PRIM_ARRAY || a->arr.len < P_COUNT) return k_default;
    return a->arr.data;
}

/* ================================================================== bitmaps */

typedef struct gbitmap {
    int w, h;
    size_t stride;
    uint8_t *px;
    CGContextRef ctx;               /* drawn into by a Canvas; also how its pixels become a CGImage */
    uint8_t *lock_px;               /* staging buffer for non-RGBA_8888 AndroidBitmap_lockPixels */
    int lock_fmt;                   /* ANDROID_BITMAP_FORMAT_* of lock_px */
} gbitmap;

static CGColorSpaceRef rgb(void)
{
    static CGColorSpaceRef cs;
    if (!cs) cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

static gbitmap *bm_new(int w, int h)
{
    if (w <= 0 || h <= 0 || (int64_t)w * h > (1ll << 28)) return NULL;
    gbitmap *b = calloc(1, sizeof(*b));
    b->w = w; b->h = h; b->stride = (size_t)w * 4;
    b->px = calloc((size_t)h, b->stride);
    if (!b->px) { free(b); return NULL; }
    b->ctx = CGBitmapContextCreate(b->px, (size_t)w, (size_t)h, 8, b->stride, rgb(), kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!b->ctx) { free(b->px); free(b); return NULL; }
    return b;
}
/* libjnigraphics: native code reads and writes a Bitmap's pixels in place (Lottie's and Rive's renderers, image decoders,
 * Adobe AIR's software surface). Husk's bitmaps are premultiplied RGBA_8888 internally; if the Java Bitmap was created with
 * RGB_565, ALPHA_8, or ARGB_4444, we report that format and stage lock/unlock conversions so native renderers writing 16-bit
 * or 8-bit pixels don't corrupt the 32-bit backing store. */
enum {
    ABM_FMT_RGBA_8888 = 1,
    ABM_FMT_RGB_565   = 4,
    ABM_FMT_RGBA_4444 = 7,
    ABM_FMT_A_8       = 8,
};
typedef struct { uint32_t width, height, stride; int32_t format; uint32_t flags; } tl_abitmap_info;
static gbitmap *bm_of_java(void *bitmap)
{
    if (!bitmap) return NULL;
    jvalue n = tl_jni_get_field((jobj *)bitmap, "mNative", "J");
    if (tl_jni_pending()) { tl_jni_clear(); return NULL; }
    return (gbitmap *)(uintptr_t)n.j;
}
static int bm_android_format(void *bitmap)
{
    if (!bitmap) return ABM_FMT_RGBA_8888;
    jobj *cfg = tl_jni_get_field((jobj *)bitmap, "mConfig", "Landroid/graphics/Bitmap$Config;").l;
    if (tl_jni_pending()) { tl_jni_clear(); return ABM_FMT_RGBA_8888; }
    if (!cfg) return ABM_FMT_RGBA_8888;
    int ord = tl_jni_get_field(cfg, "ordinal", "I").i;
    if (tl_jni_pending()) { tl_jni_clear(); return ABM_FMT_RGBA_8888; }
    switch (ord) {
    case 0: return ABM_FMT_A_8;        /* ALPHA_8 */
    case 1: return ABM_FMT_RGB_565;    /* RGB_565 */
    case 2: return ABM_FMT_RGBA_4444;  /* ARGB_4444 */
    default: return ABM_FMT_RGBA_8888; /* ARGB_8888, etc. */
    }
}
static size_t bm_format_bpp(int fmt)
{
    return fmt == ABM_FMT_A_8 ? 1 : (fmt == ABM_FMT_RGB_565 || fmt == ABM_FMT_RGBA_4444) ? 2 : 4;
}
int tl_AndroidBitmap_getInfo(void *env, void *bitmap, tl_abitmap_info *info)
{
    (void)env;
    gbitmap *b = bm_of_java(bitmap);
    if (!b || !info) return -1;                                 /* ANDROID_BITMAP_RESULT_BAD_PARAMETER */
    int fmt = bm_android_format(bitmap);
    info->width = (uint32_t)b->w;
    info->height = (uint32_t)b->h;
    info->stride = (uint32_t)((size_t)b->w * bm_format_bpp(fmt));
    info->format = fmt;
    info->flags = 0;                                            /* premultiplied */
    return 0;
}
int tl_AndroidBitmap_lockPixels(void *env, void *bitmap, void **addr)
{
    (void)env;
    gbitmap *b = bm_of_java(bitmap);
    if (!b) return -1;
    int fmt = bm_android_format(bitmap);
    if (fmt == ABM_FMT_RGBA_8888) {
        if (addr) *addr = b->px;
        return 0;
    }
    size_t n = (size_t)b->w * (size_t)b->h;
    size_t bytes = n * bm_format_bpp(fmt);
    if (!b->lock_px || b->lock_fmt != fmt) {
        free(b->lock_px);
        b->lock_px = malloc(bytes ? bytes : 1);
        if (!b->lock_px) { b->lock_fmt = 0; return -4; }        /* ANDROID_BITMAP_RESULT_ALLOCATION_FAILED */
        b->lock_fmt = fmt;
    }
    if (fmt == ABM_FMT_RGB_565) {
        const uint32_t *src = (const uint32_t *)b->px;
        uint16_t *dst = (uint16_t *)b->lock_px;
        for (size_t i = 0; i < n; i++) {
            uint32_t p = src[i];
            uint32_t r = p & 0xFFu, g = (p >> 8) & 0xFFu, bl = (p >> 16) & 0xFFu;
            dst[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3));
        }
    } else if (fmt == ABM_FMT_A_8) {
        const uint8_t *src = b->px;
        uint8_t *dst = b->lock_px;
        for (size_t i = 0; i < n; i++) dst[i] = src[i * 4 + 3];
    } else if (fmt == ABM_FMT_RGBA_4444) {
        const uint32_t *src = (const uint32_t *)b->px;
        uint16_t *dst = (uint16_t *)b->lock_px;
        for (size_t i = 0; i < n; i++) {
            uint32_t p = src[i];
            uint32_t r = (p >> 4) & 0xFu, g = (p >> 12) & 0xFu, bl = (p >> 20) & 0xFu, a = (p >> 28) & 0xFu;
            dst[i] = (uint16_t)((r << 12) | (g << 8) | (bl << 4) | a);
        }
    }
    if (addr) *addr = b->lock_px;
    return 0;
}
int tl_AndroidBitmap_unlockPixels(void *env, void *bitmap)
{
    (void)env;
    gbitmap *b = bm_of_java(bitmap);
    if (!b) return -1;
    if (b->lock_px) {
        size_t n = (size_t)b->w * (size_t)b->h;
        if (b->lock_fmt == ABM_FMT_RGB_565) {
            const uint16_t *src = (const uint16_t *)b->lock_px;
            uint32_t *dst = (uint32_t *)b->px;
            for (size_t i = 0; i < n; i++) {
                uint32_t v = src[i];
                uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, bl = v & 31u;
                r = (r << 3) | (r >> 2);
                g = (g << 2) | (g >> 4);
                bl = (bl << 3) | (bl >> 2);
                dst[i] = 0xFF000000u | (bl << 16) | (g << 8) | r;
            }
        } else if (b->lock_fmt == ABM_FMT_A_8) {
            const uint8_t *src = b->lock_px;
            uint32_t *dst = (uint32_t *)b->px;
            for (size_t i = 0; i < n; i++) dst[i] = (uint32_t)src[i] << 24;
        } else if (b->lock_fmt == ABM_FMT_RGBA_4444) {
            const uint16_t *src = (const uint16_t *)b->lock_px;
            uint32_t *dst = (uint32_t *)b->px;
            for (size_t i = 0; i < n; i++) {
                uint32_t v = src[i];
                uint32_t r = ((v >> 12) & 15u) * 17u;
                uint32_t g = ((v >> 8) & 15u) * 17u;
                uint32_t bl = ((v >> 4) & 15u) * 17u;
                uint32_t a = (v & 15u) * 17u;
                dst[i] = (a << 24) | (bl << 16) | (g << 8) | r;
            }
        }
    }
    return 0;
}
int32_t tl_AndroidBitmap_getDataSpace(void *env, void *bitmap) { (void)env; (void)bitmap; return 142671872; /* ADATASPACE_SRGB */ }

static void bm_free(gbitmap *b)
{
    if (!b) return;
    CGContextRelease(b->ctx);
    free(b->lock_px);
    free(b->px);
    free(b);
}
static CGImageRef bm_image(gbitmap *b) { return CGBitmapContextCreateImage(b->ctx); }

/* ARGB (unpremultiplied, as Android hands colours) to and from the premultiplied RGBA bytes */
static inline uint32_t to_argb(const uint8_t *p)
{
    uint32_t a = p[3];
    if (!a) return 0;
    uint32_t r = p[0], g = p[1], b = p[2];
    if (a != 255) { r = (r * 255 + a / 2) / a; g = (g * 255 + a / 2) / a; b = (b * 255 + a / 2) / a; if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255; }
    return a << 24 | r << 16 | g << 8 | b;
}
static inline void from_argb(uint8_t *p, uint32_t c)
{
    uint32_t a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    if (a != 255) { r = (r * a + 127) / 255; g = (g * a + 127) / 255; b = (b * a + 127) / 255; }
    p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; p[3] = (uint8_t)a;
}

static gbitmap *bm_from_image(CGImageRef img, int sample)
{
    if (sample < 1) sample = 1;
    int w = (int)CGImageGetWidth(img) / sample, h = (int)CGImageGetHeight(img) / sample;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    gbitmap *b = bm_new(w, h);
    if (!b) return NULL;
    CGContextSetInterpolationQuality(b->ctx, kCGInterpolationHigh);
    CGContextSetBlendMode(b->ctx, kCGBlendModeCopy);
    CGContextDrawImage(b->ctx, CGRectMake(0, 0, w, h), img);
    CGContextSetBlendMode(b->ctx, kCGBlendModeNormal);
    return b;
}

/* ================================================================== typefaces */

typedef struct gface {
    CTFontRef base;                 /* at 12 pt; sized copies are cached below */
    int style;                      /* Typeface.BOLD 1, ITALIC 2 */
    int weight;
} gface;

static CTFontRef roboto(void)
{
    static CTFontRef f; static bool tried;
    if (tried) return f;
    tried = true;
    char buf[1100];
    const char *p = tl_path_resolve("/system/fonts/Roboto-Regular.ttf", buf, sizeof(buf));
    struct stat st;
    if (getenv("TL_SYSFONTS")) { snprintf(buf, sizeof(buf), "%s/fonts/Roboto-Regular.ttf", getenv("TL_SYSFONTS")); p = buf; }
    if (!p || stat(p, &st) != 0 || p[0] != '/' || !strncmp(p, "/system/", 8)) { tl_log_line("text: no Roboto (%s); the system font draws", p ? p : "?"); return NULL; }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)p, (CFIndex)strlen(p), false);
    CFArrayRef ds = url ? CTFontManagerCreateFontDescriptorsFromURL(url) : NULL;
    if (ds && CFArrayGetCount(ds) > 0) f = CTFontCreateWithFontDescriptor(CFArrayGetValueAtIndex(ds, 0), 12, NULL);
    if (ds) CFRelease(ds);
    if (url) CFRelease(url);
    tl_log_line("text: Roboto %s (%s)", f ? "from the system fonts" : "did not load", p);
    return f;
}

/* A variable font (Roboto is one) at a weight: its 'wght' axis; others get the bold trait from 700 up. */
static CTFontRef with_weight(CTFontRef f, int weight, bool italic)
{
    CTFontRef out = NULL;
    CFArrayRef axes = CTFontCopyVariationAxes(f);
    if (axes && CFArrayGetCount(axes) > 0 && weight != 400) {
        int tag = 0x77676874; /* 'wght' */
        CFNumberRef k = CFNumberCreate(NULL, kCFNumberIntType, &tag);
        double w = weight;
        CFNumberRef v = CFNumberCreate(NULL, kCFNumberDoubleType, &w);
        CFDictionaryRef var = CFDictionaryCreate(NULL, (const void **)&k, (const void **)&v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *ak[] = { kCTFontVariationAttribute }; const void *av[] = { var };
        CFDictionaryRef attrs = CFDictionaryCreate(NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CTFontDescriptorRef d = CTFontDescriptorCreateWithAttributes(attrs);
        out = CTFontCreateCopyWithAttributes(f, 12, NULL, d);
        CFRelease(d); CFRelease(attrs); CFRelease(var); CFRelease(v); CFRelease(k);
    }
    if (axes) CFRelease(axes);
    if (!out) {
        CTFontSymbolicTraits t = (weight >= 600 ? kCTFontBoldTrait : 0) | (italic ? kCTFontItalicTrait : 0);
        if (t) out = CTFontCreateCopyWithSymbolicTraits(f, 12, NULL, t, t);
        if (!out) { CFRetain(f); out = f; }
    } else if (italic) {
        CTFontRef it = CTFontCreateCopyWithSymbolicTraits(out, 12, NULL, kCTFontItalicTrait, kCTFontItalicTrait);
        if (it) { CFRelease(out); out = it; }
    }
    return out;
}

static gface *face_make(CTFontRef base, int style, int weight)
{
    gface *g = calloc(1, sizeof(*g));
    if (!weight) weight = (style & 1) ? 700 : 400;
    g->base = with_weight(base, weight, (style & 2) != 0);
    g->style = style; g->weight = weight;
    return g;
}

static gface *face_family(const char *family, int style)
{
    CTFontRef base = NULL; bool own = false;
    int weight = (style & 1) ? 700 : 400;
    char fam[96]; snprintf(fam, sizeof(fam), "%s", family ? family : "sans-serif");
    for (char *c = fam; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
    if (strstr(fam, "medium")) weight = (style & 1) ? 800 : 500;
    else if (strstr(fam, "light")) weight = 300;
    else if (strstr(fam, "thin")) weight = 200;
    else if (strstr(fam, "black")) weight = 900;
    if (strstr(fam, "mono")) { base = CTFontCreateWithName(CFSTR("Menlo"), 12, NULL); own = true; }
    else if (strstr(fam, "serif") && !strstr(fam, "sans")) { base = CTFontCreateWithName(CFSTR("Georgia"), 12, NULL); own = true; }
    else if ((base = roboto())) own = false;
    else { base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 12, NULL); own = true; }
    gface *g = face_make(base, style, weight);
    if (own) CFRelease(base);
    return g;
}

static gface *default_face(void)
{
    static gface *f;
    if (!f) f = face_family("sans-serif", 0);
    return f;
}

/* sized fonts, cached by face and size; the caller releases what it is given */
static CTFontRef sized(gface *g, float size)
{
    static struct { gface *g; int q; CTFontRef f; } cache[512];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!g) g = default_face();
    if (!(size > 0)) size = 12;
    int q = (int)lrintf(size * 8);
    unsigned h = ((unsigned)(uintptr_t)g * 2654435761u ^ (unsigned)q * 40503u) % 512;
    pthread_mutex_lock(&lock);
    if (cache[h].g == g && cache[h].q == q) { CTFontRef f = cache[h].f; CFRetain(f); pthread_mutex_unlock(&lock); return f; }
    CTFontRef f = CTFontCreateCopyWithAttributes(g->base, q / 8.0, NULL, NULL);
    if (cache[h].f) CFRelease(cache[h].f);
    cache[h].g = g; cache[h].q = q; cache[h].f = f;
    CFRetain(f);
    pthread_mutex_unlock(&lock);
    return f;
}

/* ================================================================== shaders */

enum { SH_LINEAR, SH_RADIAL, SH_SWEEP, SH_BITMAP, SH_RUNTIME };
typedef struct gshader {
    int kind;
    float x0, y0, x1, y1, r;
    CGGradientRef grad;
    int ncolors;
    uint32_t *colors; float *pos;
    int tile;                       /* 0 clamp, 1 repeat, 2 mirror */
    CGImageRef image;               /* SH_BITMAP */
    int iw, ih;
    CGAffineTransform local;
    struct grt *rt;                 /* SH_RUNTIME: an AGSL shader, its uniforms and children */
} gshader;

/* A RuntimeShader: the translated program (shared, compiled for Metal once) and its uniforms and child shaders as set */
typedef struct gprog { atomic_int refs; agsl_info *info; void *pso; bool failed; } gprog;
typedef struct grt { gprog *prog; float *u; gshader *child[16]; } grt;
static gshader *shader_copy(const gshader *s);
static void shader_free(gshader *s);
static void rt_free(grt *r)
{
    if (!r) return;
    for (int i = 0; i < 16; i++) shader_free(r->child[i]);
    if (r->prog && atomic_fetch_sub(&r->prog->refs, 1) == 1) { agsl_info_free(r->prog->info); free(r->prog); }
    free(r->u);
    free(r);
}
static grt *rt_copy(const grt *r)
{
    if (!r) return NULL;
    grt *c = calloc(1, sizeof(*c));
    c->prog = r->prog;
    if (c->prog) atomic_fetch_add(&c->prog->refs, 1);
    int n = r->prog && r->prog->info ? r->prog->info->nfloats : 0;
    c->u = calloc((size_t)(n > 0 ? n : 1), sizeof(float));
    if (n > 0 && r->u) memcpy(c->u, r->u, sizeof(float) * (size_t)n);
    for (int i = 0; i < 16; i++) c->child[i] = shader_copy(r->child[i]);
    return c;
}
static void rt_fill(CGContextRef c, const gshader *s);

static CGColorRef color_of(uint32_t c, float alpha)
{
    CGFloat comp[4] = { ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, (c >> 24) / 255.0 * alpha };
    return CGColorCreate(rgb(), comp);
}

static gshader *shader_new(int kind, const uint32_t *colors, const float *pos, int n, int tile)
{
    gshader *s = calloc(1, sizeof(*s));
    s->kind = kind; s->tile = tile; s->local = CGAffineTransformIdentity;
    if (n < 1) n = 1;
    s->ncolors = n;
    s->colors = malloc(sizeof(uint32_t) * (size_t)n);
    s->pos = malloc(sizeof(float) * (size_t)n);
    CGFloat *comp = malloc(sizeof(CGFloat) * 4 * (size_t)n), *loc = malloc(sizeof(CGFloat) * (size_t)n);
    for (int i = 0; i < n; i++) {
        uint32_t c = colors ? colors[i] : 0xFF000000u;
        s->colors[i] = c;
        s->pos[i] = pos ? pos[i] : (n == 1 ? 0 : (float)i / (n - 1));
        comp[4 * i] = ((c >> 16) & 255) / 255.0; comp[4 * i + 1] = ((c >> 8) & 255) / 255.0; comp[4 * i + 2] = (c & 255) / 255.0; comp[4 * i + 3] = (c >> 24) / 255.0;
        loc[i] = s->pos[i];
    }
    s->grad = CGGradientCreateWithColorComponents(rgb(), comp, loc, (size_t)n);
    free(comp); free(loc);
    return s;
}

/* The colour a sweep gradient has at t in [0, 1] */
static uint32_t sweep_at(const gshader *s, float t)
{
    if (s->ncolors == 1 || t <= s->pos[0]) return s->colors[0];
    for (int i = 1; i < s->ncolors; i++) {
        if (t <= s->pos[i]) {
            float span = s->pos[i] - s->pos[i - 1], k = span > 0 ? (t - s->pos[i - 1]) / span : 0;
            uint32_t a = s->colors[i - 1], b = s->colors[i], out = 0;
            for (int sh = 0; sh < 32; sh += 8) {
                float ca = (a >> sh) & 255, cb = (b >> sh) & 255;
                out |= (uint32_t)lrintf(ca + (cb - ca) * k) << sh;
            }
            return out;
        }
    }
    return s->colors[s->ncolors - 1];
}

/* Fill the current clip with the shader, the paint's alpha applied. The path to fill is already the clip. */
static void shader_fill(CGContextRef c, const gshader *s, float alpha)
{
    CGContextSaveGState(c);
    CGContextSetAlpha(c, alpha);
    CGContextConcatCTM(c, s->local);
    if (s->kind == SH_RUNTIME) { rt_fill(c, s); CGContextRestoreGState(c); return; }
    CGGradientDrawingOptions ext = s->tile == 0 ? (kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation) : 0;
    if (s->kind == SH_LINEAR) {
        if (s->tile == 0) CGContextDrawLinearGradient(c, s->grad, CGPointMake(s->x0, s->y0), CGPointMake(s->x1, s->y1), ext);
        else {
            /* repeat or mirror: the gradient laid out again along its axis, over what the clip covers */
            CGRect box = CGContextGetClipBoundingBox(c);
            float dx = s->x1 - s->x0, dy = s->y1 - s->y0, len = sqrtf(dx * dx + dy * dy);
            if (len < 1e-3f) { CGContextRestoreGState(c); return; }
            float reach = (float)(fabs(box.size.width) + fabs(box.size.height) + fabs(box.origin.x - s->x0) + fabs(box.origin.y - s->y0));
            int nrep = (int)(reach / len) + 2;
            if (nrep > 400) nrep = 400;
            for (int k = -nrep; k <= nrep; k++) {
                bool flip = s->tile == 2 && (k & 1);
                CGPoint a = CGPointMake(s->x0 + dx * k, s->y0 + dy * k), b = CGPointMake(s->x1 + dx * k, s->y1 + dy * k);
                CGContextSaveGState(c);
                /* the band this repetition covers */
                CGMutablePathRef band = CGPathCreateMutable();
                float nx = -dy / len * reach * 2, ny = dx / len * reach * 2;
                CGPathMoveToPoint(band, NULL, a.x + nx, a.y + ny); CGPathAddLineToPoint(band, NULL, b.x + nx, b.y + ny);
                CGPathAddLineToPoint(band, NULL, b.x - nx, b.y - ny); CGPathAddLineToPoint(band, NULL, a.x - nx, a.y - ny);
                CGPathCloseSubpath(band);
                CGContextAddPath(c, band); CGContextClip(c); CGPathRelease(band);
                if (flip) CGContextDrawLinearGradient(c, s->grad, b, a, kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
                else CGContextDrawLinearGradient(c, s->grad, a, b, kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
                CGContextRestoreGState(c);
            }
        }
    } else if (s->kind == SH_RADIAL) {
        CGContextDrawRadialGradient(c, s->grad, CGPointMake(s->x0, s->y0), 0, CGPointMake(s->x0, s->y0), s->r, ext);
    } else if (s->kind == SH_SWEEP) {
        /* wedges around the centre; Android's sweep starts at 3 o'clock and turns clockwise (y down) */
        CGRect box = CGContextGetClipBoundingBox(c);
        float R = (float)(fabs(box.size.width) + fabs(box.size.height) + fabs(box.origin.x - s->x0) + fabs(box.origin.y - s->y0)) + 1;
        const int N = 180;
        for (int i = 0; i < N; i++) {
            float a0 = (float)(2 * M_PI * i / N), a1 = (float)(2 * M_PI * (i + 1) / N) + 0.01f;
            CGColorRef col = color_of(sweep_at(s, (i + 0.5f) / N), 1);
            CGContextSetFillColorWithColor(c, col);
            CGColorRelease(col);
            CGContextMoveToPoint(c, s->x0, s->y0);
            CGContextAddLineToPoint(c, s->x0 + R * cosf(a0), s->y0 + R * sinf(a0));
            CGContextAddLineToPoint(c, s->x0 + R * cosf(a1), s->y0 + R * sinf(a1));
            CGContextClosePath(c);
            CGContextFillPath(c);
        }
    } else if (s->kind == SH_BITMAP && s->image) {
        CGRect box = CGContextGetClipBoundingBox(c);
        if (s->tile == 0) {
            CGContextTranslateCTM(c, 0, s->ih); CGContextScaleCTM(c, 1, -1);
            CGContextDrawImage(c, CGRectMake(0, 0, s->iw, s->ih), s->image);
        } else {
            int x0 = (int)floor(box.origin.x / s->iw) - 1, y0 = (int)floor(box.origin.y / s->ih) - 1;
            int x1 = (int)ceil((box.origin.x + box.size.width) / s->iw) + 1, y1 = (int)ceil((box.origin.y + box.size.height) / s->ih) + 1;
            if ((int64_t)(x1 - x0) * (y1 - y0) > 20000) { CGContextRestoreGState(c); return; }
            for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
                CGContextSaveGState(c);
                CGContextTranslateCTM(c, x * s->iw, (y + 1) * s->ih); CGContextScaleCTM(c, 1, -1);
                CGContextDrawImage(c, CGRectMake(0, 0, s->iw, s->ih), s->image);
                CGContextRestoreGState(c);
            }
        }
    }
    CGContextRestoreGState(c);
}

/* ================================================================== where the drawing's time goes (the frame-time log) */

/* counted on the thread that presents the screen only, logged every 2 s from present() as per-frame averages */
enum { PR_COLOR, PR_RECT, PR_PATH, PR_IMAGE, PR_IMAGEM, PR_TEXT, PR_CLIP, PR_LAYER_IN, PR_LAYER_OUT, PR_FX, PR_N };
static uint64_t g_pr_ns[PR_N];
static uint64_t g_pr_layers, g_pr_layerpx, g_pr_cflayers, g_pr_cfpx, g_pr_mask_new, g_pr_mask_kept;
static pthread_t g_ui_thread;
static bool g_ui_known;
static inline bool pr_on(void) { return g_ui_known && pthread_equal(pthread_self(), g_ui_thread); }
static inline uint64_t pr_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec; }
/* the device pixels a layer begun now over this user-space rect would hold */
static double pr_area(CGContextRef c, CGRect r)
{
    CGRect cb = CGContextGetClipBoundingBox(c);
    r = CGRectIsNull(r) ? cb : CGRectIntersection(r, cb);
    if (CGRectIsNull(r) || CGRectIsEmpty(r)) return 0;
    r = CGRectApplyAffineTransform(r, CGContextGetUserSpaceToDeviceSpaceTransform(c));
    return r.size.width * r.size.height;
}

/* ================================================================== canvases */

typedef struct gcanvas {
    gbitmap *bm;
    CGContextRef c;
    CGAffineTransform base;         /* the flip: Android's identity */
    int depth;                      /* Android's save count - 1 */
    uint64_t layer_bits[4];         /* which save levels are layers (end a transparency layer on restore) */
    struct grec *rec;               /* a RenderNode's or Picture's recording: no context, the calls are kept (see display lists) */
} gcanvas;

static gcanvas *cv_new(gbitmap *b)
{
    gcanvas *v = calloc(1, sizeof(*v));
    v->bm = b; v->c = b->ctx;
    CGContextSaveGState(v->c);              /* the canvas's own level, undone when it is freed */
    CGContextTranslateCTM(v->c, 0, b->h);
    CGContextScaleCTM(v->c, 1, -1);
    v->base = CGContextGetCTM(v->c);
    CGContextSetTextMatrix(v->c, CGAffineTransformMakeScale(1, -1));
    return v;
}
static void cv_free(gcanvas *v)
{
    if (!v) return;
    while (v->depth > 0) {
        if (v->layer_bits[(v->depth - 1) >> 6] & (1ull << ((v->depth - 1) & 63))) CGContextEndTransparencyLayer(v->c);
        CGContextRestoreGState(v->c);
        v->depth--;
    }
    CGContextRestoreGState(v->c);
    free(v);
}
static CGBlendMode blend_of(int mode);
static int cv_save_mode(gcanvas *v, bool layer, float alpha, CGRect bounds, int mode);
static int cv_save(gcanvas *v, bool layer, float alpha, CGRect bounds) { return cv_save_mode(v, layer, alpha, bounds, 3); }
/* a layer is composited on restore with the alpha and blend mode set when it began */
static int cv_save_mode(gcanvas *v, bool layer, float alpha, CGRect bounds, int mode)
{
    CGContextSaveGState(v->c);
    if (v->depth < 256) {
        uint64_t bit = 1ull << (v->depth & 63);
        if (layer) {
            bool pr = pr_on();
            uint64_t t0 = pr ? pr_now() : 0;
            if (pr) { g_pr_layers++; g_pr_layerpx += (uint64_t)pr_area(v->c, bounds.size.width > 0 && bounds.size.height > 0 ? bounds : CGRectNull); }
            v->layer_bits[v->depth >> 6] |= bit;
            CGContextSetAlpha(v->c, alpha);
            CGContextSetBlendMode(v->c, blend_of(mode));
            if (bounds.size.width > 0 && bounds.size.height > 0) CGContextBeginTransparencyLayerWithRect(v->c, bounds, NULL);
            else CGContextBeginTransparencyLayer(v->c, NULL);
            CGContextSetAlpha(v->c, 1);
            CGContextSetBlendMode(v->c, kCGBlendModeNormal);
            if (pr) g_pr_ns[PR_LAYER_IN] += pr_now() - t0;
        } else v->layer_bits[v->depth >> 6] &= ~bit;
    }
    return ++v->depth;
}
static void cv_restore(gcanvas *v)
{
    if (v->depth <= 0) return;
    v->depth--;
    if (v->depth < 256 && (v->layer_bits[v->depth >> 6] & (1ull << (v->depth & 63)))) {
        bool pr = pr_on();
        uint64_t t0 = pr ? pr_now() : 0;
        CGContextEndTransparencyLayer(v->c);
        if (pr) g_pr_ns[PR_LAYER_OUT] += pr_now() - t0;
    }
    CGContextRestoreGState(v->c);
}

static CGBlendMode blend_of(int mode)
{
    switch (mode) {
    case 0: return kCGBlendModeClear;
    case 1: return kCGBlendModeCopy;
    case 4: return kCGBlendModeDestinationOver;
    case 5: return kCGBlendModeSourceIn;
    case 6: return kCGBlendModeDestinationIn;
    case 7: return kCGBlendModeSourceOut;
    case 8: return kCGBlendModeDestinationOut;
    case 9: return kCGBlendModeSourceAtop;
    case 10: return kCGBlendModeDestinationAtop;
    case 11: return kCGBlendModeXOR;
    case 12: return kCGBlendModePlusLighter;
    case 13: return kCGBlendModeMultiply;
    case 14: return kCGBlendModeScreen;
    case 15: return kCGBlendModeOverlay;
    case 16: return kCGBlendModeDarken;
    case 17: return kCGBlendModeLighten;
    default: return kCGBlendModeNormal;
    }
}

/* Set up the context for one draw with this paint: colour, stroke, blend, shadow. Returns false when nothing would show. */
/* area: user-space bounds of what the draw can touch (CGRectNull when not known); a colour filter's layer need be no bigger */
static bool paint_begin(CGContextRef c, const int32_t *p, bool *layered, CGRect area)
{
    *layered = false;
    if (p[P_XFER] == 2) return false;                               /* DST: leaves the destination as it is */
    CGContextSaveGState(c);
    uint32_t col = (uint32_t)p[P_COLOR];
    CGColorRef cc = color_of(col, 1);
    CGContextSetFillColorWithColor(c, cc);
    CGContextSetStrokeColorWithColor(c, cc);
    CGColorRelease(cc);
    CGContextSetShouldAntialias(c, (p[P_FLAGS] & PF_AA) != 0);
    float sw = pf(p, P_STROKE);
    CGContextSetLineWidth(c, sw > 0 ? sw : 1.0f);    /* hairline: one pixel */
    CGContextSetLineCap(c, p[P_CAP] == 1 ? kCGLineCapRound : p[P_CAP] == 2 ? kCGLineCapSquare : kCGLineCapButt);
    CGContextSetLineJoin(c, p[P_JOIN] == 1 ? kCGLineJoinRound : p[P_JOIN] == 2 ? kCGLineJoinBevel : kCGLineJoinMiter);
    CGContextSetMiterLimit(c, pf(p, P_MITER) > 0 ? pf(p, P_MITER) : 4);
    CGContextSetInterpolationQuality(c, (p[P_FLAGS] & PF_FILTER) ? kCGInterpolationDefault : kCGInterpolationNone);
    if (pf(p, P_SHRAD) > 0) {
        CGColorRef sc = color_of((uint32_t)p[P_SHCOL], 1);
        CGContextSetShadowWithColor(c, CGSizeMake(pf(p, P_SHDX), -pf(p, P_SHDY)), pf(p, P_SHRAD), sc);
        CGColorRelease(sc);
    }
    if (p[P_CFMODE] >= 0) {
        /* a colour filter: the draw goes into a layer, then the filter colour is laid over it with its mode. The layer covers
           only what the draw can reach (and its shadow), not the whole clip: one offscreen of the screen's size per tinted icon
           was most of a frame's drawing */
        if (pf(p, P_SHRAD) > 0) area = CGRectNull;     /* a shadow is laid in device space: the layer stays the clip's */
        if (!CGRectIsNull(area) && !CGRectIsInfinite(area)) area = CGRectInset(area, -2, -2);
        if (pr_on()) { g_pr_cflayers++; g_pr_cfpx += (uint64_t)pr_area(c, CGRectIsInfinite(area) ? CGRectNull : area); }
        if (!CGRectIsNull(area) && !CGRectIsInfinite(area) && area.size.width > 0 && area.size.height > 0) CGContextBeginTransparencyLayerWithRect(c, area, NULL);
        else CGContextBeginTransparencyLayer(c, NULL);
        *layered = true;
    } else CGContextSetBlendMode(c, blend_of(p[P_XFER]));
    return true;
}
/* What was drawn, as a clip: MULTIPLY's filter colour is laid only over it (Android keeps the drawing's alpha, Sa*Da; CoreGraphics's
   multiply would fill the whole area -- Telegram's tinted wordmark came out a solid block). */
typedef void (*clip_fn)(CGContextRef c, const void *ctx);
static void paint_end_clip(CGContextRef c, const int32_t *p, bool layered, CGRect area, clip_fn clip, const void *ctx);
static void paint_end(CGContextRef c, const int32_t *p, bool layered, CGRect area) { paint_end_clip(c, p, layered, area, NULL, NULL); }
static void paint_end_clip(CGContextRef c, const int32_t *p, bool layered, CGRect area, clip_fn clip, const void *ctx)
{
    if (layered) {
        CGColorRef fc = color_of((uint32_t)p[P_CFCOLOR], 1);
        CGContextSetFillColorWithColor(c, fc);
        CGColorRelease(fc);
        CGContextSetShadowWithColor(c, CGSizeZero, 0, NULL);
        int m = p[P_CFMODE];
        CGContextSetBlendMode(c, m == 3 ? kCGBlendModeNormal : blend_of(m));
        if (m == 13 && clip) { CGContextSaveGState(c); clip(c, ctx); CGContextFillRect(c, CGRectInset(area, -2, -2)); CGContextRestoreGState(c); }
        else CGContextFillRect(c, CGRectInset(area, -2, -2));
        CGContextEndTransparencyLayer(c);
    }
    CGContextRestoreGState(c);
}

struct path_clip { CGPathRef path; bool even_odd; int style; };
static void clip_path(CGContextRef c, const void *ctx)
{
    const struct path_clip *pc = ctx;
    CGContextAddPath(c, pc->path);
    if (pc->style == 1) { CGContextReplacePathWithStrokedPath(c); CGContextClip(c); }
    else if (pc->even_odd) CGContextEOClip(c); else CGContextClip(c);
}
struct text_clip { CTLineRef line; CGFloat x, y; };
static void clip_text(CGContextRef c, const void *ctx)
{
    const struct text_clip *tc = ctx;
    CGContextSetTextDrawingMode(c, kCGTextClip);
    CGContextSetTextPosition(c, tc->x, tc->y);
    CTLineDraw(tc->line, c);
}
struct image_clip { CGImageRef img; CGAffineTransform t; CGRect r; };
static void clip_image(CGContextRef c, const void *ctx)
{
    const struct image_clip *ic = ctx;
    CGContextConcatCTM(c, ic->t);
    CGContextClipToMask(c, ic->r, ic->img);
    CGContextConcatCTM(c, CGAffineTransformInvert(ic->t));
}

/* Draw the path now in the context with this paint (fill, stroke or both; through the shader when there is one). */
static void draw_path(CGContextRef c, CGPathRef path, const int32_t *p, gshader *sh, bool even_odd)
{
    bool layered;
    int style = p[P_STYLE];
    CGRect area = CGPathGetBoundingBox(path);
    area = CGRectInset(area, -pf(p, P_STROKE), -pf(p, P_STROKE));
    /* a stroke's miter joins reach out up to miter x half its width */
    float sw = pf(p, P_STROKE) > 0 ? pf(p, P_STROKE) : 1, mt = pf(p, P_MITER) > 1 ? pf(p, P_MITER) : 1;
    CGRect reach = style != 0 ? CGRectInset(CGPathGetBoundingBox(path), -sw * mt - 1, -sw * mt - 1) : area;
    if (!paint_begin(c, p, &layered, reach)) return;
    float alpha = (float)((uint32_t)p[P_COLOR] >> 24) / 255.0f;
    struct path_clip pc = { path, even_odd, style };
    if (sh) {
        CGContextSaveGState(c);
        CGContextAddPath(c, path);
        if (style == 1) { CGContextReplacePathWithStrokedPath(c); CGContextClip(c); }
        else if (even_odd) CGContextEOClip(c); else CGContextClip(c);
        shader_fill(c, sh, alpha);
        CGContextRestoreGState(c);
        if (style == 2) {
            CGContextSaveGState(c);
            CGContextAddPath(c, path); CGContextReplacePathWithStrokedPath(c); CGContextClip(c);
            shader_fill(c, sh, alpha);
            CGContextRestoreGState(c);
        }
    } else {
        CGContextAddPath(c, path);
        CGContextDrawPath(c, style == 1 ? kCGPathStroke : style == 2 ? (even_odd ? kCGPathEOFillStroke : kCGPathFillStroke) : (even_odd ? kCGPathEOFill : kCGPathFill));
    }
    paint_end_clip(c, p, layered, area, clip_path, &pc);
}

/* ---- Path, as husk.Gfx streams it: op codes and their floats */
enum { OP_MOVE, OP_LINE, OP_QUAD, OP_CUBIC, OP_CLOSE, OP_ARC, OP_RECT, OP_OVAL, OP_RRECT, OP_TRANSFORM, OP_RMOVE, OP_RLINE, OP_RQUAD, OP_RCUBIC, OP_RRECT8 };

static void add_rrect8(CGMutablePathRef p, const CGAffineTransform *t, float l, float tp, float r, float b, const float *rad, bool ccw)
{
    /* corners: top-left, top-right, bottom-right, bottom-left, each (rx, ry), as Android's addRoundRect(float[]) */
    float w = r - l, h = b - tp;
    float rx[4], ry[4];
    /* as Skia's SkRRect: a corner with a zero radius is square, and radii too large for a side are all scaled by one factor so
       each side's two fit (a radius larger than the height makes a pill, not an ellipse: Material buttons, Picsart) */
    for (int i = 0; i < 4; i++) {
        rx[i] = fmaxf(rad[2 * i], 0); ry[i] = fmaxf(rad[2 * i + 1], 0);
        if (rx[i] == 0 || ry[i] == 0) rx[i] = ry[i] = 0;
    }
    float sc = 1;
    if (rx[0] + rx[1] > w) sc = fminf(sc, w / (rx[0] + rx[1]));
    if (rx[3] + rx[2] > w) sc = fminf(sc, w / (rx[3] + rx[2]));
    if (ry[0] + ry[3] > h) sc = fminf(sc, h / (ry[0] + ry[3]));
    if (ry[1] + ry[2] > h) sc = fminf(sc, h / (ry[1] + ry[2]));
    if (w <= 0 || h <= 0) sc = 0;
    for (int i = 0; i < 4; i++) { rx[i] *= sc; ry[i] *= sc; }
    const float k = 0.5522847f;
    (void)ccw;
    CGPathMoveToPoint(p, t, l + rx[0], tp);
    CGPathAddLineToPoint(p, t, r - rx[1], tp);
    CGPathAddCurveToPoint(p, t, r - rx[1] + rx[1] * k, tp, r, tp + ry[1] - ry[1] * k, r, tp + ry[1]);
    CGPathAddLineToPoint(p, t, r, b - ry[2]);
    CGPathAddCurveToPoint(p, t, r, b - ry[2] + ry[2] * k, r - rx[2] + rx[2] * k, b, r - rx[2], b);
    CGPathAddLineToPoint(p, t, l + rx[3], b);
    CGPathAddCurveToPoint(p, t, l + rx[3] - rx[3] * k, b, l, b - ry[3] + ry[3] * k, l, b - ry[3]);
    CGPathAddLineToPoint(p, t, l, tp + ry[0]);
    CGPathAddCurveToPoint(p, t, l, tp + ry[0] - ry[0] * k, l + rx[0] - rx[0] * k, tp, l + rx[0], tp);
    CGPathCloseSubpath(p);
}

static void add_arc(CGMutablePathRef p, float l, float t, float r, float b, float start, float sweep, bool move)
{
    float cx = (l + r) / 2, cy = (t + b) / 2, rx = (r - l) / 2, ry = (b - t) / 2;
    if (rx <= 0 || ry <= 0) return;
    CGAffineTransform m = CGAffineTransformMakeTranslation(cx, cy);
    m = CGAffineTransformScale(m, rx, ry);
    double a0 = start * M_PI / 180, a1 = (start + sweep) * M_PI / 180;
    CGPoint s = CGPointApplyAffineTransform(CGPointMake(cos(a0), sin(a0)), m);
    if (move || CGPathIsEmpty(p)) CGPathMoveToPoint(p, NULL, s.x, s.y);
    else CGPathAddLineToPoint(p, NULL, s.x, s.y);
    if (fabsf(sweep) >= 360) {
        CGPathAddEllipseInRect(p, NULL, CGRectMake(l, t, r - l, b - t));
        CGPathMoveToPoint(p, NULL, s.x, s.y);
        return;
    }
    CGPathAddRelativeArc(p, &m, 0, 0, 1, a0, a1 - a0);
}

static CGPathRef build_path(const float *f, int n)
{
    CGMutablePathRef p = CGPathCreateMutable();
    float lx = 0, ly = 0;                       /* the last point, for the relative ops */
    for (int i = 0; i < n; ) {
        int op = (int)f[i++];
        switch (op) {
        case OP_MOVE: CGPathMoveToPoint(p, NULL, f[i], f[i + 1]); lx = f[i]; ly = f[i + 1]; i += 2; break;
        case OP_RMOVE: lx += f[i]; ly += f[i + 1]; CGPathMoveToPoint(p, NULL, lx, ly); i += 2; break;
        case OP_LINE: case OP_RLINE: {
            float x = f[i], y = f[i + 1]; if (op == OP_RLINE) { x += lx; y += ly; }
            if (CGPathIsEmpty(p)) CGPathMoveToPoint(p, NULL, 0, 0);
            CGPathAddLineToPoint(p, NULL, x, y); lx = x; ly = y; i += 2; break; }
        case OP_QUAD: case OP_RQUAD: {
            float ox = op == OP_RQUAD ? lx : 0, oy = op == OP_RQUAD ? ly : 0;
            if (CGPathIsEmpty(p)) CGPathMoveToPoint(p, NULL, 0, 0);
            CGPathAddQuadCurveToPoint(p, NULL, f[i] + ox, f[i + 1] + oy, f[i + 2] + ox, f[i + 3] + oy);
            lx = f[i + 2] + ox; ly = f[i + 3] + oy; i += 4; break; }
        case OP_CUBIC: case OP_RCUBIC: {
            float ox = op == OP_RCUBIC ? lx : 0, oy = op == OP_RCUBIC ? ly : 0;
            if (CGPathIsEmpty(p)) CGPathMoveToPoint(p, NULL, 0, 0);
            CGPathAddCurveToPoint(p, NULL, f[i] + ox, f[i + 1] + oy, f[i + 2] + ox, f[i + 3] + oy, f[i + 4] + ox, f[i + 5] + oy);
            lx = f[i + 4] + ox; ly = f[i + 5] + oy; i += 6; break; }
        case OP_CLOSE: if (!CGPathIsEmpty(p)) { CGPathCloseSubpath(p); CGPoint c = CGPathGetCurrentPoint(p); lx = (float)c.x; ly = (float)c.y; } break;
        case OP_ARC: add_arc(p, f[i], f[i + 1], f[i + 2], f[i + 3], f[i + 4], f[i + 5], f[i + 6] != 0); { CGPoint c = CGPathGetCurrentPoint(p); lx = (float)c.x; ly = (float)c.y; } i += 7; break;
        case OP_RECT: {
            float l = f[i], t = f[i + 1], r = f[i + 2], b = f[i + 3];
            if (f[i + 4] != 0) { CGPathMoveToPoint(p, NULL, l, t); CGPathAddLineToPoint(p, NULL, l, b); CGPathAddLineToPoint(p, NULL, r, b); CGPathAddLineToPoint(p, NULL, r, t); CGPathCloseSubpath(p); }
            else CGPathAddRect(p, NULL, CGRectMake(fminf(l, r), fminf(t, b), fabsf(r - l), fabsf(b - t)));
            lx = l; ly = t; i += 5; break; }
        case OP_OVAL: CGPathAddEllipseInRect(p, NULL, CGRectMake(f[i], f[i + 1], f[i + 2] - f[i], f[i + 3] - f[i + 1])); i += 5; break;
        case OP_RRECT: { float rad[8] = { f[i + 4], f[i + 5], f[i + 4], f[i + 5], f[i + 4], f[i + 5], f[i + 4], f[i + 5] };
            add_rrect8(p, NULL, f[i], f[i + 1], f[i + 2], f[i + 3], rad, f[i + 6] != 0); i += 7; break; }
        case OP_RRECT8: add_rrect8(p, NULL, f[i], f[i + 1], f[i + 2], f[i + 3], f + i + 4, f[i + 12] != 0); i += 13; break;
        case OP_TRANSFORM: {
            CGAffineTransform m = CGAffineTransformMake(f[i], f[i + 3], f[i + 1], f[i + 4], f[i + 2], f[i + 5]);
            CGMutablePathRef q = CGPathCreateMutableCopyByTransformingPath(p, &m);
            CGPathRelease(p); p = q;
            CGPoint c = CGPointApplyAffineTransform(CGPointMake(lx, ly), m); lx = (float)c.x; ly = (float)c.y;
            i += 6; break; }
        default: i = n; break;
        }
    }
    return p;
}

/* ================================================================== text */

static CFStringRef cfstr(jobj *s, int start, int end)
{
    int32_t n = 0;
    const uint16_t *u = s ? tl_dvm_string_chars(s, &n) : NULL;
    if (!u) return CFStringCreateWithCharacters(NULL, NULL, 0);
    if (start < 0) start = 0;
    if (end > n || end < 0) end = n;
    if (end < start) end = start;
    return CFStringCreateWithCharacters(NULL, u + start, end - start);
}

static CTLineRef make_line(CFStringRef str, const int32_t *p, gface *g)
{
    CTFontRef f = sized(g, pf(p, P_TEXTSIZE));
    float ls = pf(p, P_LSPACE) * pf(p, P_TEXTSIZE);
    CFNumberRef kern = CFNumberCreate(NULL, kCFNumberFloatType, &ls);
    const void *k[] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, kCTKernAttributeName };
    const void *v[] = { f, kCFBooleanTrue, kern };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, ls != 0 ? 3 : 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, str, attrs);
    CTLineRef line = CTLineCreateWithAttributedString(as);
    CFRelease(as); CFRelease(attrs); CFRelease(kern); CFRelease(f);
    return line;
}

static float line_width(CTLineRef line, const int32_t *p)
{
    return (float)CTLineGetTypographicBounds(line, NULL, NULL, NULL) * (pf(p, P_SCALEX) > 0 ? pf(p, P_SCALEX) : 1);
}

/*
 * Android's text gamma. Skia, as Android builds it (SK_GAMMA_APPLY_TO_A8, SK_GAMMA_EXPONENT 1.4, SK_GAMMA_CONTRAST 0), corrects a
 * glyph's coverage for the luminance of the text's colour before it is blended (SkMaskGamma's pre-blend): light text on a dark
 * background gets more ink, as it would blended in linear light, dark text on light a little less. CoreGraphics blends the raw
 * coverage, so light text came out thinner than on a phone. Text is drawn here into a coverage mask, the mask is put through
 * Skia's table for the colour's luminance (one of 8 levels, as Skia keeps them), and the paint is filled through it.
 */
static uint8_t g_tgamma[8][256];
static void tgamma_build(void)
{
    const float g = 1.4f;
    for (int i = 0; i < 8; i++) {
        int si = (i << 5) | (i << 2) | (i >> 1);                       /* sk_t_scale255<3> */
        float src = si / 255.0f, lsrc = powf(src, g);
        float dst = 1.0f - src, ldst = powf(dst, g);
        for (int k = 0; k < 256; k++) {
            float a = k / 255.0f, r;
            if (fabsf(src - dst) < 1.0f / 256.0f) r = a;
            else {
                float lin = lsrc * a + (1.0f - a) * ldst;
                float out = powf(lin, 1.0f / g);
                r = (out - dst) / (src - dst);
            }
            int v = (int)lrintf(r * 255.0f);
            g_tgamma[i][k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
}

typedef struct tmask {
    CGImageRef img;                 /* device-gray coverage, gamma-corrected */
    double k[4];                    /* the device transform it was made for (its linear part) */
    int fx, fy, lum, rx, ry, w, h;  /* quarter-pixel phase of the origin, gamma level; where it lies from the origin's pixel */
} tmask;
static void tmask_free(tmask *t) { if (t) { if (t->img) CGImageRelease(t->img); free(t); } }

/* text drawn through a gamma-corrected mask; false when it cannot be (then it is drawn as it is) */
static bool draw_line_masked(CGContextRef c, CTLineRef line, float x, float y, CGRect area, CGTextDrawingMode mode, float lw,
                             const int32_t *p, tmask **cache)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, tgamma_build);
    CGAffineTransform T = CGContextGetUserSpaceToDeviceSpaceTransform(c);
    CGPoint o = CGPointApplyAffineTransform(CGPointMake(x, y), T);
    if (!isfinite(o.x) || !isfinite(o.y)) return false;
    double ix = floor(o.x), iy = floor(o.y);
    int fx = (int)lrint((o.x - ix) * 4), fy = (int)lrint((o.y - iy) * 4);
    if (fx == 4) { fx = 0; ix += 1; }
    if (fy == 4) { fy = 0; iy += 1; }
    uint32_t col = (uint32_t)p[P_COLOR];
    int lum = (int)((((col >> 16) & 255) * 54 + ((col >> 8) & 255) * 183 + (col & 255) * 19) >> 8) >> 5;

    tmask *t = cache ? __atomic_exchange_n(cache, (tmask *)NULL, __ATOMIC_ACQ_REL) : NULL;  /* taken while in use */
    if (t && (t->k[0] != T.a || t->k[1] != T.b || t->k[2] != T.c || t->k[3] != T.d || t->fx != fx || t->fy != fy || t->lum != lum)) {
        tmask_free(t); t = NULL;
    }
    if (pr_on()) { if (t) g_pr_mask_kept++; else g_pr_mask_new++; }
    if (!t) {
        CGRect dr = CGRectApplyAffineTransform(area, T);
        dr = CGRectOffset(dr, -ix, -iy);
        dr = CGRectIntegral(CGRectInset(dr, -1, -1));
        if (CGRectIsNull(dr) || dr.size.width < 1 || dr.size.height < 1 || dr.size.width * dr.size.height > 8.0 * 1024 * 1024
            || dr.size.width > 16384 || dr.size.height > 16384) return false;
        int w = (int)dr.size.width, h = (int)dr.size.height;
        uint8_t *px = calloc((size_t)w * h, 1);
        if (!px) return false;
        CGColorSpaceRef gs = CGColorSpaceCreateDeviceGray();
        CGContextRef m = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w, gs, (CGBitmapInfo)kCGImageAlphaNone);
        CGColorSpaceRelease(gs);
        if (!m) { free(px); return false; }
        /* the device transform, with the origin at its quarter-pixel phase and the mask's corner at (0, 0) */
        CGAffineTransform Tm = T;
        Tm.tx += (ix + fx / 4.0 - o.x) - dr.origin.x - ix;
        Tm.ty += (iy + fy / 4.0 - o.y) - dr.origin.y - iy;
        CGContextConcatCTM(m, Tm);
        CGContextSetShouldAntialias(m, (p[P_FLAGS] & PF_AA) != 0);
        CGContextSetShouldSmoothFonts(m, false);
        CGContextSetGrayFillColor(m, 1, 1);
        CGContextSetGrayStrokeColor(m, 1, 1);
        float sx = pf(p, P_SCALEX) > 0 ? pf(p, P_SCALEX) : 1, skew = pf(p, P_SKEWX);
        CGContextSetTextMatrix(m, CGAffineTransformMake(sx, 0, -skew, -1, 0, 0));
        CGContextSetTextDrawingMode(m, mode);
        CGContextSetLineWidth(m, lw);
        CGContextSetLineJoin(m, kCGLineJoinRound);
        CGContextSetTextPosition(m, x, y);
        CTLineDraw(line, m);
        const uint8_t *lut = g_tgamma[lum];
        for (size_t i = 0, n = (size_t)w * h; i < n; i++) px[i] = lut[px[i]];
        CGImageRef img = CGBitmapContextCreateImage(m);
        CGContextRelease(m);
        free(px);
        if (!img) return false;
        t = calloc(1, sizeof(*t));
        if (!t) { CGImageRelease(img); return false; }
        t->img = img; t->k[0] = T.a; t->k[1] = T.b; t->k[2] = T.c; t->k[3] = T.d;
        t->fx = fx; t->fy = fy; t->lum = lum; t->rx = (int)dr.origin.x; t->ry = (int)dr.origin.y; t->w = w; t->h = h;
    }
    CGRect r = CGRectMake(ix + t->rx, iy + t->ry, t->w, t->h);
    CGContextSaveGState(c);
    CGContextConcatCTM(c, CGAffineTransformInvert(T));
    CGContextClipToMask(c, r, t->img);
    CGContextFillRect(c, r);
    CGContextRestoreGState(c);
    if (cache) { tmask *old = __atomic_exchange_n(cache, t, __ATOMIC_ACQ_REL); tmask_free(old); }
    else tmask_free(t);
    return true;
}

/* a line laid out (make_line), drawn: a recording keeps the line, so text is shaped once however often it is replayed */
static void draw_line(gcanvas *v, CTLineRef line, float x, float y, const int32_t *p, gshader *sh, tmask **cache)
{
    float w = line_width(line, p);
    if (p[P_ALIGN] == 1) x -= w / 2;
    else if (p[P_ALIGN] == 2) x -= w;
    CGContextRef c = v->c;
    bool layered;
    CGFloat asc0 = 0, desc0 = 0;
    CTLineGetTypographicBounds(line, &asc0, &desc0, NULL);
    float ts0 = pf(p, P_TEXTSIZE), lw0 = pf(p, P_STROKE) > ts0 / 24 ? pf(p, P_STROKE) : ts0 / 24;
    float mg0 = ts0 / 2 + 2 + fabsf(pf(p, P_SKEWX)) * ts0 + lw0;
    float sx0 = pf(p, P_SCALEX) > 1 ? pf(p, P_SCALEX) : 1;
    /* what the glyphs can reach: past their advance and line (italics, accents), stretched by text scale-x */
    CGRect reach = CGRectMake(x - mg0, y - (float)asc0 - mg0, w * sx0 + 2 * mg0, (float)(asc0 + desc0) + 2 * mg0);
    if (paint_begin(c, p, &layered, reach)) {
        float sx = pf(p, P_SCALEX) > 0 ? pf(p, P_SCALEX) : 1, skew = pf(p, P_SKEWX);
        CGContextSetTextMatrix(c, CGAffineTransformMake(sx, 0, -skew, -1, 0, 0));
        int style = p[P_STYLE];
        bool bold = (p[P_FLAGS] & PF_FAKEBOLD) != 0;
        CGTextDrawingMode mode = kCGTextFill;
        float lw = 0;
        if (bold || style != 0) {
            lw = style != 0 ? pf(p, P_STROKE) : pf(p, P_TEXTSIZE) / 24;
            mode = style == 1 ? kCGTextStroke : kCGTextFillStroke;
        } else {
            /* Android's glyph rasteriser (FreeType hinting + Skia's text contrast) gives stems more ink than
               CoreText does on iOS, where text otherwise looks thin: darken stems with a thin outline in the
               fill colour. It is a share of the em, as stems are, so text has the same weight at every resolution
               (a fixed 0.6 px made 3x text thinner than 2x): 2.2% of the em up to 60 px, down to 1% at 160 px and up,
               as FreeType's darkening tapers off for large text */
            CGSize d = CGContextConvertSizeToDeviceSpace(c, CGSizeMake(1, 0));
            float scale = (float)hypot(d.width, d.height); if (scale <= 0) scale = 1;
            float tsd = pf(p, P_TEXTSIZE) * scale;
            float k = tsd <= 60 ? 0.022f : tsd >= 160 ? 0.010f : 0.022f - (tsd - 60) * (0.012f / 100);
            float dark = tsd * k;
            if (dark > 0.05f) { lw = dark / scale; mode = kCGTextFillStroke; }
        }
        CGContextSetLineWidth(c, lw > 0 ? lw : 1);
        CGContextSetLineJoin(c, kCGLineJoinRound);
        CGContextSetTextDrawingMode(c, mode);
        CGFloat asc = 0, desc = 0;
        CTLineGetTypographicBounds(line, &asc, &desc, NULL);
        CGRect area = CGRectMake(x - 2, y - asc - 2, w + 4, asc + desc + 4);
        if (sh) {
            CGContextSaveGState(c);
            CGContextSetTextDrawingMode(c, kCGTextClip);
            CGContextSetTextPosition(c, x, y);
            CTLineDraw(line, c);
            shader_fill(c, sh, (float)((uint32_t)p[P_COLOR] >> 24) / 255.0f);
            CGContextRestoreGState(c);
        } else {
            /* the mask covers what glyphs reach past their advance and line (italics, accents) */
            float ts = pf(p, P_TEXTSIZE), mg = ts / 2 + 2 + fabsf(skew) * ts + lw;
            CGRect marea = CGRectMake(x - mg, y - (float)asc - mg, w + 2 * mg, (float)(asc + desc) + 2 * mg);
            bool masked = pf(p, P_SHRAD) <= 0 && !getenv("TL_TEXT_GAMMA_OFF")
                          && draw_line_masked(c, line, x, y, marea, mode, lw, p, cache);
            if (!masked) {
                CGContextSetTextPosition(c, x, y);
                CTLineDraw(line, c);
            }
        }
        if (p[P_FLAGS] & (PF_UNDERLINE | PF_STRIKE)) {
            float ts = pf(p, P_TEXTSIZE), th = ts / 18 > 1 ? ts / 18 : 1;
            if (p[P_FLAGS] & PF_UNDERLINE) CGContextFillRect(c, CGRectMake(x, y + ts / 9, w, th));
            if (p[P_FLAGS] & PF_STRIKE) CGContextFillRect(c, CGRectMake(x, y - ts * 0.3f, w, th));
        }
        struct text_clip tcl = { line, x, y };
        paint_end_clip(c, p, layered, area, clip_text, &tcl);
    }
}

/* ================================================================== the natives (husk.Gfx) */

#define NAT(fn) static bool fn(jobj *self, const jvalue *a, jvalue *ret)
static jvalue J(int64_t j) { jvalue v; v.j = j; return v; }
static jvalue Ii(int32_t i) { jvalue v; v.j = (uint32_t)i; return v; }
static jvalue Ff(float f) { jvalue v; v.j = 0; v.f = f; return v; }
static jvalue Ll(void *p) { jvalue v; v.j = 0; v.l = p; return v; }
#define H(T, k) ((T *)(uintptr_t)a[k].j)
static void *arr_data(jobj *x) { return x && x->kind == TL_K_PRIM_ARRAY ? x->arr.data : NULL; }
static uint32_t arr_len(jobj *x) { return x && x->kind == TL_K_PRIM_ARRAY ? x->arr.len : 0; }

/* ---- Bitmap */
NAT(G_bmNew) { (void)self; *ret = J((int64_t)(uintptr_t)bm_new(a[0].i, a[1].i)); return true; }
NAT(G_bmFree) { (void)self; (void)ret; bm_free(H(gbitmap, 0)); return true; }
NAT(G_bmErase)
{
    (void)self; (void)ret;
    gbitmap *b = H(gbitmap, 0);
    if (!b) return true;
    uint8_t px[4]; from_argb(px, (uint32_t)a[1].i);
    uint32_t v; memcpy(&v, px, 4);
    uint32_t *d = (uint32_t *)b->px;
    size_t n = (size_t)b->w * b->h;
    if (!v) memset(d, 0, n * 4); else for (size_t i = 0; i < n; i++) d[i] = v;
    return true;
}
NAT(G_bmGetPixel)
{
    (void)self;
    gbitmap *b = H(gbitmap, 0); int x = a[1].i, y = a[2].i;
    *ret = Ii(b && x >= 0 && y >= 0 && x < b->w && y < b->h ? (int32_t)to_argb(b->px + (size_t)y * b->stride + (size_t)x * 4) : 0);
    return true;
}
NAT(G_bmSetPixel)
{
    (void)self; (void)ret;
    gbitmap *b = H(gbitmap, 0); int x = a[1].i, y = a[2].i;
    if (b && x >= 0 && y >= 0 && x < b->w && y < b->h) from_argb(b->px + (size_t)y * b->stride + (size_t)x * 4, (uint32_t)a[3].i);
    return true;
}
/* (long bm, int[] px, int offset, int stride, int x, int y, int w, int h, boolean set) */
NAT(G_bmPixels)
{
    (void)self; (void)ret;
    gbitmap *b = H(gbitmap, 0);
    int32_t *px = arr_data(a[1].l); uint32_t len = arr_len(a[1].l);
    int off = a[2].i, stride = a[3].i, x = a[4].i, y = a[5].i, w = a[6].i, h = a[7].i;
    bool set = a[8].z;
    if (!b || !px || x < 0 || y < 0 || x + w > b->w || y + h > b->h) return dvm_throw("java/lang/IllegalArgumentException", "pixels out of bounds");
    for (int r = 0; r < h; r++) {
        int64_t base = off + (int64_t)r * stride;
        if (base < 0 || base + w > len) return dvm_throw("java/lang/ArrayIndexOutOfBoundsException", "pixels");
        uint8_t *row = b->px + (size_t)(y + r) * b->stride + (size_t)x * 4;
        for (int k = 0; k < w; k++) {
            if (set) from_argb(row + 4 * k, (uint32_t)px[base + k]);
            else px[base + k] = (int32_t)to_argb(row + 4 * k);
        }
    }
    return true;
}
/* raw premultiplied bytes, for copyPixelsToBuffer / copyPixelsFromBuffer (long bm, byte[] or a buffer's address, boolean set) */
NAT(G_bmRaw)
{
    (void)self; (void)ret;
    gbitmap *b = H(gbitmap, 0);
    uint8_t *d = (uint8_t *)(uintptr_t)a[1].j;
    if (!b || !d) return true;
    if (a[2].z) memcpy(b->px, d, b->stride * (size_t)b->h); else memcpy(d, b->px, b->stride * (size_t)b->h);
    return true;
}
NAT(G_bmAddress) { (void)self; gbitmap *b = H(gbitmap, 0); *ret = J(b ? (int64_t)(uintptr_t)b->px : 0); return true; }

/* (byte[] data, int offset, int length, int sample, int[] outWH, boolean boundsOnly) -> long */
NAT(G_bmDecode)
{
    (void)self;
    uint8_t *d = arr_data(a[0].l); uint32_t len = arr_len(a[0].l);
    int off = a[1].i, n = a[2].i, sample = a[3].i;
    int32_t *wh = arr_data(a[4].l);
    *ret = J(0);
    if (!d || off < 0 || n <= 0 || (uint32_t)off + (uint32_t)n > len) return true;
    CFDataRef data = CFDataCreate(NULL, d + off, n);
    CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
    CFRelease(data);
    if (!src) return true;
    if (a[5].z) {
        CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, NULL);
        if (props && wh) {
            int w = 0, h = 0;
            CFNumberRef nw = CFDictionaryGetValue(props, kCGImagePropertyPixelWidth), nh = CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
            if (nw) CFNumberGetValue(nw, kCFNumberIntType, &w);
            if (nh) CFNumberGetValue(nh, kCFNumberIntType, &h);
            wh[0] = w / (sample > 1 ? sample : 1); wh[1] = h / (sample > 1 ? sample : 1);
        }
        if (props) CFRelease(props);
        CFRelease(src);
        return true;
    }
    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    if (!img) return true;
    gbitmap *b = bm_from_image(img, sample);
    CGImageRelease(img);
    if (b && wh) { wh[0] = b->w; wh[1] = b->h; }
    *ret = J((int64_t)(uintptr_t)b);
    return true;
}
/* (long bm, int format 0 jpeg 1 png 2 webp, int quality) -> byte[] */
NAT(G_bmCompress)
{
    (void)self;
    gbitmap *b = H(gbitmap, 0);
    *ret = Ll(NULL);
    if (!b) return true;
    CGImageRef img = bm_image(b);
    CFMutableDataRef out = CFDataCreateMutable(NULL, 0);
    CFStringRef type = a[1].i == 0 ? CFSTR("public.jpeg") : CFSTR("public.png");
    CGImageDestinationRef dst = CGImageDestinationCreateWithData(out, type, 1, NULL);
    if (dst) {
        float q = a[2].i / 100.0f;
        CFNumberRef qn = CFNumberCreate(NULL, kCFNumberFloatType, &q);
        const void *k[] = { kCGImageDestinationLossyCompressionQuality }; const void *v[] = { qn };
        CFDictionaryRef opt = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CGImageDestinationAddImage(dst, img, opt);
        CGImageDestinationFinalize(dst);
        CFRelease(opt); CFRelease(qn); CFRelease(dst);
        jobj *arr = tl_jni_new_prim_array('B', (uint32_t)CFDataGetLength(out));
        memcpy(arr->arr.data, CFDataGetBytePtr(out), (size_t)CFDataGetLength(out));
        *ret = Ll(arr);
    }
    CFRelease(out);
    CGImageRelease(img);
    return true;
}
/* (long src, int x, int y, int w, int h, float[] matrix or null, boolean filter) -> long: a new bitmap of the region, transformed */
NAT(G_bmCopy)
{
    (void)self;
    gbitmap *s = H(gbitmap, 0);
    int x = a[1].i, y = a[2].i, w = a[3].i, h = a[4].i;
    float *m = arr_data(a[5].l);
    *ret = J(0);
    if (!s || w <= 0 || h <= 0) return true;
    CGAffineTransform t = m ? CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]) : CGAffineTransformIdentity;
    CGRect box = CGRectApplyAffineTransform(CGRectMake(0, 0, w, h), t);
    int nw = (int)lrint(box.size.width), nh = (int)lrint(box.size.height);
    gbitmap *d = bm_new(nw > 0 ? nw : 1, nh > 0 ? nh : 1);
    if (!d) return true;
    CGImageRef full = bm_image(s);
    CGImageRef sub = CGImageCreateWithImageInRect(full, CGRectMake(x, y, w, h));
    CGContextRef c = d->ctx;
    CGContextSaveGState(c);
    CGContextTranslateCTM(c, 0, d->h); CGContextScaleCTM(c, 1, -1);           /* y down */
    CGContextTranslateCTM(c, -box.origin.x, -box.origin.y);
    CGContextConcatCTM(c, t);
    CGContextSetInterpolationQuality(c, a[6].z ? kCGInterpolationHigh : kCGInterpolationNone);
    CGContextTranslateCTM(c, 0, h); CGContextScaleCTM(c, 1, -1);
    CGContextDrawImage(c, CGRectMake(0, 0, w, h), sub);
    CGContextRestoreGState(c);
    CGImageRelease(sub); CGImageRelease(full);
    *ret = J((int64_t)(uintptr_t)d);
    return true;
}

/* ================================================================== RuntimeShader (AGSL, on the GPU) */

/* Run the shader over w x h pixels: pixel (x, y) is its main() at m * (x + 0.5, y + 0.5). The child content_idx, when there is
   content, reads those pixels (a RenderEffect's input: transparent outside them, filtered); the other children are what the app
   set (bitmaps, gradients). */
static bool rt_run_locked(const gshader *s, const gbitmap *content, int content_idx, uint8_t *out, int w, int h, size_t stride, const float m[6]);
/* one at a time: the pipeline is made on first use, and the screen is drawn in bands on several threads */
static bool rt_run(const gshader *s, const gbitmap *content, int content_idx, uint8_t *out, int w, int h, size_t stride, const float m[6])
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    bool ok = rt_run_locked(s, content, content_idx, out, w, h, stride, m);
    pthread_mutex_unlock(&lock);
    return ok;
}
static bool rt_run_locked(const gshader *s, const gbitmap *content, int content_idx, uint8_t *out, int w, int h, size_t stride, const float m[6])
{
    grt *rt = s ? s->rt : NULL;
    if (!rt || !rt->prog || !rt->prog->info || !rt->prog->info->msl) return false;
    gprog *g = rt->prog;
    if (!g->pso) {
        if (g->failed) return false;
        char err[1024] = "";
        g->pso = agsl_pipeline(g->info->msl, err, sizeof(err));
        if (!g->pso) { g->failed = true; tl_log_line("agsl: a RuntimeShader did not compile for Metal (it draws nothing): %s", err); return false; }
    }
    const agsl_info *in = g->info;
    agsl_cdesc cd[16];
    memset(cd, 0, sizeof(cd));
    uint8_t *pix = NULL; size_t npix = 0;
    float *stops = NULL; int nstops = 0;
    for (int k = 0; k < in->nc && k < 16; k++) {
        agsl_cdesc *d = &cd[k];
        d->m[0] = 1; d->m[4] = 1;
        if (in->c[k].kind != AGSL_CHILD_SHADER) continue;
        if (k == content_idx && content) {
            size_t bytes = content->stride * (size_t)content->h;
            uint8_t *np = realloc(pix, npix + bytes);
            if (!np) continue;
            pix = np;
            memcpy(pix + npix, content->px, bytes);
            d->kind = AGSL_C_IMAGE; d->tile = 3; d->filter = 1;
            d->w = content->w; d->h = content->h; d->stride = (int)(content->stride / 4); d->off = (int)(npix / 4);
            npix += bytes;
            continue;
        }
        const gshader *c = rt->child[k];
        if (!c) continue;
        CGAffineTransform inv = CGAffineTransformInvert(c->local);
        d->m[0] = (float)inv.a; d->m[1] = (float)inv.c; d->m[2] = (float)inv.tx; d->m[3] = (float)inv.b; d->m[4] = (float)inv.d; d->m[5] = (float)inv.ty;
        d->tile = c->tile;
        if (c->kind == SH_BITMAP && c->image && CGImageGetBitsPerPixel(c->image) == 32 && CGImageGetBytesPerRow(c->image) % 4 == 0) {
            CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(c->image));
            if (!data) continue;
            size_t bytes = (size_t)CFDataGetLength(data);
            uint8_t *np = realloc(pix, npix + bytes);
            if (np) {
                pix = np;
                memcpy(pix + npix, CFDataGetBytePtr(data), bytes);
                d->kind = AGSL_C_IMAGE; d->filter = 1;
                d->w = c->iw; d->h = c->ih; d->stride = (int)(CGImageGetBytesPerRow(c->image) / 4); d->off = (int)(npix / 4);
                npix += bytes;
            }
            CFRelease(data);
        } else if ((c->kind == SH_LINEAR || c->kind == SH_RADIAL || c->kind == SH_SWEEP) && c->ncolors > 0 && c->colors) {
            int n = c->ncolors;
            float *ns = realloc(stops, sizeof(float) * 4 * (size_t)(nstops + 2 * n));
            if (!ns) continue;
            stops = ns;
            for (int i = 0; i < n; i++) {
                uint32_t col = c->colors[i];
                float *q = stops + 4 * (nstops + i);
                q[0] = ((col >> 16) & 255) / 255.0f; q[1] = ((col >> 8) & 255) / 255.0f; q[2] = (col & 255) / 255.0f; q[3] = (col >> 24) / 255.0f;
                float *pp = stops + 4 * (nstops + n + i);
                pp[0] = c->pos ? c->pos[i] : (n == 1 ? 0 : (float)i / (n - 1)); pp[1] = pp[2] = pp[3] = 0;
            }
            d->kind = c->kind == SH_LINEAR ? AGSL_C_LINEAR : c->kind == SH_RADIAL ? AGSL_C_RADIAL : AGSL_C_SWEEP;
            d->n = n; d->stop0 = nstops;
            nstops += 2 * n;
            d->g[0] = c->x0; d->g[1] = c->y0; d->g[2] = c->kind == SH_LINEAR ? c->x1 : c->r; d->g[3] = c->y1;
        }
    }
    bool ok = agsl_run(g->pso, rt->u, in->nfloats, cd, in->nc, pix, npix, stops, nstops, out, w, h, stride, m);
    free(pix); free(stops);
    return ok;
}
/* a paint's RuntimeShader: run over the pixels the clip covers, put there 1:1 (the context is in the shader's coordinates) */
static void rt_fill(CGContextRef c, const gshader *s)
{
    CGRect box = CGContextGetClipBoundingBox(c);
    if (CGRectIsNull(box) || CGRectIsEmpty(box)) return;
    CGRect dev = CGContextConvertRectToDeviceSpace(c, box);
    double x0 = floor(dev.origin.x), y0 = floor(dev.origin.y), x1 = ceil(dev.origin.x + dev.size.width), y1 = ceil(dev.origin.y + dev.size.height);
    int w = (int)(x1 - x0), h = (int)(y1 - y0);
    if (w <= 0 || h <= 0 || (int64_t)w * h > 4096 * 4096) return;
    CGAffineTransform inv = CGAffineTransformInvert(CGContextGetCTM(c));
    /* output row 0 is the top: device y1, y up */
    CGAffineTransform t = CGAffineTransformConcat(CGAffineTransformMake(1, 0, 0, -1, x0, y1), inv);
    float m[6] = { (float)t.a, (float)t.c, (float)t.tx, (float)t.b, (float)t.d, (float)t.ty };
    gbitmap *o = bm_new(w, h);
    if (!o) return;
    if (rt_run(s, NULL, -1, o->px, w, h, o->stride, m)) {
        CGImageRef img = bm_image(o);
        if (img) {
            CGContextSaveGState(c);
            CGContextConcatCTM(c, inv);
            CGContextSetInterpolationQuality(c, kCGInterpolationNone);
            CGContextDrawImage(c, CGRectMake(x0, y0, w, h), img);
            CGContextRestoreGState(c);
            CGImageRelease(img);
        }
    }
    bm_free(o);
}

/* ================================================================== display lists (RenderNode, Picture) */
/*
 * Android records what a RenderNode's (or a Picture's) canvas draws and replays it each time the node is drawn; so does Husk. A
 * recording canvas keeps the calls, with copies of what they use -- the paint, the shader as it was, the path as a CGPath, the
 * text laid out, the bitmap's pixels as they were -- and tracks the matrix and the clip, so that getMatrix, getClipBounds and
 * quickReject answer as on Android. Recording is cheap; the drawing happens where the node is drawn, and only what falls in the
 * clip there is drawn (a blur source the size of the screen, drawn under a small piece of glass, costs that piece).
 *
 * A node drawn in another's recording is kept by reference: its properties and content when the outer one is drawn are what
 * show, as on Android. A node's RenderEffect (blur, colour filter, offset, and chains of them) is applied to its content drawn
 * in a layer of the node's own size, as HWUI does (so a node recorded small and drawn scaled up is blurred small, as apps that
 * downsample their blur sources expect).
 */
typedef struct gnode gnode;
typedef struct geffect geffect;
enum { DL_SAVE, DL_LAYER, DL_RESTORE, DL_RESTORETO, DL_MATRIX, DL_CLIPRECT, DL_CLIPPATH, DL_COLOR, DL_RECT, DL_PATH, DL_IMAGE, DL_IMAGEM, DL_TEXT, DL_NODE };
typedef struct dlop {
    uint8_t kind, flag;
    int32_t i, j;
    float f[8];
    CGRect bb;                      /* what a draw may touch, in its own coordinates; CGRectNull: anywhere */
    gshader *sh;
    CGPathRef path;
    CGImageRef img;
    CTLineRef line;
    struct tmask *tm;               /* DL_TEXT: its coverage, gamma-corrected, kept for the next replay (draw_line) */
    gnode *node;
    int32_t p[P_COUNT];             /* the paint, for the draws */
} dlop;
typedef struct gdl { dlop *ops; int n, cap; } gdl;

enum { FX_BLUR, FX_CMATRIX, FX_CMODE, FX_OFFSET, FX_CHAIN, FX_NONE, FX_RUNTIME };
struct geffect {
    atomic_int refs;
    int kind;
    float a, b;                     /* the blur's radii, the offset */
    int tile, color, mode;
    float cm[20];
    geffect *in, *in2;              /* the input (applied first); a chain's outer (in) and inner (in2) */
    gshader *rt;                    /* FX_RUNTIME: the shader as it was, and which of its children is the content */
    int content;
};

struct gnode {
    atomic_int refs;
    gdl *dl;
    float l, t, w, h;
    CGAffineTransform m;            /* translation, scale, rotation about the pivot, the animation matrix */
    bool ident, clip_bounds, has_clip;
    CGRect clip;
    float alpha;
    CGPathRef outline;              /* clipped to when clipToOutline */
    int layer_alpha, layer_mode;    /* the layer paint's */
    geffect *fx;
    gbitmap *fx_bm;                 /* the layer the effect is applied in, kept from frame to frame */
    uint64_t fx_frame;              /* the screen frame fx_bm was made for (drawn in bands, each band uses it) */
    float fx_dx, fx_dy;             /* and the offset the effect gave it */
};

typedef struct grec {
    gnode *node;
    gdl *dl;
    int depth;
    CGAffineTransform m;            /* the matrix, and the clip's bounds in the recording's coordinates */
    CGRect clip;
    struct { CGAffineTransform m; CGRect clip; } *st;
    int stcap;
} grec;

static void shader_free(gshader *s)
{
    if (!s) return;
    if (s->grad) CGGradientRelease(s->grad);
    if (s->image) CGImageRelease(s->image);
    rt_free(s->rt);
    free(s->colors); free(s->pos); free(s);
}
/* the shader as it is now: a recording keeps it so, whatever is done to the Java one later (a new local matrix each frame) */
static gshader *shader_copy(const gshader *s)
{
    if (!s) return NULL;
    gshader *c = malloc(sizeof(*c));
    *c = *s;
    if (c->grad) CGGradientRetain(c->grad);
    if (c->image) CGImageRetain(c->image);
    if (s->colors && s->ncolors > 0) { c->colors = malloc(sizeof(uint32_t) * (size_t)s->ncolors); memcpy(c->colors, s->colors, sizeof(uint32_t) * (size_t)s->ncolors); }
    else c->colors = NULL;
    if (s->pos && s->ncolors > 0) { c->pos = malloc(sizeof(float) * (size_t)s->ncolors); memcpy(c->pos, s->pos, sizeof(float) * (size_t)s->ncolors); }
    else c->pos = NULL;
    c->rt = rt_copy(s->rt);
    return c;
}

static void fx_unref(geffect *e)
{
    if (!e || atomic_fetch_sub(&e->refs, 1) != 1) return;
    fx_unref(e->in); fx_unref(e->in2);
    shader_free(e->rt);
    free(e);
}
static geffect *fx_ref(geffect *e) { if (e) atomic_fetch_add(&e->refs, 1); return e; }

static void dl_free(gdl *d);
static void node_unref(gnode *n)
{
    if (!n || atomic_fetch_sub(&n->refs, 1) != 1) return;
    dl_free(n->dl);
    if (n->outline) CGPathRelease(n->outline);
    fx_unref(n->fx);
    bm_free(n->fx_bm);
    free(n);
}
static gnode *node_ref(gnode *n) { if (n) atomic_fetch_add(&n->refs, 1); return n; }
static gnode *node_new(void)
{
    gnode *n = calloc(1, sizeof(*n));
    atomic_init(&n->refs, 1);
    n->m = CGAffineTransformIdentity; n->ident = true; n->alpha = 1; n->layer_alpha = 255; n->layer_mode = 3;
    return n;
}

static void dl_free(gdl *d)
{
    if (!d) return;
    for (int k = 0; k < d->n; k++) {
        dlop *o = &d->ops[k];
        shader_free(o->sh);
        if (o->path) CGPathRelease(o->path);
        if (o->img) CGImageRelease(o->img);
        if (o->line) CFRelease(o->line);
        tmask_free(o->tm);
        node_unref(o->node);
    }
    free(d->ops);
    free(d);
}
static dlop *dl_add(grec *r, int kind)
{
    gdl *d = r->dl;
    if (d->n == d->cap) {
        int cap = d->cap ? d->cap * 2 : 64;
        dlop *ops = realloc(d->ops, sizeof(dlop) * (size_t)cap);
        if (!ops) return NULL;
        d->ops = ops; d->cap = cap;
    }
    dlop *o = &d->ops[d->n++];
    memset(o, 0, offsetof(dlop, p));
    o->kind = (uint8_t)kind;
    o->bb = CGRectNull;
    return o;
}
static void rec_push(grec *r)
{
    if (r->depth >= r->stcap) {
        int cap = r->stcap ? r->stcap * 2 : 16;
        void *st = realloc(r->st, sizeof(*r->st) * (size_t)cap);
        if (!st) return;
        r->st = st; r->stcap = cap;
    }
    r->st[r->depth].m = r->m; r->st[r->depth].clip = r->clip;
    r->depth++;
}
static void rec_pop(grec *r)
{
    if (r->depth <= 0) return;
    r->depth--;
    r->m = r->st[r->depth].m; r->clip = r->st[r->depth].clip;
}
/* the clip's bounds in the current coordinates, as CGContextGetClipBoundingBox gives them for a context */
static CGRect rec_local_clip(grec *r)
{
    if (CGRectIsNull(r->clip) || CGRectIsEmpty(r->clip)) return CGRectZero;
    double det = r->m.a * r->m.d - r->m.b * r->m.c;
    if (fabs(det) < 1e-12) return CGRectZero;
    return CGRectApplyAffineTransform(r->clip, CGAffineTransformInvert(r->m));
}
static void rec_clip(grec *r, CGRect local)
{
    CGRect d = CGRectApplyAffineTransform(CGRectStandardize(local), r->m);
    r->clip = CGRectIntersection(r->clip, d);
    if (CGRectIsNull(r->clip)) r->clip = CGRectZero;
}
static void rec_free(grec *r)
{
    if (!r) return;
    dl_free(r->dl);
    node_unref(r->node);
    free(r->st);
    free(r);
}

/* what a draw with this paint may touch beyond its geometry: the stroke, the miter, the shadow */
static CGRect paint_bounds(CGRect r, const int32_t *p)
{
    float s = 1;
    if (p[P_STYLE] != 0) s += pf(p, P_STROKE) / 2 * (p[P_JOIN] == 0 ? fmaxf(pf(p, P_MITER), 1) : 1) + pf(p, P_STROKE);
    r = CGRectInset(CGRectStandardize(r), -s, -s);
    if (pf(p, P_SHRAD) > 0) {
        float k = pf(p, P_SHRAD) * 3 + 1;
        CGRect sr = CGRectInset(CGRectOffset(r, pf(p, P_SHDX), pf(p, P_SHDY)), -k, -k);
        r = CGRectUnion(r, sr);
    }
    return r;
}

/* ---- the canvas operations, on a context (also what a recording replays) */
static void ex_matrix(gcanvas *v, const float *m, bool set)
{
    CGAffineTransform t = CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]);
    if (set) {
        CGAffineTransform cur = CGContextGetCTM(v->c);
        CGContextConcatCTM(v->c, CGAffineTransformInvert(cur));
        CGContextConcatCTM(v->c, CGAffineTransformConcat(t, v->base));
    } else CGContextConcatCTM(v->c, t);
}
static bool ex_clip_rect(gcanvas *v, CGRect r, int op)
{
    if (op == 0) {
        CGRect all = CGContextGetClipBoundingBox(v->c);
        CGContextAddRect(v->c, CGRectInset(all, -1, -1));
        CGContextAddRect(v->c, r);
        CGContextEOClip(v->c);
    } else CGContextClipToRect(v->c, r);
    return !CGRectIsEmpty(CGContextGetClipBoundingBox(v->c));
}
static bool ex_clip_path(gcanvas *v, CGPathRef p, bool even_odd, int op)
{
    if (op == 0) {
        CGRect all = CGContextGetClipBoundingBox(v->c);
        CGContextAddRect(v->c, CGRectInset(all, -1, -1));
        CGContextAddPath(v->c, p);
        CGContextEOClip(v->c);
    } else {
        CGContextAddPath(v->c, p);
        if (even_odd) CGContextEOClip(v->c); else CGContextClip(v->c);
    }
    return !CGRectIsEmpty(CGContextGetClipBoundingBox(v->c));
}
static void ex_color(gcanvas *v, uint32_t color, int mode)
{
    CGContextRef c = v->c;
    CGContextSaveGState(c);
    CGRect all = CGContextGetClipBoundingBox(c);
    if (mode == 0) CGContextClearRect(c, all);
    else {
        CGColorRef col = color_of(color, 1);
        CGContextSetFillColorWithColor(c, col);
        CGColorRelease(col);
        CGContextSetBlendMode(c, blend_of(mode));
        CGContextFillRect(c, all);
    }
    CGContextRestoreGState(c);
}
static void ex_rect(gcanvas *v, CGRect r, const int32_t *p, gshader *sh)
{
    if (!sh && p[P_STYLE] == 0 && p[P_CFMODE] < 0 && pf(p, P_SHRAD) <= 0 && p[P_XFER] == 3) {
        /* the common case, without a path */
        CGContextSaveGState(v->c);
        CGColorRef cc = color_of((uint32_t)p[P_COLOR], 1);
        CGContextSetFillColorWithColor(v->c, cc);
        CGColorRelease(cc);
        CGContextSetShouldAntialias(v->c, (p[P_FLAGS] & PF_AA) != 0);
        CGContextFillRect(v->c, r);
        CGContextRestoreGState(v->c);
        return;
    }
    CGPathRef path = CGPathCreateWithRect(r, NULL);
    draw_path(v->c, path, p, sh, false);
    CGPathRelease(path);
}
/* q: the paint, with PF_FILTER set when there was none */
static void ex_image(gcanvas *v, CGImageRef full, float sl, float st, float sr, float sb, float dl, float dt, float dr, float db, const int32_t *q)
{
    float bw = (float)CGImageGetWidth(full), bh = (float)CGImageGetHeight(full);
    bool whole = sl == 0 && st == 0 && sr == bw && sb == bh;
    CGImageRef img = whole ? full : CGImageCreateWithImageInRect(full, CGRectMake(sl, st, sr - sl, sb - st));
    CGContextRef c = v->c;
    bool layered;
    if (img && paint_begin(c, q, &layered, CGRectStandardize(CGRectMake(dl, dt, dr - dl, db - dt)))) {
        CGContextSetFillColorWithColor(c, CGColorGetConstantColor(kCGColorBlack));
        CGContextSetAlpha(c, (float)((uint32_t)q[P_COLOR] >> 24) / 255.0f);
        CGContextSaveGState(c);
        CGContextTranslateCTM(c, dl, db); CGContextScaleCTM(c, 1, -1);
        CGContextDrawImage(c, CGRectMake(0, 0, dr - dl, db - dt), img);
        CGContextRestoreGState(c);
        struct image_clip icl = { img, CGAffineTransformMake(1, 0, 0, -1, dl, db), CGRectMake(0, 0, dr - dl, db - dt) };
        paint_end_clip(c, q, layered, CGRectMake(dl, dt, dr - dl, db - dt), clip_image, &icl);
    }
    if (img && !whole) CGImageRelease(img);
}
static void ex_image_m(gcanvas *v, CGImageRef img, const float *m, const int32_t *q)
{
    float bw = (float)CGImageGetWidth(img), bh = (float)CGImageGetHeight(img);
    CGAffineTransform t = CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]);
    CGContextRef c = v->c;
    bool layered;
    if (paint_begin(c, q, &layered, CGRectApplyAffineTransform(CGRectMake(0, 0, bw, bh), t))) {
        CGContextSetAlpha(c, (float)((uint32_t)q[P_COLOR] >> 24) / 255.0f);
        CGContextSaveGState(c);
        CGContextConcatCTM(c, t);
        CGContextTranslateCTM(c, 0, bh); CGContextScaleCTM(c, 1, -1);
        CGContextDrawImage(c, CGRectMake(0, 0, bw, bh), img);
        CGContextRestoreGState(c);
        struct image_clip icl = { img, CGAffineTransformConcat(CGAffineTransformMake(1, 0, 0, -1, 0, bh), t), CGRectMake(0, 0, bw, bh) };
        paint_end_clip(c, q, layered, CGRectApplyAffineTransform(CGRectMake(0, 0, bw, bh), t), clip_image, &icl);
    }
}

/* ---- RenderEffect, on the pixels of a node's layer */
static int blur_box(float radius)
{
    /* Android's radius is turned into a Gaussian's sigma as HWUI does (Blur::convertRadiusToSigma); three box blurs of this
       width make that Gaussian (the SVG filter spec's approximation) */
    float sigma = radius > 0 ? 0.57735f * radius + 0.5f : 0;
    if (sigma < 0.6f) return 1;
    int d = (int)floorf(sigma * 3 * sqrtf(2 * (float)M_PI) / 4 + 0.5f);
    return d < 1 ? 1 : (d | 1);
}
static void fx_blur(gbitmap *b, float rx, float ry, int tile)
{
    int kw = blur_box(rx), kh = blur_box(ry);
    if (kw <= 1 && kh <= 1) return;
    vImage_Buffer src = { b->px, (vImagePixelCount)b->h, (vImagePixelCount)b->w, b->stride };
    vImage_Buffer tmp = { malloc(b->stride * (size_t)b->h), (vImagePixelCount)b->h, (vImagePixelCount)b->w, b->stride };
    if (!tmp.data) return;
    Pixel_8888 clear = { 0, 0, 0, 0 };
    /* CLAMP (and REPEAT, MIRROR) carry the edge on; DECAL is transparent outside */
    vImage_Flags fl = tile == 3 ? kvImageBackgroundColorFill : kvImageEdgeExtend;
    vImageBoxConvolve_ARGB8888(&src, &tmp, NULL, 0, 0, (uint32_t)kh, (uint32_t)kw, clear, fl);
    vImageBoxConvolve_ARGB8888(&tmp, &src, NULL, 0, 0, (uint32_t)kh, (uint32_t)kw, clear, fl);
    vImageBoxConvolve_ARGB8888(&src, &tmp, NULL, 0, 0, (uint32_t)kh, (uint32_t)kw, clear, fl);
    memcpy(b->px, tmp.data, b->stride * (size_t)b->h);
    free(tmp.data);
}
/* Android's 4x5 colour matrix, on unpremultiplied colours (offsets in 0..255) */
static void fx_cmatrix(gbitmap *b, const float *m)
{
    bool premul_ok = m[3] == 0 && m[8] == 0 && m[13] == 0 && m[4] == 0 && m[9] == 0 && m[14] == 0 &&
                     m[15] == 0 && m[16] == 0 && m[17] == 0 && m[18] == 1 && m[19] == 0;
    if (premul_ok) {
        /* alpha untouched and no offsets: the same matrix works on premultiplied colours, in one pass of vImage. Its matrix is
           applied as out[i] = sum_j in[j] * M[j*4+i] / divisor, on the bytes in memory order (R G B A here) */
        int16_t mm[16];
        for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
            float v = j < 3 && i < 3 ? m[i * 5 + j] : (i == j ? 1.0f : 0.0f);
            float s = v * 256.0f;
            mm[j * 4 + i] = (int16_t)lrintf(fmaxf(-32768.0f, fminf(32767.0f, s)));
        }
        vImage_Buffer buf = { b->px, (vImagePixelCount)b->h, (vImagePixelCount)b->w, b->stride };
        vImageMatrixMultiply_ARGB8888(&buf, &buf, mm, 256, NULL, NULL, kvImageNoFlags);
        /* colour above alpha is not premultiplied any more: clamp it */
        for (int y = 0; y < b->h; y++) {
            uint8_t *row = b->px + (size_t)y * b->stride;
            for (int x = 0; x < b->w; x++) {
                uint8_t *q = row + 4 * x, a = q[3];
                if (q[0] > a) q[0] = a;
                if (q[1] > a) q[1] = a;
                if (q[2] > a) q[2] = a;
            }
        }
        return;
    }
    for (int y = 0; y < b->h; y++) {
        uint8_t *row = b->px + (size_t)y * b->stride;
        for (int x = 0; x < b->w; x++) {
            uint8_t *q = row + 4 * x;
            float a = q[3], r = q[0], g = q[1], bl = q[2];
            if (a > 0 && a < 255) { r = r * 255 / a; g = g * 255 / a; bl = bl * 255 / a; }
            float o[4];
            for (int i = 0; i < 4; i++) o[i] = m[i * 5] * r + m[i * 5 + 1] * g + m[i * 5 + 2] * bl + m[i * 5 + 3] * a + m[i * 5 + 4];
            float na = fmaxf(0, fminf(255, o[3]));
            for (int i = 0; i < 3; i++) q[i] = (uint8_t)lrintf(fmaxf(0, fminf(255, o[i])) * na / 255);
            q[3] = (uint8_t)lrintf(na);
        }
    }
}
static void fx_cmode(gbitmap *b, uint32_t color, int mode)
{
    CGContextRef c = b->ctx;
    CGContextSaveGState(c);
    CGColorRef col = color_of(color, 1);
    CGContextSetFillColorWithColor(c, col);
    CGColorRelease(col);
    CGContextSetBlendMode(c, blend_of(mode));
    CGContextFillRect(c, CGRectMake(0, 0, b->w, b->h));
    CGContextRestoreGState(c);
}
static void fx_apply(const geffect *e, gbitmap *b, float *dx, float *dy, int depth)
{
    if (!e || depth > 32) return;
    if (e->kind == FX_CHAIN) {
        fx_apply(e->in2, b, dx, dy, depth + 1);
        fx_apply(e->in, b, dx, dy, depth + 1);
        return;
    }
    fx_apply(e->in, b, dx, dy, depth + 1);
    switch (e->kind) {
    case FX_BLUR: fx_blur(b, e->a, e->b, e->tile); break;
    case FX_CMATRIX: fx_cmatrix(b, e->cm); break;
    case FX_CMODE: fx_cmode(b, (uint32_t)e->color, e->mode); break;
    case FX_OFFSET: *dx += e->a; *dy += e->b; break;
    case FX_RUNTIME: { const float id[6] = { 1, 0, 0, 0, 1, 0 }; rt_run(e->rt, b, e->content, b->px, b->w, b->h, b->stride, id); break; }
    default: break;
    }
}

/* ---- replaying */
static void node_draw(gcanvas *v, gnode *n);
static void dl_replay(gcanvas *v, const gdl *d)
{
    if (!d || !d->n) return;
    CGContextRef c = v->c;
    int base = v->depth;
    CGAffineTransform obase = v->base;
    v->base = CGContextGetCTM(c);           /* setMatrix in a recording is relative to where it is drawn */
    CGRect cb = CGRectNull;
    bool cbv = false;
    for (int k = 0; k < d->n; k++) {
        const dlop *o = &d->ops[k];
        if (o->kind >= DL_RECT && o->kind != DL_NODE && !CGRectIsNull(o->bb)) {
            if (!cbv) { cb = CGContextGetClipBoundingBox(c); cbv = true; }
            if (!CGRectIntersectsRect(cb, o->bb)) continue;      /* nothing of it would show */
        }
        if (o->kind < DL_COLOR || o->kind == DL_NODE) cbv = false;
        bool pr = o->kind != DL_NODE && pr_on();
        uint64_t t0 = pr ? pr_now() : 0;
        switch (o->kind) {
        case DL_SAVE: cv_save(v, false, 1, CGRectNull); break;
        case DL_LAYER: cv_save_mode(v, true, o->i / 255.0f, CGRectMake(o->f[0], o->f[1], o->f[2] - o->f[0], o->f[3] - o->f[1]), o->j); break;
        case DL_RESTORE: if (v->depth > base) cv_restore(v); break;
        case DL_RESTORETO: { int to = base + o->i - 1; while (v->depth > to && v->depth > base) cv_restore(v); break; }
        case DL_MATRIX: ex_matrix(v, o->f, o->flag != 0); break;
        case DL_CLIPRECT: ex_clip_rect(v, CGRectMake(o->f[0], o->f[1], o->f[2] - o->f[0], o->f[3] - o->f[1]), o->i); break;
        case DL_CLIPPATH: ex_clip_path(v, o->path, o->flag != 0, o->i); break;
        case DL_COLOR: ex_color(v, (uint32_t)o->i, o->j); break;
        case DL_RECT: ex_rect(v, CGRectMake(o->f[0], o->f[1], o->f[2] - o->f[0], o->f[3] - o->f[1]), o->p, o->sh); break;
        case DL_PATH: draw_path(c, o->path, o->p, o->sh, o->flag != 0); break;
        case DL_IMAGE: ex_image(v, o->img, o->f[0], o->f[1], o->f[2], o->f[3], o->f[4], o->f[5], o->f[6], o->f[7], o->p); break;
        case DL_IMAGEM: ex_image_m(v, o->img, o->f, o->p); break;
        case DL_TEXT: draw_line(v, o->line, o->f[0], o->f[1], o->p, o->sh, &o->tm); break;
        case DL_NODE: node_draw(v, o->node); break;
        }
        if (pr) {
            /* a layer's own begin and end are counted apart (cv_save_mode, cv_restore) and taken out here */
            int k = o->kind == DL_COLOR ? PR_COLOR : o->kind == DL_RECT ? PR_RECT : o->kind == DL_PATH ? PR_PATH : o->kind == DL_IMAGE ? PR_IMAGE
                  : o->kind == DL_IMAGEM ? PR_IMAGEM : o->kind == DL_TEXT ? PR_TEXT : o->kind >= DL_MATRIX ? PR_CLIP : -1;
            if (k >= 0) g_pr_ns[k] += pr_now() - t0;
        }
    }
    while (v->depth > base) cv_restore(v);
    v->base = obase;
}
/* the node's content in a layer of its size, the effect applied to the layer, the layer drawn where the node is */
/* Several bands of the screen can draw the same node at once: its layer is made once per frame, under this lock (recursive:
   a node's content can hold another node with an effect) */
static pthread_mutex_t g_fx_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static uint64_t g_frame_id;         /* non-zero while the screen's frame is drawn in bands */
static void node_draw_fx(gcanvas *v, gnode *n, float alpha)
{
    int w = (int)ceilf(n->w), h = (int)ceilf(n->h);
    if (w <= 0 || h <= 0) return;
    if ((int64_t)w * h > 4096 * 4096) { dl_replay(v, n->dl); return; }
    pthread_mutex_lock(&g_fx_lock);
    bool have = g_frame_id && n->fx_frame == g_frame_id && n->fx_bm && n->fx_bm->w == w && n->fx_bm->h == h;
    if (!have) {
        if (!n->fx_bm || n->fx_bm->w != w || n->fx_bm->h != h) {
            bm_free(n->fx_bm);
            n->fx_bm = bm_new(w, h);
            if (!n->fx_bm) { pthread_mutex_unlock(&g_fx_lock); return; }
        } else memset(n->fx_bm->px, 0, n->fx_bm->stride * (size_t)h);
        gcanvas *o = cv_new(n->fx_bm);
        dl_replay(o, n->dl);
        cv_free(o);
        bool pr = pr_on();
        uint64_t t0 = pr ? pr_now() : 0;
        n->fx_dx = 0; n->fx_dy = 0;
        fx_apply(n->fx, n->fx_bm, &n->fx_dx, &n->fx_dy, 0);
        n->fx_frame = g_frame_id;
        if (pr) g_pr_ns[PR_FX] += pr_now() - t0;
    }
    CGImageRef img = bm_image(n->fx_bm);
    float dx = n->fx_dx, dy = n->fx_dy;
    pthread_mutex_unlock(&g_fx_lock);
    if (!img) return;
    bool pr = pr_on();
    uint64_t t0 = pr ? pr_now() : 0;
    CGContextRef c = v->c;
    CGContextSaveGState(c);
    CGContextSetAlpha(c, alpha);
    CGContextSetBlendMode(c, blend_of(n->layer_mode));
    CGContextSetInterpolationQuality(c, kCGInterpolationDefault);   /* a layer drawn scaled is filtered, as a texture is */
    CGContextTranslateCTM(c, dx, dy + h); CGContextScaleCTM(c, 1, -1);
    CGContextDrawImage(c, CGRectMake(0, 0, w, h), img);
    CGContextRestoreGState(c);
    CGImageRelease(img);
    if (pr) g_pr_ns[PR_FX] += pr_now() - t0;
}
/* the nodes this thread is drawing: a node drawn inside itself stops there (per thread: bands draw the same node at once) */
static _Thread_local gnode *t_drawing[64];
static _Thread_local int t_ndrawing;
static void node_draw(gcanvas *v, gnode *n)
{
    if (!n || !n->dl || n->alpha <= 0 || t_ndrawing >= 64) return;
    for (int i = 0; i < t_ndrawing; i++) if (t_drawing[i] == n) return;
    CGContextRef c = v->c;
    t_drawing[t_ndrawing++] = n;
    cv_save(v, false, 1, CGRectNull);
    if (n->l != 0 || n->t != 0) CGContextTranslateCTM(c, n->l, n->t);
    if (!n->ident) CGContextConcatCTM(c, n->m);
    if (n->clip_bounds && (n->w > 0 || n->h > 0)) CGContextClipToRect(c, CGRectMake(0, 0, n->w, n->h));
    if (n->has_clip) CGContextClipToRect(c, n->clip);
    if (n->outline) { CGContextAddPath(c, n->outline); CGContextClip(c); }
    float alpha = n->alpha * (float)n->layer_alpha / 255.0f;
    if (!CGRectIsEmpty(CGContextGetClipBoundingBox(c))) {
        if (n->fx) node_draw_fx(v, n, alpha);
        else if (alpha < 1 || n->layer_mode != 3) {
            cv_save_mode(v, true, alpha, CGRectNull, n->layer_mode);
            dl_replay(v, n->dl);
            cv_restore(v);
        } else dl_replay(v, n->dl);
    }
    cv_restore(v);
    t_ndrawing--;
}

/* ---- recording: what each Canvas call keeps */
static dlop *rec_draw(grec *r, int kind, const int32_t *p, gshader *sh, CGRect geom)
{
    dlop *o = dl_add(r, kind);
    if (!o) return NULL;
    if (p) { memcpy(o->p, p, sizeof(o->p)); if (!CGRectIsNull(geom)) o->bb = paint_bounds(geom, p); }
    o->sh = shader_copy(sh);
    return o;
}
/* a shape: kept as its path, or drawn now */
static void cv_shape(gcanvas *v, CGPathRef path, const int32_t *p, gshader *sh, bool even_odd)
{
    if (v->rec) {
        dlop *o = rec_draw(v->rec, DL_PATH, p, sh, CGPathGetBoundingBox(path));
        if (!o) return;
        o->path = CGPathRetain(path);
        o->flag = even_odd;
        /* a path with a shader is filled through a clip of it; its bounds are the path's */
        return;
    }
    draw_path(v->c, path, p, sh, even_odd);
}

/* ---- Canvas */
NAT(G_cvNew) { (void)self; gbitmap *b = H(gbitmap, 0); *ret = J(b ? (int64_t)(uintptr_t)cv_new(b) : 0); return true; }
NAT(G_cvFree)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (v && v->rec && v->bm) { rec_free(v->rec); v->rec = NULL; }    /* the screen's, freed while recording a frame */
    if (v && v->rec) { rec_free(v->rec); free(v); return true; }
    cv_free(v);
    return true;
}
NAT(G_cvSave)
{
    (void)self;
    gcanvas *v = H(gcanvas, 0);
    if (v && v->rec) { rec_push(v->rec); dl_add(v->rec, DL_SAVE); *ret = Ii(v->rec->depth); return true; }   /* the count before it, as Android's */
    *ret = Ii(v ? cv_save(v, false, 1, CGRectNull) : 1);
    return true;
}
static int rec_layer(grec *r, CGRect b, int alpha, int mode)
{
    rec_push(r);
    dlop *o = dl_add(r, DL_LAYER);
    if (o) {
        o->f[0] = (float)b.origin.x; o->f[1] = (float)b.origin.y; o->f[2] = (float)(b.origin.x + b.size.width); o->f[3] = (float)(b.origin.y + b.size.height);
        o->i = alpha; o->j = mode;
    }
    if (b.size.width > 0 && b.size.height > 0) rec_clip(r, b);
    return r->depth;                /* the save count before it, what restoreToCount takes */
}
/* (long, l, t, r, b, int alpha) */
NAT(G_cvSaveLayer)
{
    (void)self;
    gcanvas *v = H(gcanvas, 0);
    CGRect r = CGRectMake(a[1].f, a[2].f, a[3].f - a[1].f, a[4].f - a[2].f);
    if (v && v->rec) { *ret = Ii(rec_layer(v->rec, r, a[5].i, 3)); return true; }
    *ret = Ii(v ? cv_save(v, true, a[5].i / 255.0f, r) : 1);
    return true;
}
NAT(G_cvSaveLayerMode)
{
    (void)self;
    gcanvas *v = H(gcanvas, 0);
    CGRect r = CGRectMake(a[1].f, a[2].f, a[3].f - a[1].f, a[4].f - a[2].f);
    if (v && v->rec) { *ret = Ii(rec_layer(v->rec, r, a[5].i, a[6].i)); return true; }
    *ret = Ii(v ? cv_save_mode(v, true, a[5].i / 255.0f, r, a[6].i) : 1);
    return true;
}
NAT(G_cvRestore)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (v && v->rec) { if (v->rec->depth > 0) { rec_pop(v->rec); dl_add(v->rec, DL_RESTORE); } return true; }
    if (v) cv_restore(v);
    return true;
}
NAT(G_cvRestoreTo)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); int n = a[1].i;
    if (v && v->rec) {
        grec *r = v->rec;
        if (r->depth + 1 > n && r->depth > 0) {
            while (r->depth + 1 > n && r->depth > 0) rec_pop(r);
            dlop *o = dl_add(r, DL_RESTORETO);
            if (o) o->i = n < 1 ? 1 : n;
        }
        return true;
    }
    if (v) while (v->depth + 1 > n && v->depth > 0) cv_restore(v);
    return true;
}
NAT(G_cvSaveCount) { (void)self; gcanvas *v = H(gcanvas, 0); *ret = Ii(!v ? 1 : v->rec ? v->rec->depth + 1 : v->depth + 1); return true; }
/* (long, float[6] affine: sx kx tx ky sy ty, boolean set) */
NAT(G_cvMatrix)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); float *m = arr_data(a[1].l);
    if (!v || !m) return true;
    if (v->rec) {
        grec *r = v->rec;
        CGAffineTransform t = CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]);
        r->m = a[2].z ? t : CGAffineTransformConcat(t, r->m);
        dlop *o = dl_add(r, DL_MATRIX);
        if (o) { memcpy(o->f, m, sizeof(float) * 6); o->flag = a[2].z; }
        return true;
    }
    ex_matrix(v, m, a[2].z);
    return true;
}
NAT(G_cvGetMatrix)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); float *m = arr_data(a[1].l);
    if (!v || !m) return true;
    CGAffineTransform t = v->rec ? v->rec->m : CGAffineTransformConcat(CGContextGetCTM(v->c), CGAffineTransformInvert(v->base));
    m[0] = (float)t.a; m[1] = (float)t.c; m[2] = (float)t.tx; m[3] = (float)t.b; m[4] = (float)t.d; m[5] = (float)t.ty;
    return true;
}
/* (long, l, t, r, b, int op: 1 intersect, 0 difference) -> boolean */
NAT(G_cvClipRect)
{
    (void)self;
    gcanvas *v = H(gcanvas, 0);
    *ret = Ii(1);
    if (!v) return true;
    CGRect r = CGRectMake(a[1].f, a[2].f, a[3].f - a[1].f, a[4].f - a[2].f);
    if (v->rec) {
        grec *g = v->rec;
        dlop *o = dl_add(g, DL_CLIPRECT);
        if (o) { o->f[0] = a[1].f; o->f[1] = a[2].f; o->f[2] = a[3].f; o->f[3] = a[4].f; o->i = a[5].i; }
        if (a[5].i != 0) rec_clip(g, r);
        *ret = Ii(!CGRectIsEmpty(g->clip));
        return true;
    }
    *ret = Ii(ex_clip_rect(v, r, a[5].i));
    return true;
}
/* (long, float[] path, int n, int fill (1 even-odd), int op) */
NAT(G_cvClipPath)
{
    (void)self;
    gcanvas *v = H(gcanvas, 0); float *f = arr_data(a[1].l);
    *ret = Ii(1);
    if (!v || !f) return true;
    CGPathRef p = build_path(f, a[2].i);
    if (v->rec) {
        grec *g = v->rec;
        dlop *o = dl_add(g, DL_CLIPPATH);
        if (o) { o->path = CGPathRetain(p); o->flag = a[3].i == 1; o->i = a[4].i; }
        if (a[4].i != 0) rec_clip(g, CGPathIsEmpty(p) ? CGRectZero : CGPathGetPathBoundingBox(p));
        *ret = Ii(!CGRectIsEmpty(g->clip));
    } else *ret = Ii(ex_clip_path(v, p, a[3].i == 1, a[4].i));
    CGPathRelease(p);
    return true;
}
NAT(G_cvClipBounds)
{
    (void)self;
    gcanvas *v = H(gcanvas, 0); int32_t *o = arr_data(a[1].l);
    *ret = Ii(0);
    if (!v || !o) return true;
    CGRect r = v->rec ? rec_local_clip(v->rec) : CGContextGetClipBoundingBox(v->c);
    if (CGRectIsNull(r) || CGRectIsEmpty(r)) { o[0] = o[1] = o[2] = o[3] = 0; return true; }
    o[0] = (int32_t)floor(r.origin.x); o[1] = (int32_t)floor(r.origin.y);
    o[2] = (int32_t)ceil(r.origin.x + r.size.width); o[3] = (int32_t)ceil(r.origin.y + r.size.height);
    *ret = Ii(1);
    return true;
}
/* (long, int color, int mode) */
NAT(G_cvDrawColor)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v) return true;
    if (v->rec) { dlop *o = dl_add(v->rec, DL_COLOR); if (o) { o->i = a[1].i; o->j = a[2].i; } return true; }
    ex_color(v, (uint32_t)a[1].i, a[2].i);
    return true;
}
/* shapes: (long, l, t, r, b, [extra...], int[] paint, long shader) */
static void shape(gcanvas *v, CGPathRef p, jobj *paint, int64_t shader)
{
    cv_shape(v, p, paint_of(paint), (gshader *)(uintptr_t)shader, false);
}
NAT(G_cvDrawRect)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v) return true;
    CGRect r = CGRectMake(a[1].f, a[2].f, a[3].f - a[1].f, a[4].f - a[2].f);
    const int32_t *p = paint_of(a[5].l);
    gshader *sh = (gshader *)(uintptr_t)a[6].j;
    if (v->rec) {
        dlop *o = rec_draw(v->rec, DL_RECT, p, sh, r);
        if (o) { o->f[0] = a[1].f; o->f[1] = a[2].f; o->f[2] = a[3].f; o->f[3] = a[4].f; }
        return true;
    }
    ex_rect(v, r, p, sh);
    return true;
}
NAT(G_cvDrawRRect)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v) return true;
    float rad[8]; for (int i = 0; i < 8; i++) rad[i] = (i & 1) ? a[6].f : a[5].f;
    CGMutablePathRef p = CGPathCreateMutable();
    add_rrect8(p, NULL, a[1].f, a[2].f, a[3].f, a[4].f, rad, false);
    shape(v, p, a[7].l, a[8].j);
    CGPathRelease(p);
    return true;
}
NAT(G_cvDrawOval)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v) return true;
    CGPathRef p = CGPathCreateWithEllipseInRect(CGRectMake(a[1].f, a[2].f, a[3].f - a[1].f, a[4].f - a[2].f), NULL);
    shape(v, p, a[5].l, a[6].j);
    CGPathRelease(p);
    return true;
}
/* (long, l, t, r, b, float start, float sweep, boolean useCenter, int[] paint, long shader) */
NAT(G_cvDrawArc)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v) return true;
    CGMutablePathRef p = CGPathCreateMutable();
    float l = a[1].f, t = a[2].f, r = a[3].f, b = a[4].f;
    if (a[7].z) {
        CGPathMoveToPoint(p, NULL, (l + r) / 2, (t + b) / 2);
        add_arc(p, l, t, r, b, a[5].f, a[6].f, false);
        CGPathCloseSubpath(p);
    } else add_arc(p, l, t, r, b, a[5].f, a[6].f, true);
    shape(v, p, a[8].l, a[9].j);
    CGPathRelease(p);
    return true;
}
/* (long, float[] path, int n, int fill, int[] paint, long shader) */
NAT(G_cvDrawPath)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); float *f = arr_data(a[1].l);
    if (!v || !f) return true;
    CGPathRef p = build_path(f, a[2].i);
    cv_shape(v, p, paint_of(a[4].l), (gshader *)(uintptr_t)a[5].j, a[3].i == 1);
    CGPathRelease(p);
    return true;
}
/* (long, float[] pts, int offset, int count (floats), int[] paint, long shader, boolean points) */
NAT(G_cvDrawLines)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); float *f = arr_data(a[1].l);
    if (!v || !f) return true;
    int off = a[2].i, n = a[3].i;
    if (off < 0 || (uint32_t)(off + n) > arr_len(a[1].l)) return true;
    const int32_t *p = paint_of(a[4].l);
    int32_t q[P_COUNT]; memcpy(q, p, sizeof(q));
    q[P_STYLE] = 1;
    CGMutablePathRef path = CGPathCreateMutable();
    if (a[6].z) {
        float sw = pf(p, P_STROKE) > 0 ? pf(p, P_STROKE) : 1;
        q[P_STYLE] = 0;
        for (int i = off; i + 1 < off + n; i += 2) {
            if (p[P_CAP] == 1) CGPathAddEllipseInRect(path, NULL, CGRectMake(f[i] - sw / 2, f[i + 1] - sw / 2, sw, sw));
            else CGPathAddRect(path, NULL, CGRectMake(f[i] - sw / 2, f[i + 1] - sw / 2, sw, sw));
        }
    } else for (int i = off; i + 3 < off + n; i += 4) { CGPathMoveToPoint(path, NULL, f[i], f[i + 1]); CGPathAddLineToPoint(path, NULL, f[i + 2], f[i + 3]); }
    cv_shape(v, path, q, (gshader *)(uintptr_t)a[5].j, false);
    CGPathRelease(path);
    return true;
}
/* (long, long bm, sl, st, sr, sb, dl, dt, dr, db, int[] paint or null) */
NAT(G_cvDrawBitmap)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); gbitmap *b = H(gbitmap, 1);
    if (!v || !b) return true;
    const int32_t *p = paint_of(a[10].l);
    int32_t q[P_COUNT]; memcpy(q, p, sizeof(q));
    if (!a[10].l) q[P_FLAGS] |= PF_FILTER;
    float sl = a[2].f, st = a[3].f, sr = a[4].f, sb = a[5].f, dl = a[6].f, dt = a[7].f, dr = a[8].f, db = a[9].f;
    if (sr - sl <= 0 || sb - st <= 0 || dr - dl == 0 || db - dt == 0) return true;
    CGImageRef full = bm_image(b);
    if (!full) return true;
    if (v->rec) {
        dlop *o = rec_draw(v->rec, DL_IMAGE, q, NULL, CGRectMake(dl, dt, dr - dl, db - dt));
        if (o) { o->img = full; float f[8] = { sl, st, sr, sb, dl, dt, dr, db }; memcpy(o->f, f, sizeof(f)); }
        else CGImageRelease(full);
        return true;
    }
    ex_image(v, full, sl, st, sr, sb, dl, dt, dr, db, q);
    CGImageRelease(full);
    return true;
}
/* (long, long bm, float[6] matrix, int[] paint or null) */
NAT(G_cvDrawBitmapM)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); gbitmap *b = H(gbitmap, 1); float *m = arr_data(a[2].l);
    if (!v || !b || !m) return true;
    const int32_t *p = paint_of(a[3].l);
    int32_t q[P_COUNT]; memcpy(q, p, sizeof(q));
    if (!a[3].l) q[P_FLAGS] |= PF_FILTER;
    CGImageRef img = bm_image(b);
    if (!img) return true;
    if (v->rec) {
        CGAffineTransform t = CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]);
        dlop *o = rec_draw(v->rec, DL_IMAGEM, q, NULL, CGRectApplyAffineTransform(CGRectMake(0, 0, b->w, b->h), t));
        if (o) { o->img = img; memcpy(o->f, m, sizeof(float) * 6); }
        else CGImageRelease(img);
        return true;
    }
    ex_image_m(v, img, m, q);
    CGImageRelease(img);
    return true;
}
/* (long, String, int start, int end, float x, float y, int[] paint, long typeface, long shader) */
NAT(G_cvDrawText)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v || !a[1].l) return true;
    const int32_t *p = paint_of(a[6].l);
    gshader *sh = (gshader *)(uintptr_t)a[8].j;
    float x = a[4].f, y = a[5].f;
    CFStringRef str = cfstr(a[1].l, a[2].i, a[3].i);
    CTLineRef line = make_line(str, p, (gface *)(uintptr_t)a[7].j);
    CFRelease(str);
    if (v->rec) {
        float w = line_width(line, p), ts = pf(p, P_TEXTSIZE);
        float xa = p[P_ALIGN] == 1 ? x - w / 2 : p[P_ALIGN] == 2 ? x - w : x;
        CGFloat asc = 0, desc = 0;
        CTLineGetTypographicBounds(line, &asc, &desc, NULL);
        float m = ts / 2 + 2 + fabsf(pf(p, P_SKEWX)) * ts;      /* italics, glyphs past their advance, accents */
        CGRect bb = CGRectMake(xa - m, y - (float)asc - m, w + 2 * m, (float)(asc + desc) + 2 * m);
        dlop *o = rec_draw(v->rec, DL_TEXT, p, sh, bb);
        if (o) { o->line = line; o->f[0] = x; o->f[1] = y; }
        else CFRelease(line);
        return true;
    }
    draw_line(v, line, x, y, p, sh, NULL);
    CFRelease(line);
    return true;
}

/* ---- RenderNode and Picture: (rnNew) -> long node */
NAT(G_rnNew) { (void)self; (void)a; *ret = J((int64_t)(uintptr_t)node_new()); return true; }
NAT(G_rnFree) { (void)self; (void)ret; node_unref(H(gnode, 0)); return true; }
/* (long node, int w, int h) -> long canvas: a recording, which rnEnd puts in the node */
NAT(G_rnBegin)
{
    (void)self;
    gnode *n = H(gnode, 0);
    *ret = J(0);
    if (!n) return true;
    gcanvas *v = calloc(1, sizeof(*v));
    grec *r = calloc(1, sizeof(*r));
    r->node = node_ref(n);
    r->dl = calloc(1, sizeof(gdl));
    r->m = CGAffineTransformIdentity;
    int w = a[1].i > 0 ? a[1].i : 0, h = a[2].i > 0 ? a[2].i : 0;
    r->clip = CGRectMake(0, 0, w, h);
    v->rec = r;
    *ret = J((int64_t)(uintptr_t)v);
    return true;
}
/* (long canvas): the recording becomes the node's content; the canvas is freed */
NAT(G_rnEnd)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v || !v->rec) return true;
    grec *r = v->rec;
    gdl *old = r->node->dl;
    r->node->dl = r->dl;
    r->dl = NULL;
    rec_free(r);
    free(v);
    dl_free(old);
    return true;
}
NAT(G_rnDiscard)
{
    (void)self; (void)ret;
    gnode *n = H(gnode, 0);
    if (!n) return true;
    dl_free(n->dl); n->dl = NULL;
    bm_free(n->fx_bm); n->fx_bm = NULL;
    return true;
}
/* (long node, float[] props, float[] outline path or null, int n, long effect)
   props: left top width height, matrix (6: sx kx tx ky sy ty), identity, alpha, clipToBounds, has clip rect, clip l t r b,
   layer alpha, layer mode */
NAT(G_rnProps)
{
    (void)self; (void)ret;
    gnode *n = H(gnode, 0); float *f = arr_data(a[1].l);
    if (!n || !f || arr_len(a[1].l) < 20) return true;
    n->l = f[0]; n->t = f[1]; n->w = f[2]; n->h = f[3];
    n->m = CGAffineTransformMake(f[4], f[7], f[5], f[8], f[6], f[9]);
    n->ident = f[10] != 0;
    n->alpha = f[11];
    n->clip_bounds = f[12] != 0;
    n->has_clip = f[13] != 0;
    n->clip = CGRectMake(f[14], f[15], f[16] - f[14], f[17] - f[15]);
    n->layer_alpha = (int)f[18];
    n->layer_mode = (int)f[19];
    if (n->outline) { CGPathRelease(n->outline); n->outline = NULL; }
    float *op = arr_data(a[2].l);
    if (op) n->outline = build_path(op, a[3].i);
    geffect *fx = fx_ref(H(geffect, 4));
    fx_unref(n->fx);
    n->fx = fx;
    if (!fx && n->fx_bm) { bm_free(n->fx_bm); n->fx_bm = NULL; }
    return true;
}
/* (long canvas, long node): drawn now, or kept in a recording by reference */
NAT(G_rnDraw)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0); gnode *n = H(gnode, 1);
    if (!v || !n) return true;
    if (v->rec) {
        if (n == v->rec->node) return true;         /* a node drawn into its own recording */
        dlop *o = dl_add(v->rec, DL_NODE);
        if (o) o->node = node_ref(n);
        return true;
    }
    node_draw(v, n);
    return true;
}
/* ---- the screen's frame. The window's views draw into a recording of the whole frame (as Android's do, for its render
   thread); then the recording is drawn into the screen in horizontal bands, on every core at once. Each band is a context
   over its own rows of the same pixels, clipped to them, with the same transform the screen has: each pixel is drawn by one
   band, as it would have been by the one context (antialiasing, text and blending are worked out per pixel). The UI thread
   waits for the bands, so what the frame drew from (bitmaps, nodes) does not change under them. */
static uint64_t g_pr_bands_ns, g_pr_bands_n;
static uint64_t g_frame_seq;
struct band { gbitmap *bm; const gdl *d; int y0, y1; };
static void band_draw(void *ctx, size_t i)
{
    struct band *b = &((struct band *)ctx)[i];
    gbitmap *bm = b->bm;
    int hb = b->y1 - b->y0;
    if (hb <= 0) return;
    CGContextRef c = CGBitmapContextCreate(bm->px + (size_t)b->y0 * bm->stride, (size_t)bm->w, (size_t)hb, 8, bm->stride, rgb(),
                                           kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!c) return;
    gcanvas cv;
    memset(&cv, 0, sizeof(cv));
    cv.bm = bm; cv.c = c;
    CGContextSaveGState(c);
    CGContextTranslateCTM(c, 0, hb);
    CGContextScaleCTM(c, 1, -1);
    CGContextTranslateCTM(c, 0, -b->y0);       /* the band's rows are where they are on the screen */
    cv.base = CGContextGetCTM(c);
    CGContextSetTextMatrix(c, CGAffineTransformMakeScale(1, -1));
    dl_replay(&cv, b->d);
    while (cv.depth > 0) cv_restore(&cv);
    CGContextRestoreGState(c);
    CGContextRelease(c);
}
/* (long canvas): the screen's canvas keeps what the frame draws, from here to cvFrameEnd */
NAT(G_cvFrameBegin)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v || v->rec || !v->bm || v->depth != 0) return true;
    grec *r = calloc(1, sizeof(*r));
    if (!r) return true;
    r->dl = calloc(1, sizeof(gdl));
    if (!r->dl) { free(r); return true; }
    r->m = CGAffineTransformIdentity;
    r->clip = CGRectMake(0, 0, v->bm->w, v->bm->h);
    v->rec = r;
    return true;
}
/* (long canvas): the frame kept since cvFrameBegin, drawn into the screen's bitmap */
NAT(G_cvFrameEnd)
{
    (void)self; (void)ret;
    gcanvas *v = H(gcanvas, 0);
    if (!v || !v->rec || !v->bm) return true;
    grec *r = v->rec;
    v->rec = NULL;
    gdl *d = r->dl;
    r->dl = NULL;
    rec_free(r);
    if (d && d->n) {
        bool pr = pr_on();
        uint64_t t0 = pr ? pr_now() : 0;
        gbitmap *bm = v->bm;
        /* more bands than cores, so a core done with an empty band takes another (most of a screen's drawing is in a part of it) */
        static int ncpu;
        if (!ncpu) { long k = sysconf(_SC_NPROCESSORS_ONLN); ncpu = k > 0 ? (int)k : 1; }
        int nb = ncpu > 1 ? ncpu * 3 : 1;
        if (nb > 64) nb = 64;
        if (nb > bm->h / 16) nb = bm->h / 16 > 0 ? bm->h / 16 : 1;
        struct band bands[64];
        for (int i = 0; i < nb; i++) {
            bands[i].bm = bm; bands[i].d = d;
            bands[i].y0 = (int)((int64_t)bm->h * i / nb);
            bands[i].y1 = (int)((int64_t)bm->h * (i + 1) / nb);
        }
        g_frame_id = ++g_frame_seq;
        if (nb == 1) band_draw(bands, 0);
        else dispatch_apply_f((size_t)nb, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), bands, band_draw);
        g_frame_id = 0;
        if (pr) { g_pr_bands_ns += pr_now() - t0; g_pr_bands_n += (uint64_t)nb; }
    }
    dl_free(d);
    return true;
}
/* (long a, long b) -> the pixels that differ by more than 24 in a channel (the frame check, ViewRoot) */
NAT(G_bmDiff)
{
    (void)self;
    gbitmap *x = H(gbitmap, 0), *y = H(gbitmap, 1);
    *ret = Ii(0);
    if (!x || !y || x->w != y->w || x->h != y->h) return true;
    int32_t n = 0;
    for (int r = 0; r < x->h; r++) {
        const uint8_t *p = x->px + (size_t)r * x->stride, *q = y->px + (size_t)r * y->stride;
        if (!memcmp(p, q, (size_t)x->w * 4)) continue;
        for (int k = 0; k < x->w * 4; k += 4)
            if (abs(p[k] - q[k]) > 24 || abs(p[k + 1] - q[k + 1]) > 24 || abs(p[k + 2] - q[k + 2]) > 24 || abs(p[k + 3] - q[k + 3]) > 24) n++;
    }
    *ret = Ii(n);
    return true;
}
NAT(G_bmCopyPixels)
{
    (void)self; (void)ret;
    gbitmap *x = H(gbitmap, 0), *y = H(gbitmap, 1);
    if (!x || !y || x->w != y->w || x->h != y->h) return true;
    for (int r = 0; r < x->h; r++) memcpy(y->px + (size_t)r * y->stride, x->px + (size_t)r * x->stride, (size_t)x->w * 4);
    return true;
}
/* RenderEffect: (int kind, float a, float b, int tile or colour, int mode, long input, long input2, float[] matrix) -> long */
NAT(G_fxNew)
{
    (void)self;
    geffect *e = calloc(1, sizeof(*e));
    atomic_init(&e->refs, 1);
    e->kind = a[0].i; e->a = a[1].f; e->b = a[2].f;
    e->tile = a[3].i; e->color = a[3].i; e->mode = a[4].i;
    e->in = fx_ref(H(geffect, 5)); e->in2 = fx_ref(H(geffect, 6));
    float *m = arr_data(a[7].l);
    if (m && arr_len(a[7].l) >= 20) memcpy(e->cm, m, sizeof(e->cm));
    else if (e->kind == FX_CMATRIX) e->kind = FX_NONE;
    *ret = J((int64_t)(uintptr_t)e);
    return true;
}
NAT(G_fxFree) { (void)self; (void)ret; fx_unref(H(geffect, 0)); return true; }
/* (long runtime shader, String content child) -> long: the shader as it is now, run over a node's content */
NAT(G_fxRuntime)
{
    (void)self;
    gshader *s = H(gshader, 0);
    geffect *e = calloc(1, sizeof(*e));
    atomic_init(&e->refs, 1);
    e->kind = FX_NONE;
    e->content = -1;
    if (s && s->rt) {
        e->kind = FX_RUNTIME;
        e->rt = shader_copy(s);
        e->content = a[1].l ? agsl_child_index(s->rt->prog->info, tl_jni_string(a[1].l)) : -1;
    }
    *ret = J((int64_t)(uintptr_t)e);
    return true;
}
/* (String agsl) -> long shader */
NAT(G_rtNew)
{
    (void)self;
    const char *src = a[0].l ? tl_jni_string(a[0].l) : NULL;
    gshader *s = calloc(1, sizeof(*s));
    s->kind = SH_RUNTIME; s->local = CGAffineTransformIdentity;
    grt *rt = calloc(1, sizeof(*rt));
    gprog *g = calloc(1, sizeof(*g));
    atomic_init(&g->refs, 1);
    g->info = agsl_translate(src ? src : "");
    if (g->info && !g->info->msl) tl_log_line("agsl: a RuntimeShader could not be translated (%s); it draws nothing", g->info->err);
    rt->prog = g;
    int n = g->info ? g->info->nfloats : 0;
    rt->u = calloc((size_t)(n > 0 ? n : 1), sizeof(float));
    s->rt = rt;
    *ret = J((int64_t)(uintptr_t)s);
    return true;
}
/* (long shader, String name, float[] values) */
NAT(G_rtUniform)
{
    (void)self; (void)ret;
    gshader *s = H(gshader, 0);
    float *v = arr_data(a[2].l);
    if (!s || !s->rt || !a[1].l || !v) return true;
    const agsl_info *in = s->rt->prog->info;
    int k = agsl_uniform_index(in, tl_jni_string(a[1].l));
    if (k < 0) return true;
    int n = (int)arr_len(a[2].l), room = in->u[k].size * in->u[k].count;
    memcpy(s->rt->u + in->u[k].off, v, sizeof(float) * (size_t)(n < room ? n : room));
    return true;
}
/* (long shader, String name, long child shader or 0) */
NAT(G_rtChild)
{
    (void)self; (void)ret;
    gshader *s = H(gshader, 0);
    if (!s || !s->rt || !a[1].l) return true;
    int k = agsl_child_index(s->rt->prog->info, tl_jni_string(a[1].l));
    if (k < 0 || k >= 16) return true;
    shader_free(s->rt->child[k]);
    s->rt->child[k] = shader_copy(H(gshader, 2));
    return true;
}

/* ---- text measuring: (String, int start, int end, int[] paint, long typeface, ...) */
NAT(G_txMeasure)
{
    (void)self;
    CFStringRef s = cfstr(a[0].l, a[1].i, a[2].i);
    const int32_t *p = paint_of(a[3].l);
    CTLineRef line = make_line(s, p, (gface *)(uintptr_t)a[4].j);
    *ret = Ff(line_width(line, p));
    CFRelease(line); CFRelease(s);
    return true;
}
/* (int[] paint, long typeface, float[] out: top ascent descent bottom leading) -> float spacing */
NAT(G_txMetrics)
{
    (void)self;
    const int32_t *p = paint_of(a[0].l);
    CTFontRef f = sized((gface *)(uintptr_t)a[1].j, pf(p, P_TEXTSIZE));
    float *o = arr_data(a[2].l);
    float asc = (float)CTFontGetAscent(f), desc = (float)CTFontGetDescent(f), lead = (float)CTFontGetLeading(f);
    CGRect bb = CTFontGetBoundingBox(f);
    if (o && arr_len(a[2].l) >= 5) {
        o[0] = -(float)fmax(bb.origin.y + bb.size.height, asc);
        o[1] = -asc; o[2] = desc;
        o[3] = (float)fmax(-bb.origin.y, desc);
        o[4] = lead;
    }
    *ret = Ff(asc + desc + lead);
    CFRelease(f);
    return true;
}
/* (String, int start, int end, int[] paint, long typeface, int[] outRect) */
NAT(G_txBounds)
{
    (void)self; (void)ret;
    CFStringRef s = cfstr(a[0].l, a[1].i, a[2].i);
    const int32_t *p = paint_of(a[3].l);
    CTLineRef line = make_line(s, p, (gface *)(uintptr_t)a[4].j);
    int32_t *o = arr_data(a[5].l);
    if (o) {
        CGRect r = CTLineGetImageBounds(line, NULL);
        if (CGRectIsNull(r) || CGRectIsEmpty(r)) { o[0] = o[1] = o[2] = o[3] = 0; }
        else {
            float sx = pf(p, P_SCALEX) > 0 ? pf(p, P_SCALEX) : 1;
            o[0] = (int32_t)floor(r.origin.x * sx); o[2] = (int32_t)ceil((r.origin.x + r.size.width) * sx);
            o[1] = (int32_t)floor(-(r.origin.y + r.size.height)); o[3] = (int32_t)ceil(-r.origin.y);
        }
    }
    CFRelease(line); CFRelease(s);
    return true;
}
/* (String, int start, int end, float maxWidth, int[] paint, long typeface, boolean words) -> chars that fit */
NAT(G_txBreak)
{
    (void)self;
    CFStringRef s = cfstr(a[0].l, a[1].i, a[2].i);
    const int32_t *p = paint_of(a[4].l);
    CTFontRef f = sized((gface *)(uintptr_t)a[5].j, pf(p, P_TEXTSIZE));
    const void *k[] = { kCTFontAttributeName }; const void *v[] = { f };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, s, attrs);
    CTTypesetterRef ts = CTTypesetterCreateWithAttributedString(as);
    float sx = pf(p, P_SCALEX) > 0 ? pf(p, P_SCALEX) : 1;
    double w = a[3].f / sx;
    CFIndex n = a[6].z ? CTTypesetterSuggestLineBreak(ts, 0, w) : CTTypesetterSuggestClusterBreak(ts, 0, w);
    *ret = Ii((int32_t)n);
    CFRelease(ts); CFRelease(as); CFRelease(attrs); CFRelease(s); CFRelease(f);
    return true;
}
/* (String, int start, int end, int[] paint, long typeface, float[] out) -> advances per UTF-16 unit */
NAT(G_txWidths)
{
    (void)self; (void)ret;
    CFStringRef s = cfstr(a[0].l, a[1].i, a[2].i);
    const int32_t *p = paint_of(a[3].l);
    float *o = arr_data(a[5].l);
    CFIndex n = CFStringGetLength(s);
    if (o && (CFIndex)arr_len(a[5].l) >= n) {
        CTLineRef line = make_line(s, p, (gface *)(uintptr_t)a[4].j);
        float sx = pf(p, P_SCALEX) > 0 ? pf(p, P_SCALEX) : 1;
        double prev = 0;
        for (CFIndex i = 0; i < n; i++) {
            double x = CTLineGetOffsetForStringIndex(line, i + 1, NULL);
            o[i] = (float)((x - prev) * sx);
            prev = x;
        }
        CFRelease(line);
    }
    CFRelease(s);
    return true;
}

/* ---- Typeface */
NAT(G_tfCreate) { (void)self; const char *fam = a[0].l ? tl_jni_string(a[0].l) : NULL; *ret = J((int64_t)(uintptr_t)face_family(fam, a[1].i)); return true; }
NAT(G_tfDefault) { (void)self; (void)a; *ret = J((int64_t)(uintptr_t)default_face()); return true; }
NAT(G_tfDerive)
{
    (void)self;
    gface *g = H(gface, 0);
    if (!g) g = default_face();
    int style = a[1].i, weight = a[2].i;
    *ret = J((int64_t)(uintptr_t)face_make(g->base, style, weight > 0 ? weight : ((style & 1) ? 700 : 400)));
    return true;
}
/* (byte[] data) -> long, 0 when it is not a font */
NAT(G_tfFromData)
{
    (void)self;
    uint8_t *d = arr_data(a[0].l); uint32_t n = arr_len(a[0].l);
    *ret = J(0);
    if (!d || !n) return true;
    CFDataRef data = CFDataCreate(NULL, d, n);
    CTFontDescriptorRef desc = CTFontManagerCreateFontDescriptorFromData(data);
    CFRelease(data);
    if (!desc) return true;
    CTFontRef f = CTFontCreateWithFontDescriptor(desc, 12, NULL);
    CFRelease(desc);
    gface *g = calloc(1, sizeof(*g));
    g->base = f; g->weight = 400;
    *ret = J((int64_t)(uintptr_t)g);
    return true;
}
NAT(G_tfWeight) { (void)self; gface *g = H(gface, 0); *ret = Ii(g ? g->weight : 400); return true; }

/* ---- shaders */
static gshader *grad_shader(int kind, jobj *colors, jobj *pos, int tile)
{
    int n = (int)arr_len(colors);
    const float *p = pos && (int)arr_len(pos) >= n ? arr_data(pos) : NULL;
    return shader_new(kind, arr_data(colors), p, n, tile);
}
/* (x0, y0, x1, y1, int[] colors, float[] pos, int tile) */
NAT(G_shLinear)
{
    (void)self;
    gshader *s = grad_shader(SH_LINEAR, a[4].l, a[5].l, a[6].i);
    s->x0 = a[0].f; s->y0 = a[1].f; s->x1 = a[2].f; s->y1 = a[3].f;
    *ret = J((int64_t)(uintptr_t)s);
    return true;
}
/* (cx, cy, r, int[] colors, float[] pos, int tile) */
NAT(G_shRadial)
{
    (void)self;
    gshader *s = grad_shader(SH_RADIAL, a[3].l, a[4].l, a[5].i);
    s->x0 = a[0].f; s->y0 = a[1].f; s->r = a[2].f;
    *ret = J((int64_t)(uintptr_t)s);
    return true;
}
/* (cx, cy, int[] colors, float[] pos) */
NAT(G_shSweep)
{
    (void)self;
    gshader *s = grad_shader(SH_SWEEP, a[2].l, a[3].l, 0);
    s->x0 = a[0].f; s->y0 = a[1].f;
    *ret = J((int64_t)(uintptr_t)s);
    return true;
}
/* (long bm, int tile) */
NAT(G_shBitmap)
{
    (void)self;
    gbitmap *b = H(gbitmap, 0);
    gshader *s = calloc(1, sizeof(*s));
    s->kind = SH_BITMAP; s->tile = a[1].i; s->local = CGAffineTransformIdentity;
    if (b) { s->image = bm_image(b); s->iw = b->w; s->ih = b->h; }
    *ret = J((int64_t)(uintptr_t)s);
    return true;
}
NAT(G_shMatrix)
{
    (void)self; (void)ret;
    gshader *s = H(gshader, 0); float *m = arr_data(a[1].l);
    if (s) s->local = m ? CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]) : CGAffineTransformIdentity;
    return true;
}
NAT(G_shFree)
{
    (void)self; (void)ret;
    shader_free(H(gshader, 0));
    return true;
}

/* ---- Path queries: (float[] path, int n, ...) */
NAT(G_pathBounds)
{
    (void)self; (void)ret;
    float *f = arr_data(a[0].l), *o = arr_data(a[2].l);
    if (!f || !o) return true;
    CGPathRef p = build_path(f, a[1].i);
    CGRect r = CGPathIsEmpty(p) ? CGRectZero : CGPathGetPathBoundingBox(p);
    o[0] = (float)r.origin.x; o[1] = (float)r.origin.y; o[2] = (float)(r.origin.x + r.size.width); o[3] = (float)(r.origin.y + r.size.height);
    CGPathRelease(p);
    return true;
}
NAT(G_pathContains)
{
    (void)self;
    float *f = arr_data(a[0].l);
    *ret = Ii(0);
    if (!f) return true;
    CGPathRef p = build_path(f, a[1].i);
    *ret = Ii(CGPathContainsPoint(p, NULL, CGPointMake(a[3].f, a[4].f), a[2].i == 1));
    CGPathRelease(p);
    return true;
}
/* (float[] path, int n, float[] out) -> length of the first contour, and out[0..1] its first point (for PathMeasure) */
NAT(G_pathLength)
{
    (void)self;
    float *f = arr_data(a[0].l);
    *ret = Ff(0);
    if (!f) return true;
    CGPathRef p = build_path(f, a[1].i);
    /* flatten by dashing-free stroke approximation: sample the path's elements */
    __block struct st { CGPoint last, first; double len; bool started; } st = { 0 };
    CGPathApplyWithBlock(p, ^(const CGPathElement *e) {
        CGPoint *pt = e->points;
        switch (e->type) {
        case kCGPathElementMoveToPoint: if (!st.started) { st.first = pt[0]; st.started = true; } st.last = pt[0]; break;
        case kCGPathElementAddLineToPoint: st.len += hypot(pt[0].x - st.last.x, pt[0].y - st.last.y); st.last = pt[0]; break;
        case kCGPathElementAddQuadCurveToPoint: case kCGPathElementAddCurveToPoint: {
            int np = e->type == kCGPathElementAddQuadCurveToPoint ? 2 : 3;
            CGPoint p0 = st.last, prev = p0;
            for (int i = 1; i <= 16; i++) {
                double t = i / 16.0, u = 1 - t; CGPoint q;
                if (np == 2) { q.x = u * u * p0.x + 2 * u * t * pt[0].x + t * t * pt[1].x; q.y = u * u * p0.y + 2 * u * t * pt[0].y + t * t * pt[1].y; }
                else { q.x = u * u * u * p0.x + 3 * u * u * t * pt[0].x + 3 * u * t * t * pt[1].x + t * t * t * pt[2].x; q.y = u * u * u * p0.y + 3 * u * u * t * pt[0].y + 3 * u * t * t * pt[1].y + t * t * t * pt[2].y; }
                st.len += hypot(q.x - prev.x, q.y - prev.y); prev = q;
            }
            st.last = pt[np - 1]; break; }
        case kCGPathElementCloseSubpath: st.len += hypot(st.first.x - st.last.x, st.first.y - st.last.y); st.last = st.first; break;
        }
    });
    *ret = Ff((float)st.len);
    CGPathRelease(p);
    return true;
}

/* ================================================================== the frame on screen */

static struct {
    pthread_mutex_t lock;
    uint8_t *px; int w, h;          /* the latest frame the view system drew */
    atomic_bool fresh;
    atomic_bool any;
} S = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* husk.Native.present(long bitmap): the window's views, drawn; the GL thread puts them on screen. */
size_t tl_dvm_gfx_report(char *buf, size_t n, double frames);
static void pr_report(void)
{
    static uint64_t t_last, frames;
    uint64_t now = pr_now();
    frames++;
    if (!t_last) { t_last = now; frames = 0; memset(g_pr_ns, 0, sizeof(g_pr_ns)); return; }
    if (now - t_last < 2000000000ull || !frames) return;
    double f = (double)frames, ms = 1e6;
    static const char *names[PR_N] = { "drawColor", "rects", "paths", "bitmaps", "bitmaps(matrix)", "text", "clip/matrix", "layer begin", "layer end", "effects (blur...)" };
    char b[1024]; size_t o = 0;
    for (int i = 0; i < PR_N; i++) o += (size_t)snprintf(b + o, sizeof(b) - o, "%s%s %.1f", i ? ", " : "", names[i], g_pr_ns[i] / f / ms);
    tl_log_line("DrawTime per frame ms: %s | layers %.1f/frame (%.2f screens of pixels), tinted draws %.1f/frame (%.2f screens) | text masks made %.1f, kept %.1f /frame",
                b, g_pr_layers / f, g_pr_layerpx / f / ((double)S.w * S.h + 1), g_pr_cflayers / f, g_pr_cfpx / f / ((double)S.w * S.h + 1),
                g_pr_mask_new / f, g_pr_mask_kept / f);
    char nb[1024];
    tl_dvm_gfx_report(nb, sizeof(nb), f);
    tl_log_line("DrawTime natives per frame ms: %s", nb);
    if (g_pr_bands_n) tl_log_line("DrawTime screen drawn in %.0f bands at once: %.1f ms per frame (the times above are the UI thread's own bands)",
                                  g_pr_bands_n / f, g_pr_bands_ns / f / ms);
    g_pr_bands_ns = g_pr_bands_n = 0;
    memset(g_pr_ns, 0, sizeof(g_pr_ns));
    g_pr_layers = g_pr_layerpx = g_pr_cflayers = g_pr_cfpx = g_pr_mask_new = g_pr_mask_kept = 0;
    t_last = now; frames = 0;
}

NAT(G_present)
{
    (void)self; (void)ret;
    if (!g_ui_known) { g_ui_thread = pthread_self(); g_ui_known = true; }
    pr_report();
    gbitmap *b = H(gbitmap, 0);
    if (!b) { atomic_store(&S.any, false); atomic_store(&S.fresh, true); return true; }
    pthread_mutex_lock(&S.lock);
    if (S.w != b->w || S.h != b->h) { free(S.px); S.px = malloc(b->stride * (size_t)b->h); S.w = b->w; S.h = b->h; }
    memcpy(S.px, b->px, b->stride * (size_t)b->h);
    pthread_mutex_unlock(&S.lock);
    atomic_store(&S.any, true);
    atomic_store(&S.fresh, true);
    return true;
}

/* For the GL thread: when there is a new frame, its pixels (locked until tl_ui_frame_done). */
bool tl_ui_frame_take(const uint8_t **px, int *w, int *h, bool *any)
{
    if (!atomic_exchange(&S.fresh, false)) return false;
    pthread_mutex_lock(&S.lock);
    *px = S.px; *w = S.w; *h = S.h; *any = atomic_load(&S.any);
    return true;
}
void tl_ui_frame_done(void) { pthread_mutex_unlock(&S.lock); }
bool tl_ui_has_frame(void) { return atomic_load(&S.any); }

/* ---- the frame-time log (husk.ViewRoot): 0 this thread's time in these natives, 1 its CPU time, 2 and 3 the render thread's
   upload of the screen and its drawing + swap; nanoseconds, running totals */
uint64_t tl_dvm_gfx_nanos(void);
uint64_t tl_ui_gl_nanos(int which);
NAT(G_frameNanos)
{
    (void)self;
    int k = a[0].i;
    uint64_t v = 0;
    if (k == 0) v = tl_dvm_gfx_nanos();
    else if (k == 1) { struct timespec ts; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts); v = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec; }
    else v = tl_ui_gl_nanos(k == 3);
    *ret = J((int64_t)v);
    return true;
}

static const struct { const char *name, *sig; dvm_native_fn fn; } k_gfx[] = {
    { "frameNanos", "(I)J", G_frameNanos },
    { "bmNew", "(II)J", G_bmNew },
    { "bmFree", "(J)V", G_bmFree },
    { "bmErase", "(JI)V", G_bmErase },
    { "bmGetPixel", "(JII)I", G_bmGetPixel },
    { "bmSetPixel", "(JIII)V", G_bmSetPixel },
    { "bmPixels", "(J[IIIIIIIZ)V", G_bmPixels },
    { "bmRaw", "(JJZ)V", G_bmRaw },
    { "bmAddress", "(J)J", G_bmAddress },
    { "bmDecode", "([BIII[IZ)J", G_bmDecode },
    { "bmCompress", "(JII)[B", G_bmCompress },
    { "bmCopy", "(JIIII[FZ)J", G_bmCopy },
    { "cvNew", "(J)J", G_cvNew },
    { "cvFree", "(J)V", G_cvFree },
    { "cvSave", "(J)I", G_cvSave },
    { "cvSaveLayer", "(JFFFFI)I", G_cvSaveLayer }, { "cvSaveLayerMode", "(JFFFFII)I", G_cvSaveLayerMode },
    { "cvRestore", "(J)V", G_cvRestore },
    { "cvRestoreTo", "(JI)V", G_cvRestoreTo },
    { "cvFrameBegin", "(J)V", G_cvFrameBegin },
    { "cvFrameEnd", "(J)V", G_cvFrameEnd },
    { "bmDiff", "(JJ)I", G_bmDiff }, { "bmCopyPixels", "(JJ)V", G_bmCopyPixels },
    { "cvSaveCount", "(J)I", G_cvSaveCount },
    { "cvMatrix", "(J[FZ)V", G_cvMatrix },
    { "cvGetMatrix", "(J[F)V", G_cvGetMatrix },
    { "cvClipRect", "(JFFFFI)Z", G_cvClipRect },
    { "cvClipPath", "(J[FIII)Z", G_cvClipPath },
    { "cvClipBounds", "(J[I)Z", G_cvClipBounds },
    { "cvDrawColor", "(JII)V", G_cvDrawColor },
    { "cvDrawRect", "(JFFFF[IJ)V", G_cvDrawRect },
    { "cvDrawRRect", "(JFFFFFF[IJ)V", G_cvDrawRRect },
    { "cvDrawOval", "(JFFFF[IJ)V", G_cvDrawOval },
    { "cvDrawArc", "(JFFFFFFZ[IJ)V", G_cvDrawArc },
    { "cvDrawPath", "(J[FII[IJ)V", G_cvDrawPath },
    { "cvDrawLines", "(J[FII[IJZ)V", G_cvDrawLines },
    { "cvDrawBitmap", "(JJFFFFFFFF[I)V", G_cvDrawBitmap },
    { "cvDrawBitmapM", "(JJ[F[I)V", G_cvDrawBitmapM },
    { "cvDrawText", "(JLjava/lang/String;IIFF[IJJ)V", G_cvDrawText },
    { "rnNew", "()J", G_rnNew },
    { "rnFree", "(J)V", G_rnFree },
    { "rnBegin", "(JII)J", G_rnBegin },
    { "rnEnd", "(J)V", G_rnEnd },
    { "rnDiscard", "(J)V", G_rnDiscard },
    { "rnProps", "(J[F[FIJ)V", G_rnProps },
    { "rnDraw", "(JJ)V", G_rnDraw },
    { "fxNew", "(IFFIIJJ[F)J", G_fxNew },
    { "fxFree", "(J)V", G_fxFree },
    { "fxRuntime", "(JLjava/lang/String;)J", G_fxRuntime },
    { "rtNew", "(Ljava/lang/String;)J", G_rtNew },
    { "rtUniform", "(JLjava/lang/String;[F)V", G_rtUniform },
    { "rtChild", "(JLjava/lang/String;J)V", G_rtChild },
    { "txMeasure", "(Ljava/lang/String;II[IJ)F", G_txMeasure },
    { "txMetrics", "([IJ[F)F", G_txMetrics },
    { "txBounds", "(Ljava/lang/String;II[IJ[I)V", G_txBounds },
    { "txBreak", "(Ljava/lang/String;IIF[IJZ)I", G_txBreak },
    { "txWidths", "(Ljava/lang/String;II[IJ[F)V", G_txWidths },
    { "tfCreate", "(Ljava/lang/String;I)J", G_tfCreate },
    { "tfDefault", "()J", G_tfDefault },
    { "tfDerive", "(JII)J", G_tfDerive },
    { "tfFromData", "([B)J", G_tfFromData },
    { "tfWeight", "(J)I", G_tfWeight },
    { "shLinear", "(FFFF[I[FI)J", G_shLinear },
    { "shRadial", "(FFF[I[FI)J", G_shRadial },
    { "shSweep", "(FF[I[F)J", G_shSweep },
    { "shBitmap", "(JI)J", G_shBitmap },
    { "shMatrix", "(J[F)V", G_shMatrix },
    { "shFree", "(J)V", G_shFree },
    { "pathBounds", "([FI[F)V", G_pathBounds },
    { "pathContains", "([FIIFF)Z", G_pathContains },
    { "pathLength", "([FI[F)F", G_pathLength },
    { "present", "(J)V", G_present },
    { NULL, NULL, NULL },
};

dvm_native_fn tl_gfx_native(const char *name, const char *sig);
dvm_native_fn tl_gfx_native(const char *name, const char *sig)
{
    for (int i = 0; k_gfx[i].name; i++) if (!strcmp(k_gfx[i].name, name) && !strcmp(k_gfx[i].sig, sig)) return k_gfx[i].fn;
    return NULL;
}
