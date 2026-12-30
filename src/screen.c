#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* From JF VIZ 1.5.0 (JJ DA PLUG), used by CRATE RIPPA for its TV (no full screen, no pad hook there).
 * JF VIZ (JJ DA PLUG): the screen layer.
 *
 * MPC draws its whole UI on the CPU into DRM dumb buffers and shows them on the display's primary plane. A plugin cannot
 * draw into the plugin page, so JF VIZ does this instead:
 *   - The skin paints the visual area in one exact key colour (KEY_RGB).
 *   - A thread here looks at MPC's current frame (read-only: the buffer is exported and mapped) and checks whether the key
 *     area of one of the known rectangles is on screen, in either panel rotation.
 *   - OVERLAY mode (preferred): our frames go on a free hardware plane above MPC's picture, exactly over that area (or the
 *     whole screen in FULL). If the display scales planes, the plane gets the small render and the hardware scales it.
 *     MPC's own buffers and commits are never changed.
 *   - REPLACE mode (fallback when there is no free plane): like Force Shadow, MPC's commits are pointed at our own buffer,
 *     which holds MPC's picture with the key pixels replaced by the visual.
 * MPC's DRM calls go through our ioctl hook only to take turns with our commits (one mutex) and, in REPLACE mode, to swap
 * the buffer id. Every step fails closed: anything unexpected and the layer switches itself off. */
#define _GNU_SOURCE
#include "screen.h"
#include "drmdefs.h"
#include "hook.h"
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAXR 8
#define NMAP 6

typedef struct { uint32_t id; uint8_t *px; size_t len; uint32_t w, h, pitch; int dfd; } fbmap_t;
typedef struct { uint32_t fb, handle, pitch, w, h; uint8_t *px; size_t size; } dumb_t;

static struct {
    pthread_mutex_t mu;           /* serialises DRM commits (MPC's through the hook, ours) and the state below */
    pthread_t th; int running, quit;
    scr_cb_t cb;
    int full, quality, fps, mode;
    srect_t rects[MAXR]; int nrects;
    /* DRM */
    int fd, crtc_id, crtc_idx, ready, fail_until, hz;
    uint32_t mpc_fb, mpc_plane, fbprop, mpc_seq;   /* MPC's latest frame (from its commits or GETCRTC) */
    uint32_t fbw, fbh;                             /* panel buffer size */
    int orient;                                    /* 0 landscape, 1 rotated (Force), 2 rotated the other way; -1 unknown */
    fbmap_t maps[NMAP]; int nextmap;
    /* overlay */
    uint32_t ov_plane; int ov_scale_ok; int ov_shown; dumb_t ov[2]; int ov_cur; int ov_x, ov_y, ov_w, ov_h; double ov_check;
    /* overlay guard (Live III): MPC's own commits may switch our layer off; the hook puts it back in each of them */
    uint32_t ovp[10]; int ov_guard; uint32_t ov_src_w, ov_src_h, ov_fb; int steals; double steal_t0; int auto_rp; unsigned guarded;
    /* sharing the display with JF CORE (JF LOOPER, JF SPUREN, widgets) and other overlays: never take a layer that is in use,
       never fight for one, stay under JF CORE's layer, no REPLACE, no hook into MPC's commits */
    int polite; uint32_t foreign[16]; int n_foreign;
    /* replace */
    dumb_t rp[2]; int rp_cur, rp_active; uint32_t rp_front; uint32_t *snap; uint32_t snap_seq;
    /* status */
    int hooked_ioctl, hooked_midi, rp_hooked; char last_err[96]; float fps_meas, ms_render, ms_blit; int vis, active_mode;
    int rw, rh;                                    /* current render size */
    /* touch */
    int touch_fd, touch_down;
} S = { .mu = PTHREAD_MUTEX_INITIALIZER, .fd = -1, .orient = -1, .touch_fd = -1 };

static void *volatile orig_ioctl, *volatile orig_ioctl64;              /* what MPC's libraries called before the hook */
static ssize_t (*volatile real_rawmidi_read)(void *, void *, size_t);
static char g_log[600];
static void jlog(const char *fmt, ...) {
    if (!g_log[0]) return;
    FILE *f = fopen(g_log, "a");
    if (!f) return;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    fprintf(f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}
void scr_log_path(const char *p) { snprintf(g_log, sizeof g_log, "%s", p); }
static const char *(*p_rawmidi_name)(void *);

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
/* our own DRM calls go straight to the kernel: never through a hook (ours, or another plugin's in the same process) */
static int rioctl(int fd, unsigned long req, void *arg) { return (int)syscall(SYS_ioctl, fd, req, arg); }
static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do r = rioctl(fd, req, arg); while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}
static void err(const char *fmt, ...) {
    char m[96];
    va_list ap; va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    if (strcmp(m, S.last_err)) jlog("screen: %s", m);
    snprintf(S.last_err, sizeof S.last_err, "%s", m);
}

/* ------------------------------------------------------------------ hooks */
static uint32_t prop_is_fb[64]; static uint32_t prop_not_fb[64]; static int npf, npn;
static int is_fb_prop(int fd, uint32_t id) {
    for (int i = 0; i < npf; i++) if (prop_is_fb[i] == id) return 1;
    for (int i = 0; i < npn; i++) if (prop_not_fb[i] == id) return 0;
    struct jdrm_get_prop gp; memset(&gp, 0, sizeof gp); gp.prop_id = id;
    int fb = 0;
    if (!xioctl(fd, JDRM_GETPROPERTY, &gp)) fb = !strcmp(gp.name, "FB_ID");
    if (fb) { if (npf < 64) prop_is_fb[npf++] = id; }
    else if (npn < 64) prop_not_fb[npn++] = id;
    return fb;
}

typedef int (*ioctl_fn)(int, unsigned long, void *);
static int hk_body(ioctl_fn real_ioctl, int fd, unsigned long req, void *arg);
static int hk_ioctl(int fd, unsigned long req, void *arg) {
    ioctl_fn f = (ioctl_fn)orig_ioctl;
    if (!f) f = (ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
    if (_IOC_TYPE(req) != 'd' || !S.rp_hooked) return f(fd, req, arg);
    return hk_body(f, fd, req, arg);
}
static int hk_ioctl64(int fd, unsigned long req, void *arg) {
    ioctl_fn f = (ioctl_fn)orig_ioctl64;
    if (!f) f = (ioctl_fn)dlsym(RTLD_NEXT, "__ioctl_time64");
    if (_IOC_TYPE(req) != 'd' || !S.rp_hooked) return f(fd, req, arg);
    return hk_body(f, fd, req, arg);
}
static int hk_body(ioctl_fn real_ioctl, int fd, unsigned long req, void *arg) {
    if (req == JDRM_ATOMIC) {
        struct jdrm_atomic *a = arg;
        pthread_mutex_lock(&S.mu);
        uint32_t *objs = (uint32_t *)(uintptr_t)a->objs_ptr, *cnt = (uint32_t *)(uintptr_t)a->count_props_ptr;
        uint32_t *props = (uint32_t *)(uintptr_t)a->props_ptr; uint64_t *vals = (uint64_t *)(uintptr_t)a->prop_values_ptr;
        uint64_t saved = a->prop_values_ptr, *copy = NULL;
        unsigned k = 0, total = 0;
        for (unsigned o = 0; o < a->count_objs; o++) total += cnt[o];
        for (unsigned o = 0; o < a->count_objs && total < 4096; o++)
            for (unsigned p = 0; p < cnt[o]; p++, k++) {
                if (objs[o] == S.ov_plane && S.ov_plane) {
                    /* MPC's commit names our layer (usually to switch it off): keep it showing our picture */
                    if (S.ov_guard && S.ov_shown && S.ov_fb) {
                        uint64_t want[10] = { S.ov_fb, (uint64_t)S.crtc_id, (uint64_t)(int64_t)S.ov_x, (uint64_t)(int64_t)S.ov_y, (uint64_t)S.ov_w, (uint64_t)S.ov_h,
                                              0, 0, (uint64_t)S.ov_src_w << 16, (uint64_t)S.ov_src_h << 16 };
                        for (int n = 0; n < 10; n++) if (S.ovp[n] && props[k] == S.ovp[n] && vals[k] != want[n]) {
                            if (!copy) { copy = malloc(total * sizeof *copy); if (copy) memcpy(copy, vals, total * sizeof *copy); }
                            if (copy) { copy[k] = want[n]; S.guarded++; }
                        }
                    }
                    continue;
                }
                if (!is_fb_prop(fd, props[k]) || !vals[k]) continue;
                if (S.mpc_plane && objs[o] != S.mpc_plane) continue;
                if (vals[k] == S.rp[0].fb || vals[k] == S.rp[1].fb) continue;
                S.fd = S.fd < 0 ? fd : S.fd;
                S.mpc_plane = objs[o]; S.fbprop = props[k]; S.mpc_fb = (uint32_t)vals[k]; S.mpc_seq++;
                if (S.rp_active && S.rp_front) {
                    if (!copy) { copy = malloc(total * sizeof *copy); if (copy) memcpy(copy, vals, total * sizeof *copy); }
                    if (copy) copy[k] = S.rp_front;
                }
            }
        if (copy) a->prop_values_ptr = (uintptr_t)copy;
        int r = real_ioctl(fd, req, arg);
        if (copy) { a->prop_values_ptr = saved; free(copy); }
        pthread_mutex_unlock(&S.mu);
        return r;
    }
    if (req == JDRM_PAGE_FLIP || req == JDRM_SETPLANE || req == JDRM_SETCRTC) {
        pthread_mutex_lock(&S.mu);
        uint32_t *fbp = NULL, saved = 0;
        if (req == JDRM_PAGE_FLIP) fbp = &((struct jdrm_page_flip *)arg)->fb_id;
        else if (req == JDRM_SETPLANE) { struct jdrm_set_plane *sp = arg; if (sp->plane_id != S.ov_plane) fbp = &sp->fb_id; }
        else fbp = &((struct jdrm_crtc *)arg)->fb_id;
        if (fbp && *fbp && *fbp != S.rp[0].fb && *fbp != S.rp[1].fb) {
            S.fd = S.fd < 0 ? fd : S.fd;
            S.mpc_fb = *fbp; S.mpc_seq++;
            if (S.rp_active && S.rp_front && req != JDRM_SETCRTC) { saved = *fbp; *fbp = S.rp_front; }
        }
        int r = real_ioctl(fd, req, arg);
        if (saved) *fbp = saved;
        pthread_mutex_unlock(&S.mu);
        return r;
    }
    return real_ioctl(fd, req, arg);
}

/* pads and buttons: raw MIDI bytes MPC reads from its control surface */
typedef struct { void *h; uint8_t st, d[2]; int n, priv; } mstate_t;
static mstate_t ms[4];
static ssize_t hk_rawmidi_read(void *h, void *buf, size_t size) {
    ssize_t (*f)(void *, void *, size_t) = real_rawmidi_read;
    if (!f) return -5;   /* -EIO: cannot happen, the original is set before the hook */
    ssize_t r = f(h, buf, size);
    if (r <= 0 || !S.running || !S.cb.hw_note) return r;
    mstate_t *m = NULL;
    for (int i = 0; i < 4; i++) if (ms[i].h == h) m = &ms[i];
    if (!m) for (int i = 0; i < 4; i++) if (!ms[i].h) {
        m = &ms[i]; m->h = h;
        const char *nm = p_rawmidi_name ? p_rawmidi_name(h) : NULL;
        m->priv = nm ? (strstr(nm, "Private") != NULL || strstr(nm, "private") != NULL) : 1;
        break;
    }
    if (!m) return r;
    const uint8_t *b = buf;
    for (ssize_t i = 0; i < r; i++) {
        uint8_t c = b[i];
        if (c >= 0xF8) continue;
        if (c & 0x80) { m->st = c < 0xF0 ? c : 0; m->n = 0; continue; }
        if (!m->st) continue;
        m->d[m->n++] = c;
        int need = ((m->st & 0xE0) == 0xC0) ? 1 : 2;
        if (m->n < need) continue;
        m->n = 0;
        if ((m->st & 0xF0) == 0x90 && m->d[1] > 0 && m->priv) S.cb.hw_note(S.cb.ctx, m->st & 15, m->d[0], m->d[1]);
    }
    return r;
}

/* ------------------------------------------------------------------ DRM helpers */
static void unmap_all(void) {
    for (int i = 0; i < NMAP; i++) if (S.maps[i].px) { munmap(S.maps[i].px, S.maps[i].len); close(S.maps[i].dfd); memset(&S.maps[i], 0, sizeof S.maps[i]); }
}

static fbmap_t *map_fb(uint32_t id) {
    for (int i = 0; i < NMAP; i++) if (S.maps[i].id == id && S.maps[i].px) return &S.maps[i];
    struct jdrm_fb_cmd2 f; memset(&f, 0, sizeof f); f.fb_id = id;
    if (xioctl(S.fd, JDRM_GETFB2, &f) || !f.handles[0]) { err("GETFB2 %u: %s", id, strerror(errno)); return NULL; }
    if (f.pixel_format != JDRM_FMT_XRGB8888 && f.pixel_format != JDRM_FMT_ARGB8888) {
        err("MPC frame format %.4s", (char *)&f.pixel_format);
        return NULL;
    }
    struct jdrm_prime_handle ph = { f.handles[0], JDRM_CLOEXEC, -1 };
    int pr = xioctl(S.fd, JDRM_PRIME_HANDLE_TO_FD, &ph);   /* the handle stays open: never close a handle on MPC's own file */
    if (pr) { err("PRIME: %s", strerror(errno)); return NULL; }
    size_t len = (size_t)f.pitches[0] * f.height + f.offsets[0];
    uint8_t *px = mmap(NULL, len, PROT_READ, MAP_SHARED, ph.fd, 0);
    if (px == MAP_FAILED) { close(ph.fd); err("mmap MPC frame: %s", strerror(errno)); return NULL; }
    fbmap_t *m = &S.maps[S.nextmap]; S.nextmap = (S.nextmap + 1) % NMAP;
    if (m->px) { munmap(m->px, m->len); close(m->dfd); }
    m->id = id; m->px = px + f.offsets[0]; m->len = len; m->w = f.width; m->h = f.height; m->pitch = f.pitches[0]; m->dfd = ph.fd;
    m->px = px; /* offsets[0] added on read */
    m->len = len;
    if (f.offsets[0]) { munmap(px, len); close(ph.fd); m->px = NULL; m->id = 0; err("frame offset"); return NULL; }
    return m;
}

static int dumb_create(dumb_t *d, uint32_t w, uint32_t h) {
    struct jdrm_create_dumb c; memset(&c, 0, sizeof c); c.width = w; c.height = h; c.bpp = 32;
    if (xioctl(S.fd, JDRM_CREATE_DUMB, &c)) { err("CREATE_DUMB: %s", strerror(errno)); return 0; }
    struct jdrm_fb_cmd2 f; memset(&f, 0, sizeof f);
    f.width = w; f.height = h; f.pixel_format = JDRM_FMT_XRGB8888; f.handles[0] = c.handle; f.pitches[0] = c.pitch;
    if (xioctl(S.fd, JDRM_ADDFB2, &f)) { err("ADDFB2: %s", strerror(errno)); struct jdrm_destroy_dumb dd = { c.handle }; xioctl(S.fd, JDRM_DESTROY_DUMB, &dd); return 0; }
    struct jdrm_map_dumb m; memset(&m, 0, sizeof m); m.handle = c.handle;
    if (xioctl(S.fd, JDRM_MAP_DUMB, &m)) { err("MAP_DUMB: %s", strerror(errno)); return 0; }
    void *px = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, S.fd, m.offset);
    if (px == MAP_FAILED) { err("mmap dumb: %s", strerror(errno)); return 0; }
    for (size_t i = 0; i < c.size / 4; i++) ((uint32_t *)px)[i] = 0xff000000u;   /* opaque black */
    d->fb = f.fb_id; d->handle = c.handle; d->pitch = c.pitch; d->w = w; d->h = h; d->px = px; d->size = c.size;
    return 1;
}
static void dumb_free(dumb_t *d) {
    if (!d->fb) return;
    munmap(d->px, d->size);
    unsigned int fb = d->fb; xioctl(S.fd, JDRM_RMFB, &fb);
    struct jdrm_destroy_dumb dd = { d->handle }; xioctl(S.fd, JDRM_DESTROY_DUMB, &dd);
    memset(d, 0, sizeof *d);
}

static int find_drm_fd(void) {
    if (S.fd >= 0) return 1;
    DIR *d = opendir("/proc/self/fd");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char p[64], t[128]; snprintf(p, sizeof p, "/proc/self/fd/%s", e->d_name);
        ssize_t n = readlink(p, t, sizeof t - 1); if (n <= 0) continue; t[n] = 0;
        if (strncmp(t, "/dev/dri/card", 13)) continue;
        int fd = atoi(e->d_name);
        struct jdrm_card_res r; memset(&r, 0, sizeof r);
        if (xioctl(fd, JDRM_GETRESOURCES, &r) == 0 && r.count_crtcs > 0) { S.fd = fd; break; }
    }
    closedir(d);
    return S.fd >= 0;
}

static int find_crtc(void) {
    struct jdrm_card_res r; memset(&r, 0, sizeof r);
    if (xioctl(S.fd, JDRM_GETRESOURCES, &r)) return 0;
    uint32_t crtcs[8]; if (r.count_crtcs > 8) r.count_crtcs = 8;
    struct jdrm_card_res r2; memset(&r2, 0, sizeof r2); r2.crtc_id_ptr = (uintptr_t)crtcs; r2.count_crtcs = r.count_crtcs;
    if (xioctl(S.fd, JDRM_GETRESOURCES, &r2)) return 0;
    for (unsigned i = 0; i < r2.count_crtcs; i++) {
        struct jdrm_crtc c; memset(&c, 0, sizeof c); c.crtc_id = crtcs[i];
        if (xioctl(S.fd, JDRM_GETCRTC, &c) || !c.fb_id || !c.mode_valid) continue;
        S.crtc_id = crtcs[i]; S.crtc_idx = i;
        S.hz = c.mode.vrefresh ? (int)c.mode.vrefresh : 60;
        if (!S.mpc_fb) S.mpc_fb = c.fb_id;
        return 1;
    }
    err("no active CRTC");
    return 0;
}

static uint64_t plane_type(uint32_t id) {
    uint32_t props[32]; uint64_t vals[32];
    struct jdrm_obj_props op; memset(&op, 0, sizeof op);
    op.obj_id = id; op.obj_type = JDRM_OBJECT_PLANE; op.props_ptr = (uintptr_t)props; op.prop_values_ptr = (uintptr_t)vals; op.count_props = 32;
    if (xioctl(S.fd, JDRM_OBJ_GETPROPERTIES, &op)) return 9;
    for (unsigned i = 0; i < op.count_props && i < 32; i++) {
        struct jdrm_get_prop gp; memset(&gp, 0, sizeof gp); gp.prop_id = props[i];
        if (!xioctl(S.fd, JDRM_GETPROPERTY, &gp) && !strcmp(gp.name, "type")) return vals[i];
    }
    return 9;
}

/* the plane's property ids, by name, in the order the guard rewrites them */
static const char *const OVP_NAME[10] = { "FB_ID", "CRTC_ID", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "SRC_X", "SRC_Y", "SRC_W", "SRC_H" };
static void ov_props(uint32_t plane) {
    uint32_t props[48]; uint64_t vals[48];
    memset(S.ovp, 0, sizeof S.ovp);
    struct jdrm_obj_props op; memset(&op, 0, sizeof op);
    op.obj_id = plane; op.obj_type = JDRM_OBJECT_PLANE; op.props_ptr = (uintptr_t)props; op.prop_values_ptr = (uintptr_t)vals; op.count_props = 48;
    if (xioctl(S.fd, JDRM_OBJ_GETPROPERTIES, &op)) return;
    for (unsigned i = 0; i < op.count_props && i < 48; i++) {
        uint64_t rv[2] = { 0, 0 };
        struct jdrm_get_prop gp; memset(&gp, 0, sizeof gp); gp.prop_id = props[i];
        if (xioctl(S.fd, JDRM_GETPROPERTY, &gp)) continue;
        if (gp.count_values == 2) { gp.values_ptr = (uintptr_t)rv; gp.count_enum_blobs = 0; xioctl(S.fd, JDRM_GETPROPERTY, &gp); }
        for (int k = 0; k < 10; k++) if (!strcmp(gp.name, OVP_NAME[k])) S.ovp[k] = props[i];
        if (!strcmp(gp.name, "alpha") && gp.count_values == 2 && !(gp.flags & 4) && vals[i] < rv[1]) {   /* plane opacity: full */
            struct jdrm_obj_set_prop sp = { rv[1], props[i], plane, JDRM_OBJECT_PLANE };
            int r = xioctl(S.fd, JDRM_OBJ_SETPROPERTY, &sp);
            jlog("screen: plane alpha %llu -> %llu %s", (unsigned long long)vals[i], (unsigned long long)rv[1], r ? strerror(errno) : "ok");
        }
        if (!strcmp(gp.name, "pixel blend mode")) jlog("screen: plane %u pixel blend mode %llu", plane, (unsigned long long)vals[i]);
        if (!strcmp(gp.name, "zpos")) {
            /* the layer must lie on top of MPC's picture: some displays put a free layer underneath by default */
            int imm = (gp.flags & 4) != 0;
            jlog("screen: plane %u zpos %lld (range %lld..%lld%s)", plane, (long long)vals[i], (long long)rv[0], (long long)rv[1], imm ? ", fixed" : "");
            uint64_t want = rv[1];
            if (S.polite && rv[1] > rv[0] + 1) want = rv[1] - 1;   /* JF CORE sits at the top: one under it, still over MPC's picture */
            if (!imm && want != (uint64_t)vals[i] && (want > (uint64_t)vals[i] || S.polite)) {
                struct jdrm_obj_set_prop sp = { want, props[i], plane, JDRM_OBJECT_PLANE };
                int r = xioctl(S.fd, JDRM_OBJ_SETPROPERTY, &sp);
                jlog("screen: zpos -> %lld %s", (long long)want, r ? strerror(errno) : "ok");
            }
        }
    }
}

/* JF CORE in this process? (LD_PRELOAD add-in; it draws its own layer and keeps it in MPC's commits) */
static int jfcore_present(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512]; int yes = 0;
    while (!yes && fgets(line, sizeof line, f)) if (strstr(line, "jfcore")) yes = 1;
    fclose(f);
    return yes;
}
/* the layer JF CORE took (its log: "freie Ebene N"), so we never pick it even while JF CORE has it hidden */
static uint32_t jfcore_plane(void) {
    const char *paths[] = { "/data/jf-addins/log.txt", "/nvme/.jf-addins/log.txt", NULL };
    uint32_t pl = 0;
    for (int i = 0; paths[i] && !pl; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        if (fseek(f, 0, SEEK_END) == 0) { long n = ftell(f); fseek(f, n > 262144 ? n - 262144 : 0, SEEK_SET); }
        char line[600];
        while (fgets(line, sizeof line, f)) { char *q = strstr(line, "freie Ebene "); if (q) { unsigned v = 0; if (sscanf(q + 12, "%u", &v) == 1 && v) pl = v; } }
        fclose(f);
    }
    return pl;
}
static int is_foreign(uint32_t id) { for (int i = 0; i < S.n_foreign; i++) if (S.foreign[i] == id) return 1; return 0; }
static void add_foreign(uint32_t id) { if (id && !is_foreign(id) && S.n_foreign < 16) S.foreign[S.n_foreign++] = id; }

static int find_overlay(void) {
    uint32_t ids[16];
    struct jdrm_plane_res pr; memset(&pr, 0, sizeof pr); pr.plane_id_ptr = (uintptr_t)ids; pr.count_planes = 16;
    if (xioctl(S.fd, JDRM_GETPLANERESOURCES, &pr)) { err("GETPLANERESOURCES: %s", strerror(errno)); return 0; }
    uint32_t best = 0;
    unsigned np = pr.count_planes < 16 ? pr.count_planes : 16;
    for (unsigned ii = 0; ii < np; ii++) {
        unsigned i = S.polite ? np - 1 - ii : ii;   /* polite: from the other end than JF CORE, which takes the first free one */
        if (is_foreign(ids[i])) continue;
        uint32_t fmts[64];
        struct jdrm_get_plane gp; memset(&gp, 0, sizeof gp); gp.plane_id = ids[i]; gp.format_type_ptr = (uintptr_t)fmts; gp.count_format_types = 64;
        if (xioctl(S.fd, JDRM_GETPLANE, &gp)) continue;
        if (!(gp.possible_crtcs & (1u << S.crtc_idx))) continue;
        if (gp.fb_id || ids[i] == S.mpc_plane) continue;
        int ok = 0;
        for (unsigned f = 0; f < gp.count_format_types && f < 64; f++) if (fmts[f] == JDRM_FMT_XRGB8888 || fmts[f] == JDRM_FMT_ARGB8888) ok = 1;
        if (!ok) continue;
        uint64_t t = plane_type(ids[i]);
        if (t == 2) continue;          /* cursor */
        if (t == 0) { best = ids[i]; break; }   /* overlay */
        if (!best && t != 1) best = ids[i];
    }
    S.ov_plane = best;
    if (!best) err("no free overlay plane");
    else ov_props(best);
    return best != 0;
}

/* ------------------------------------------------------------------ geometry
 * Everything here is in the panel buffer's own pixels (portrait 800 x 1280 on the MPC: MPC rotates its picture).
 * o: 0 the buffer is landscape, 1 / 2 portrait, rotated one way or the other. */
typedef struct { int x, y, w, h; } box_t;

static inline int is_key(uint32_t p) {
    int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
    return g > 200 && r < 70 && b < 70;   /* tolerant: the colour may pass a converter on the way */
}

/* finds the visual area: the one rectangle in MPC's frame filled with the key colour, wherever MPC put it */
static int scan_key(const uint8_t *px, uint32_t pitch, box_t *out) {
    const int st = 6;
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1, n = 0;
    for (int y = st / 2; y < (int)S.fbh; y += st) {
        const uint32_t *row = (const uint32_t *)(px + (size_t)y * pitch);
        for (int x = st / 2; x < (int)S.fbw; x += st)
            if (is_key(row[x])) { n++; if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    }
    if (n < 40) return 0;
    long cells = (long)((x1 - x0) / st + 1) * ((y1 - y0) / st + 1);
    if (n * 100 < cells * 88) return 0;   /* not a filled rectangle (a popup over it, or stray pixels): hide */
    /* exact edges along the middle lines */
    int my = (y0 + y1) / 2, mx = (x0 + x1) / 2;
    const uint32_t *mrow = (const uint32_t *)(px + (size_t)my * pitch);
    while (x0 > 0 && is_key(mrow[x0 - 1])) x0--;
    while (x0 < x1 && !is_key(mrow[x0])) x0++;
    while (x1 < (int)S.fbw - 1 && is_key(mrow[x1 + 1])) x1++;
    #define KEYAT(xx, yy) is_key(*(const uint32_t *)(px + (size_t)(yy) * pitch + (size_t)(xx) * 4))
    while (y0 > 0 && KEYAT(mx, y0 - 1)) y0--;
    while (y0 < y1 && !KEYAT(mx, y0)) y0++;
    while (y1 < (int)S.fbh - 1 && KEYAT(mx, y1 + 1)) y1++;
    #undef KEYAT
    out->x = x0; out->y = y0; out->w = x1 - x0 + 1; out->h = y1 - y0 + 1;
    return out->w >= 64 && out->h >= 64;
}

/* the largest 16:10 picture (landscape) inside a buffer box, centred */
static box_t fit_box(box_t b, int o) {
    int LW = o ? b.h : b.w, LH = o ? b.w : b.h, w = LW, h = LH;
    if (LW * 10 > LH * 16) w = LH * 16 / 10; else h = LW * 10 / 16;
    int dx = (LW - w) / 2, dy = (LH - h) / 2;
    box_t r = b;
    if (o == 0) { r.x += dx; r.y += dy; r.w = w; r.h = h; }
    else { r.x += dy; r.y += dx; r.w = h; r.h = w; }
    return r;
}

/* ------------------------------------------------------------------ blits */
/* src (sw x sh, landscape) -> dst buffer box, bilinear, rotated by o. key (REPLACE): only key-coloured pixels. */
static void blit(const uint32_t *src, int sw, int sh, uint8_t *dst, uint32_t pitch, int o, const box_t *b,
                 const uint32_t *key, uint32_t kpitch_px, int y_from, int y_to) {
    int LW = o ? b->h : b->w, LH = o ? b->w : b->h;
    for (int y = b->y + y_from; y < b->y + y_to && y < b->y + b->h; y++) {
        uint32_t *row = (uint32_t *)(dst + (size_t)y * pitch);
        const uint32_t *krow = key ? key + (size_t)y * kpitch_px : NULL;
        for (int x = b->x; x < b->x + b->w; x++) {
            int u, v;   /* landscape position inside the picture */
            if (o == 0) { u = x - b->x; v = y - b->y; }
            else if (o == 1) { u = b->y + b->h - 1 - y; v = x - b->x; }
            else { u = y - b->y; v = b->x + b->w - 1 - x; }
            if (krow && !is_key(krow[x])) { row[x] = krow[x]; continue; }
            int ux = (int)(((int64_t)u * 2 + 1) * sw * 128 / LW) - 128, uy = (int)(((int64_t)v * 2 + 1) * sh * 128 / LH) - 128;
            int ix = ux >> 8, iy = uy >> 8, fx = ux & 255, fy = uy & 255;
            if (ix < 0) { ix = 0; fx = 0; } if (ix >= sw - 1) { ix = sw - 2; fx = 255; }
            if (iy < 0) { iy = 0; fy = 0; } if (iy >= sh - 1) { iy = sh - 2; fy = 255; }
            const uint32_t *p0 = src + (size_t)iy * sw + ix, *p1 = p0 + sw;
            uint32_t a = p0[0], bb = p0[1], c = p1[0], d = p1[1];
            uint32_t rb0 = (a & 0xff00ff) * (256 - fx) + (bb & 0xff00ff) * fx, g0 = (a & 0xff00) * (256 - fx) + (bb & 0xff00) * fx;
            uint32_t rb1 = (c & 0xff00ff) * (256 - fx) + (d & 0xff00ff) * fx, g1 = (c & 0xff00) * (256 - fx) + (d & 0xff00) * fx;
            rb0 = (rb0 >> 8) & 0xff00ff; rb1 = (rb1 >> 8) & 0xff00ff; g0 = (g0 >> 8) & 0xff00; g1 = (g1 >> 8) & 0xff00;
            row[x] = (((rb0 * (256 - fy) + rb1 * fy) >> 8) & 0xff00ff) | (((g0 * (256 - fy) + g1 * fy) >> 8) & 0xff00) | 0xff000000u;
        }
    }
}

/* our frame rotated 1:1 into a plane buffer (the display scales it) */
static void blit_rot(const uint32_t *src, int sw, int sh, dumb_t *d, int o) {
    for (int y = 0; y < (int)d->h; y++) {
        uint32_t *row = (uint32_t *)(d->px + (size_t)y * d->pitch);
        if (o == 0) { const uint32_t *sr = src + (size_t)y * sw; for (int x = 0; x < sw; x++) row[x] = sr[x] | 0xff000000u; continue; }
        for (int x = 0; x < (int)d->w; x++) {
            int lx, ly;
            if (o == 1) { lx = (int)d->h - 1 - y; ly = x; } else { lx = y; ly = (int)d->w - 1 - x; }
            row[x] = src[(size_t)ly * sw + lx] | 0xff000000u;
        }
    }
}

/* a second thread for the CPU-scaled blit */
static struct { pthread_t th; pthread_mutex_t mu; pthread_cond_t cv, dn; int go, done, started;
    const uint32_t *src; int sw, sh; uint8_t *dst; uint32_t pitch; int o; box_t b; const uint32_t *key; uint32_t kp; int h2; } B;
static void *blit_thread(void *a) {
    (void)a;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 8);
    pthread_mutex_lock(&B.mu);
    for (;;) {
        while (!B.go) pthread_cond_wait(&B.cv, &B.mu);
        B.go = 0;
        pthread_mutex_unlock(&B.mu);
        blit(B.src, B.sw, B.sh, B.dst, B.pitch, B.o, &B.b, B.key, B.kp, B.h2, 1 << 20);
        pthread_mutex_lock(&B.mu);
        B.done = 1; pthread_cond_signal(&B.dn);
    }
    return NULL;
}
static void blit2(const uint32_t *src, int sw, int sh, uint8_t *dst, uint32_t pitch, int o, const box_t *b, const uint32_t *key, uint32_t kp) {
    if (!B.started) { pthread_mutex_init(&B.mu, NULL); pthread_cond_init(&B.cv, NULL); pthread_cond_init(&B.dn, NULL); B.started = !pthread_create(&B.th, NULL, blit_thread, NULL) ? 1 : -1; }
    if (B.started < 0) { blit(src, sw, sh, dst, pitch, o, b, key, kp, 0, b->h); return; }
    pthread_mutex_lock(&B.mu);
    B.src = src; B.sw = sw; B.sh = sh; B.dst = dst; B.pitch = pitch; B.o = o; B.b = *b; B.key = key; B.kp = kp; B.h2 = b->h / 2; B.done = 0; B.go = 1;
    pthread_cond_signal(&B.cv);
    pthread_mutex_unlock(&B.mu);
    blit(src, sw, sh, dst, pitch, o, b, key, kp, 0, b->h / 2);
    pthread_mutex_lock(&B.mu);
    while (!B.done) pthread_cond_wait(&B.dn, &B.mu);
    pthread_mutex_unlock(&B.mu);
}

/* waits for the display's vertical blank number `seq` (absolute; 0 = the next one). Returns the blank reached, or 0. */
struct jdrm_vblank { uint32_t type, sequence; unsigned long tv_sec, tv_usec; };
#define JDRM_WAIT_VBLANK DRM_IOWR(0x3a, struct jdrm_vblank)
static uint32_t wait_vblank(uint32_t seq) {
    struct jdrm_vblank v; memset(&v, 0, sizeof v);
    uint32_t hi = S.crtc_idx > 1 ? ((uint32_t)S.crtc_idx << 1) & 0x3e : S.crtc_idx == 1 ? 0x20000000u : 0;
    v.type = (seq ? 0x0u : 0x1u) | hi;   /* ABSOLUTE or RELATIVE */
    v.sequence = seq ? seq : 1;
    if (rioctl(S.fd, JDRM_WAIT_VBLANK, &v)) return 0;
    return v.sequence ? v.sequence : 1;
}


/* ------------------------------------------------------------------ touch (full screen exit) */
static int open_touch(void) {
    for (int i = 0; i < 16; i++) {
        char p[32]; snprintf(p, sizeof p, "/dev/input/event%d", i);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long bits[(ABS_MAX + 1) / (8 * sizeof(long)) + 1]; memset(bits, 0, sizeof bits);
        if (rioctl(fd, EVIOCGBIT(EV_ABS, sizeof bits), bits) >= 0 && (bits[ABS_MT_POSITION_X / (8 * sizeof(long))] >> (ABS_MT_POSITION_X % (8 * sizeof(long))) & 1)) return fd;
        close(fd);
    }
    return -1;
}
static void touch_poll(void) {
    if (S.full && S.touch_fd < 0) { S.touch_fd = open_touch(); if (S.touch_fd >= 0) rioctl(S.touch_fd, EVIOCGRAB, (void *)1); S.touch_down = 0; }
    if (!S.full && S.touch_fd >= 0) { rioctl(S.touch_fd, EVIOCGRAB, NULL); close(S.touch_fd); S.touch_fd = -1; }
    if (S.touch_fd < 0) return;
    struct input_event ev[32];
    ssize_t n;
    while ((n = read(S.touch_fd, ev, sizeof ev)) > 0)
        for (int i = 0; i < (int)(n / sizeof ev[0]); i++)
            if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH) {
                if (ev[i].value) S.touch_down = 1;
                else if (S.touch_down) { S.touch_down = 0; S.full = 0; if (S.cb.exit_full) S.cb.exit_full(S.cb.ctx); }
            }
}

/* ------------------------------------------------------------------ the thread */
static int setplane(uint32_t fb, int x, int y, int w, int h, int sw, int sh) {
    struct jdrm_set_plane sp; memset(&sp, 0, sizeof sp);
    sp.plane_id = S.ov_plane; sp.crtc_id = S.crtc_id; sp.fb_id = fb;
    sp.crtc_x = x; sp.crtc_y = y; sp.crtc_w = w; sp.crtc_h = h;
    sp.src_x = 0; sp.src_y = 0; sp.src_w = (uint32_t)sw << 16; sp.src_h = (uint32_t)sh << 16;
    int r = -1;
    for (int tries = 0; tries < 8; tries++) {   /* EBUSY: MPC's own commit is still pending; that is no refusal */
        pthread_mutex_lock(&S.mu);
        r = xioctl(S.fd, JDRM_SETPLANE, &sp);
        pthread_mutex_unlock(&S.mu);
        if (!r || (errno != EBUSY && errno != EINTR && errno != EAGAIN)) break;
        usleep(2000);
    }
    return r;
}
static void ov_hide(void) {
    if (!S.ov_shown) return;
    struct jdrm_set_plane sp; memset(&sp, 0, sizeof sp); sp.plane_id = S.ov_plane; sp.crtc_id = S.crtc_id;
    pthread_mutex_lock(&S.mu); S.ov_shown = 0; xioctl(S.fd, JDRM_SETPLANE, &sp); pthread_mutex_unlock(&S.mu);
}
static int atomic_fb(uint32_t fb) {
    uint32_t obj = S.mpc_plane, cnt = 1, prop = S.fbprop; uint64_t val = fb;
    struct jdrm_atomic a; memset(&a, 0, sizeof a);
    a.count_objs = 1; a.objs_ptr = (uintptr_t)&obj; a.count_props_ptr = (uintptr_t)&cnt; a.props_ptr = (uintptr_t)&prop; a.prop_values_ptr = (uintptr_t)&val;
    pthread_mutex_lock(&S.mu);
    int r = xioctl(S.fd, JDRM_ATOMIC, &a);
    pthread_mutex_unlock(&S.mu);
    return r;
}
static void rp_stop(void) {
    if (!S.rp_active) return;
    pthread_mutex_lock(&S.mu); S.rp_active = 0; S.rp_front = 0; pthread_mutex_unlock(&S.mu);
    if (S.mpc_plane && S.fbprop && S.mpc_fb) atomic_fb(S.mpc_fb);
}

static void render_size(int q, int *w, int *h) {   /* one 16:10 picture for every window: the preview shows the full screen */
    static const int W[] = { 640, 384, 512, 640, 800, 1280 };
    if (q < 0 || q > 5) q = 0;
#ifndef __aarch64__
    if (q == SQ_MAX) q = SQ_ULTRA;   /* Live 1: 1280x800 does not fit next to a beat */
#endif
    *w = W[q]; *h = W[q] * 10 / 16;
}

/* How much of each display frame the picture may take. The Live 1 has 4 small cores and the MPC's audio needs
   most of them while a beat runs, so JF VIZ keeps to a small share there and gives up detail first. The Live III
   (8 cores, 4 of them big) can spend more, up to 1280x800. */
#ifdef __aarch64__
/* 1.4.1: AUTO stays at social-video detail (640x400, scaled up by the display) and takes at most ~45 % of a frame.
   ULTRA and MAX can still be picked by hand. */
#define Q_START SQ_HIGH
#define Q_MIN SQ_ECO
#define Q_MAX SQ_HIGH
#define BUDGET_HI 0.45
#define BUDGET_LO 0.20
#define SCR_NICE 10
#else
#define Q_START SQ_STD
#define Q_MIN SQ_ECO
#define Q_MAX SQ_HIGH
#define BUDGET_HI 0.50
#define BUDGET_LO 0.22
#define SCR_NICE 14
#endif
static void install_drm_hook(void);
static void *thread_main(void *arg) {
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), SCR_NICE);
#ifdef __aarch64__
    if (sysconf(_SC_NPROCESSORS_ONLN) >= 8) { cpu_set_t cs; CPU_ZERO(&cs); for (int c = 4; c < 7; c++) CPU_SET(c, &cs); sched_setaffinity(0, sizeof cs, &cs); }   /* not core 7 (the fastest): left to MPC */
#endif
    uint32_t *frame = NULL; size_t frame_cap = 0;
    double fps_t0 = now(), last_det = 0, win_t0 = now(), last_t = now();
    int fps_n = 0, auto_q = Q_START, period = 1, slow_win = 0, fast_win = 0, have_box = 0;
    uint32_t last_mfb = 0, vbl = 0;
    double rsum = 0; int rn = 0;
    box_t box = { 0, 0, 0, 0 };
    while (!S.quit) {
        double t = now();
        if (S.mode == SM_OFF) { ov_hide(); rp_stop(); S.vis = 0; usleep(100000); continue; }
        if (!S.ready) {
            if (t < S.fail_until) { usleep(200000); continue; }
            S.ready = find_drm_fd() && find_crtc();
            if (S.ready) { fbmap_t *m = map_fb(S.mpc_fb); if (m) { S.fbw = m->w; S.fbh = m->h; } else S.ready = 0; }
            if (!S.ready) { S.fail_until = (int)t + 3; continue; }
            S.orient = S.fbw > S.fbh ? 0 : 1;
            S.polite = jfcore_present();
            if (S.polite) {
                uint32_t jp = jfcore_plane();
                add_foreign(jp);
                if (S.mode == SM_REPLACE) S.mode = SM_AUTO;   /* never draw into MPC's picture next to JF CORE */
                jlog("screen: JF CORE runs here (its layer %u): sharing the display, no REPLACE, no hook", jp);
            }
            if (S.mode != SM_REPLACE) find_overlay();
#ifdef __aarch64__
            /* Live III: MPC commits its whole display state, which can switch a foreign layer off at every frame (the
               picture flickers, the green key shows). The hook keeps our layer in those commits. */
            if (S.mode != SM_REPLACE && S.ov_plane && !S.rp_hooked && !S.polite) install_drm_hook();
            S.ov_guard = S.rp_hooked;
#endif
            jlog("screen: DRM fd %d, crtc %d (%d Hz), MPC frame %ux%u, overlay plane %u", S.fd, S.crtc_id, S.hz, S.fbw, S.fbh, S.ov_plane);
        }
        /* MPC's current frame, and where the visual area is in it (looked for a few times a second) */
        uint32_t mfb = S.mpc_fb;
        if (!S.rp_hooked || !mfb) {
            struct jdrm_crtc c; memset(&c, 0, sizeof c); c.crtc_id = S.crtc_id;
            if (!xioctl(S.fd, JDRM_GETCRTC, &c) && c.fb_id && c.fb_id != S.rp[0].fb && c.fb_id != S.rp[1].fb) mfb = S.mpc_fb = c.fb_id;
        }
        fbmap_t *m = map_fb(mfb);
        if (m && (mfb != last_mfb || t - last_det > 0.2 || (S.rp_active && S.snap_seq != S.mpc_seq))) {
            struct jdma_sync sy = { 1 }; rioctl(m->dfd, JDMA_BUF_SYNC, &sy);
            box_t nb; int ok = scan_key(m->px, m->pitch, &nb);
            sy.flags = 4 | 1; rioctl(m->dfd, JDMA_BUF_SYNC, &sy);
            if (ok && (!have_box || nb.x != box.x || nb.y != box.y || nb.w != box.w || nb.h != box.h)) jlog("screen: visual area at %d,%d %dx%d", nb.x, nb.y, nb.w, nb.h);
            if (ok) box = nb;
            have_box = ok; last_det = t; last_mfb = mfb;
        }
        touch_poll();
        S.vis = have_box || S.full;
        if (!S.vis) { ov_hide(); rp_stop(); usleep(40000); last_t = now(); continue; }
        int o = S.orient;
        box_t full = { 0, 0, (int)S.fbw, (int)S.fbh };
        box_t tb = fit_box(S.full ? full : box, o);
        int q = S.quality == SQ_AUTO ? auto_q : S.quality, w, h;
        render_size(q, &w, &h);
        if ((size_t)w * h > frame_cap) { free(frame); frame_cap = (size_t)w * h; frame = malloc(frame_cap * 4); if (!frame) { frame_cap = 0; usleep(100000); continue; } }
        S.rw = w; S.rh = h;
        /* the animation advances by whole display frames, so motion stays even */
        float dt = vbl ? (float)period / (S.hz > 0 ? S.hz : 60) : (float)(t - last_t);
        last_t = t;
        double t0 = now();
        S.cb.render(S.cb.ctx, frame, w, h, w, dt);
        double t1 = now();
        /* wait for the display, then draw into the visible buffer: a small copy, done before the scan reaches it */
        if (S.mode != SM_REPLACE && !S.auto_rp && S.ov_plane) {   /* REPLACE waits in its own commit */
            if (vbl) { uint32_t got = wait_vblank(vbl + period); vbl = got ? got : 0; }
            else vbl = wait_vblank(0);
        } else vbl = 0;
        double t2 = now();
        int use_ov = S.ov_plane && S.mode != SM_REPLACE && !S.auto_rp;
        if (use_ov) {
            int hw = S.ov_scale_ok >= 0;
            int pw = hw ? (o == 0 ? w : h) : tb.w, ph = hw ? (o == 0 ? h : w) : tb.h;
            dumb_t *d = &S.ov[0];
            if (d->fb && (d->w != (uint32_t)pw || d->h != (uint32_t)ph)) { ov_hide(); dumb_free(d); }
            if (!d->fb && !dumb_create(d, pw, ph)) { S.ov_plane = 0; continue; }
            if (hw) blit_rot(frame, w, h, d, o);
            else { box_t zb = { 0, 0, pw, ph }; blit2(frame, w, h, d->px, d->pitch, o, &zb, NULL, 0); }
            int need = !S.ov_shown || S.ov_x != tb.x || S.ov_y != tb.y || S.ov_w != tb.w || S.ov_h != tb.h;
#ifdef __aarch64__
            const double chk = 0;      /* every frame: a taken layer comes back at once */
#else
            const double chk = 0.5;
#endif
            if (!need && t - S.ov_check >= chk) {
                S.ov_check = t;
                struct jdrm_get_plane gp; memset(&gp, 0, sizeof gp); gp.plane_id = S.ov_plane;
                if (!xioctl(S.fd, JDRM_GETPLANE, &gp) && gp.fb_id != d->fb) {
                    if (gp.fb_id) {
                        /* someone else shows a picture on this layer (JF CORE, another plugin): never fight, take another one */
                        jlog("screen: layer %u is in use by someone else (picture %u): moving off it", S.ov_plane, gp.fb_id);
                        add_foreign(S.ov_plane);
                        dumb_free(d);
                        pthread_mutex_lock(&S.mu); S.ov_shown = 0; pthread_mutex_unlock(&S.mu);
                        S.ov_plane = 0; S.steals = 0;
                        if (!find_overlay()) { err("no free display layer (JF CORE and others use them): TV paused"); usleep(500000); }
                        continue;
                    }
                    need = 1;
                    if (t - S.steal_t0 > 2) { S.steal_t0 = t; S.steals = 0; }
                    if (++S.steals >= 6 && S.mode == SM_AUTO && !S.polite) {
                        /* MPC keeps taking the layer back: draw into MPC's own picture instead */
                        jlog("screen: MPC switched the overlay off %d times in 2 s (guarded %u): AUTO uses REPLACE", S.steals, S.guarded);
                        ov_hide(); dumb_free(d); S.auto_rp = 1; continue;
                    }
                }
            }
            if (need) {
                if (setplane(d->fb, tb.x, tb.y, tb.w, tb.h, pw, ph)) {
                    if (hw) { err("display does not scale the plane (%s): scaling on the CPU", strerror(errno)); S.ov_scale_ok = -1; ov_hide(); dumb_free(d); continue; }
                    err("overlay plane refused: %s", strerror(errno)); ov_hide(); dumb_free(d); S.ov_plane = 0; continue;
                }
                if (hw && S.ov_scale_ok == 0) { S.ov_scale_ok = 1; jlog("screen: overlay plane %u, hardware scaling %dx%d -> %dx%d", S.ov_plane, pw, ph, tb.w, tb.h); }
                pthread_mutex_lock(&S.mu);
                S.ov_shown = 1; S.ov_x = tb.x; S.ov_y = tb.y; S.ov_w = tb.w; S.ov_h = tb.h; S.ov_src_w = pw; S.ov_src_h = ph; S.ov_fb = d->fb;
                pthread_mutex_unlock(&S.mu);
            }
            S.active_mode = SM_OVERLAY;
        } else if ((S.mode == SM_REPLACE || S.auto_rp) && !S.rp_hooked) {
            install_drm_hook();
            if (!S.rp_hooked) { err("REPLACE: could not hook MPC's screen calls"); usleep(500000); continue; }
        } else if (S.rp_hooked && S.mpc_plane && S.fbprop) {   /* REPLACE */
            if (!S.rp[0].fb) {
                if (!dumb_create(&S.rp[0], S.fbw, S.fbh) || !dumb_create(&S.rp[1], S.fbw, S.fbh)) { dumb_free(&S.rp[0]); dumb_free(&S.rp[1]); S.mode = SM_OFF; continue; }
                S.snap = malloc((size_t)S.fbw * S.fbh * 4); S.snap_seq = 0;
                if (!S.snap) { S.mode = SM_OFF; continue; }
            }
            if (S.snap_seq != S.mpc_seq || !S.rp_active) {
                S.snap_seq = S.mpc_seq;
                if (m) for (uint32_t y = 0; y < S.fbh; y++) memcpy(S.snap + (size_t)y * S.fbw, m->px + (size_t)y * m->pitch, S.fbw * 4);
            }
            dumb_t *d = &S.rp[S.rp_cur];
            for (uint32_t y = 0; y < S.fbh; y++) memcpy(d->px + (size_t)y * d->pitch, S.snap + (size_t)y * S.fbw, S.fbw * 4);
            if (S.full) { box_t fb2 = full; uint32_t *dp = (uint32_t *)d->px; for (uint32_t y = 0; y < S.fbh; y++) memset(dp + (size_t)y * (d->pitch / 4), 0, S.fbw * 4); blit2(frame, w, h, d->px, d->pitch, o, &tb, NULL, 0); (void)fb2; }
            else blit2(frame, w, h, d->px, d->pitch, o, &tb, S.snap, S.fbw);
            pthread_mutex_lock(&S.mu); S.rp_active = 1; S.rp_front = d->fb; pthread_mutex_unlock(&S.mu);
            if (atomic_fb(d->fb)) { err("own commit refused: %s", strerror(errno)); rp_stop(); S.mode = SM_OFF; continue; }
            S.rp_cur ^= 1; S.active_mode = SM_REPLACE;
        } else {
            if (S.mode != SM_REPLACE && !S.auto_rp) {   /* no layer: look again now and then (one may come free), never take MPC's picture */
                static double last_try;
                if (t - last_try > 2.0) { last_try = t; if (find_overlay()) continue; }
                err(S.polite ? "no free display layer (JF CORE uses it): TV paused" : "no free display layer");
                usleep(200000); continue;
            }
            err("REPLACE: waiting for MPC to draw");
            usleep(200000); continue;
        }
        double t3 = now();
        S.ms_render = S.ms_render * 0.9f + (float)(t1 - t0) * 100; S.ms_blit = S.ms_blit * 0.9f + (float)(t3 - t2) * 100;
        rsum += (t1 - t0) + (t3 - t2); rn++; fps_n++;
        if (t3 - fps_t0 >= 1) {
            S.fps_meas = fps_n / (float)(t3 - fps_t0); fps_n = 0; fps_t0 = t3;
            static int logged; static unsigned last_g;
            if (logged < 6 && (S.guarded != last_g || !logged)) { logged++; last_g = S.guarded; jlog("screen: %s %.0f fps, layer kept in %u MPC commits", S.active_mode == SM_REPLACE ? "replace" : "overlay", S.fps_meas, S.guarded); }
        }
        /* every 3 s: steady frame rate first (60 or 30), then the most detail that keeps it */
        if (t3 - win_t0 >= 3 && rn) {
            double avg = rsum / rn, frame_t = 1.0 / (S.hz > 0 ? S.hz : 60);
            int want_period = S.fps == 30 ? 2 : 1;
            if (avg > frame_t * period * BUDGET_HI) { slow_win++; fast_win = 0; }
            else if (avg < frame_t * period * BUDGET_LO) { fast_win++; slow_win = 0; }
            else slow_win = fast_win = 0;
            if (slow_win >= 2) {
                if (S.quality == SQ_AUTO && auto_q > Q_MIN) { auto_q--; jlog("screen: quality down to %d (%.1f ms)", auto_q, avg * 1000); }
                else if (period < 2) { period = 2; jlog("screen: 30 fps (%.1f ms per frame)", avg * 1000); }
                slow_win = 0;
            } else if (fast_win >= 3) {
                if (period > want_period && avg < frame_t * BUDGET_LO) { period = want_period; jlog("screen: back to %d fps", (S.hz > 0 ? S.hz : 60) / period); }
                else if (S.quality == SQ_AUTO && auto_q < Q_MAX) { auto_q++; jlog("screen: quality up to %d", auto_q); }
                fast_win = 0;
            }
            if (want_period == 2) period = 2;
            rsum = 0; rn = 0; win_t0 = t3;
        }
        if (!vbl) {   /* no vblank from the display: pace by the clock */
            double target = (S.fps == 30 ? 2.0 : 1.0) / 60, spent = now() - t;
            if (spent < target - 0.002) usleep((useconds_t)((target - spent - 0.001) * 1e6));
        }
    }
    ov_hide(); rp_stop();
    dumb_free(&S.ov[0]); dumb_free(&S.ov[1]); dumb_free(&S.rp[0]); dumb_free(&S.rp[1]);
    free(S.snap); S.snap = NULL; unmap_all(); free(frame);
    if (S.touch_fd >= 0) { rioctl(S.touch_fd, EVIOCGRAB, NULL); close(S.touch_fd); S.touch_fd = -1; }
    return NULL;
}


static void install_drm_hook(void) {
    int a = hook_install("ioctl", (void *)hk_ioctl, (void **)&orig_ioctl);
    int b = hook_install("__ioctl_time64", (void *)hk_ioctl64, (void **)&orig_ioctl64);
    jlog("screen: DRM hook %d + %d slots", a, b);
    if (a + b > 0) { S.hooked_ioctl = 1; S.rp_hooked = 1; }
}

/* ------------------------------------------------------------------ API */
void scr_start(const scr_cb_t *cb) {
    if (S.running) { S.cb = *cb; return; }
    S.cb = *cb;
    hook_pin_self();
    /* the original is stored before any slot changes, so a call that races the patch always has somewhere to go.
       CRATE RIPPA has no use for the hardware pads here (no hw_note): no MIDI hook then */
    if (cb->hw_note) {
        if (hook_install("snd_rawmidi_read", (void *)hk_rawmidi_read, (void **)&real_rawmidi_read) > 0) S.hooked_midi = 1;
        p_rawmidi_name = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "snd_rawmidi_name");
        jlog("start: pad hook %s", S.hooked_midi ? "on" : "not found");
    }
    S.quit = 0; S.running = 1;
    if (pthread_create(&S.th, NULL, thread_main, NULL)) S.running = 0;
}

void scr_stop(void) {
    if (!S.running) return;
    S.quit = 1;
    pthread_join(S.th, NULL);
    S.running = 0;   /* the hooks stay in place and pass everything through */
}

void scr_config(int full, int quality, int fps, int mode) { S.full = full; S.quality = quality; S.fps = fps; if (mode != S.mode) S.auto_rp = 0; S.mode = mode; }
void scr_rects(const srect_t *r, int n) { if (n > MAXR) n = MAXR; memcpy(S.rects, r, n * sizeof *r); S.nrects = n; }
int scr_running(void) { return S.running; }
int scr_hooked(void) { return S.hooked_ioctl + 2 * S.hooked_midi; }

void scr_status(char *buf, int len) {
    if (S.mode == SM_OFF) { snprintf(buf, len, "SCREEN OFF"); return; }
    if (!S.ready) { snprintf(buf, len, "SCREEN: waiting%s%s", S.last_err[0] ? " - " : "", S.last_err); return; }
    if (!S.vis) { snprintf(buf, len, "%s %s - %s", S.ov_plane ? "OVERLAY" : "REPLACE", S.hooked_midi ? "PADS OK" : "NO PAD HOOK", "visual area not on screen"); return; }
    snprintf(buf, len, "%s%s %dx%d %.0f FPS %.1f+%.1f MS", S.active_mode == SM_REPLACE ? (S.auto_rp ? "AUTO REPLACE" : "REPLACE") : "OVERLAY",
             S.active_mode == SM_OVERLAY ? (S.ov_scale_ok > 0 ? " HW" : " SW") : "", S.rw, S.rh, S.fps_meas, S.ms_render, S.ms_blit);
}

#ifdef SCREEN_TEST
int scr_test_scan(const uint8_t *px, uint32_t pitch, int w, int h, int *bx, int *by, int *bw, int *bh) {
    S.fbw = w; S.fbh = h; box_t b; int ok = scan_key(px, pitch, &b);
    *bx = b.x; *by = b.y; *bw = b.w; *bh = b.h; return ok;
}
void scr_test_fit(int x, int y, int w, int h, int o, int *r) { box_t b = { x, y, w, h }, f = fit_box(b, o); r[0] = f.x; r[1] = f.y; r[2] = f.w; r[3] = f.h; }
void scr_test_blit(const uint32_t *src, int sw, int sh, uint8_t *dst, uint32_t pitch, int o, int x, int y, int w, int h, int fbw, int fbh) {
    S.fbw = fbw; S.fbh = fbh; box_t b = { x, y, w, h }; blit(src, sw, sh, dst, pitch, o, &b, NULL, 0, 0, h);
}
#endif
