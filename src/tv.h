/* CRATE RIPPA (JJ DA PLUG): the picture side. A song's video lives as small JPEG frames in memory (a vclip); a chop frozen
 * from an older song keeps the frames of its stretch. The TV (screen.c draws it over the skin's key area) shows the frame
 * of the deck's position, or of the pad that sounds last. MIT. */
#pragma once
#include <stdint.h>

#define TV_FPS 15.0f       /* frames a second kept for the TV */
#define TV_W 256           /* their size: 16:10, the shape of the TV's glass (1.1: 192 x 120; those still decode) */
#define TV_H 160

typedef struct vclip {
    struct vclip *next;    /* the list of live clips (vc_lock) */
    float fps;
    int k0;                /* frame k shows song time (k0 + k) / fps */
    int n, cap;
    uint8_t **f;           /* JPEG bytes */
    int *sz;
} vclip_t;

/* every vclip is in one list; the screen thread only touches a clip while it holds the lock and after vc_live() said yes */
void vc_lock(void);
void vc_unlock(void);
vclip_t *vc_new(float fps, int k0);
void vc_free(vclip_t *c);                                  /* takes the lock itself */
int vc_live(const vclip_t *c);                             /* under the lock */
int vc_append(vclip_t *c, const uint8_t *jpg, int n);      /* under the lock */
vclip_t *vc_slice(vclip_t *src, int k0, int k1);           /* frames [k0, k1): a new clip (takes the lock) */
int vc_save(vclip_t *c, const char *path);                 /* "CRV1" file (takes the lock) */
vclip_t *vc_load(const char *path);
/* the frame for song time sec: copies its JPEG into *buf (grown as needed); returns the frame index, -1 none. Under the lock. */
int vc_frame(const vclip_t *c, double sec, uint8_t **buf, int *cap, int *len);

int jpg_encode(const uint8_t *rgb, int w, int h, int quality, uint8_t **out, int *n);   /* malloc'd JPEG */
int jpg_decode_xrgb(const uint8_t *jpg, int n, uint32_t *out, int w, int h);             /* exactly w x h or fails */
int jpg_decode_any(const uint8_t *jpg, int n, uint32_t *out, int cap, int *w, int *h);    /* any size up to cap pixels */
int jpg_size(const uint8_t *jpg, int n, int *w, int *h);

/* the TV's glass: img (iw x ih XRGB, may be NULL = no signal) into out (w x h), with scan lines and a soft vignette;
 * no signal shows snow */
void tv_draw(uint32_t *out, int w, int h, int stride, const uint32_t *img, int iw, int ih, unsigned seed);

/* AVI with MJPEG pictures and 16-bit stereo 44.1 kHz sound (what JF VIZ imports by itself), written as .part and renamed */
int avi_write(const char *path, uint8_t *const *jpg, const int *sz, int n, int w, int h, double fps, const int16_t *pcm, int frames);
