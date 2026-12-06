// Themed icons for remotewm-wayland-agent (window icons, app catalogue). KDE apps mostly ship SVG icons (breeze), which
// the X11 agent's PNG-only lookup cannot read, so the icon theme is resolved and rasterised by Qt (QIcon::fromTheme
// with the user's icon theme from kdeglobals, hicolor as fallback, SVG through Qt's svg icon engine plugin).
// Needs a QGuiApplication on the calling thread (the agent creates one on the "offscreen" platform: it never becomes
// a Wayland client of its own).
#pragma once
#include <map>
#include <optional>
#include <string>

#include "remotewm/host/image.h"

namespace remotewm::wayland_agent {

class IconRenderer {
public:
    IconRenderer();
    // An icon name ("org.kde.kate") or an absolute file path, rendered at most `size` px (B,G,R,A, not premultiplied).
    // Cached; nullopt when the theme has no such icon.
    std::optional<host::Image> render(const std::string& nameOrPath, int size = 48);
    bool has(const std::string& nameOrPath) { return render(nameOrPath).has_value(); }
    static std::string userIconTheme();  // [Icons] Theme= of ~/.config/kdeglobals, "" when unset

private:
    std::map<std::string, std::optional<host::Image>> cache_;
};

}  // namespace remotewm::wayland_agent
