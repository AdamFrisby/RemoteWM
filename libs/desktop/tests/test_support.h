#pragma once
#include <ostream>

#include "remotewm/desktop/window_model.h"

namespace remotewm::desktop {
inline void PrintTo(const Rect& r, std::ostream* os) {
    *os << "Rect(" << r.x << "," << r.y << " " << r.w << "x" << r.h << ")";
}
inline void PrintTo(const Point& p, std::ostream* os) {
    *os << "Point(" << p.x << "," << p.y << ")";
}
inline void PrintTo(const Size& s, std::ostream* os) {
    *os << "Size(" << s.w << "x" << s.h << ")";
}
inline void PrintTo(SnapSlot s, std::ostream* os) {
    *os << toString(s);
}

inline Display display(int id, Rect g, bool primary = false, int strutBottom = 0) {
    Display d;
    d.id = id;
    d.geometry = g;
    d.primary = primary;
    d.strutBottom = strutBottom;
    return d;
}
inline Window window(const char* id, Point pos = {100, 100}, Size size = {800, 600}, const char* app = "app",
                     const char* endpoint = "ep1") {
    Window w;
    w.id = id;
    w.endpointId = endpoint;
    w.appKey = app;
    w.pos = pos;
    w.shared.size = size;
    w.shared.title = id;
    return w;
}
// One 1920x1080 display with a 40 px taskbar at the bottom.
inline WindowModel singleDisplayModel() {
    WindowModel m;
    m.setDisplays({display(0, {0, 0, 1920, 1080}, true, 40)});
    return m;
}
}  // namespace remotewm::desktop
