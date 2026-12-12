// Layout side of the shell (design §11, §27): local display topology -> topology profile -> remotewm::layout::solve ->
// per-display tile geometry. Owns focus (which tile), temporary geometry (maximise / peek / PiP / swap, never
// written to the saved layout), the zone editor's working copy, the hot-plug debouncer and the per-session
// remote-resize governors. Knows nothing about keys or pointers: ShellController follows focusChanged().
#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QRectF>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <map>
#include <memory>
#include <optional>

#include "remotewm/layout/focus.h"
#include "remotewm/layout/solver.h"
#include "remotewm/layout/stability.h"
#include "remotewm/layout/topology.h"
#include "remotewm/layout/zones.h"
#include "shell_backend.h"
#include "shell_settings.h"

class WorkspaceController : public QObject {
    Q_OBJECT
    // display: id, index, name, alias, x, y, width, height (logical), scale, primary, internal
    Q_PROPERTY(VariantListModel* displays READ displays CONSTANT)
    // tile (active workspace, solved): id, endpointId, surfaceId, displayIndex, x,y,w,h (DIP inside the display's
    //   stage), fitMode(contain|cover|oneToOne|stretch), visible, z, compact, pip, temporary, overviewOnly, tabbed,
    //   zone, reason (remap reason or ""), reasonDetail, stability
    Q_PROPERTY(VariantListModel* tiles READ tiles CONSTANT)
    Q_PROPERTY(int tilesRevision READ tilesRevision NOTIFY tilesChanged)
    // workspace: id, name, slot, trustZone, protectedZone, bannerText, active, templateName,
    //   tiles[{endpointId,x,y,w,h}] (normalised to the whole topology, for minimaps)
    Q_PROPERTY(VariantListModel* workspaces READ workspaces CONSTANT)
    Q_PROPERTY(QVariantMap activeWorkspace READ activeWorkspace NOTIFY activeWorkspaceChanged)
    Q_PROPERTY(QString focusedTileId READ focusedTileId NOTIFY focusChanged)
    Q_PROPERTY(QString previousTileId READ previousTileId NOTIFY focusChanged)
    Q_PROPERTY(QString maximisedTileId READ maximisedTileId NOTIFY temporaryChanged)
    Q_PROPERTY(QString peekTileId READ peekTileId NOTIFY temporaryChanged)
    Q_PROPERTY(QStringList pipTileIds READ pipTileIds NOTIFY temporaryChanged)
    Q_PROPERTY(bool swapped READ swapped NOTIFY temporaryChanged)
    // Topology: profile name, "stable" | "settling", whether the active layout is shown remapped (e.g. desk layout
    // collapsed onto a laptop) and a one-line explanation.
    Q_PROPERTY(QString topologyName READ topologyName NOTIFY topologyChanged)
    Q_PROPERTY(QString topologyState READ topologyState NOTIFY topologyChanged)
    Q_PROPERTY(bool remapped READ remapped NOTIFY tilesChanged)
    Q_PROPERTY(QString remapSummary READ remapSummary NOTIFY tilesChanged)
    // Zone editor working copy (nothing is saved until editApply).
    Q_PROPERTY(bool editing READ editing NOTIFY editChanged)
    Q_PROPERTY(int editDisplay READ editDisplay NOTIFY editChanged)
    // editZone: id, name, x,y,w,h (normalised to the display), selected, floating, percent ("66 × 100 %"),
    //   aspect ("2.35:1"), endpointName, colour
    Q_PROPERTY(QVariantList editZones READ editZones NOTIFY editChanged)
    Q_PROPERTY(QVariantList editSnapLinesX READ editSnapLinesX NOTIFY editChanged)
    Q_PROPERTY(QVariantList editSnapLinesY READ editSnapLinesY NOTIFY editChanged)
    Q_PROPERTY(QString editTemplate READ editTemplateName NOTIFY editChanged)
    Q_PROPERTY(QString editMessage READ editMessage NOTIFY editChanged)
    Q_PROPERTY(QVariantList editTemplates READ editTemplates NOTIFY editChanged)

public:
    WorkspaceController(ShellBackend* backend, ShellSettings* settings, QObject* parent = nullptr);

    VariantListModel* displays() { return &m_displays; }
    VariantListModel* tiles() { return &m_tiles; }
    int tilesRevision() const { return m_tilesRevision; }
    VariantListModel* workspaces() { return &m_workspaces; }
    QVariantMap activeWorkspace() const { return m_activeRow; }
    QString focusedTileId() const { return m_focused; }
    QString previousTileId() const { return m_previous; }
    QString maximisedTileId() const { return m_maximised; }
    QString peekTileId() const { return m_peek; }
    QStringList pipTileIds() const { return m_pip; }
    bool swapped() const { return m_swap.has_value(); }
    QString topologyName() const { return QString::fromStdString(m_profile.name); }
    QString topologyState() const {
        return m_debouncer.state() == remotewm::layout::TopologyDebouncer::State::Stable ? QStringLiteral("stable")
                                                                                         : QStringLiteral("settling");
    }
    bool remapped() const { return m_remapped; }
    QString remapSummary() const { return m_remapSummary; }

    // ---- topology (§27.4) ----
    void setDebounce(remotewm::layout::DebounceConfig cfg);
    void setInitialTopology(const remotewm::layout::Topology& t);
    // The OS reported a display change. Debounced; windows and tiles follow once it settles.
    void onDisplayChange(const remotewm::layout::Topology& t);
    const remotewm::layout::Topology& topology() const { return m_topology; }
    const remotewm::layout::TopologyProfile& profile() const { return m_profile; }
    const remotewm::layout::MatchResult& match() const { return m_match; }
    // Where the tiles of a display may go: the stage of that display's shell window, in global logical coordinates.
    Q_INVOKABLE void setStageRect(int displayIndex, qreal x, qreal y, qreal w, qreal h);
    QRectF stageRect(int displayIndex) const;
    // Last solve result (tests, diagnostics).
    const remotewm::layout::SolvedLayout& solved() const { return m_solved; }
    const remotewm::layout::WorkspaceLayout& effectiveLayout() const { return m_layout; }
    bool layoutIsAutomatic() const { return m_auto; }
    bool layoutIsVariant() const { return m_variant; }
    // Id of the stored workspace whose layout is shown: the active workspace, or its variant for this topology.
    QString effectiveWorkspaceId() const;

    // ---- focus (which tile; input ownership is ShellController's) ----
    Q_INVOKABLE bool focusTile(const QString& tileId);
    bool focusEndpoint(const QString& endpointId);
    bool focusSlot(int slot);
    bool focusDirection(const QString& direction);
    bool focusPrevious();
    bool focusCycle(int step);
    void clearFocus();
    Q_INVOKABLE QVariantMap focusedEndpoint() const;
    Q_INVOKABLE QVariantMap tile(const QString& tileId) const { return m_tiles.byId(tileId); }
    QString tileForSession(const QString& sessionId) const;
    QString sessionForTile(const QString& tileId) const;
    bool tilePersisted(const QString& tileId) const { return !m_auto && !tileId.isEmpty(); }

    // ---- temporary geometry (§11.2) ----
    bool toggleMaximise();
    bool togglePeek();
    bool togglePip();
    bool moveTile(const QString& destination);
    bool swapDirection(const QString& direction);
    void clearTemporary();
    void setOverview(bool on);

    // ---- saved geometry ----
    bool cycleFit();
    bool resizeDirection(const QString& direction);  // nudges the focused tile's zone edge (snapping), then saves
    bool saveLayout();                               // commits a temporary swap / the automatic layout
    bool revertLayout();  // drops temporary geometry and, on a non-home topology, the local variant
    bool exportLayout(QString* pathOut);
    // Stable Canvas (§11.7): explicit one-off "make the remote desktop match this tile".
    bool requestRemoteResize();
    int remoteResizeRequests() const { return m_resizeRequests; }  // issued to the backend (tests)

    // ---- zone editor (§11.3) ----
    bool editing() const { return m_edit.active; }
    int editDisplay() const { return m_edit.display; }
    QVariantList editZones() const;
    QVariantList editSnapLinesX() const;
    QVariantList editSnapLinesY() const;
    QString editTemplateName() const { return m_edit.templateName; }
    QString editMessage() const { return m_edit.message; }
    QVariantList editTemplates() const;
    Q_INVOKABLE bool editBegin(int displayIndex);
    Q_INVOKABLE bool editApplyTemplate(const QString& templateName);
    Q_INVOKABLE void editSelect(int step);
    Q_INVOKABLE void editSelectId(const QString& zoneId);
    Q_INVOKABLE bool editSplit(bool verticalDivider, double ratio = 0.5);
    // edge: left | right | top | bottom | auto-x | auto-y (the inner edge of the selected zone); delta normalised.
    Q_INVOKABLE bool editResize(const QString& edge, double delta);
    Q_INVOKABLE bool editMerge();
    Q_INVOKABLE bool editRename(const QString& name);
    Q_INVOKABLE bool editSetPercent(const QString& xywhPercent);  // "x y w h" in percent of the display
    Q_INVOKABLE bool editApply();                                 // validates, reassigns tiles, saves the workspace
    Q_INVOKABLE void editCancel();

signals:
    void focusChanged();
    void tilesChanged();
    void temporaryChanged();
    void activeWorkspaceChanged();
    void editChanged();
    void topologyChanged();    // settled topology applied (or settling state changed)
    void topologyApplied();    // windows must be reconciled with topology()
    void inputFocusDropped();  // §27.4 step 8: the focused tile did not survive the topology change
    void notification(const QString& level, const QString& title, const QString& body);

private:
    struct Temp {
        QString focused, previous, maximised, peek;
        QStringList pip;
        std::optional<std::pair<QString, QString>> swap;
    };
    struct Edit {
        bool active = false;
        int display = -1;
        std::string alias;
        double aspect = 16.0 / 9.0;
        std::vector<remotewm::layout::Zone> zones;  // zones of `alias` only
        remotewm::ZoneId selected;
        QString templateName, message;
    };
    struct Governor {
        remotewm::layout::ResizeGovernor gov;
        remotewm::layout::PixelSize lastTile;
    };

    void rebuild();  // effective layout + solve + publish
    void scheduleRebuild();
    void resolveActive();
    void selectProfile();
    remotewm::layout::Topology stageTopology() const;
    remotewm::layout::WorkspaceLayout automaticLayout(const QString& workspaceId, const QString& name) const;
    // Effective layout of a saved workspace under the current profile; sets *solveProfile / *match accordingly.
    remotewm::layout::WorkspaceLayout effectiveFor(const WorkspaceInfo& info,
                                                   remotewm::layout::TopologyProfile* solveProfile,
                                                   remotewm::layout::MatchResult* match, bool* variant) const;
    static remotewm::WorkspaceId variantIdFor(const QString& baseId, const QString& profileId);
    const WorkspaceInfo* variantInfo(const QString& baseId, const remotewm::TopologyProfileId& profile) const;
    void importLegacyVariants();
    void publishWorkspaces();
    void publishDisplays();
    void applyTemp(remotewm::layout::TemporaryState& t) const;
    void setFocusInternal(const QString& tileId);
    Temp& temp();
    void storeTemp();
    void loadTemp();
    QString tempKey() const;
    bool commit(remotewm::layout::WorkspaceLayout layout, const QString& what);
    void materialiseZones(remotewm::layout::WorkspaceLayout& layout) const;
    static void normaliseIds(remotewm::layout::WorkspaceLayout& layout);
    void handleTopologyActions(const std::vector<remotewm::layout::TopologyAction>& actions);
    void armTopologyTimer();
    void feedGovernors(bool animating);
    void pollGovernors();
    void reportTiers();
    std::optional<remotewm::layout::Direction> parseDirection(const QString& d) const;
    QString neighbour(const QString& tileId, remotewm::layout::Direction d) const;
    const remotewm::layout::Zone* zoneOfTile(const remotewm::layout::WorkspaceLayout& l,
                                             const remotewm::layout::TilePlacement& t) const;
    std::string primaryAlias(const remotewm::layout::TopologyProfile& p) const;
    void editTouched(const QString& message = {});
    std::chrono::milliseconds now() const { return std::chrono::milliseconds(m_clock.elapsed()); }

    ShellBackend* m_backend;
    ShellSettings* m_settings;
    VariantListModel m_displays, m_tiles, m_workspaces;
    QVariantMap m_activeRow;
    QElapsedTimer m_clock;
    QTimer m_rebuildTimer, m_topologyTimer, m_governorTimer, m_animationTimer;

    remotewm::layout::Topology m_topology;
    remotewm::layout::TopologyDebouncer m_debouncer;
    remotewm::layout::TopologyProfile m_profile;  // selected for m_topology
    remotewm::layout::MatchResult m_match;
    QHash<int, QRectF> m_stage;

    QString m_activeId;  // active workspace id ("" = automatic)
    const WorkspaceInfo* m_activeInfo = nullptr;
    remotewm::layout::WorkspaceLayout m_layout;        // effective layout being shown
    remotewm::layout::TopologyProfile m_solveProfile;  // profile the effective layout was saved for
    remotewm::layout::MatchResult m_solveMatch;
    remotewm::layout::SolvedLayout m_solved;
    bool m_auto = false, m_variant = false, m_remapped = false, m_overview = false;
    QString m_remapSummary;
    QHash<QString, remotewm::layout::WorkspaceLayout> m_optimistic;  // saved but not yet echoed by the backend
    QSet<QString> m_importing;                                       // legacy shell.json variants being handed over

    QString m_focused, m_previous, m_maximised, m_peek;
    QStringList m_pip;
    std::optional<std::pair<QString, QString>> m_swap;
    QHash<QString, Temp> m_tempByKey;  // "<workspace>|<profile>" -> ephemeral state (§11.5 step 5)
    QString m_tempLoadedKey;
    remotewm::layout::FocusHistory m_history;
    QString m_pendingFocusEndpoint;

    Edit m_edit;
    std::map<QString, Governor> m_governors;  // by session id
    bool m_resizeFrozen = false;
    int m_resizeRequests = 0;
    QHash<QString, quint64> m_reportedTier;
    QHash<QString, remotewm::layout::FitMode> m_autoFit;  // endpoint id -> fit chosen while the layout is automatic
    bool m_initialFocusPending = true;
    int m_tilesRevision = 0;
};
