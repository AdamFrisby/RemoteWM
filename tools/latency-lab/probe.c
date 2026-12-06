/* remotewm-latency-probe: the remote-side half of the latency lab (docs/performance/latency.md).
 *
 * An X11 window that reacts to input by immediately repainting a sequence-number marker (common.h) and logs,
 * per reaction, CLOCK_MONOTONIC at event receipt and at paint completion (after XSync, i.e. the X server has
 * executed the drawing and the remoting server can see it).
 *
 *   remotewm-latency-probe --mode key|motion|full|anim [--log FILE] [--layout FILE] [--geometry WxH+X+Y]
 *                     [--fps N] [--cell PX] [--title T]
 *
 *   key     every KeyPress: seq++ and repaint only the changed marker cells (small damage, "key echo")
 *   motion  every MotionNotify: seq++, a crosshair at the pointer and the marker (remote-drawn feedback)
 *   full    every KeyPress: seq++ and the whole window is repainted with shifted texture (large damage)
 *   anim    free-running at --fps (default 60): seq++, a moving square and the marker (sustained animation)
 * The window's pointer is a solid green 24x24 square so the harness can tell a remote-drawn cursor (pixels in
 * the client's framebuffer) from a locally drawn one (XFixes cursor image of the client display).
 * Log lines: "seq kind t_recv_ns t_paint_ns xserver_time_ms" (kind k=key m=motion a=anim).
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/XShm.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>

#include "common.h"

static Display* dpy;
static Window win;
static GC gc_black, gc_white, gc_magenta, gc_bg, gc_fg;
static int W = 0, H = 0, cell = 20, bx, by;
static unsigned shown = 0xFFFFFFFFu; /* value currently painted */
static int logfd = -1;
static const char* layout_path = NULL;
static const char* mode = "key";
static volatile sig_atomic_t quit = 0;

/* full mode: a texture larger than the window, shown at a moving offset */
static XImage* tex;
static XShmSegmentInfo shminfo;
static int use_shm = 0;
#define TEX_PAD 256

static unsigned long rgb(int r, int g, int b) { return ((unsigned long)r << 16) | ((unsigned long)g << 8) | (unsigned long)b; }
static GC mkgc(unsigned long px) {
    XGCValues v;
    v.foreground = px;
    v.graphics_exposures = False;
    return XCreateGC(dpy, win, GCForeground | GCGraphicsExposures, &v);
}

static void write_layout(void) {
    if (!layout_path) return;
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp", layout_path);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"w\":%d,\"h\":%d,\"cell\":%d,\"bx\":%d,\"by\":%d,\"cols\":%d,\"rows\":%d,\"border\":%d,\"mode\":\"%s\"}\n",
            W, H, cell, bx, by, LAB_COLS, LAB_ROWS, LAB_BORDER, mode);
    fclose(f);
    rename(tmp, layout_path);
}

static void paint_marker(unsigned v, int force) {
    v &= LAB_MOD - 1;
    for (int c = 0; c < LAB_COLS * LAB_ROWS; c++) {
        int bit = lab_cell_bit(v, c);
        if (!force && shown != 0xFFFFFFFFu && lab_cell_bit(shown, c) == bit) continue;
        int x = bx + (c % LAB_COLS) * cell, y = by + (c / LAB_COLS) * cell;
        XFillRectangle(dpy, win, bit ? gc_white : gc_black, x, y, (unsigned)cell, (unsigned)cell);
    }
    shown = v;
}

static void paint_border(void) {
    XFillRectangle(dpy, win, gc_magenta, 0, 0, (unsigned)W, LAB_BORDER);
    XFillRectangle(dpy, win, gc_magenta, 0, H - LAB_BORDER, (unsigned)W, LAB_BORDER);
    XFillRectangle(dpy, win, gc_magenta, 0, 0, LAB_BORDER, (unsigned)H);
    XFillRectangle(dpy, win, gc_magenta, W - LAB_BORDER, 0, LAB_BORDER, (unsigned)H);
}

static void make_texture(void) {
    int tw = W + TEX_PAD, th = H + TEX_PAD;
    Visual* vis = DefaultVisual(dpy, DefaultScreen(dpy));
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    if (XShmQueryExtension(dpy)) {
        tex = XShmCreateImage(dpy, vis, (unsigned)depth, ZPixmap, NULL, &shminfo, (unsigned)tw, (unsigned)th);
        if (tex) {
            shminfo.shmid = shmget(IPC_PRIVATE, (size_t)tex->bytes_per_line * (size_t)th, IPC_CREAT | 0600);
            shminfo.shmaddr = tex->data = shminfo.shmid >= 0 ? shmat(shminfo.shmid, NULL, 0) : (char*)-1;
            shminfo.readOnly = True;
            if (shminfo.shmaddr != (char*)-1 && XShmAttach(dpy, &shminfo)) {
                XSync(dpy, False);
                shmctl(shminfo.shmid, IPC_RMID, NULL);
                use_shm = 1;
            } else {
                XDestroyImage(tex);
                tex = NULL;
            }
        }
    }
    if (!tex) {
        char* data = malloc((size_t)tw * (size_t)th * 4);
        tex = XCreateImage(dpy, vis, (unsigned)depth, ZPixmap, 0, data, (unsigned)tw, (unsigned)th, 32, 0);
    }
    /* 8x8 blocks of a 64-colour palette with a little per-pixel noise: content a codec has to work for,
       roughly like a busy document / photo mix, not a flat fill it can encode for free. */
    unsigned seed = 12345;
    for (int y = 0; y < th; y += 8)
        for (int x = 0; x < tw; x += 8) {
            seed = seed * 1103515245u + 12345u;
            int pr = (int)((seed >> 8) & 3) * 80, pg = (int)((seed >> 10) & 3) * 80, pb = (int)((seed >> 12) & 3) * 80;
            for (int yy = y; yy < y + 8 && yy < th; yy++)
                for (int xx = x; xx < x + 8 && xx < tw; xx++) {
                    int n = (int)((((unsigned)xx * 2654435761u) ^ ((unsigned)yy * 40503u)) >> 28);
                    XPutPixel(tex, xx, yy, rgb(pr + n, pg + n, pb + n));
                }
        }
}

static void paint_all(unsigned seq, int full_offset) {
    if (tex && full_offset >= 0) {
        int ox = (full_offset * 37) % TEX_PAD, oy = (full_offset * 53) % TEX_PAD;
        if (use_shm) XShmPutImage(dpy, win, gc_bg, tex, ox, oy, 0, 0, (unsigned)W, (unsigned)H, False);
        else XPutImage(dpy, win, gc_bg, tex, ox, oy, 0, 0, (unsigned)W, (unsigned)H);
    } else {
        XFillRectangle(dpy, win, gc_bg, 0, 0, (unsigned)W, (unsigned)H);
    }
    paint_border();
    paint_marker(seq, 1);
}

static void logline(unsigned seq, char kind, int64_t trecv, int64_t tpaint, unsigned long xtime) {
    if (logfd < 0) return;
    char b[160];
    int n = snprintf(b, sizeof b, "%u %c %lld %lld %lu\n", seq, kind, (long long)trecv, (long long)tpaint, xtime);
    if (write(logfd, b, (size_t)n) < 0) { /* best effort */ }
}

static void on_signal(int s) { (void)s; quit = 1; }

int main(int argc, char** argv) {
    const char* logpath = NULL;
    const char* geometry = NULL;
    const char* title = "remotewm-latency-probe";
    double fps = 60.0;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--mode") && v) mode = argv[++i];
        else if (!strcmp(a, "--log") && v) logpath = argv[++i];
        else if (!strcmp(a, "--layout") && v) layout_path = argv[++i];
        else if (!strcmp(a, "--geometry") && v) geometry = argv[++i];
        else if (!strcmp(a, "--fps") && v) fps = atof(argv[++i]);
        else if (!strcmp(a, "--cell") && v) cell = atoi(argv[++i]);
        else if (!strcmp(a, "--title") && v) title = argv[++i];
        else { fprintf(stderr, "usage: %s --mode key|motion|full|anim [--log F] [--layout F] [--geometry WxH+X+Y] [--fps N] [--cell PX]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "probe: cannot open display\n"); return 1; }
    if (logpath) logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    int scr = DefaultScreen(dpy);
    int x = 0, y = 0;
    unsigned gw = (unsigned)DisplayWidth(dpy, scr), gh = (unsigned)DisplayHeight(dpy, scr);
    int fullscreen = 1;
    if (geometry) {
        XParseGeometry(geometry, &x, &y, &gw, &gh);
        fullscreen = 0;
    }
    W = (int)gw;
    H = (int)gh;
    bx = LAB_BORDER + 16;
    by = LAB_BORDER + 16;
    XSetWindowAttributes swa;
    swa.background_pixel = rgb(40, 44, 52);
    swa.event_mask = KeyPressMask | KeyReleaseMask | PointerMotionMask | ButtonPressMask | ExposureMask | StructureNotifyMask;
    win = XCreateWindow(dpy, RootWindow(dpy, scr), x, y, gw, gh, 0, CopyFromParent, InputOutput, CopyFromParent,
                        CWBackPixel | CWEventMask, &swa);
    XStoreName(dpy, win, title);
    XSizeHints sh = {0};
    sh.flags = PPosition | PSize | USPosition | USSize;
    sh.x = x; sh.y = y; sh.width = W; sh.height = H;
    XSetWMNormalHints(dpy, win, &sh);
    if (fullscreen) {
        Atom st = XInternAtom(dpy, "_NET_WM_STATE", False), fs = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
        XChangeProperty(dpy, win, st, XA_ATOM, 32, PropModeReplace, (unsigned char*)&fs, 1);
    }
    /* solid green 24x24 pointer, hotspot in the middle */
    {
        Pixmap pm = XCreatePixmap(dpy, win, 24, 24, 1);
        GC g = XCreateGC(dpy, pm, 0, NULL);
        XSetForeground(dpy, g, 1);
        XFillRectangle(dpy, pm, g, 0, 0, 24, 24);
        XColor green = {.red = 0, .green = 0xFFFF, .blue = 0, .flags = DoRed | DoGreen | DoBlue};
        Cursor cur = XCreatePixmapCursor(dpy, pm, pm, &green, &green, 12, 12);
        XDefineCursor(dpy, win, cur);
        XFreeGC(dpy, g);
        XFreePixmap(dpy, pm);
    }
    gc_black = mkgc(rgb(0, 0, 0));
    gc_white = mkgc(rgb(255, 255, 255));
    gc_magenta = mkgc(rgb(255, 0, 255));
    gc_bg = mkgc(rgb(40, 44, 52));
    gc_fg = mkgc(rgb(255, 200, 0));
    XMapRaised(dpy, win);
    XSync(dpy, False);
    if (!strcmp(mode, "full")) make_texture();

    const int is_key = !strcmp(mode, "key"), is_motion = !strcmp(mode, "motion"), is_full = !strcmp(mode, "full"),
              is_anim = !strcmp(mode, "anim");
    if (!is_key && !is_motion && !is_full && !is_anim) { fprintf(stderr, "probe: unknown mode %s\n", mode); return 2; }
    unsigned seq = 0;
    int mapped = 0, cross_x = -1, cross_y = -1, sq_x = 0;
    const int64_t period = (int64_t)(1e9 / (fps > 0 ? fps : 60));
    int64_t next_tick = lab_now_ns() + period;
    const int fd = ConnectionNumber(dpy);
    write_layout();
    while (!quit) {
        if (!XPending(dpy)) {
            int timeout = -1;
            if (is_anim && mapped) {
                int64_t d = next_tick - lab_now_ns();
                timeout = d <= 0 ? 0 : (int)((d + 999999) / 1000000);
                if (d > 0 && d < 1000000) timeout = 0;
            }
            if (timeout != 0) {
                struct pollfd p = {fd, POLLIN, 0};
                if (poll(&p, 1, timeout < 0 ? 200 : timeout) < 0 && errno != EINTR) break;
            }
            if (is_anim && mapped && lab_now_ns() >= next_tick) {
                /* busy-wait the last sub-millisecond for an even cadence */
                while (lab_now_ns() < next_tick) {}
                int64_t t0 = lab_now_ns();
                seq++;
                XFillRectangle(dpy, win, gc_bg, LAB_BORDER + sq_x, H / 2 - 80, 160, 160);
                sq_x = (sq_x + 12) % (W - 2 * LAB_BORDER - 160);
                XFillRectangle(dpy, win, gc_fg, LAB_BORDER + sq_x, H / 2 - 80, 160, 160);
                paint_marker(seq, 0);
                XSync(dpy, False);
                logline(seq, 'a', t0, lab_now_ns(), 0);
                next_tick += period;
                if (lab_now_ns() > next_tick + period) next_tick = lab_now_ns() + period; /* fell behind: resync */
            }
            continue;
        }
        XEvent ev;
        XNextEvent(dpy, &ev);
        int64_t trecv = lab_now_ns();
        switch (ev.type) {
        case MapNotify:
            mapped = 1;
            next_tick = lab_now_ns() + period;
            break;
        case ConfigureNotify:
            if (ev.xconfigure.width != W || ev.xconfigure.height != H) {
                W = ev.xconfigure.width;
                H = ev.xconfigure.height;
                if (is_full) {
                    if (tex) { if (use_shm) XShmDetach(dpy, &shminfo); XDestroyImage(tex); tex = NULL; use_shm = 0; }
                    make_texture();
                }
                write_layout();
            }
            break;
        case Expose:
            if (ev.xexpose.count == 0) {
                paint_all(seq, is_full ? (int)seq : -1);
                XSync(dpy, False);
            }
            break;
        case KeyPress:
            if (is_key || is_full) {
                seq++;
                if (is_full) paint_all(seq, (int)seq);
                else paint_marker(seq, 0);
                XSync(dpy, False);
                logline(seq, 'k', trecv, lab_now_ns(), ev.xkey.time);
            }
            break;
        case MotionNotify:
            if (is_motion) {
                seq++;
                if (cross_x >= 0) {
                    XFillRectangle(dpy, win, gc_bg, cross_x - 15, cross_y - 1, 31, 3);
                    XFillRectangle(dpy, win, gc_bg, cross_x - 1, cross_y - 15, 3, 31);
                }
                cross_x = ev.xmotion.x;
                cross_y = ev.xmotion.y;
                XFillRectangle(dpy, win, gc_fg, cross_x - 15, cross_y - 1, 31, 3);
                XFillRectangle(dpy, win, gc_fg, cross_x - 1, cross_y - 15, 3, 31);
                paint_marker(seq, 0);
                XSync(dpy, False);
                logline(seq, 'm', trecv, lab_now_ns(), ev.xmotion.time);
            }
            break;
        default:
            break;
        }
    }
    if (logfd >= 0) close(logfd);
    XCloseDisplay(dpy);
    return 0;
}
