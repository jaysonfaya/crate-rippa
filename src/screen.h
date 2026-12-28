/* JF VIZ (JJ DA PLUG): showing the visuals on the MPC's own screen. See screen.c. */
#pragma once
#include <stdint.h>

/* the skin paints the visual area in this exact colour; the screen layer looks for it in MPC's picture */
#define KEY_R 3
#define KEY_G 251
#define KEY_B 7
#define KEY_RGB 0x03FB07u

typedef struct { int x, y, w, h; } srect_t;   /* landscape screen pixels, 1280 x 800 */

typedef struct {
    /* renders one frame of w x h into out (XRGB8888); dt in seconds */
    void (*render)(void *ctx, uint32_t *out, int w, int h, int stride, float dt);
    /* a note-on from the MPC's own controls (pads and buttons), channel 0..15 */
    void (*hw_note)(void *ctx, int ch, int note, int vel);
    void (*exit_full)(void *ctx);
    void *ctx;
} scr_cb_t;

enum { SQ_AUTO, SQ_ECO, SQ_STD, SQ_HIGH, SQ_ULTRA, SQ_MAX };
enum { SM_AUTO, SM_OVERLAY, SM_REPLACE, SM_OFF };

void scr_start(const scr_cb_t *cb);
void scr_stop(void);
void scr_config(int full, int quality, int fps, int mode);
void scr_rects(const srect_t *r, int n);     /* where the visual area can be (one per skin tab that has one) */
void scr_status(char *buf, int len);
int scr_hooked(void);
void scr_log_path(const char *path);
int scr_running(void);
