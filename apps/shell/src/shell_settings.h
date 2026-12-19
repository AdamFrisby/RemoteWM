// Shell-local preferences (design §36 accessibility options, input presets). Per-topology workspace variants
// (DISP-005) live in remotewm-core (`Workspace.variant_of`); the ones older shells wrote here are only read, handed to
// core once by WorkspaceController and then removed. One JSON file under the XDG config dir; an empty path
// keeps everything in memory (demo, screenshots, tests).
#pragma once
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>
#include <optional>

#include "remotewm/layout/solver.h"

class ShellSettings : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool hostAltTab READ hostAltTab WRITE setHostAltTab NOTIFY changed)
    Q_PROPERTY(bool hostShortcuts READ hostShortcuts WRITE setHostShortcuts NOTIFY changed)
    Q_PROPERTY(bool immersive READ immersive WRITE setImmersive NOTIFY changed)
    Q_PROPERTY(QString colourScheme READ colourScheme WRITE setColourScheme NOTIFY changed)
    Q_PROPERTY(QString accent READ accent WRITE setAccent NOTIFY changed)
    Q_PROPERTY(QUrl wallpaper READ wallpaper NOTIFY changed)
    Q_PROPERTY(QVariantMap chromeColours READ chromeColours WRITE setChromeColours NOTIFY changed)
    Q_PROPERTY(bool wallpaperFit READ wallpaperFit WRITE setWallpaperFit NOTIFY changed)
    Q_PROPERTY(bool matchAppTheme READ matchAppTheme WRITE setMatchAppTheme NOTIFY changed)
    Q_PROPERTY(bool highContrast READ highContrast WRITE setHighContrast NOTIFY changed)
    Q_PROPERTY(bool reducedMotion READ reducedMotion WRITE setReducedMotion NOTIFY changed)
    Q_PROPERTY(double textScale READ textScale WRITE setTextScale NOTIFY changed)
    Q_PROPERTY(bool largeTargetOverlay READ largeTargetOverlay WRITE setLargeTargetOverlay NOTIFY changed)
    Q_PROPERTY(bool hoverFocus READ hoverFocus WRITE setHoverFocus NOTIFY changed)
    Q_PROPERTY(bool swapCommandCtrl READ swapCommandCtrl WRITE setSwapCommandCtrl NOTIFY changed)
    Q_PROPERTY(bool followRemoteGeometry READ followRemoteGeometry WRITE setFollowRemoteGeometry NOTIFY changed)
    // Clipboard policy (§16): announce local copies to the broker as content-free offers (default on). The text
    // itself is only ever handed over by an explicit paste, whatever this says.
    Q_PROPERTY(bool localClipboardOffers READ localClipboardOffers WRITE setLocalClipboardOffers NOTIFY changed)
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(QString leader READ leader NOTIFY changed)
    Q_PROPERTY(QString leaderStyle READ leaderStyle NOTIFY changed)
    Q_PROPERTY(bool globalLeader READ globalLeader WRITE setGlobalLeader NOTIFY changed)
    Q_PROPERTY(QString newEndpointClipboard READ newEndpointClipboard WRITE setNewEndpointClipboard NOTIFY changed)
    Q_PROPERTY(int onboardingDone READ onboardingDone WRITE setOnboardingDone NOTIFY changed)
    Q_PROPERTY(bool trayIcon READ trayIcon WRITE setTrayIcon NOTIFY changed)

public:
    explicit ShellSettings(const QString& path = {}, QObject* parent = nullptr);
    static QString defaultPath();  // $XDG_CONFIG_HOME/remotewm/shell.json

    QString path() const { return m_path; }
    QString colourScheme() const { return m_colourScheme; }
    void setColourScheme(const QString& scheme);
    QString accent() const { return m_accent; }
    void setAccent(const QString& accent);
    QUrl wallpaper() const { return m_wallpaper; }
    QVariantMap chromeColours() const { return m_chromeColours; }
    void setChromeColours(const QVariantMap& colours);
    Q_INVOKABLE void chooseChromeColour(const QString& area);
    Q_INVOKABLE void resetChromeColour(const QString& area);
    bool wallpaperFit() const { return m_wallpaperFit; }
    void setWallpaperFit(bool fit);
    bool setWallpaper(const QString& localPath);
    Q_INVOKABLE bool chooseWallpaper();
    Q_INVOKABLE void clearWallpaper() { setWallpaper({}); }
    bool matchAppTheme() const { return m_matchAppTheme; }
    void setMatchAppTheme(bool enabled);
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
    // The display mode last used ("desktop" | "tiles"; "" = never chosen). remotewm-shell starts in it when --mode is
    // not given; with neither, desktop mode is the default (ADR 0011).
    bool fullscreen() const { return m_fullscreen; }
    void setFullscreen(bool v);
    bool immersive() const { return m_immersive; }
    void setImmersive(bool v);
    bool hostAltTab() const { return m_hostAltTab; }
    void setHostAltTab(bool v);
    bool hostShortcuts() const { return m_hostShortcuts; }
    void setHostShortcuts(bool v);
    QString displayMode() const { return m_displayMode; }
    void setDisplayMode(const QString& mode);

    // Leader (§12.1), chosen in the first-run setup: a Qt portable key sequence ("Ctrl+Space", "F13", "CapsLock")
    // and the style it was picked as ("chord" | "hyper" | "fkey" | "prefix"). "" = never chosen (Ctrl+Space).
    QString leader() const { return m_leader; }
    QString leaderStyle() const { return m_leaderStyle; }
    Q_INVOKABLE void setLeader(const QString& sequence, const QString& style);
    // Register the Leader with the desktop's global-shortcut service (XDG GlobalShortcuts portal) so it works while
    // RemoteWM is not focused. Default on.
    bool globalLeader() const { return m_globalLeader; }
    void setGlobalLeader(bool v);
    // Clipboard default for endpoints added from now on: "zone" (both directions for Personal and Work, off for
    // Production; default), "off" (every new endpoint off), "on" (both directions, Production too).
    QString newEndpointClipboard() const { return m_newEndpointClipboard; }
    void setNewEndpointClipboard(const QString& v);
    // First-run setup: the version of the setup the user finished (0 = never; the shell opens it at start).
    int onboardingDone() const { return m_onboardingDone; }
    void setOnboardingDone(int version);
    bool trayIcon() const { return m_trayIcon; }
    void setTrayIcon(bool v);

    // Modifier preset the user chose for an endpoint id ("physical" | "native" | "mac-from-pc" | "mac-ctrl-cmd" |
    // "pc-from-mac" | "pc-from-mac-cmd-ctrl"); "" = no choice: the default applies (see swapCommandCtrl).
    QString modifierPreset(const QString& endpointId) const { return m_modifierPresets.value(endpointId); }
    // Default for endpoints without an explicit preset, on by default: when exactly one side is a Mac, Command
    // and Ctrl trade places so the usual shortcut key works on both sides (Ctrl+C on a PC keyboard is Command+C
    // on a Mac target; Command+C on a Mac keyboard is Ctrl+C on a PC target). Off = physical key positions.
    bool swapCommandCtrl() const { return m_swapCommandCtrl; }
    void setSwapCommandCtrl(bool v);
    void setModifierPreset(const QString& endpointId, const QString& preset);

    // Legacy `workspace_variants` ("<workspace id>|<topology profile id>" -> layout) awaiting their one-time
    // import into the backend. Nothing is ever added here; the key leaves the file with its last entry.
    QStringList legacyVariantKeys() const { return m_variants.keys(); }
    std::optional<remotewm::layout::WorkspaceLayout> legacyVariant(const QString& key) const;
    void removeLegacyVariant(const QString& key);

signals:
    void changed();

private:
    void load();
    void save() const;

    QString m_path;
    bool m_highContrast = false, m_reducedMotion = false, m_largeTarget = false, m_hoverFocus = false,
         m_swapCommandCtrl = true, m_followRemote = false, m_localClipboardOffers = true;
    QString m_colourScheme = QStringLiteral("dark"), m_accent = QStringLiteral("amber");
    bool m_matchAppTheme = false;
    QUrl m_wallpaper;
    QVariantMap m_chromeColours;
    bool m_wallpaperFit = false;
    double m_textScale = 1.0;
    bool m_fullscreen = false, m_immersive = false, m_hostShortcuts = false, m_hostAltTab = false;
    QString m_displayMode;
    QString m_leader, m_leaderStyle, m_newEndpointClipboard = QStringLiteral("zone");
    bool m_globalLeader = true, m_trayIcon = true;
    int m_onboardingDone = 0;
    QHash<QString, QString> m_modifierPresets;
    QHash<QString, QByteArray> m_variants;  // legacy, read-only: "<workspace>|<profile>" -> layout JSON
};
