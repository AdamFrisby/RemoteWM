/* remotewm-latency-cursorshot: screenshot of an X display WITH the pointer composited in (Xvfb's GetImage hides the
 * software cursor). Shows which cursor a client displays over a remote surface (docs/performance/latency.md).
 *   remotewm-latency-cursorshot out.ppm [x y w h]     (crop optional; convert to PNG with ImageMagick) */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s out.ppm [x y w h]\n", argv[0]); return 2; }
    Display* d = XOpenDisplay(NULL);
    if (!d) return 1;
    Window root = DefaultRootWindow(d);
    int sw = DisplayWidth(d, DefaultScreen(d)), sh = DisplayHeight(d, DefaultScreen(d));
    int x = 0, y = 0, w = sw, h = sh;
    if (argc >= 6) { x = atoi(argv[2]); y = atoi(argv[3]); w = atoi(argv[4]); h = atoi(argv[5]); }
    XImage* im = XGetImage(d, root, x, y, (unsigned)w, (unsigned)h, AllPlanes, ZPixmap);
    if (!im) return 1;
    unsigned char* rgb = malloc((size_t)w * h * 3);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            unsigned long p = XGetPixel(im, i, j);
            unsigned char* o = rgb + ((size_t)j * w + i) * 3;
            o[0] = (p >> 16) & 255; o[1] = (p >> 8) & 255; o[2] = p & 255;
        }
    XFixesCursorImage* c = XFixesGetCursorImage(d);
    if (c) {
        for (int j = 0; j < c->height; j++)
            for (int i = 0; i < c->width; i++) {
                int px = c->x - c->xhot + i - x, py = c->y - c->yhot + j - y;
                if (px < 0 || py < 0 || px >= w || py >= h) continue;
                unsigned long a = c->pixels[j * c->width + i];
                unsigned al = (a >> 24) & 255;  /* premultiplied ARGB */
                unsigned char* o = rgb + ((size_t)py * w + px) * 3;
                o[0] = (unsigned char)(((a >> 16) & 255) + o[0] * (255 - al) / 255);
                o[1] = (unsigned char)(((a >> 8) & 255) + o[1] * (255 - al) / 255);
                o[2] = (unsigned char)((a & 255) + o[2] * (255 - al) / 255);
            }
        fprintf(stderr, "cursor %dx%d hot %d,%d at %d,%d\n", c->width, c->height, c->xhot, c->yhot, c->x, c->y);
    }
    FILE* f = fopen(argv[1], "wb");
    if (!f) return 1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb, 1, (size_t)w * h * 3, f);
    fclose(f);
    return 0;
}
