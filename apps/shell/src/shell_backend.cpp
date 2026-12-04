#include "shell_backend.h"

ShellBackend::ShellBackend(QObject* parent) : QObject(parent) {}

QVariantMap ShellBackend::focusedEndpoint() const {
    const QVariantMap tile = m_tiles.byId(m_focusedTileId);
    return m_endpointsById.value(tile.value(QStringLiteral("endpointId")).toString()).toMap();
}

void ShellBackend::syncEndpoints(const QVariantList& rows) {
    QVariantMap byId;
    for (const QVariant& v : rows) {
        const QVariantMap m = v.toMap();
        byId.insert(m.value(QStringLiteral("id")).toString(), m);
    }
    if (byId == m_endpointsById && rows.size() == m_endpoints.count()) return;
    m_endpoints.sync(rows);
    m_endpointsById = byId;
    emit endpointsChanged();
}

void ShellBackend::syncWorkspaces(const QVariantList& rows, const QString& activeId) {
    m_workspaces.sync(rows);
    const QVariantMap active = m_workspaces.byId(activeId);
    if (active != m_activeWorkspace) {
        m_activeWorkspace = active;
        emit activeWorkspaceChanged();
    }
}

void ShellBackend::setFocus(const QString& tileId, const QString& previous) {
    if (tileId == m_focusedTileId && previous == m_previousTileId) return;
    m_focusedTileId = tileId;
    m_previousTileId = previous;
    emit focusChanged();
}
void ShellBackend::setMaximisedTileId(const QString& id) {
    if (id == m_maximisedTileId) return;
    m_maximisedTileId = id;
    emit maximisedTileIdChanged();
}
void ShellBackend::setShielded(bool s) {
    if (s == m_shielded) return;
    m_shielded = s;
    emit shieldedChanged();
}
void ShellBackend::setSeamless(bool s) {
    if (s == m_seamless) return;
    m_seamless = s;
    emit seamlessChanged();
}
void ShellBackend::setClipboardOffer(const QVariantMap& o) {
    if (o == m_clipboardOffer) return;
    m_clipboardOffer = o;
    emit clipboardOfferChanged();
}
void ShellBackend::setAudio(const QVariantMap& a) {
    if (a == m_audio) return;
    m_audio = a;
    emit audioChanged();
}
void ShellBackend::setCoreState(const QString& s) {
    if (s == m_coreState) return;
    m_coreState = s;
    emit coreStateChanged();
}
void ShellBackend::setIdentityPrompt(const QVariantMap& p) {
    if (p == m_identityPrompt) return;
    m_identityPrompt = p;
    emit identityPromptChanged();
}
