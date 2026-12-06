#include "icons.h"

#include <QFile>
#include <QIcon>
#include <QImage>
#include <QPixmap>
#include <QSize>
#include <QString>
#include <QStringList>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace remotewm::wayland_agent {

namespace {
constexpr std::size_t kMaxCache = 512;
}

std::string IconRenderer::userIconTheme() {
    const char* cfg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    const std::string path = cfg && *cfg ? std::string(cfg) + "/kdeglobals"
                                         : (home ? std::string(home) + "/.config/kdeglobals" : std::string());
    std::ifstream f(path);
    std::string line;
    bool inIcons = false;
    while (std::getline(f, line)) {
        if (!line.empty() && line.front() == '[') {
            inIcons = line.rfind("[Icons]", 0) == 0;
            continue;
        }
        if (inIcons && line.rfind("Theme=", 0) == 0)
            return line.substr(6, 64);
    }
    return {};
}

IconRenderer::IconRenderer() {
    // The offscreen platform has no platform theme, so Qt knows only ":/icons": give it the XDG icon directories.
    QStringList paths, pixmaps;
    const char* home = std::getenv("HOME");
    const char* dataHome = std::getenv("XDG_DATA_HOME");
    const std::string dh =
        dataHome && *dataHome ? dataHome : (home ? std::string(home) + "/.local/share" : std::string());
    if (!dh.empty())
        paths << QString::fromStdString(dh + "/icons");
    if (home)
        paths << QString::fromStdString(std::string(home) + "/.icons");
    const char* dirs = std::getenv("XDG_DATA_DIRS");
    const QString dataDirs =
        dirs && *dirs ? QString::fromLocal8Bit(dirs) : QStringLiteral("/usr/local/share:/usr/share");
    for (const QString& d : dataDirs.split(QLatin1Char(':'), Qt::SkipEmptyParts)) {
        paths << d + QStringLiteral("/icons");
        pixmaps << d + QStringLiteral("/pixmaps");
    }
    QIcon::setThemeSearchPaths(paths);
    QIcon::setFallbackSearchPaths(pixmaps);
    std::string theme = userIconTheme();
    if (theme.empty())
        theme = "breeze";
    QIcon::setThemeName(QString::fromStdString(theme));
    QIcon::setFallbackThemeName(QStringLiteral("hicolor"));
}

std::optional<host::Image> IconRenderer::render(const std::string& nameOrPath, int size) {
    if (nameOrPath.empty() || nameOrPath.size() > 512)
        return std::nullopt;
    const std::string key = nameOrPath + "@" + std::to_string(size);
    if (auto it = cache_.find(key); it != cache_.end())
        return it->second;
    if (cache_.size() >= kMaxCache)
        cache_.clear();
    QIcon icon;
    const QString q = QString::fromStdString(nameOrPath);
    if (nameOrPath.front() == '/') {
        if (QFile::exists(q))
            icon = QIcon(q);
    } else if (nameOrPath.find('/') == std::string::npos) {
        icon = QIcon::fromTheme(q);
    }
    std::optional<host::Image> out;
    if (!icon.isNull()) {
        // QIcon::pixmap() wants a QWindow/screen for its device pixel ratio; paint at 1x explicitly.
        const QImage img = icon.pixmap(QSize(size, size), 1.0).toImage().convertToFormat(QImage::Format_ARGB32);
        if (!img.isNull() && img.width() > 0 && img.height() > 0) {
            host::Image im;
            im.width = img.width();
            im.height = img.height();
            im.bgra.resize(static_cast<std::size_t>(im.width) * im.height * 4);
            for (int y = 0; y < im.height; ++y)  // ARGB32 in memory = B,G,R,A on little-endian
                std::memcpy(im.bgra.data() + static_cast<std::size_t>(y) * im.width * 4, img.constScanLine(y),
                            static_cast<std::size_t>(im.width) * 4);
            out = host::fitWithin(im, size);
        }
    }
    cache_.emplace(key, out);
    return out;
}

}  // namespace remotewm::wayland_agent
