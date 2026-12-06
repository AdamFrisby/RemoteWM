/* remotewm-latency-harness: the client-side half of the latency lab (docs/performance/latency.md).
 *
 * Runs on the X display where the CLIENT under test draws (an Xvfb). Finds the probe's magenta-bordered
 * screen inside the client's output, injects input with XTEST (t0, CLOCK_MONOTONIC), watches the client's
 * pixels (XDamage on the root window + MIT-SHM GetImage of the marker, re-read at least every millisecond) and
 * records t1 = when the first read that shows the marker value the input must produce returned (an upper
 * bound: the pixels were on the client's screen by then; the read itself takes ~50 us).
 *
 *   remotewm-latency-harness --scenario key|full|motion|burst|anim --layout probe-layout.json --out samples.csv
 *       [--meta meta.json] [--samples 500] [--gap-min-ms 25] [--gap-max-ms 60] [--timeout-ms 3000]
 *       [--click] [--burst-n 20] [--burst-ms 30] [--anim-s 20] [--calib-timeout-s 90]
 *
 * CSV: scenario,sample,t0_ns,t1_ns,tcursor_ns,expected,observed,status
 *   key/full/motion: one row per input; expected/observed are 12-bit marker values; status ok|timeout|mismatch
 *   burst: one row per key of each burst (t0 = when that key was injected)
 *   anim: one row per newly observed marker value (t0 = -1; join with the probe log for the paint time)
 *   tcursor_ns (motion): when a remote-drawn (green) cursor was first seen at the new position, -1 if never.
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/keysym.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>

#include "common.h"

static Display* dpy;
static Window root;
static int damage_ev = 0, have_damage = 0;
static Damage damage;
/* probe layout (remote coordinates) */
static int L_w, L_h, L_cell, L_bx, L_by;
/* calibrated probe rectangle in client coordinates */
static double C_x0, C_y0, C_sx, C_sy;
/* marker grab region */
static int G_x, G_y, G_w, G_h;
static XImage* gimg;
static XShmSegmentInfo gshm;
static int g_shm = 0;
static long n_grabs = 0;
static double grab_ns_total = 0;
static int64_t g_grab_end = 0; /* when the last grab returned: the pixels read were on screen by then */

static int64_t ms(double v) { return (int64_t)(v * 1e6); }
static void sleep_until(int64_t t) {
    for (;;) {
        int64_t d = t - lab_now_ns();
        if (d <= 0) return;
        struct timespec ts = {d / 1000000000LL, d % 1000000000LL};
        nanosleep(&ts, NULL);
    }
}

static int json_int(const char* s, const char* key) {
    char k[64];
    snprintf(k, sizeof k, "\"%s\":", key);
    const char* p = strstr(s, k);
    return p ? atoi(p + strlen(k)) : -1;
}

static int read_layout(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char buf[1024] = {0};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    L_w = json_int(buf, "w"); L_h = json_int(buf, "h"); L_cell = json_int(buf, "cell");
    L_bx = json_int(buf, "bx"); L_by = json_int(buf, "by");
    return (L_w > 0 && L_h > 0 && L_cell > 0) ? 0 : -1;
}

static inline void px_rgb(XImage* im, int x, int y, int* r, int* g, int* b) {
    unsigned long p = XGetPixel(im, x, y);
    *r = (int)((p >> 16) & 255); *g = (int)((p >> 8) & 255); *b = (int)(p & 255);
}

/* Find the probe's magenta border on the whole screen. */
static int calibrate(void) {
    int sw = DisplayWidth(dpy, DefaultScreen(dpy)), sh = DisplayHeight(dpy, DefaultScreen(dpy));
    XImage* im = XGetImage(dpy, root, 0, 0, (unsigned)sw, (unsigned)sh, AllPlanes, ZPixmap);
    if (!im) return -1;
    int minx = sw, miny = sh, maxx = -1, maxy = -1;
    long count = 0;
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            int r, g, b;
            px_rgb(im, x, y, &r, &g, &b);
            if (r > 190 && g < 80 && b > 190) {
                count++;
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
            }
        }
    XDestroyImage(im);
    if (count < 200 || maxx - minx < 50 || maxy - miny < 50) return -1;
    C_x0 = minx; C_y0 = miny;
    C_sx = (double)(maxx - minx + 1) / L_w;
    C_sy = (double)(maxy - miny + 1) / L_h;
    /* grab region: the marker cells plus a margin */
    G_x = (int)floor(C_x0 + (L_bx - 2) * C_sx);
    G_y = (int)floor(C_y0 + (L_by - 2) * C_sy);
    G_w = (int)ceil((LAB_COLS * L_cell + 4) * C_sx);
    G_h = (int)ceil((LAB_ROWS * L_cell + 4) * C_sy);
    if (G_x < 0) G_x = 0;
    if (G_y < 0) G_y = 0;
    if (G_x + G_w > sw) G_w = sw - G_x;
    if (G_y + G_h > sh) G_h = sh - G_y;
    return 0;
}

static XImage* make_grab_image(int w, int h, XShmSegmentInfo* si, int* shm) {
    Visual* vis = DefaultVisual(dpy, DefaultScreen(dpy));
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    XImage* im = NULL;
    *shm = 0;
    if (XShmQueryExtension(dpy)) {
        im = XShmCreateImage(dpy, vis, (unsigned)depth, ZPixmap, NULL, si, (unsigned)w, (unsigned)h);
        if (im) {
            si->shmid = shmget(IPC_PRIVATE, (size_t)im->bytes_per_line * (size_t)h, IPC_CREAT | 0600);
            si->shmaddr = im->data = si->shmid >= 0 ? shmat(si->shmid, NULL, 0) : (char*)-1;
            si->readOnly = False;
            if (si->shmaddr != (char*)-1 && XShmAttach(dpy, si)) {
                XSync(dpy, False);
                shmctl(si->shmid, IPC_RMID, NULL);
                *shm = 1;
                return im;
            }
            XDestroyImage(im);
        }
    }
    return NULL;
}

static int grab_into(XImage* im, int shm, int x, int y, int w, int h, XImage** out) {
    int64_t a = lab_now_ns();
    if (shm) {
        if (!XShmGetImage(dpy, root, im, x, y, AllPlanes)) return -1;
        *out = im;
    } else {
        *out = XGetImage(dpy, root, x, y, (unsigned)w, (unsigned)h, AllPlanes, ZPixmap);
        if (!*out) return -1;
    }
    g_grab_end = lab_now_ns();
    grab_ns_total += (double)(g_grab_end - a);
    n_grabs++;
    return 0;
}

/* Decode the marker; -1 when no valid value (complement mismatch: torn / smeared / absent). */
static int decode(void) {
    XImage* im;
    if (grab_into(gimg, g_shm, G_x, G_y, G_w, G_h, &im) < 0) return -1;
    unsigned v = 0;
    int ok = 1;
    int bits[LAB_COLS * LAB_ROWS];
    int rad = (int)floor(L_cell * fmin(C_sx, C_sy) * 0.2);
    if (rad < 1) rad = 1;
    for (int c = 0; c < LAB_COLS * LAB_ROWS && ok; c++) {
        double rx = L_bx + (c % LAB_COLS + 0.5) * L_cell, ry = L_by + (c / LAB_COLS + 0.5) * L_cell;
        int cx = (int)lround(C_x0 + rx * C_sx - 0.5) - G_x, cy = (int)lround(C_y0 + ry * C_sy - 0.5) - G_y;
        long sum = 0, n = 0;
        for (int dy = -rad; dy <= rad; dy++)
            for (int dx = -rad; dx <= rad; dx++) {
                int x = cx + dx, y = cy + dy;
                if (x < 0 || y < 0 || x >= im->width || y >= im->height) continue;
                int r, g, b;
                px_rgb(im, x, y, &r, &g, &b);
                sum += (299 * r + 587 * g + 114 * b) / 1000;
                n++;
            }
        if (!n) { ok = 0; break; }
        int lum = (int)(sum / n);
        if (lum > 80 && lum < 175) ok = 0; /* neither black nor white: mid-transition or not the marker */
        bits[c] = lum >= 128;
    }
    if (im != gimg) XDestroyImage(im);
    if (!ok) return -1;
    for (int b = 0; b < LAB_BITS; b++) {
        if (bits[b] == bits[b + LAB_BITS]) return -1;
        v = (v << 1) | (unsigned)bits[b];
    }
    return (int)v;
}

/* Is the probe's solid green pointer drawn into the client's pixels around client point (x, y)? */
static XImage* cimg;
static XShmSegmentInfo cshm;
static int c_shm = 0, C_R = 0;
static int cursor_at(int x, int y) {
    int gx = x - C_R, gy = y - C_R, n = 2 * C_R;
    int sw = DisplayWidth(dpy, DefaultScreen(dpy)), sh = DisplayHeight(dpy, DefaultScreen(dpy));
    if (gx < 0 || gy < 0 || gx + n > sw || gy + n > sh) return 0;
    XImage* im;
    if (grab_into(cimg, c_shm, gx, gy, n, n, &im) < 0) return 0;
    int green = 0;
    for (int yy = 0; yy < n; yy++)
        for (int xx = 0; xx < n; xx++) {
            int r, g, b;
            px_rgb(im, xx, yy, &r, &g, &b);
            if (g > 180 && r < 90 && b < 90) green++;
        }
    if (im != cimg) XDestroyImage(im);
    double need = 0.25 * (24 * C_sx) * (24 * C_sy);
    return green >= (need < 20 ? 20 : need);
}

static void drain_events(void) {
    while (XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (have_damage && ev.type == damage_ev + XDamageNotify) XDamageSubtract(dpy, damage, None, None);
    }
}

/* Wait for the X connection (damage) or at most 1 ms. */
static void wait_tick(int64_t deadline) {
    int64_t d = deadline - lab_now_ns();
    if (d <= 0) return;
    int timeout = d > 1000000 ? 1 : 0;
    if (!XPending(dpy)) {
        struct pollfd p = {ConnectionNumber(dpy), POLLIN, 0};
        if (timeout) poll(&p, 1, timeout);
        else { struct timespec ts = {0, d}; nanosleep(&ts, NULL); }
    }
    drain_events();
}

static int current_value(int64_t timeout_ns) {
    int64_t end = lab_now_ns() + timeout_ns;
    for (;;) {
        int v = decode();
        if (v >= 0) return v;
        if (lab_now_ns() > end) return -1;
        wait_tick(lab_now_ns() + 2000000);
    }
}

static unsigned rnd_state = 0x9e3779b9u;
static double urand(void) {
    rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 17; rnd_state ^= rnd_state << 5;
    return (rnd_state & 0xFFFFFF) / (double)0x1000000;
}

static void click_at(int x, int y) {
    XTestFakeMotionEvent(dpy, -1, x, y, CurrentTime);
    XTestFakeButtonEvent(dpy, 1, True, CurrentTime);
    XTestFakeButtonEvent(dpy, 1, False, CurrentTime);
    XFlush(dpy);
}

int main(int argc, char** argv) {
    const char *scenario = "key", *layout = NULL, *out = NULL, *meta = NULL;
    int samples = 500, timeout_ms = 3000, click = 0, burst_n = 20, burst_ms = 30, calib_s = 90;
    double gap_min = 25, gap_max = 60, anim_s = 20;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        int has = i + 1 < argc;
        if (!strcmp(a, "--scenario") && has) scenario = argv[++i];
        else if (!strcmp(a, "--layout") && has) layout = argv[++i];
        else if (!strcmp(a, "--out") && has) out = argv[++i];
        else if (!strcmp(a, "--meta") && has) meta = argv[++i];
        else if (!strcmp(a, "--samples") && has) samples = atoi(argv[++i]);
        else if (!strcmp(a, "--gap-min-ms") && has) gap_min = atof(argv[++i]);
        else if (!strcmp(a, "--gap-max-ms") && has) gap_max = atof(argv[++i]);
        else if (!strcmp(a, "--timeout-ms") && has) timeout_ms = atoi(argv[++i]);
        else if (!strcmp(a, "--burst-n") && has) burst_n = atoi(argv[++i]);
        else if (!strcmp(a, "--burst-ms") && has) burst_ms = atoi(argv[++i]);
        else if (!strcmp(a, "--anim-s") && has) anim_s = atof(argv[++i]);
        else if (!strcmp(a, "--calib-timeout-s") && has) calib_s = atoi(argv[++i]);
        else if (!strcmp(a, "--click")) click = 1;
        else { fprintf(stderr, "harness: bad argument %s\n", a); return 2; }
    }
    if (!layout || !out) { fprintf(stderr, "harness: --layout and --out are required\n"); return 2; }
    if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "harness: cannot open display\n"); return 1; }
    root = DefaultRootWindow(dpy);
    int e1, e2, e3, e4;
    if (!XTestQueryExtension(dpy, &e1, &e2, &e3, &e4)) { fprintf(stderr, "harness: no XTEST\n"); return 1; }
    int derr;
    if (XDamageQueryExtension(dpy, &damage_ev, &derr)) {
        damage = XDamageCreate(dpy, root, XDamageReportNonEmpty);
        have_damage = 1;
    }
    int64_t cal_end = lab_now_ns() + (int64_t)calib_s * 1000000000LL;
    int calibrated = 0, v0 = -1;
    while (lab_now_ns() < cal_end) {
        if (read_layout(layout) == 0 && calibrate() == 0) {
            if (gimg) { if (g_shm) XShmDetach(dpy, &gshm); XDestroyImage(gimg); gimg = NULL; }
            gimg = make_grab_image(G_w, G_h, &gshm, &g_shm);
            v0 = decode();
            if (v0 >= 0) { calibrated = 1; break; }
        }
        usleep(250000);
    }
    if (!calibrated) {
        fprintf(stderr, "harness: calibration failed (probe marker not found/decodable on the client display)\n");
        return 3;
    }
    C_R = (int)ceil(40 * fmax(C_sx, C_sy));
    cimg = make_grab_image(2 * C_R, 2 * C_R, &cshm, &c_shm);
    fprintf(stderr, "harness: probe at %.0f,%.0f scale %.3fx%.3f marker grab %dx%d+%d+%d value %d\n", C_x0, C_y0, C_sx,
            C_sy, G_w, G_h, G_x, G_y, v0);

    /* Pointer into the remote screen (centre-ish, below the marker), focus the client window under it. */
    int cx = (int)(C_x0 + L_w * 0.5 * C_sx), cy = (int)(C_y0 + L_h * 0.6 * C_sy);
    XTestFakeMotionEvent(dpy, -1, cx, cy, CurrentTime);
    XSync(dpy, False);
    {
        Window r, child;
        int rx, ry, wx, wy;
        unsigned m;
        if (XQueryPointer(dpy, root, &r, &child, &rx, &ry, &wx, &wy, &m) && child != None)
            XSetInputFocus(dpy, child, RevertToPointerRoot, CurrentTime);
    }
    if (click) click_at(cx, cy);
    XSync(dpy, False);
    usleep(500000);
    drain_events();

    FILE* f = fopen(out, "w");
    if (!f) { perror(out); return 1; }
    fprintf(f, "scenario,sample,t0_ns,t1_ns,tcursor_ns,expected,observed,status\n");
    const KeyCode kc = XKeysymToKeycode(dpy, XK_a);
    const int64_t tmo = (int64_t)timeout_ms * 1000000LL;
    int n_ok = 0, n_timeout = 0, n_mismatch = 0, local_cursor_shape = -1, remote_cursor_seen = 0;
    int cur_w = -1, cur_h = -1, cur_opaque = -1; /* the client display's cursor while over the remote screen */

    if (!strcmp(scenario, "key") || !strcmp(scenario, "full") || !strcmp(scenario, "motion")) {
        const int motion = !strcmp(scenario, "motion");
        int px[2] = {(int)(C_x0 + L_w * 0.40 * C_sx), (int)(C_x0 + L_w * 0.60 * C_sx)};
        int py = cy, which = 0;
        for (int i = 0; i < samples; i++) {
            sleep_until(lab_now_ns() + ms(gap_min + (gap_max - gap_min) * urand()));
            drain_events();
            int v = current_value(ms(2000));
            if (v < 0) { fprintf(f, "%s,%d,-1,-1,-1,-1,-1,novalue\n", scenario, i); n_timeout++; continue; }
            unsigned want = ((unsigned)v + 1) % LAB_MOD;
            which ^= 1;
            int64_t t0 = lab_now_ns();
            if (motion) XTestFakeMotionEvent(dpy, -1, px[which], py, CurrentTime);
            else XTestFakeKeyEvent(dpy, kc, True, CurrentTime);
            XFlush(dpy);
            int64_t t1 = -1, tc = -1, end = t0 + tmo;
            int obs = v;
            const char* st = "timeout";
            while (lab_now_ns() < end) {
                int d = decode();
                int64_t tg = g_grab_end;
                if (motion && tc < 0 && cursor_at(px[which], py)) { tc = g_grab_end; remote_cursor_seen = 1; }
                if (d >= 0 && d != v) {
                    obs = d;
                    if (t1 < 0) t1 = tg;
                    st = (unsigned)d == want ? "ok" : "mismatch";
                    if (!motion || tc >= 0 || lab_now_ns() > t1 + ms(remote_cursor_seen ? 300 : 30)) break;
                }
                wait_tick(end);
            }
            if (!motion) { XTestFakeKeyEvent(dpy, kc, False, CurrentTime); XFlush(dpy); }
            /* the cursor the client shows over the remote screen, once the remote has had time to send its shape */
            if (motion && (i == samples - 1 || (i >= 20 && local_cursor_shape < 0) || i == 0)) {
                XFixesCursorImage* ci = XFixesGetCursorImage(dpy);
                if (ci) {
                    /* the probe's pointer is a solid green square with its hotspot in the middle: the pixel under
                       the hotspot is green whatever padding or scaling the client applied */
                    unsigned long p = ci->pixels[ci->yhot * ci->width + ci->xhot];
                    int g = (int)((p >> 8) & 255), r = (int)((p >> 16) & 255), b = (int)(p & 255);
                    local_cursor_shape = ci->width >= 8 && ci->width <= 128 && g > 180 && r < 90 && b < 90;
                    cur_w = ci->width; cur_h = ci->height; cur_opaque = 0;
                    for (int k = 0; k < ci->width * ci->height; k++) if ((ci->pixels[k] >> 24) & 0xff) cur_opaque++;
                    XFree(ci);
                }
            }
            if (!strcmp(st, "ok")) n_ok++; else if (!strcmp(st, "mismatch")) n_mismatch++; else n_timeout++;
            fprintf(f, "%s,%d,%lld,%lld,%lld,%u,%d,%s\n", scenario, i, (long long)t0, (long long)t1, (long long)tc, want, obs, st);
        }
    } else if (!strcmp(scenario, "burst")) {
        int bursts = (samples + burst_n - 1) / burst_n, idx = 0;
        for (int b = 0; b < bursts; b++) {
            sleep_until(lab_now_ns() + ms(300 + 100 * urand()));
            drain_events();
            int v = current_value(ms(2000));
            if (v < 0) { n_timeout += burst_n; continue; }
            int64_t t0s[64], t1s[64];
            int n = burst_n > 64 ? 64 : burst_n, injected = 0, released = 0, seen = 0;
            int64_t start = lab_now_ns() + ms(1), end = start + (int64_t)n * burst_ms * 1000000LL + tmo;
            for (int k = 0; k < n; k++) t1s[k] = -1;
            while (lab_now_ns() < end && seen < n) {
                int64_t now = lab_now_ns();
                if (injected < n && now >= start + (int64_t)injected * burst_ms * 1000000LL) {
                    t0s[injected] = lab_now_ns();
                    XTestFakeKeyEvent(dpy, kc, True, CurrentTime);
                    XFlush(dpy);
                    injected++;
                }
                if (released < injected && now >= t0s[released] + ms(8)) {
                    XTestFakeKeyEvent(dpy, kc, False, CurrentTime);
                    XFlush(dpy);
                    released++;
                }
                int d = decode();
                int64_t tg = g_grab_end;
                if (d >= 0) {
                    int delta = (int)(((unsigned)d - (unsigned)v) % LAB_MOD);
                    if (delta > n) delta = 0; /* garbage */
                    while (seen < delta && seen < injected) t1s[seen++] = tg;
                }
                int64_t next = injected < n ? start + (int64_t)injected * burst_ms * 1000000LL : end;
                if (released < injected && t0s[released] + ms(8) < next) next = t0s[released] + ms(8);
                wait_tick(next < end ? next : end);
            }
            while (released < injected) { XTestFakeKeyEvent(dpy, kc, False, CurrentTime); released++; }
            XFlush(dpy);
            for (int k = 0; k < n; k++, idx++) {
                const char* st = t1s[k] >= 0 ? "ok" : "timeout";
                if (t1s[k] >= 0) n_ok++; else n_timeout++;
                fprintf(f, "burst,%d,%lld,%lld,-1,%u,%d,%s\n", idx, (long long)(k < injected ? t0s[k] : -1),
                        (long long)t1s[k], ((unsigned)v + (unsigned)k + 1) % LAB_MOD, k, st);
            }
        }
    } else if (!strcmp(scenario, "anim")) {
        int64_t end = lab_now_ns() + (int64_t)(anim_s * 1e9);
        int last = -1, i = 0;
        while (lab_now_ns() < end) {
            int d = decode();
            int64_t tg = g_grab_end;
            if (d >= 0 && d != last) {
                fprintf(f, "anim,%d,-1,%lld,-1,%d,%d,ok\n", i++, (long long)tg, d, d);
                last = d;
                n_ok++;
            }
            wait_tick(end);
        }
    } else {
        fprintf(stderr, "harness: unknown scenario %s\n", scenario);
        return 2;
    }
    fclose(f);
    if (meta) {
        FILE* m = fopen(meta, "w");
        if (m) {
            fprintf(m,
                    "{\"scenario\":\"%s\",\"probe_x\":%.1f,\"probe_y\":%.1f,\"scale_x\":%.4f,\"scale_y\":%.4f,"
                    "\"ok\":%d,\"timeout\":%d,\"mismatch\":%d,\"grabs\":%ld,\"grab_us_avg\":%.1f,"
                    "\"local_cursor_shape\":%d,\"remote_cursor_seen\":%d,\"cursor_w\":%d,\"cursor_h\":%d,"
                    "\"cursor_opaque_px\":%d,\"damage\":%d}\n",
                    scenario, C_x0, C_y0, C_sx, C_sy, n_ok, n_timeout, n_mismatch, n_grabs,
                    n_grabs ? grab_ns_total / n_grabs / 1000.0 : 0.0, local_cursor_shape, remote_cursor_seen, cur_w, cur_h, cur_opaque, have_damage);
            fclose(m);
        }
    }
    fprintf(stderr, "harness: %s ok=%d timeout=%d mismatch=%d grab avg %.1f us\n", scenario, n_ok, n_timeout, n_mismatch,
            n_grabs ? grab_ns_total / n_grabs / 1000.0 : 0.0);
    return 0;
}
