#include "window_filter.h"

namespace remotewm::agent {

bool ignoreUnmanaged(const UnmanagedFacts& f, std::string* why) {
    auto no = [&](const char* rule) {
        if (why)
            *why = rule;
        return true;
    };
    if (!f.overrideRedirect)
        return no("managed");  // managed windows come from _NET_CLIENT_LIST
    if (!f.inputOutput)
        return no("input_only");
    if (!f.viewable)
        return no("unmapped");
    if (f.rect.w <= 1 || f.rect.h <= 1)
        return no("degenerate");
    // Nothing of it is on the screen: a parked helper window, never something the user sees.
    if (f.rootWidth > 0 && f.rootHeight > 0 &&
        (f.rect.x >= f.rootWidth || f.rect.y >= f.rootHeight || static_cast<std::int64_t>(f.rect.x) + f.rect.w <= 0 ||
         static_cast<std::int64_t>(f.rect.y) + f.rect.h <= 0))
        return no("off_screen");
    // Smaller than any menu, tooltip or drop-down a person could read.
    if (f.rect.w < 8 && f.rect.h < 8)
        return no("tiny");
    // The window manager's own windows (switchers, root menus, internal helpers) are not application popups.
    if (f.wmClientBase != 0 && f.clientBase == f.wmClientBase)
        return no("window_manager");
    if (f.type == WindowType::Desktop || f.type == WindowType::Dock)
        return no("desktop_or_dock");
    if (why)
        why->clear();
    return false;
}

}  // namespace remotewm::agent
