/* Test helper: x11_solid_root RRGGBB -- paints the X root window in a solid colour
 * (stand-in for xsetroot, which is not in the dev image). */
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "usage: %s RRGGBB\n", argv[0]); return 2; }
    Display* d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "cannot open display\n"); return 1; }
    unsigned long px = strtoul(argv[1], NULL, 16) & 0xFFFFFFul;
    Window root = DefaultRootWindow(d);
    XSetWindowBackground(d, root, px);
    XClearWindow(d, root);
    XSync(d, False);
    XCloseDisplay(d);
    return 0;
}
