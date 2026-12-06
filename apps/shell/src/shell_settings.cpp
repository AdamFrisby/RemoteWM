#include "shell_settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <algorithm>

#include "rws/base/log.h"
#include "rws/layout/json.h"

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
constexpr qint64 kMaxFile = 4 * 1024 * 1024;
}  // namespace

ShellSettings::ShellSettings(const QString& path, QObject* parent) : QObject(parent), m_path(path) {
    load();
}

QString ShellSettings::defaultPath() {
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    return base.isEmpty() ? QString() : base + S("/rws/shell.json");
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
        rws::log::warn("shell.settings", "parse_failed", {{"reason", err.errorString().toStdString()}});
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
    const QJsonObject presets = in.value(S("modifier_presets")).toObject();
    for (auto it = presets.begin(); it != presets.end() && m_modifierPresets.size() < 4096; ++it)
        m_modifierPresets.insert(it.key(), it.value().toString());
    m_followRemote = root.value(S("seamless")).toObject().value(S("follow_remote_geometry")).toBool(false);
    m_localClipboardOffers = root.value(S("clipboard")).toObject().value(S("offer_local_copies")).toBool(true);
    const QString mode = root.value(S("display")).toObject().value(S("mode")).toString();
    m_displayMode = mode == S("desktop") || mode == S("tiles") ? mode : QString();
    const QJsonObject variants = root.value(S("workspace_variants")).toObject();
    for (auto it = variants.begin(); it != variants.end() && m_variants.size() < 1024; ++it) {
        const QByteArray json = QJsonDocument(it.value().toObject()).toJson(QJsonDocument::Compact);
        if (rws::layout::workspaceFromJson(json.toStdString()))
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
    QJsonObject root{
        {S("accessibility"), QJsonObject{{S("high_contrast"), m_highContrast},
                                         {S("reduced_motion"), m_reducedMotion},
                                         {S("large_target_overlay"), m_largeTarget},
                                         {S("text_scale"), m_textScale}}},
        {S("input"), QJsonObject{{S("hover_focus"), m_hoverFocus}, {S("swap_command_ctrl"), m_swapCommandCtrl}, {S("modifier_presets"), presets}}},
        {S("seamless"), QJsonObject{{S("follow_remote_geometry"), m_followRemote}}},
        {S("clipboard"), QJsonObject{{S("offer_local_copies"), m_localClipboardOffers}}}};
    if (!m_displayMode.isEmpty())
        root.insert(S("display"), QJsonObject{{S("mode"), m_displayMode}});
    if (!variants.isEmpty())  // legacy entries not imported into rws-core yet
        root.insert(S("workspace_variants"), variants);
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly) || f.write(QJsonDocument(root).toJson()) < 0 || !f.commit())
        rws::log::warn("shell.settings", "save_failed", {{"reason", f.errorString().toStdString()}});
}

#define RWS_SETTER(name, member, type) \
    void ShellSettings::name(type v) { \
        if (member == v)               \
            return;                    \
        member = v;                    \
        save();                        \
        emit changed();                \
    }
RWS_SETTER(setHighContrast, m_highContrast, bool)
void ShellSettings::setDisplayMode(const QString& mode) {
    if ((mode != S("desktop") && mode != S("tiles")) || mode == m_displayMode)
        return;
    m_displayMode = mode;
    save();
    emit changed();
}
RWS_SETTER(setReducedMotion, m_reducedMotion, bool)
RWS_SETTER(setLargeTargetOverlay, m_largeTarget, bool)
RWS_SETTER(setHoverFocus, m_hoverFocus, bool)
RWS_SETTER(setSwapCommandCtrl, m_swapCommandCtrl, bool)
RWS_SETTER(setFollowRemoteGeometry, m_followRemote, bool)
RWS_SETTER(setLocalClipboardOffers, m_localClipboardOffers, bool)
#undef RWS_SETTER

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

std::optional<rws::layout::WorkspaceLayout> ShellSettings::legacyVariant(const QString& key) const {
    const auto it = m_variants.find(key);
    if (it == m_variants.end())
        return std::nullopt;
    auto parsed = rws::layout::workspaceFromJson(it->toStdString());
    if (!parsed)
        return std::nullopt;
    return *parsed;
}

void ShellSettings::removeLegacyVariant(const QString& key) {
    if (m_variants.remove(key) == 0)
        return;
    save();
}
