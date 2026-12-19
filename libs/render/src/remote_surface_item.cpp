#include "remotewm/render/remote_surface_item.h"

#include <QtQml/qqml.h>

#include <QCursor>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QSGTexture>
#ifdef _WIN32
#include <QtQuick/qsgtexture_platform.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#if REMOTEWM_RENDER_HAVE_RHI
#include <rhi/qrhi.h>
#endif

#include "remotewm/base/log.h"
#include "remotewm/render/frame_latency.h"
#include "remotewm/render/frame_source_registry.h"

namespace remotewm::render {

namespace {
#ifdef _WIN32
// Called during scene-graph synchronization. Hold the keyed mutex until Qt retires
// the texture, even if the GUI thread has already pinned a different ring slot.
QSGTexture* importTexture(QQuickWindow* window, const SharedTexture& descriptor, QSize size) {
    using Microsoft::WRL::ComPtr;
    auto* renderer = window->rendererInterface();
    if (renderer->graphicsApi() != QSGRendererInterface::Direct3D11)
        return nullptr;
    auto* device = static_cast<ID3D11Device*>(renderer->getResource(window, QSGRendererInterface::DeviceResource));
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11Texture2D> texture;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf()))) ||
        FAILED(device1->OpenSharedResourceByName(descriptor.name().c_str(), DXGI_SHARED_RESOURCE_READ,
                                                 IID_PPV_ARGS(texture.GetAddressOf()))))
        return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Width != static_cast<UINT>(size.width()) || desc.Height != static_cast<UINT>(size.height()) ||
        desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
        desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        !(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))
        return nullptr;
    ComPtr<IDXGIKeyedMutex> mutex;
    if (FAILED(texture.As(&mutex)) || mutex->AcquireSync(descriptor.key, 0) != S_OK)
        return nullptr;
    auto* native = QNativeInterface::QSGD3D11Texture::fromNative(texture.Get(), window, size);
    if (native) {
        QObject::connect(native, &QObject::destroyed,
                         [mutex, texture, key = descriptor.key] { mutex->ReleaseSync(key); });
    } else {
        mutex->ReleaseSync(descriptor.key);
    }
    return native;
}
#endif

QImage defaultCursorImage() {
    QImage img(24, 28, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.moveTo(1.5, 1.5);
    path.lineTo(1.5, 21);
    path.lineTo(6.5, 16.5);
    path.lineTo(10, 25);
    path.lineTo(13.5, 23.5);
    path.lineTo(10, 15.5);
    path.lineTo(17, 15.5);
    path.closeSubpath();
    p.setPen(QPen(QColor(10, 12, 16), 1.6));
    p.setBrush(Qt::white);
    p.drawPath(path);
    return img;
}

#if REMOTEWM_RENDER_HAVE_RHI
// Persistent texture that uploads only the regions that changed (docs/performance/latency.md, Phase B item 4).
// Staged on the render thread during sync (GUI thread blocked); uploaded in commitTextureOperations. The staged
// QImage is a shallow copy of the item's CPU mirror: the GUI thread detaches only if it writes before the upload.
class DirtyUploadTexture final : public QSGTexture {
public:
    explicit DirtyUploadTexture(bool alpha) : m_alpha(alpha) {}
    ~DirtyUploadTexture() override {
        if (m_tex)
            m_tex->deleteLater();
    }
    qint64 comparisonKey() const override { return static_cast<qint64>(reinterpret_cast<quintptr>(this)); }
    QRhiTexture* rhiTexture() const override { return m_tex; }
    QSize textureSize() const override { return m_size; }
    bool hasAlphaChannel() const override { return m_alpha; }
    bool hasMipmaps() const override { return false; }

    void stage(const QImage& image, const std::vector<QRect>& rects, bool full) {
        if (image.size() != m_size) {
            m_size = image.size();
            full = true;
        }
        m_image = image;
        if (full || m_full) {
            m_full = true;
            m_rects.clear();
            return;
        }
        m_rects.insert(m_rects.end(), rects.begin(), rects.end());
        if (m_rects.size() > 128)
            m_full = true;
    }

    void commitTextureOperations(QRhi* rhi, QRhiResourceUpdateBatch* rub) override {
        if (!m_tex || m_tex->pixelSize() != m_size) {
            if (m_tex)
                m_tex->deleteLater();
            m_bgra = rhi->isTextureFormatSupported(QRhiTexture::BGRA8);
            m_tex = rhi->newTexture(m_bgra ? QRhiTexture::BGRA8 : QRhiTexture::RGBA8, m_size);
            if (!m_tex->create()) {
                delete m_tex;
                m_tex = nullptr;
                return;
            }
            m_full = true;
        }
        if (m_image.isNull() || (!m_full && m_rects.empty()))
            return;
        QVarLengthArray<QRhiTextureUploadEntry, 16> entries;
        const auto want = m_alpha ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGBA8888;
        if (m_full) {
            entries.append(QRhiTextureUploadEntry(
                0, 0, QRhiTextureSubresourceUploadDescription(m_bgra ? m_image : m_image.convertToFormat(want))));
        } else {
            for (const QRect& r : m_rects) {
                const QRect c = r.intersected(QRect(QPoint(0, 0), m_size));
                if (c.isEmpty())
                    continue;
                if (m_bgra) {
                    QRhiTextureSubresourceUploadDescription d(m_image);
                    d.setSourceTopLeft(c.topLeft());
                    d.setSourceSize(c.size());
                    d.setDestinationTopLeft(c.topLeft());
                    entries.append(QRhiTextureUploadEntry(0, 0, d));
                } else {
                    QRhiTextureSubresourceUploadDescription d(m_image.copy(c).convertToFormat(want));
                    d.setDestinationTopLeft(c.topLeft());
                    entries.append(QRhiTextureUploadEntry(0, 0, d));
                }
            }
        }
        if (!entries.isEmpty()) {
            QRhiTextureUploadDescription desc;
            desc.setEntries(entries.cbegin(), entries.cend());
            rub->uploadTexture(m_tex, desc);
        }
        m_image = QImage();  // drop the reference: the GUI thread can patch its mirror without a detach copy
        m_rects.clear();
        m_full = false;
    }

private:
    QRhiTexture* m_tex = nullptr;
    QSize m_size;
    QImage m_image;
    std::vector<QRect> m_rects;
    bool m_full = true;
    bool m_bgra = true;
    const bool m_alpha;
};
#endif

}  // namespace

RemoteSurfaceItem::RemoteSurfaceItem(QQuickItem* parent) : QQuickItem(parent) {
    setFlag(ItemHasContents, true);
    auto* reg = FrameSourceRegistry::instance();
    connect(reg, &FrameSourceRegistry::sourceChanged, this, [this](const QString& id) {
        if (!m_injected && id == m_surfaceId)
            resolveSource();
    });
    connect(reg, &FrameSourceRegistry::frameReady, this, [this](const QString& id) {
        if (!m_injected && id == m_surfaceId)
            pullFrame();
    });
}

RemoteSurfaceItem::~RemoteSurfaceItem() = default;

void RemoteSurfaceItem::setSurfaceId(const QString& id) {
    if (id == m_surfaceId)
        return;
    m_surfaceId = id;
    m_injected = false;
    emit surfaceIdChanged();
    resolveSource();
}

void RemoteSurfaceItem::setFrameSource(std::shared_ptr<IFrameSource> source) {
    m_injected = true;
    m_cursor = {};
    m_appliedCursorKey.clear();
    m_source = std::move(source);
    m_sequence = 0;
#ifdef _WIN32
    m_sharedTexture = {};
#endif
    pullFrame();
    applyLocalCursor();
}

void RemoteSurfaceItem::resolveSource() {
    // Shape sequence numbers are scoped to a source. A replacement may start at the same sequence.
    m_cursor = {};
    m_appliedCursorKey.clear();
    m_source = FrameSourceRegistry::instance()->find(m_surfaceId);
    const bool had = hasFrame();
    m_image = QImage();
    m_sequence = 0;
#ifdef _WIN32
    m_sharedTexture = {};
#endif
    m_textureDirty = true;
    if (had) {
        emit hasFrameChanged();
        emit remoteSizeChanged();
    }
    pullFrame();
    applyLocalCursor();
    refreshGeometry();
    update();
}

void RemoteSurfaceItem::setFitMode(Fit f) {
    if (f == m_fit)
        return;
    m_fit = f;
    emit fitModeChanged();
    refreshGeometry();
    update();
}
void RemoteSurfaceItem::setSmoothSampling(bool s) {
    if (s == m_smooth)
        return;
    m_smooth = s;
    emit smoothSamplingChanged();
    update();
}
void RemoteSurfaceItem::setFreshness(Freshness f) {
    if (f == m_freshness)
        return;
    m_freshness = f;
    if (!pixelsVisible() && !m_image.isNull()) {
        // Identity-blocked / shielded: drop the cached pixels entirely rather than merely hiding them.
        m_image = QImage();
        m_sequence = 0;
#ifdef _WIN32
        m_sharedTexture = {};
#endif
        m_textureDirty = true;
        emit hasFrameChanged();
        emit remoteSizeChanged();
        refreshGeometry();
    }
    emit freshnessChanged();
    if (pixelsVisible())
        pullFrame();
    applyLocalCursor();
    update();
}
void RemoteSurfaceItem::setSourceRect(const QRectF& r) {
    if (r == m_sourceRect)
        return;
    m_sourceRect = r;
    emit sourceRectChanged();
    refreshGeometry();
    update();
}
void RemoteSurfaceItem::setCursorOverlay(bool c) {
    if (c == m_cursorOverlay)
        return;
    m_cursorOverlay = c;
    emit cursorOverlayChanged();
    update();
}
void RemoteSurfaceItem::setLocalCursor(bool on) {
    if (on == m_localCursor)
        return;
    m_localCursor = on;
    emit localCursorChanged();
    applyLocalCursor();
    update();
}
void RemoteSurfaceItem::setWindowCursorFallback(bool on) {
    if (on == m_windowCursorFallback)
        return;
    m_windowCursorFallback = on;
    emit windowCursorFallbackChanged();
    applyLocalCursor();
}
void RemoteSurfaceItem::setCursorTarget(QQuickItem* target) {
    if (target == m_cursorTarget)
        return;
    if (QQuickItem* old = m_cursorTarget ? m_cursorTarget.data() : this; !m_appliedCursorKey.isEmpty())
        old->unsetCursor();
    m_appliedCursorKey.clear();
    m_cursorTarget = target;
    emit cursorTargetChanged();
    applyLocalCursor();
}

// Remote cursor shape as the local pointer: it moves with the local mouse at zero latency, exactly like the
// remote-cursor handling of vncviewer / xfreerdp. Scaled with the presented image so it matches the remote's size.
void RemoteSurfaceItem::applyLocalCursor() {
    QQuickItem* target = m_cursorTarget ? m_cursorTarget.data() : this;
    if (!m_localCursor || !pixelsVisible()) {
        if (!m_appliedCursorKey.isEmpty()) {
            target->unsetCursor();
            m_appliedCursorKey.clear();
        }
        return;
    }
    const FitResult fit = currentFit();
    double scale = fit.valid && fit.src.w > 0 ? fit.dest.w / fit.src.w : 1.0;
    if (!(scale > 0.05 && scale < 20))
        scale = 1.0;
    const bool shapeOk = m_cursor.known && !m_cursor.hidden && m_cursor.bgra && m_cursor.width > 0 &&
                         m_cursor.height > 0 && m_cursor.width <= 256 && m_cursor.height <= 256;
    QString key;
    if (m_cursor.hidden || (!m_cursor.known && !m_windowCursorFallback))
        key = QStringLiteral("blank");  // desktop streams can already contain the pointer
    else if (!shapeOk)
        key = QStringLiteral("arrow");
    else
        key = QStringLiteral("shape:%1:%2:%3")
                  .arg(m_cursor.shapeSequence)
                  .arg(std::lround(scale * 100))
                  .arg(m_windowCursorFallback);
    if (key == m_appliedCursorKey)
        return;
    m_appliedCursorKey = key;
    if (key == QLatin1String("blank")) {
        target->setCursor(Qt::BlankCursor);
    } else if (key == QLatin1String("arrow")) {
        target->setCursor(Qt::ArrowCursor);
    } else {
        // Check alpha only on a new shape/scale, never on every frame. Transparent pixels are not a hide request.
        if (m_windowCursorFallback) {
            const auto bytes = m_cursor.width * m_cursor.height * 4;
            unsigned i = 3;
            while (i < bytes && m_cursor.bgra[i] == 0)
                i += 4;
            if (i >= bytes) {
                target->setCursor(Qt::ArrowCursor);
                return;
            }
        }
        QImage img(m_cursor.bgra, static_cast<int>(m_cursor.width), static_cast<int>(m_cursor.height),
                   static_cast<qsizetype>(m_cursor.width) * 4, QImage::Format_ARGB32_Premultiplied);
        int hx = std::clamp<int>(m_cursor.hotspotX, 0, static_cast<int>(m_cursor.width) - 1);
        int hy = std::clamp<int>(m_cursor.hotspotY, 0, static_cast<int>(m_cursor.height) - 1);
        QPixmap pm;
        if (std::abs(scale - 1.0) > 0.05) {
            const int w = std::max(1, static_cast<int>(std::lround(m_cursor.width * scale)));
            const int h = std::max(1, static_cast<int>(std::lround(m_cursor.height * scale)));
            pm = QPixmap::fromImage(img.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
            hx = std::min(w - 1, static_cast<int>(std::lround(hx * scale)));
            hy = std::min(h - 1, static_cast<int>(std::lround(hy * scale)));
        } else {
            pm = QPixmap::fromImage(img.copy());
        }
        target->setCursor(QCursor(pm, hx, hy));
    }
}

void RemoteSurfaceItem::setLive(bool l) {
    if (l == m_live)
        return;
    m_live = l;
    emit liveChanged();
    if (m_live)
        pullFrame();
}

void RemoteSurfaceItem::pullFrame() {
    if (!m_source || !pixelsVisible())
        return;
    if (!m_live && !m_image.isNull())
        return;
    const CursorState before = m_cursor;
    m_cursor = m_source->cursor();
    applyLocalCursor();
    // Redraw for a cursor change only when the overlay can show it (the 50 ms safety poll used to repaint every
    // visible surface 20 times a second at idle).
    const bool cursorMoved = before.known != m_cursor.known || before.visible != m_cursor.visible ||
                             before.hidden != m_cursor.hidden || before.x != m_cursor.x || before.y != m_cursor.y ||
                             before.shapeSequence != m_cursor.shapeSequence;
    const bool cursorRedraw = cursorMoved && m_cursorOverlay && !m_localCursor;
    auto view = m_source->acquireLatest();
    if (!view) {
        if (cursorRedraw)
            update();
        return;
    }
    std::string why;
    if (!validateFrame(*view, &why)) {
        m_source->release();
        ++m_rejected;
        emit rejectedFramesChanged();
        if (m_rejected == 1 || m_rejected % 1000 == 0)
            remotewm::log::warn("render", "frame_rejected", {{"reason", why}, {"count", std::to_string(m_rejected)}});
        return;
    }
    if (view->sequence == m_sequence && !m_image.isNull()) {  // cursor-only wake (or the idle safety poll)
        m_source->release();
        if (cursorRedraw)
            update();
        return;
    }
    const int w = static_cast<int>(view->width), h = static_cast<int>(view->height);
    const bool popupAlpha = m_popupEdges && view->popupAlpha;
    const auto format = popupAlpha ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32;
    const bool sizeChanged = m_image.width() != w || m_image.height() != h || m_image.format() != format;
    const bool hadFrame = !m_image.isNull();
    if (sizeChanged)
        m_image = QImage(w, h, format);
    if (m_image.isNull()) {  // allocation failure
        m_source->release();
        return;
    }
    const std::uint64_t base = view->dirtyBaseSequence ? view->dirtyBaseSequence : view->sequence - 1;
    const bool incremental =
        !sizeChanged && hadFrame && base == m_sequence && !view->dirty.empty() && view->dirty.size() <= 256;
    auto copyRect = [&](const DirtyRect& r) {
        const std::size_t bytes = static_cast<std::size_t>(r.w) * 4u;
        for (int y = r.y; y < r.y + r.h; ++y) {
            const std::uint8_t* src =
                view->data + static_cast<std::size_t>(y) * view->stride + static_cast<std::size_t>(r.x) * 4u;
            auto* dest = m_image.scanLine(y) + static_cast<std::size_t>(r.x) * 4u;
            std::memcpy(dest, src, bytes);
            if (popupAlpha)
                constrainPopupAlpha(dest, r.x, r.w, y, w, h);
        }
    };
#ifdef _WIN32
    m_sharedTexture = view->texture;
    static const bool sharingEnabled = qEnvironmentVariable("REMOTEWM_D3D11_SHARE") == QStringLiteral("1");
    if (!sharingEnabled || m_sharedTexture.key != view->sequence || popupAlpha)
        m_sharedTexture = {};
    if (m_sharedTexture.gpuOnly) {
        if (sizeChanged)
            m_image.fill(Qt::black);
    } else
#endif
        if (incremental) {
        for (const DirtyRect& raw : view->dirty)
            if (auto r = clampDirtyRect(raw, view->width, view->height)) {
                copyRect(*r);
                m_pendingDirty.emplace_back(r->x, r->y, r->w, r->h);
            }
        if (m_pendingDirty.size() > 128)
            m_fullUpload = true;
    } else {
        copyRect(DirtyRect{0, 0, w, h});
        m_fullUpload = true;
    }
    m_sequence = view->sequence;
    m_publishNs = view->timestampUs > 0 ? view->timestampUs * 1000 : 0;
    m_pullNs = monotonicNs();
    m_source->release();
    m_textureDirty = true;
    if (sizeChanged) {
        emit remoteSizeChanged();
        refreshGeometry();
    }
    if (!hadFrame)
        emit hasFrameChanged();
    emit frameAdvanced();
    update();
}

QRectF RemoteSurfaceItem::effectiveSource() const {
    const QRectF full(0, 0, m_image.width(), m_image.height());
    if (m_sourceRect.isEmpty())
        return full;
    return m_sourceRect.intersected(full);  // crop metadata is untrusted too
}

FitResult RemoteSurfaceItem::currentFit() const {
    const QRectF s = effectiveSource();
    const double dpr = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    return computeFit({s.x(), s.y(), s.width(), s.height()}, width(), height(), static_cast<FitMode>(m_fit), dpr);
}

void RemoteSurfaceItem::refreshGeometry() {
    const FitResult f = currentFit();
    const QRectF r = f.valid ? QRectF(f.dest.x, f.dest.y, f.dest.w, f.dest.h) : QRectF();
    if (r != m_contentRect) {
        m_contentRect = r;
        emit contentRectChanged();
    }
}

void RemoteSurfaceItem::geometryChange(const QRectF& n, const QRectF& o) {
    QQuickItem::geometryChange(n, o);
    refreshGeometry();
    applyLocalCursor();  // the cursor is scaled with the presented image
    update();
}

QPointF RemoteSurfaceItem::mapToRemote(qreal x, qreal y, bool clampToEdge) const {
    if (auto p = itemToRemote(currentFit(), x, y, clampToEdge))
        return {p->x, p->y};
    return {-1, -1};
}
QPointF RemoteSurfaceItem::mapFromRemote(qreal rx, qreal ry) const {
    const PointD p = remoteToItem(currentFit(), rx, ry);
    return {p.x, p.y};
}

QSGNode* RemoteSurfaceItem::updatePaintNode(QSGNode* old, UpdatePaintNodeData*) {
    const FitResult fit = currentFit();
    if (m_image.isNull() || !pixelsVisible() || !fit.valid || !window()) {
        delete old;
        return nullptr;
    }
    auto* node = static_cast<QSGImageNode*>(old);
    if (!node) {
        node = window()->createImageNode();
        node->setOwnsTexture(true);
        m_textureDirty = true;
        m_cursorDirty = true;
    }
    if (m_textureDirty) {  // a new frame goes out with this sync: its sample completes at frameSwapped
        m_syncedPublishNs.store(m_publishNs, std::memory_order_relaxed);
        m_syncedPullNs.store(m_pullNs, std::memory_order_release);
    }
#ifdef _WIN32
    if (m_sharedTexture.key && m_source && m_textureDirty) {
        auto* native = importTexture(window(), m_sharedTexture, m_image.size());
        m_source->acknowledgeTexture(native ? m_sequence : 0);
        if (native) {
            node->setTexture(native);
            node->markDirty(QSGNode::DirtyMaterial);
            m_textureDirty = false;
            m_pendingDirty.clear();
            m_fullUpload = true;
        } else if (m_sharedTexture.gpuOnly && node->texture()) {
            // Preserve the last presentation while the producer restores CPU frames.
            m_textureDirty = false;
        }
    }
    if (m_textureDirty || !node->texture())
#endif
    {
#if REMOTEWM_RENDER_HAVE_RHI
        if (window()->rhi()) {
            // Persistent texture, only the changed regions are uploaded (§21.3 step 2).
            auto* tex = dynamic_cast<DirtyUploadTexture*>(node->texture());
            if (!tex || tex->hasAlphaChannel() != m_image.hasAlphaChannel()) {
                tex = new DirtyUploadTexture(m_image.hasAlphaChannel());
                node->setTexture(tex);
                m_fullUpload = true;
                m_textureDirty = true;
            }
            if (m_textureDirty) {
                tex->stage(m_image, m_pendingDirty, m_fullUpload);
                m_pendingDirty.clear();
                m_fullUpload = false;
                m_textureDirty = false;
                node->markDirty(QSGNode::DirtyMaterial);
            }
        } else
#endif
            if (m_textureDirty || !node->texture()) {
            // Software scene graph: re-wrap the CPU image (the raster renderer repaints only dirty item regions).
            const QQuickWindow::CreateTextureOptions options =
                m_image.hasAlphaChannel() ? QQuickWindow::TextureHasAlphaChannel : QQuickWindow::TextureIsOpaque;
            node->setTexture(window()->createTextureFromImage(m_image, options));
            m_textureDirty = false;
            m_pendingDirty.clear();
            m_fullUpload = false;
        }
    }
    node->setFiltering(m_smooth ? QSGTexture::Linear : QSGTexture::Nearest);
    node->setRect(QRectF(fit.dest.x, fit.dest.y, fit.dest.w, fit.dest.h));
    node->setSourceRect(QRectF(fit.src.x, fit.src.y, fit.src.w, fit.src.h));

    auto* cursorNode = static_cast<QSGImageNode*>(node->firstChild());
    const bool showCursor = m_cursorOverlay && !m_localCursor && m_cursor.known && m_cursor.visible &&
                            !m_cursor.hidden && m_freshness <= QuietLive;
    PointD cp{};
    bool cursorInside = false;
    if (showCursor) {
        cp = remoteToItem(fit, m_cursor.x, m_cursor.y);
        cursorInside = cp.x >= fit.dest.x && cp.y >= fit.dest.y && cp.x <= fit.dest.x + fit.dest.w &&
                       cp.y <= fit.dest.y + fit.dest.h;
    }
    if (!showCursor || !cursorInside) {
        if (cursorNode) {
            node->removeChildNode(cursorNode);
            delete cursorNode;
        }
        return node;
    }
    const bool newCursorNode = !cursorNode;
    if (newCursorNode) {
        cursorNode = window()->createImageNode();
        cursorNode->setOwnsTexture(true);
        m_cursorDirty = true;  // appended below, once it has a texture (the software renderer needs one)
    }
    if (m_cursorDirty || m_cursorShapeSeq != m_cursor.shapeSequence || !cursorNode->texture()) {
        const bool shapeOk = m_cursor.bgra && m_cursor.width > 0 && m_cursor.height > 0 && m_cursor.width <= 256 &&
                             m_cursor.height <= 256;
        if (shapeOk) {
            m_cursorImage = QImage(m_cursor.bgra, static_cast<int>(m_cursor.width), static_cast<int>(m_cursor.height),
                                   static_cast<qsizetype>(m_cursor.width) * 4, QImage::Format_ARGB32_Premultiplied)
                                .copy();
        } else {
            m_cursorImage = defaultCursorImage();
        }
        cursorNode->setTexture(window()->createTextureFromImage(m_cursorImage, QQuickWindow::TextureHasAlphaChannel));
        m_cursorShapeSeq = m_cursor.shapeSequence;
        m_cursorDirty = false;
    }
    const bool customShape =
        m_cursor.bgra && m_cursor.width > 0 && m_cursor.width <= 256 && m_cursor.height > 0 && m_cursor.height <= 256;
    const double hx = customShape ? std::clamp<double>(m_cursor.hotspotX, 0, m_cursor.width) : 1.5;
    const double hy = customShape ? std::clamp<double>(m_cursor.hotspotY, 0, m_cursor.height) : 1.5;
    cursorNode->setFiltering(QSGTexture::Linear);
    cursorNode->setRect(QRectF(cp.x - hx, cp.y - hy, m_cursorImage.width(), m_cursorImage.height()));
    cursorNode->setSourceRect(QRectF(0, 0, m_cursorImage.width(), m_cursorImage.height()));
    if (newCursorNode)
        node->appendChildNode(cursorNode);
    return node;
}

double RemoteSurfaceItem::frameAgeMs() const {
    return m_pullNs > 0 ? static_cast<double>(monotonicNs() - m_pullNs) / 1e6 : -1.0;
}

void RemoteSurfaceItem::itemChange(ItemChange change, const ItemChangeData& value) {
    QQuickItem::itemChange(change, value);
    if (change != ItemSceneChange)
        return;
    disconnect(m_swapConnection);
    if (QQuickWindow* w = value.window) {
        // Emitted on the render thread right after the swap (threaded loop) or on the GUI thread (basic loop).
        m_swapConnection = connect(
            w, &QQuickWindow::frameSwapped, this,
            [this] {
                const std::int64_t pulled = m_syncedPullNs.exchange(0, std::memory_order_acq_rel);
                if (pulled > 0)
                    FrameLatencyStats::instance().record(m_syncedPublishNs.load(std::memory_order_relaxed), pulled,
                                                         monotonicNs());
            },
            Qt::DirectConnection);
    }
}

void registerQmlTypes() {
    qmlRegisterType<RemoteSurfaceItem>("RemoteWM.Render", 1, 0, "RemoteSurface");
}

}  // namespace remotewm::render
