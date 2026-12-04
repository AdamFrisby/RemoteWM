#include "shell_backend.h"

ShellBackend::ShellBackend(QObject* parent) : QObject(parent) {}

void ShellBackend::syncEndpoints(const QVariantList& rows) {
    QVariantMap byId;
    for (const QVariant& v : rows) {
        const QVariantMap m = v.toMap();
        byId.insert(m.value(QStringLiteral("id")).toString(), m);
    }
    if (byId == m_endpointsById && rows.size() == m_endpoints.count())
        return;
    m_endpoints.sync(rows);
    m_endpointsById = byId;
    emit endpointsChanged();
}

void ShellBackend::setWorkspaces(std::vector<WorkspaceInfo> infos, const QString& activeId) {
    m_workspaceInfos = std::move(infos);
    m_activeWorkspaceId = activeId;
    emit workspacesChanged();
}

void ShellBackend::setTopologyProfiles(std::vector<rws::layout::TopologyProfile> profiles) {
    m_profiles = std::move(profiles);
    emit topologyProfilesChanged();
}

void ShellBackend::setShielded(bool s) {
    if (s == m_shielded)
        return;
    m_shielded = s;
    emit shieldedChanged();
}
void ShellBackend::setClipboardOffer(const QVariantMap& o) {
    if (o == m_clipboardOffer)
        return;
    m_clipboardOffer = o;
    emit clipboardOfferChanged();
}
void ShellBackend::setAudio(const QVariantMap& a) {
    if (a == m_audio)
        return;
    m_audio = a;
    emit audioChanged();
}
void ShellBackend::setCoreState(const QString& s) {
    if (s == m_coreState)
        return;
    m_coreState = s;
    emit coreStateChanged();
}
void ShellBackend::setCompanions(const QVariantList& c) {
    if (c == m_companions)
        return;
    m_companions = c;
    emit companionsChanged();
}
void ShellBackend::setEnrolState(const QVariantMap& s) {
    if (s == m_enrolState)
        return;
    m_enrolState = s;
    emit enrolStateChanged();
}
void ShellBackend::setIdentityPrompt(const QVariantMap& p) {
    if (p == m_identityPrompt)
        return;
    m_identityPrompt = p;
    emit identityPromptChanged();
}

namespace rws::shell {
QString idString(const rws::Uuid& u) {
    return u.isNil() ? QString() : QString::fromStdString(u.toString());
}
std::optional<rws::Uuid> parseUuid(const QString& s) {
    return rws::Uuid::parse(s.toStdString());
}
QString fitName(rws::layout::FitMode f) {
    switch (f) {
        case rws::layout::FitMode::Cover:
            return QStringLiteral("cover");
        case rws::layout::FitMode::OneToOne:
        case rws::layout::FitMode::SmartPan:
            return QStringLiteral("oneToOne");
        case rws::layout::FitMode::Stretch:
            return QStringLiteral("stretch");
        case rws::layout::FitMode::Contain:
            break;
    }
    return QStringLiteral("contain");
}
rws::layout::FitMode fitFromName(const QString& n) {
    if (n == QLatin1String("cover"))
        return rws::layout::FitMode::Cover;
    if (n == QLatin1String("oneToOne"))
        return rws::layout::FitMode::OneToOne;
    if (n == QLatin1String("stretch"))
        return rws::layout::FitMode::Stretch;
    return rws::layout::FitMode::Contain;
}
}  // namespace rws::shell
