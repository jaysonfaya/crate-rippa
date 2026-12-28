/* CRATE RIPPA (JJ DA PLUG): the picture side, see tv.h. MIT.
 * JPEG with stb_image / stb_image_write (public domain, Sean Barrett). */
#define _GNU_SOURCE
#include "tv.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STBIW_NO_STDIO
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static vclip_t *g_list;

void vc_lock(void) { pthread_mutex_lock(&g_mu); }
void vc_unlock(void) { pthread_mutex_unlock(&g_mu); }

vclip_t *vc_new(float fps, int k0) {
    vclip_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fps = fps > 0 ? fps : TV_FPS;
    c->k0 = k0 < 0 ? 0 : k0;
    vc_lock();
    c->next = g_list;
    g_list = c;
    vc_unlock();
    return c;
}

void vc_free(vclip_t *c) {
    if (!c) return;
    vc_lock();
    for (vclip_t **p = &g_list; *p; p = &(*p)->next)
        if (*p == c) { *p = c->next; break; }
    vc_unlock();
    for (int i = 0; i < c->n; i++) free(c->f[i]);
    free(c->f);
    free(c->sz);
    free(c);
}

int vc_live(const vclip_t *c) {
    for (vclip_t *p = g_list; p; p = p->next) if (p == c) return 1;
    return 0;
}

int vc_append(vclip_t *c, const uint8_t *jpg, int n) {
    if (c->n == c->cap) {
        int nc = c->cap ? c->cap * 2 : 256;
        uint8_t **f = realloc(c->f, (size_t)nc * sizeof *f);
        if (!f) return -1;
        c->f = f;
        int *s = realloc(c->sz, (size_t)nc * sizeof *s);
        if (!s) return -1;
        c->sz = s;
        c->cap = nc;
    }
    uint8_t *b = malloc((size_t)n);
    if (!b) return -1;
    memcpy(b, jpg, (size_t)n);
    c->f[c->n] = b;
    c->sz[c->n] = n;
    c->n++;
    return 0;
}

vclip_t *vc_slice(vclip_t *src, int k0, int k1) {
    if (!src) return NULL;
    vc_lock();
    int live = vc_live(src);
    if (!live || src->n == 0) { vc_unlock(); return NULL; }
    int a = k0 - src->k0, b = k1 - src->k0;
    if (a < 0) a = 0;
    if (b > src->n) b = src->n;
    if (b <= a) { vc_unlock(); return NULL; }
    float fps = src->fps;
    int base = src->k0 + a;
    /* copy under the lock (the song's clip may grow meanwhile), register after */
    vclip_t *c = calloc(1, sizeof *c);
    if (c) {
        c->fps = fps;
        c->k0 = base;
        for (int i = a; i < b; i++) if (vc_append(c, src->f[i], src->sz[i])) break;
    }
    if (c) { c->next = g_list; g_list = c; }
    vc_unlock();
    return c;
}

static void put32(FILE *f, uint32_t v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; fwrite(b, 1, 4, f); }
static int get32(FILE *f, uint32_t *v) { uint8_t b[4]; if (fread(b, 1, 4, f) != 4) return -1; *v = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; return 0; }

int vc_save(vclip_t *c, const char *path) {
    char part[1100];
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "wb");
    if (!f) return -1;
    vc_lock();
    int ok = vc_live(c);
    if (ok) {
        fwrite("CRV1", 1, 4, f);
        put32(f, (uint32_t)(c->fps * 1000 + 0.5f));
        put32(f, (uint32_t)c->k0);
        put32(f, (uint32_t)c->n);
        for (int i = 0; i < c->n; i++) { put32(f, (uint32_t)c->sz[i]); fwrite(c->f[i], 1, (size_t)c->sz[i], f); }
    }
    vc_unlock();
    ok = ok && !ferror(f);
    if (fclose(f)) ok = 0;
    if (!ok || rename(part, path)) { unlink(part); return -1; }
    return 0;
}

vclip_t *vc_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char m[4];
    uint32_t fps, k0, n;
    if (fread(m, 1, 4, f) != 4 || memcmp(m, "CRV1", 4) || get32(f, &fps) || get32(f, &k0) || get32(f, &n) ||
        fps < 1000 || fps > 120000 || n == 0 || n > 200000 || k0 > 10000000) { fclose(f); return NULL; }
    vclip_t *c = calloc(1, sizeof *c);
    if (!c) { fclose(f); return NULL; }
    c->fps = fps / 1000.0f;
    c->k0 = (int)k0;
    uint8_t *buf = NULL;
    int ok = 1;
    for (uint32_t i = 0; i < n && ok; i++) {
        uint32_t sz;
        if (get32(f, &sz) || sz == 0 || sz > (1u << 22)) { ok = 0; break; }
        uint8_t *nb = realloc(buf, sz);
        if (!nb) { ok = 0; break; }
        buf = nb;
        if (fread(buf, 1, sz, f) != sz || vc_append(c, buf, (int)sz)) ok = 0;
    }
    free(buf);
    fclose(f);
    if (!ok) {
        for (int i = 0; i < c->n; i++) free(c->f[i]);
        free(c->f); free(c->sz); free(c);
        return NULL;
    }
    vc_lock();
    c->next = g_list;
    g_list = c;
    vc_unlock();
    return c;
}

int vc_frame(const vclip_t *c, double sec, uint8_t **buf, int *cap, int *len) {
    if (!c || c->n == 0) return -1;
    int k = (int)(sec * c->fps) - c->k0;
    if (k < 0) k = 0;
    if (k >= c->n) k = c->n - 1;
    if (c->sz[k] > *cap) {
        uint8_t *nb = realloc(*buf, (size_t)c->sz[k]);
        if (!nb) return -1;
        *buf = nb;
        *cap = c->sz[k];
    }
    memcpy(*buf, c->f[k], (size_t)c->sz[k]);
    *len = c->sz[k];
    return k;
}

/* ------------------------------------------------------------------ JPEG */
typedef struct { uint8_t *d; int n, cap, bad; } mem_t;
static void mem_put(void *ctx, void *data, int size) {
    mem_t *m = ctx;
    if (m->bad) return;
    if (m->n + size > m->cap) {
        int nc = (m->n + size) * 2;
        uint8_t *nd = realloc(m->d, (size_t)nc);
        if (!nd) { m->bad = 1; return; }
        m->d = nd;
        m->cap = nc;
    }
    memcpy(m->d + m->n, data, (size_t)size);
    m->n += size;
}

int jpg_encode(const uint8_t *rgb, int w, int h, int quality, uint8_t **out, int *n) {
    mem_t m = {0};
    if (!stbi_write_jpg_to_func(mem_put, &m, w, h, 3, rgb, quality) || m.bad || !m.n) { free(m.d); return -1; }
    *out = m.d;
    *n = m.n;
    return 0;
}

int jpg_decode_xrgb(const uint8_t *jpg, int n, uint32_t *out, int w, int h) {
    int iw, ih, ch;
    uint8_t *p = stbi_load_from_memory(jpg, n, &iw, &ih, &ch, 3);
    if (!p) return -1;
    if (iw != w || ih != h) { stbi_image_free(p); return -1; }
    for (int i = 0; i < w * h; i++) out[i] = 0xFF000000u | (uint32_t)p[3 * i] << 16 | (uint32_t)p[3 * i + 1] << 8 | p[3 * i + 2];
    stbi_image_free(p);
    return 0;
}

int jpg_decode_any(const uint8_t *jpg, int n, uint32_t *out, int cap, int *w, int *h) {
    int iw, ih, ch;
    uint8_t *p = stbi_load_from_memory(jpg, n, &iw, &ih, &ch, 3);
    if (!p) return -1;
    if (iw < 2 || ih < 2 || (long)iw * ih > cap) { stbi_image_free(p); return -1; }
    for (int i = 0; i < iw * ih; i++) out[i] = 0xFF000000u | (uint32_t)p[3 * i] << 16 | (uint32_t)p[3 * i + 1] << 8 | p[3 * i + 2];
    stbi_image_free(p);
    *w = iw; *h = ih;
    return 0;
}
int jpg_size(const uint8_t *jpg, int n, int *w, int *h) {
    int ch;
    return stbi_info_from_memory(jpg, n, w, h, &ch) ? 0 : -1;
}

/* ------------------------------------------------------------------ the glass */
void tv_draw(uint32_t *out, int w, int h, int stride, const uint32_t *img, int iw, int ih, unsigned seed) {
    for (int y = 0; y < h; y++) {
        uint32_t *row = out + (size_t)y * stride;
        /* a scan line every 3rd row of the picture's own lines, softly */
        int line = img ? (int)((long)y * ih * 3 / h) % 3 : y % 3;
        int dim = line == 2 ? 200 : 256;
        float vy = (y - h * 0.5f) / (h * 0.5f);
        if (img) {
            float fy = (y + 0.5f) * ih / h - 0.5f;
            int y0 = fy < 0 ? 0 : (int)fy, y1 = y0 + 1 < ih ? y0 + 1 : ih - 1;
            int wy = (int)((fy - (int)fy) * 256);
            if (fy < 0) wy = 0;
            const uint32_t *r0 = img + (size_t)y0 * iw, *r1 = img + (size_t)y1 * iw;
            for (int x = 0; x < w; x++) {
                float fx = (x + 0.5f) * iw / w - 0.5f;
                int x0 = fx < 0 ? 0 : (int)fx, x1 = x0 + 1 < iw ? x0 + 1 : iw - 1;
                int wx = fx < 0 ? 0 : (int)((fx - (int)fx) * 256);
                uint32_t a = r0[x0], b = r0[x1], c = r1[x0], d = r1[x1];
                float vx = (x - w * 0.5f) / (w * 0.5f);
                int vig = 256 - (int)(70 * (vx * vx * vx * vx + vy * vy * vy * vy));
                int g = dim * vig >> 8;
                uint32_t px = 0xFF000000u;
                for (int sh = 0; sh <= 16; sh += 8) {
                    int ca = (a >> sh) & 255, cb = (b >> sh) & 255, cc = (c >> sh) & 255, cd = (d >> sh) & 255;
                    int top = ca * 256 + (cb - ca) * wx, bot = cc * 256 + (cd - cc) * wx;
                    int v = (top * 256 + (bot - top) * wy) >> 16;
                    v = v * g >> 8;
                    px |= (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v) << sh;
                }
                row[x] = px;
            }
        } else {
            /* no signal: snow, a bit of the tube's glow in the middle */
            for (int x = 0; x < w; x++) {
                seed = seed * 1664525u + 1013904223u;
                float vx = (x - w * 0.5f) / (w * 0.5f);
                int vig = 256 - (int)(110 * (vx * vx + vy * vy));
                int v = (int)((seed >> 24) * 0.75f) * dim >> 8;
                v = v * (vig < 0 ? 0 : vig) >> 8;
                row[x] = 0xFF000000u | (uint32_t)v << 16 | (uint32_t)v << 8 | (uint32_t)v;
            }
        }
    }
}

/* ------------------------------------------------------------------ AVI (MJPEG + PCM) */
typedef struct { char t[4]; uint32_t flags, off, size; } ix_t;
static void w32(FILE *f, uint32_t v) { put32(f, v); }
static void w16(FILE *f, uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; fwrite(b, 1, 2, f); }
static void tag(FILE *f, const char *t) { fwrite(t, 1, 4, f); }
static void patch(FILE *f, long at, uint32_t v) { long here = ftell(f); fseek(f, at, SEEK_SET); w32(f, v); fseek(f, here, SEEK_SET); }

int avi_write(const char *path, uint8_t *const *jpg, const int *sz, int n, int w, int h, double fps, const int16_t *pcm, int frames) {
    if (n <= 0 || w <= 0 || h <= 0 || fps <= 0) return -1;
    char part[1100];
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "wb");
    if (!f) return -1;
    const uint32_t SR_ = 44100, usf = (uint32_t)(1e6 / fps + 0.5), rate = (uint32_t)(fps * 1000 + 0.5);
    int maxj = 0;
    for (int i = 0; i < n; i++) if (sz[i] > maxj) maxj = sz[i];
    int aud = pcm && frames > 0;
    tag(f, "RIFF"); long riff = ftell(f); w32(f, 0); tag(f, "AVI ");
    tag(f, "LIST"); long hdrl = ftell(f); w32(f, 0); tag(f, "hdrl");
    tag(f, "avih"); w32(f, 56);
    w32(f, usf); w32(f, (uint32_t)(maxj * fps) + SR_ * 4); w32(f, 0); w32(f, 0x10);
    w32(f, (uint32_t)n); w32(f, 0); w32(f, aud ? 2 : 1); w32(f, (uint32_t)maxj + 8);
    w32(f, (uint32_t)w); w32(f, (uint32_t)h); w32(f, 0); w32(f, 0); w32(f, 0); w32(f, 0);
    tag(f, "LIST"); long s1 = ftell(f); w32(f, 0); tag(f, "strl");
    tag(f, "strh"); w32(f, 56); tag(f, "vids"); tag(f, "MJPG"); w32(f, 0); w16(f, 0); w16(f, 0); w32(f, 0);
    w32(f, 1000); w32(f, rate); w32(f, 0); w32(f, (uint32_t)n); w32(f, (uint32_t)maxj); w32(f, 0xFFFFFFFFu); w32(f, 0);
    w16(f, 0); w16(f, 0); w16(f, (uint16_t)w); w16(f, (uint16_t)h);
    tag(f, "strf"); w32(f, 40); w32(f, 40); w32(f, (uint32_t)w); w32(f, (uint32_t)h); w16(f, 1); w16(f, 24); tag(f, "MJPG");
    w32(f, (uint32_t)(w * h * 3)); w32(f, 0); w32(f, 0); w32(f, 0); w32(f, 0);
    patch(f, s1, (uint32_t)(ftell(f) - s1 - 4));
    if (aud) {
        tag(f, "LIST"); long s2 = ftell(f); w32(f, 0); tag(f, "strl");
        tag(f, "strh"); w32(f, 56); tag(f, "auds"); w32(f, 0); w32(f, 0); w16(f, 0); w16(f, 0); w32(f, 0);
        w32(f, 1); w32(f, SR_); w32(f, 0); w32(f, (uint32_t)frames); w32(f, SR_ * 4); w32(f, 0xFFFFFFFFu); w32(f, 4);
        w16(f, 0); w16(f, 0); w16(f, 0); w16(f, 0);
        tag(f, "strf"); w32(f, 16); w16(f, 1); w16(f, 2); w32(f, SR_); w32(f, SR_ * 4); w16(f, 4); w16(f, 16);
        patch(f, s2, (uint32_t)(ftell(f) - s2 - 4));
    }
    patch(f, hdrl, (uint32_t)(ftell(f) - hdrl - 4));
    tag(f, "LIST"); long movi = ftell(f); w32(f, 0); tag(f, "movi");
    long movi0 = ftell(f) - 4;
    ix_t *ix = malloc(sizeof(ix_t) * (size_t)(2 * n + 2));
    int ni = 0, adone = 0;
    for (int k = 0; k < n && ix; k++) {
        memcpy(ix[ni].t, "00dc", 4); ix[ni].flags = 0x10; ix[ni].off = (uint32_t)(ftell(f) - movi0); ix[ni].size = (uint32_t)sz[k]; ni++;
        tag(f, "00dc"); w32(f, (uint32_t)sz[k]); fwrite(jpg[k], 1, (size_t)sz[k], f);
        if (sz[k] & 1) fputc(0, f);
        if (aud) {
            int aend = k + 1 == n ? frames : (int)((long long)frames * (k + 1) / n);
            int c = aend - adone;
            if (c > 0) {
                memcpy(ix[ni].t, "01wb", 4); ix[ni].flags = 0x10; ix[ni].off = (uint32_t)(ftell(f) - movi0); ix[ni].size = (uint32_t)c * 4; ni++;
                tag(f, "01wb"); w32(f, (uint32_t)c * 4);
                for (int i = adone; i < aend; i++) { w16(f, (uint16_t)pcm[2 * i]); w16(f, (uint16_t)pcm[2 * i + 1]); }
                adone = aend;
            }
        }
    }
    patch(f, movi, (uint32_t)(ftell(f) - movi - 4));
    tag(f, "idx1"); w32(f, (uint32_t)ni * 16);
    for (int i = 0; i < ni; i++) { tag(f, ix[i].t); w32(f, ix[i].flags); w32(f, ix[i].off); w32(f, ix[i].size); }
    patch(f, riff, (uint32_t)(ftell(f) - 8));
    int ok = ix && !ferror(f);
    free(ix);
    if (fclose(f)) ok = 0;
    if (!ok || rename(part, path)) { unlink(part); return -1; }
    return 0;
}
