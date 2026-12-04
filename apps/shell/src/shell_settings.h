// Shell-local preferences and the per-topology workspace variants that rws-core has no place for (its API has
// no variant relation between workspaces; design §36 accessibility options, DISP-005 variants). One JSON file under the XDG config dir; an empty path
// keeps everything in memory (demo, screenshots, tests).
#pragma once
#include <QHash>
#include <QObject>
#include <QString>
#include <optional>

#include "rws/layout/solver.h"

class ShellSettings : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool highContrast READ highContrast WRITE setHighContrast NOTIFY changed)
    Q_PROPERTY(bool reducedMotion READ reducedMotion WRITE setReducedMotion NOTIFY changed)
    Q_PROPERTY(double textScale READ textScale WRITE setTextScale NOTIFY changed)
    Q_PROPERTY(bool largeTargetOverlay READ largeTargetOverlay WRITE setLargeTargetOverlay NOTIFY changed)
    Q_PROPERTY(bool hoverFocus READ hoverFocus WRITE setHoverFocus NOTIFY changed)
    Q_PROPERTY(bool followRemoteGeometry READ followRemoteGeometry WRITE setFollowRemoteGeometry NOTIFY changed)
    // Clipboard policy (§16): announce local copies to the broker as content-free offers (default on). The text
    // itself is only ever handed over by an explicit paste, whatever this says.
    Q_PROPERTY(bool localClipboardOffers READ localClipboardOffers WRITE setLocalClipboardOffers NOTIFY changed)
    Q_PROPERTY(QString path READ path CONSTANT)

public:
    explicit ShellSettings(const QString& path = {}, QObject* parent = nullptr);
    static QString defaultPath();  // $XDG_CONFIG_HOME/rws/shell.json

    QString path() const { return m_path; }
    bool highContrast() const { return m_highContrast; }
    bool reducedMotion() const { return m_reducedMotion; }
    double textScale() const { return m_textScale; }
    bool largeTargetOverlay() const { return m_largeTarget; }
    bool hoverFocus() const { return m_hoverFocus; }
    bool followRemoteGeometry() const { return m_followRemote; }
    void setHighContrast(bool v);
    void setReducedMotion(bool v);
    void setTextScale(double v);
    void setLargeTargetOverlay(bool v);
    void setHoverFocus(bool v);
    void setFollowRemoteGeometry(bool v);
    bool localClipboardOffers() const { return m_localClipboardOffers; }
    void setLocalClipboardOffers(bool v);

    // Modifier preset per endpoint id ("physical" | "native" | "mac-from-pc" | "pc-from-mac" | "pc-from-mac-cmd-ctrl").
    QString modifierPreset(const QString& endpointId) const {
        return m_modifierPresets.value(endpointId, QStringLiteral("physical"));
    }
    void setModifierPreset(const QString& endpointId, const QString& preset);

    // Workspace layout saved for a topology other than the workspace's home topology.
    std::optional<rws::layout::WorkspaceLayout> variant(const QString& workspaceId, const QString& profileId) const;
    void setVariant(const QString& workspaceId, const QString& profileId, const rws::layout::WorkspaceLayout& layout);
    void removeVariant(const QString& workspaceId, const QString& profileId);
    int variantCount() const { return static_cast<int>(m_variants.size()); }

signals:
    void changed();
    void variantsChanged();

private:
    void load();
    void save() const;

    QString m_path;
    bool m_highContrast = false, m_reducedMotion = false, m_largeTarget = false, m_hoverFocus = false,
         m_followRemote = false, m_localClipboardOffers = true;
    double m_textScale = 1.0;
    QHash<QString, QString> m_modifierPresets;
    QHash<QString, QByteArray> m_variants;  // "<workspace>|<profile>" -> layout JSON
};
