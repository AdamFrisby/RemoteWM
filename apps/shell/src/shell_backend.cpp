#include "shell_backend.h"

#include <algorithm>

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
    // Variants kept in memory follow their base workspace: gone when it is.
    std::erase_if(m_memoryVariants, [&](const WorkspaceInfo& v) {
        return std::none_of(infos.begin(), infos.end(), [&](const WorkspaceInfo& w) {
            return w.variantOf.isEmpty() && QString::fromStdString(w.layout.id.toString()) == v.variantOf;
        });
    });
    infos.insert(infos.end(), m_memoryVariants.begin(), m_memoryVariants.end());
    m_workspaceInfos = std::move(infos);
    m_activeWorkspaceId = activeId;
    emit workspacesChanged();
}

void ShellBackend::saveWorkspaceVariant(const remotewm::layout::WorkspaceLayout& layout, const QString& baseId,
                                        std::function<void(bool)> done) {
    std::vector<WorkspaceInfo> infos;
    bool baseKnown = false;
    for (const WorkspaceInfo& w : m_workspaceInfos)
        if (w.variantOf.isEmpty()) {
            baseKnown = baseKnown || QString::fromStdString(w.layout.id.toString()) == baseId;
            infos.push_back(w);
        }
    if (!baseKnown || !layout.preferredTopology) {
        if (done)
            done(false);
        return;
    }
    std::erase_if(m_memoryVariants, [&](const WorkspaceInfo& v) {
        return v.layout.id == layout.id ||
               (v.variantOf == baseId && v.layout.preferredTopology == layout.preferredTopology);
    });
    WorkspaceInfo v;
    v.layout = layout;
    v.layout.directSlot.reset();
    v.variantOf = baseId;
    m_memoryVariants.push_back(std::move(v));
    setWorkspaces(std::move(infos), m_activeWorkspaceId);
    if (done)
        done(true);
}

void ShellBackend::deleteWorkspace(const QString& workspaceId) {
    const auto n = std::erase_if(m_memoryVariants, [&](const WorkspaceInfo& v) {
        return QString::fromStdString(v.layout.id.toString()) == workspaceId;
    });
    if (n == 0)
        return;
    std::vector<WorkspaceInfo> infos;
    for (const WorkspaceInfo& w : m_workspaceInfos)
        if (w.variantOf.isEmpty())
            infos.push_back(w);
    setWorkspaces(std::move(infos), m_activeWorkspaceId);
}

void ShellBackend::setTopologyProfiles(std::vector<remotewm::layout::TopologyProfile> profiles) {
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

namespace remotewm::shell {
QString idString(const remotewm::Uuid& u) {
    return u.isNil() ? QString() : QString::fromStdString(u.toString());
}
std::optional<remotewm::Uuid> parseUuid(const QString& s) {
    return remotewm::Uuid::parse(s.toStdString());
}
QString fitName(remotewm::layout::FitMode f) {
    switch (f) {
        case remotewm::layout::FitMode::Cover:
            return QStringLiteral("cover");
        case remotewm::layout::FitMode::OneToOne:
        case remotewm::layout::FitMode::SmartPan:
            return QStringLiteral("oneToOne");
        case remotewm::layout::FitMode::Stretch:
            return QStringLiteral("stretch");
        case remotewm::layout::FitMode::Contain:
            break;
    }
    return QStringLiteral("contain");
}
remotewm::layout::FitMode fitFromName(const QString& n) {
    if (n == QLatin1String("cover"))
        return remotewm::layout::FitMode::Cover;
    if (n == QLatin1String("oneToOne"))
        return remotewm::layout::FitMode::OneToOne;
    if (n == QLatin1String("stretch"))
        return remotewm::layout::FitMode::Stretch;
    return remotewm::layout::FitMode::Contain;
}
}  // namespace remotewm::shell

void ShellBackend::syncRemoteWindows(const QVariantList& rows) {
    m_backendWindowRows = rows;
    m_remoteWindows.sync(m_extraWindowRows.isEmpty() ? rows : rows + m_extraWindowRows);
}

void ShellBackend::setExtraWindowRows(const QVariantList& rows) {
    if (rows == m_extraWindowRows)
        return;
    m_extraWindowRows = rows;
    m_remoteWindows.sync(m_extraWindowRows.isEmpty() ? m_backendWindowRows : m_backendWindowRows + m_extraWindowRows);
}
