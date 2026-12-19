// QQuickItem presenting one remote surface (or a crop of it) from an IFrameSource (design §21.3 step 1).
#pragma once
#include <QImage>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <atomic>
#include <memory>
#include <vector>

#include "remotewm/render/fit.h"
#include "remotewm/render/frame_source.h"

namespace remotewm::render {

class RemoteSurfaceItem : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QString surfaceId READ surfaceId WRITE setSurfaceId NOTIFY surfaceIdChanged)
    Q_PROPERTY(Fit fitMode READ fitMode WRITE setFitMode NOTIFY fitModeChanged)
    Q_PROPERTY(bool popupEdges MEMBER m_popupEdges FINAL)
    Q_PROPERTY(bool smoothSampling READ smoothSampling WRITE setSmoothSampling NOTIFY smoothSamplingChanged)
    Q_PROPERTY(Freshness freshness READ freshness WRITE setFreshness NOTIFY freshnessChanged)
    // Crop in remote framebuffer pixels (seamless windows). Empty => whole surface.
    Q_PROPERTY(QRectF sourceRect READ sourceRect WRITE setSourceRect NOTIFY sourceRectChanged)
    Q_PROPERTY(bool cursorOverlay READ cursorOverlay WRITE setCursorOverlay NOTIFY cursorOverlayChanged)
    // Local cursor (docs/performance/latency.md): while true, the remote cursor SHAPE is set as the local
    // pointer of `cursorTarget` (default: this item), so it moves with zero latency like in native clients; the
    // overlay is then not drawn. Hidden remote cursor => blank; unknown (drawn into the framebuffer) => blank;
    // system default => arrow. While false the target's cursor is left unset (normal arrow).
    Q_PROPERTY(bool localCursor READ localCursor WRITE setLocalCursor NOTIFY localCursorChanged)
    // Individual window captures exclude the pointer. Keep an arrow until a usable shape or explicit hide arrives.
    Q_PROPERTY(bool windowCursorFallback READ windowCursorFallback WRITE setWindowCursorFallback NOTIFY
                   windowCursorFallbackChanged)
    Q_PROPERTY(QQuickItem* cursorTarget READ cursorTarget WRITE setCursorTarget NOTIFY cursorTargetChanged)
    // When false the item holds its last image and ignores new frames (background / suppressed tiles).
    Q_PROPERTY(bool live READ live WRITE setLive NOTIFY liveChanged)
    Q_PROPERTY(QSize remoteSize READ remoteSize NOTIFY remoteSizeChanged)
    Q_PROPERTY(QRectF contentRect READ contentRect NOTIFY contentRectChanged)
    Q_PROPERTY(bool hasFrame READ hasFrame NOTIFY hasFrameChanged)
    Q_PROPERTY(bool pixelsVisible READ pixelsVisible NOTIFY freshnessChanged)
    Q_PROPERTY(qulonglong sequence READ sequence NOTIFY frameAdvanced)
    Q_PROPERTY(int rejectedFrames READ rejectedFrames NOTIFY rejectedFramesChanged)

public:
    double frameAgeMs() const;
    enum Fit { Contain = 0, Cover = 1, OneToOne = 2, Stretch = 3 };
    Q_ENUM(Fit)
    // Freshness semantics of the displayed image (design §10.3). Blocked and Shielded never draw remote pixels.
    enum Freshness { Live = 0, QuietLive, Suppressed, Stale, Cached, Blocked, Shielded };
    Q_ENUM(Freshness)

    explicit RemoteSurfaceItem(QQuickItem* parent = nullptr);
    ~RemoteSurfaceItem() override;

    QString surfaceId() const { return m_surfaceId; }
    void setSurfaceId(const QString& id);
    Fit fitMode() const { return m_fit; }
    void setFitMode(Fit f);
    bool smoothSampling() const { return m_smooth; }
    void setSmoothSampling(bool s);
    Freshness freshness() const { return m_freshness; }
    void setFreshness(Freshness f);
    QRectF sourceRect() const { return m_sourceRect; }
    void setSourceRect(const QRectF& r);
    bool cursorOverlay() const { return m_cursorOverlay; }
    void setCursorOverlay(bool c);
    bool localCursor() const { return m_localCursor; }
    void setLocalCursor(bool on);
    bool windowCursorFallback() const { return m_windowCursorFallback; }
    void setWindowCursorFallback(bool on);
    QQuickItem* cursorTarget() const { return m_cursorTarget; }
    void setCursorTarget(QQuickItem* target);
    bool live() const { return m_live; }
    void setLive(bool l);
    QSize remoteSize() const { return m_image.size(); }
    QRectF contentRect() const { return m_contentRect; }
    bool hasFrame() const { return !m_image.isNull(); }
    bool pixelsVisible() const { return m_freshness != Blocked && m_freshness != Shielded; }
    qulonglong sequence() const { return m_sequence; }
    int rejectedFrames() const { return m_rejected; }

    // Item coordinates -> remote framebuffer pixel; (-1,-1) when outside the presented image.
    Q_INVOKABLE QPointF mapToRemote(qreal x, qreal y, bool clampToEdge = false) const;
    Q_INVOKABLE QPointF mapFromRemote(qreal rx, qreal ry) const;

    // Direct injection for tests / non-registry use.
    void setFrameSource(std::shared_ptr<IFrameSource> source);
    FitResult currentFit() const;

signals:
    void surfaceIdChanged();
    void fitModeChanged();
    void smoothSamplingChanged();
    void freshnessChanged();
    void sourceRectChanged();
    void cursorOverlayChanged();
    void localCursorChanged();
    void windowCursorFallbackChanged();
    void cursorTargetChanged();
    void liveChanged();
    void remoteSizeChanged();
    void contentRectChanged();
    void hasFrameChanged();
    void frameAdvanced();
    void rejectedFramesChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;
    void itemChange(ItemChange change, const ItemChangeData& value) override;
    void geometryChange(const QRectF& n, const QRectF& o) override;

private:
    void resolveSource();
    void pullFrame();
    void refreshGeometry();
    QRectF effectiveSource() const;
    void applyLocalCursor();

    QString m_surfaceId;
    std::shared_ptr<IFrameSource> m_source;
    bool m_injected = false;
    Fit m_fit = Contain;
    bool m_smooth = true;
    bool m_popupEdges = false;
    Freshness m_freshness = Live;
    QRectF m_sourceRect;
    bool m_cursorOverlay = true;
    bool m_live = true;
#ifdef _WIN32
    SharedTexture m_sharedTexture{};
#endif
    QImage m_image;  // RGB32 or premultiplied popup copy of the last accepted frame (GUI thread)
    QRectF m_contentRect;
    quint64 m_sequence = 0;
    bool m_textureDirty = false;
    int m_rejected = 0;
    CursorState m_cursor;
    QImage m_cursorImage;
    quint64 m_cursorShapeSeq = ~0ull;
    bool m_cursorDirty = true;
    bool m_localCursor = false;
    bool m_windowCursorFallback = false;
    QPointer<QQuickItem> m_cursorTarget;
    QString m_appliedCursorKey;  // what was last set on the target (avoids re-creating identical QCursors)
    // Texture upload bookkeeping: regions of m_image changed since the last scene-graph sync.
    std::vector<QRect> m_pendingDirty;
    bool m_fullUpload = true;
    // Frame latency instrumentation (frame_latency.h): GUI-thread stamps of the newest pulled frame, copied at
    // sync to render-thread state that frameSwapped turns into one sample.
    std::int64_t m_publishNs = 0, m_pullNs = 0;
    std::atomic<std::int64_t> m_syncedPublishNs{0}, m_syncedPullNs{0};
    QMetaObject::Connection m_swapConnection;
};

void registerQmlTypes();  // registers RemoteSurfaceItem as RemoteWM.Render 1.0 / RemoteSurface

}  // namespace remotewm::render
