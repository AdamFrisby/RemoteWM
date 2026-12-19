#include "shell_settings.h"

#include <QColorDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <algorithm>

#include "remotewm/base/legacy_paths.h"
#include "remotewm/base/log.h"
#include "remotewm/layout/json.h"

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
bool validScheme(const QString& scheme) {
    return scheme == S("dark") || scheme == S("light") || scheme == S("system");
}
bool validAccent(const QString& accent) {
    return accent == S("amber") || accent == S("blue") || accent == S("teal") || accent == S("violet") ||
           accent == S("system");
}
constexpr qint64 kMaxFile = 4 * 1024 * 1024;
QVariantMap validChromeColours(const QVariantMap& input) {
    QVariantMap result;
    for (const auto& key : {S("activeTitle"), S("inactiveTitle"), S("taskbar"), S("launcher")}) {
        const auto hex = input.value(key).toString();
        const QColor colour(hex);
        if (hex.size() == 7 && hex.startsWith('#') && colour.isValid())
            result.insert(key, colour.name());
    }
    return result;
}
QUrl wallpaperUrl(const QString& path) {
    const QString local = QDir::fromNativeSeparators(path);
    if (local.isEmpty() || local.startsWith(S("//")) || local.startsWith(QLatin1Char(':')) ||
        !QDir::isAbsolutePath(local) || !QFileInfo(local).isFile())
        return {};
    QImageReader reader(local);
    const auto format = reader.format();
    if (format != "png" && format != "jpeg" && format != "bmp")
        return {};
    const auto size = reader.size();
    if (size.isEmpty() || qint64(size.width()) * size.height() > 64000000)
        return {};
    return QUrl::fromLocalFile(local);
}
}  // namespace

ShellSettings::ShellSettings(const QString& path, QObject* parent) : QObject(parent), m_path(path) {
    load();
}

QString ShellSettings::defaultPath() {
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    if (base.isEmpty())
        return QString();
    // Settings from before the RemoteWM rename ($XDG_CONFIG_HOME/rws) move over once.
    (void)remotewm::migrateLegacyPath((base + S("/rws")).toStdString(), (base + S("/remotewm")).toStdString());
    return base + S("/remotewm/shell.json");
}

void ShellSettings::load() {
    if (m_path.isEmpty())
        return;
    QFile f(m_path);
    if (!f.exists() || f.size() > kMaxFile || !f.open(QIODevice::ReadOnly))
        return;
    QJsonParseError err{};
    const QJsonObject root = QJsonDocument::fromJson(f.readAll(), &err).object();
    if (err.error != QJsonParseError::NoError) {
        remotewm::log::warn("shell.settings", "parse_failed", {{"reason", err.errorString().toStdString()}});
        return;
    }
    const QJsonObject a = root.value(S("accessibility")).toObject();
    m_highContrast = a.value(S("high_contrast")).toBool(false);
    m_reducedMotion = a.value(S("reduced_motion")).toBool(false);
    m_largeTarget = a.value(S("large_target_overlay")).toBool(false);
    m_textScale = std::clamp(a.value(S("text_scale")).toDouble(1.0), 0.8, 2.0);
    const QJsonObject in = root.value(S("input")).toObject();
    m_hoverFocus = in.value(S("hover_focus")).toBool(false);
    m_swapCommandCtrl = in.value(S("swap_command_ctrl")).toBool(true);
    m_leader = in.value(S("leader")).toString().left(64);
    m_leaderStyle = in.value(S("leader_style")).toString().left(16);
    m_globalLeader = in.value(S("global_leader")).toBool(true);
    const QJsonObject presets = in.value(S("modifier_presets")).toObject();
    for (auto it = presets.begin(); it != presets.end() && m_modifierPresets.size() < 4096; ++it)
        m_modifierPresets.insert(it.key(), it.value().toString());
    m_followRemote = root.value(S("seamless")).toObject().value(S("follow_remote_geometry")).toBool(false);
    m_localClipboardOffers = root.value(S("clipboard")).toObject().value(S("offer_local_copies")).toBool(true);
    const QString clip = root.value(S("clipboard")).toObject().value(S("new_endpoints")).toString();
    m_newEndpointClipboard = clip == S("off") || clip == S("on") ? clip : S("zone");
    m_onboardingDone = root.value(S("onboarding")).toObject().value(S("done_version")).toInt(0);
    m_trayIcon = root.value(S("desktop")).toObject().value(S("tray_icon")).toBool(true);
    const auto appearance = root.value(S("appearance")).toObject();
    const auto scheme = appearance.value(S("scheme")).toString();
    const auto accent = appearance.value(S("accent")).toString();
    if (validScheme(scheme))
        m_colourScheme = scheme;
    if (validAccent(accent))
        m_accent = accent;
    m_matchAppTheme = appearance.value(S("match_app_theme")).toBool();
    m_chromeColours = validChromeColours(appearance.value(S("chrome_colours")).toObject().toVariantMap());
    m_wallpaper = wallpaperUrl(appearance.value(S("wallpaper")).toString());
    m_wallpaperFit = appearance.value(S("wallpaper_fit")).toBool();
    const auto display = root.value(S("display")).toObject();
    m_fullscreen = display.value(S("fullscreen")).toBool();
    m_immersive = display.value(S("immersive")).toBool();
    m_hostAltTab = in.value(S("host_alt_tab")).toBool();
    m_hostShortcuts = in.value(S("host_shortcuts")).toBool();
    const QString mode = display.value(S("mode")).toString();
    m_displayMode = mode == S("desktop") || mode == S("tiles") ? mode : QString();
    const QJsonObject variants = root.value(S("workspace_variants")).toObject();
    for (auto it = variants.begin(); it != variants.end() && m_variants.size() < 1024; ++it) {
        const QByteArray json = QJsonDocument(it.value().toObject()).toJson(QJsonDocument::Compact);
        if (remotewm::layout::workspaceFromJson(json.toStdString()))
            m_variants.insert(it.key(), json);  // validated here, parsed again on use
    }
}

void ShellSettings::save() const {
    if (m_path.isEmpty())
        return;
    QJsonObject presets;
    for (auto it = m_modifierPresets.begin(); it != m_modifierPresets.end(); ++it)
        presets.insert(it.key(), it.value());
    QJsonObject variants;
    for (auto it = m_variants.begin(); it != m_variants.end(); ++it)
        variants.insert(it.key(), QJsonDocument::fromJson(it.value()).object());
    QJsonObject root{{S("accessibility"), QJsonObject{{S("high_contrast"), m_highContrast},
                                                      {S("reduced_motion"), m_reducedMotion},
                                                      {S("large_target_overlay"), m_largeTarget},
                                                      {S("text_scale"), m_textScale}}},
                     {S("input"), QJsonObject{{S("hover_focus"), m_hoverFocus},
                                              {S("swap_command_ctrl"), m_swapCommandCtrl},
                                              {S("leader"), m_leader},
                                              {S("leader_style"), m_leaderStyle},
                                              {S("global_leader"), m_globalLeader},
                                              {S("host_shortcuts"), m_hostShortcuts},
                                              {S("host_alt_tab"), m_hostAltTab},
                                              {S("modifier_presets"), presets}}},
                     {S("seamless"), QJsonObject{{S("follow_remote_geometry"), m_followRemote}}},
                     {S("clipboard"), QJsonObject{{S("offer_local_copies"), m_localClipboardOffers},
                                                  {S("new_endpoints"), m_newEndpointClipboard}}},
                     {S("onboarding"), QJsonObject{{S("done_version"), m_onboardingDone}}},
                     {S("desktop"), QJsonObject{{S("tray_icon"), m_trayIcon}}}};
    root.insert(S("appearance"), QJsonObject{{S("scheme"), m_colourScheme},
                                             {S("accent"), m_accent},
                                             {S("wallpaper"), m_wallpaper.toLocalFile()},
                                             {S("chrome_colours"), QJsonObject::fromVariantMap(m_chromeColours)},
                                             {S("wallpaper_fit"), m_wallpaperFit},
                                             {S("match_app_theme"), m_matchAppTheme}});
    root.insert(
        S("display"),
        QJsonObject{{S("mode"), m_displayMode}, {S("fullscreen"), m_fullscreen}, {S("immersive"), m_immersive}});
    if (!variants.isEmpty())  // legacy entries not imported into remotewm-core yet
        root.insert(S("workspace_variants"), variants);
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly) || f.write(QJsonDocument(root).toJson()) < 0 || !f.commit())
        remotewm::log::warn("shell.settings", "save_failed", {{"reason", f.errorString().toStdString()}});
}

#define REMOTEWM_SETTER(name, member, type) \
    void ShellSettings::name(type v) {      \
        if (member == v)                    \
            return;                         \
        member = v;                         \
        save();                             \
        emit changed();                     \
    }
REMOTEWM_SETTER(setFullscreen, m_fullscreen, bool)
REMOTEWM_SETTER(setImmersive, m_immersive, bool)
REMOTEWM_SETTER(setHostAltTab, m_hostAltTab, bool)
REMOTEWM_SETTER(setHostShortcuts, m_hostShortcuts, bool)
REMOTEWM_SETTER(setMatchAppTheme, m_matchAppTheme, bool)
REMOTEWM_SETTER(setWallpaperFit, m_wallpaperFit, bool)
REMOTEWM_SETTER(setHighContrast, m_highContrast, bool)
void ShellSettings::setDisplayMode(const QString& mode) {
    if ((mode != S("desktop") && mode != S("tiles")) || mode == m_displayMode)
        return;
    m_displayMode = mode;
    save();
    emit changed();
}
REMOTEWM_SETTER(setReducedMotion, m_reducedMotion, bool)
REMOTEWM_SETTER(setLargeTargetOverlay, m_largeTarget, bool)
REMOTEWM_SETTER(setHoverFocus, m_hoverFocus, bool)
REMOTEWM_SETTER(setSwapCommandCtrl, m_swapCommandCtrl, bool)
REMOTEWM_SETTER(setFollowRemoteGeometry, m_followRemote, bool)
REMOTEWM_SETTER(setLocalClipboardOffers, m_localClipboardOffers, bool)
REMOTEWM_SETTER(setGlobalLeader, m_globalLeader, bool)
REMOTEWM_SETTER(setTrayIcon, m_trayIcon, bool)
REMOTEWM_SETTER(setOnboardingDone, m_onboardingDone, int)
#undef REMOTEWM_SETTER

void ShellSettings::setChromeColours(const QVariantMap& colours) {
    const auto clean = validChromeColours(colours);
    if (clean == m_chromeColours)
        return;
    m_chromeColours = clean;
    save();
    emit changed();
}

void ShellSettings::chooseChromeColour(const QString& area) {
    auto colours = m_chromeColours;
    const auto chosen = QColorDialog::getColor(QColor(colours.value(area, S("#376bb0")).toString()), nullptr,
                                               S("Choose a tint for RemoteWM"));
    if (chosen.isValid()) {
        colours.insert(area, chosen.name());
        setChromeColours(colours);
    }
}

void ShellSettings::resetChromeColour(const QString& area) {
    auto colours = m_chromeColours;
    colours.remove(area);
    setChromeColours(colours);
}

bool ShellSettings::setWallpaper(const QString& localPath) {
    const auto url = wallpaperUrl(localPath);
    if (!localPath.isEmpty() && url.isEmpty())
        return false;
    if (m_wallpaper != url) {
        m_wallpaper = url;
        save();
        emit changed();
    }
    return true;
}

bool ShellSettings::chooseWallpaper() {
    const auto path = QFileDialog::getOpenFileName(nullptr, S("Choose desktop wallpaper"),
                                                   QStandardPaths::writableLocation(QStandardPaths::PicturesLocation),
                                                   S("Images (*.png *.jpg *.jpeg *.bmp)"));
    return path.isEmpty() || setWallpaper(path);
}

void ShellSettings::setColourScheme(const QString& scheme) {
    if (!validScheme(scheme) || scheme == m_colourScheme)
        return;
    m_colourScheme = scheme;
    save();
    emit changed();
}

void ShellSettings::setAccent(const QString& accent) {
    if (!validAccent(accent) || accent == m_accent)
        return;
    m_accent = accent;
    save();
    emit changed();
}

void ShellSettings::setLeader(const QString& sequence, const QString& style) {
    if (sequence == m_leader && style == m_leaderStyle)
        return;
    m_leader = sequence.left(64);
    m_leaderStyle = style.left(16);
    save();
    emit changed();
}

void ShellSettings::setNewEndpointClipboard(const QString& v) {
    const QString value = v == S("off") || v == S("on") ? v : S("zone");
    if (value == m_newEndpointClipboard)
        return;
    m_newEndpointClipboard = value;
    save();
    emit changed();
}

void ShellSettings::setTextScale(double v) {
    v = std::clamp(v, 0.8, 2.0);
    if (qFuzzyCompare(v, m_textScale))
        return;
    m_textScale = v;
    save();
    emit changed();
}

void ShellSettings::setModifierPreset(const QString& endpointId, const QString& preset) {
    if (m_modifierPresets.value(endpointId) == preset)
        return;
    m_modifierPresets.insert(endpointId, preset);
    save();
    emit changed();
}

std::optional<remotewm::layout::WorkspaceLayout> ShellSettings::legacyVariant(const QString& key) const {
    const auto it = m_variants.find(key);
    if (it == m_variants.end())
        return std::nullopt;
    auto parsed = remotewm::layout::workspaceFromJson(it->toStdString());
    if (!parsed)
        return std::nullopt;
    return *parsed;
}

void ShellSettings::removeLegacyVariant(const QString& key) {
    if (m_variants.remove(key) == 0)
        return;
    save();
}
