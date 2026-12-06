// Qt glue for WaylandCapture: takes wl_display / wl_seat / wl_pointer from QNativeInterface::QWaylandApplication and
// the window's wl_surface from the platform native interface, and keeps the protocol objects consistent with the
// window's surface lifetime and focus.
#include <qpa/qplatformnativeinterface.h>

#include <QEvent>
#include <QGuiApplication>
#include <QObject>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QWindow>

#include "platform/native_capture.h"
#include "platform/wayland_capture.h"

namespace remotewm::shell::platform {
namespace {

CapturePhase toPhase(WaylandCapture::Phase p) {
    switch (p) {
        case WaylandCapture::Phase::Off:
            return CapturePhase::Off;
        case WaylandCapture::Phase::Requested:
            return CapturePhase::Requested;
        case WaylandCapture::Phase::Active:
            return CapturePhase::Active;
    }
    return CapturePhase::Off;
}

class WaylandCaptureBackend final : public QObject, public NativeCaptureBackend {
public:
    WaylandCaptureBackend() {
        connect(qGuiApp, &QGuiApplication::focusWindowChanged, this, [this] { apply(); });
        ensureCore();
    }
    ~WaylandCaptureBackend() override {
        showCursor();
        if (m_window)
            m_window->removeEventFilter(this);
        if (m_core && !sameDisplay())
            (void)m_core.release();  // its connection is gone; the proxies cannot be destroyed any more
    }

    std::string name() const override { return "wayland"; }

    void setWindow(QWindow* window) override {
        if (window == m_window)
            return;
        if (m_window) {
            m_window->removeEventFilter(this);
            dropSurface();
        }
        m_window = window;
        if (m_window)
            m_window->installEventFilter(this);
        apply();
    }

    Status setShortcutsInhibited(bool inhibited) override {
        if (!inhibited) {
            m_wantInhibit = false;
            apply();
            return {};
        }
        if (!ensureCore())
            return fail(ErrorCode::Unavailable, "no Wayland connection");
        if (!m_core->hasShortcutsInhibit())
            return fail(ErrorCode::Unsupported,
                        "the compositor does not advertise zwp_keyboard_shortcuts_inhibit_manager_v1");
        m_wantInhibit = true;
        m_inhibitError.clear();
        apply();
        if (!m_inhibitError.empty())
            return fail(ErrorCode::Unavailable, m_inhibitError);
        return {};
    }

    Status setPointerLocked(bool locked, bool relative) override {
        if (!locked) {
            m_wantLock = m_wantRelative = false;
            apply();
            return {};
        }
        if (!ensureCore())
            return fail(ErrorCode::Unavailable, "no Wayland connection");
        if (!m_core->hasPointerConstraints())
            return fail(ErrorCode::Unsupported, "the compositor does not advertise zwp_pointer_constraints_v1");
        if (relative && !m_core->hasRelativePointer())
            return fail(ErrorCode::Unsupported, "the compositor does not advertise zwp_relative_pointer_manager_v1");
        wl_surface* surface = currentSurface();
        wl_pointer* pointer = waylandApp() ? waylandApp()->pointer() : nullptr;
        if (!surface)
            return fail(ErrorCode::Unavailable, "the window has no Wayland surface yet");
        if (!pointer)
            return fail(ErrorCode::Unavailable, "the Wayland seat has no pointer");
        if (auto st = m_core->lockPointer(surface, pointer, relative); !st)
            return st;
        m_wantLock = true;
        m_wantRelative = relative;
        m_surface = surface;
        sync();
        return {};
    }

    NativeCaptureState state() const override {
        NativeCaptureState s;
        if (!m_core) {
            s.shortcutsInhibitReason = s.pointerLockReason = s.relativePointerReason = "no Wayland connection";
            return s;
        }
        s.shortcutsInhibitAvailable = m_core->hasShortcutsInhibit();
        s.pointerLockAvailable = m_core->hasPointerConstraints();
        s.relativePointerAvailable = m_core->hasRelativePointer();
        if (!s.shortcutsInhibitAvailable)
            s.shortcutsInhibitReason = "the compositor does not advertise zwp_keyboard_shortcuts_inhibit_manager_v1";
        if (!s.pointerLockAvailable)
            s.pointerLockReason = "the compositor does not advertise zwp_pointer_constraints_v1";
        if (!s.relativePointerAvailable)
            s.relativePointerReason = "the compositor does not advertise zwp_relative_pointer_manager_v1";
        // Wanted but not in effect (window not focused, or the compositor has not confirmed): Requested.
        if (m_wantInhibit)
            s.shortcutsInhibit = m_core->shortcutsPhase() == WaylandCapture::Phase::Active ? CapturePhase::Active
                                                                                           : CapturePhase::Requested;
        s.pointerLock = toPhase(m_core->lockPhase());
        s.relativeMotion = m_core->relativeMotion();
        return s;
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched != m_window)
            return false;
        switch (event->type()) {
            case QEvent::PlatformSurface:
                if (static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType() ==
                    QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
                    dropSurface();
                break;
            case QEvent::Hide:  // Qt's Wayland plugin destroys the wl_surface of a hidden window
                dropSurface();
                break;
            case QEvent::Expose:
            case QEvent::Show:
                QMetaObject::invokeMethod(this, [this] { apply(); }, Qt::QueuedConnection);
                break;
            default:
                break;
        }
        return false;
    }

private:
    static QNativeInterface::QWaylandApplication* waylandApp() {
        return qGuiApp ? qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>() : nullptr;
    }
    bool sameDisplay() const { return waylandApp() && m_core && waylandApp()->display() == m_core->display(); }

    // (Re)creates the core for the application's current wl_display. Qt replaces the connection when it
    // reconnects to a restarted compositor; everything bound to the old one is void then.
    bool ensureCore() {
        auto* app = waylandApp();
        if (!app || !app->display()) {
            return false;
        }
        if (m_core && m_core->display() == app->display())
            return true;
        if (m_core) {
            m_core->onStateChanged = nullptr;
            m_core->onLockRevoked = nullptr;
            m_core->onRelativeMotion = nullptr;
            (void)m_core.release();  // proxies of a dead connection cannot be destroyed
            m_surface = nullptr;
            m_wantLock = m_wantRelative = false;
        }
        m_core = std::make_unique<WaylandCapture>(app->display());
        m_core->onStateChanged = [this] { sync(); };
        m_core->onLockRevoked = [this] {
            m_wantLock = m_wantRelative = false;
            sync();
            if (onPointerLockRevoked)
                onPointerLockRevoked();
        };
        m_core->onRelativeMotion = [this](double dx, double dy, double dxRaw, double dyRaw, std::uint64_t) {
            if (!onRelativeMotion)
                return;
            // Raw device motion when the compositor provides it: the remote applies its own acceleration.
            const bool raw = dxRaw != 0.0 || dyRaw != 0.0;
            onRelativeMotion(raw ? dxRaw : dx, raw ? dyRaw : dy);
        };
        return true;
    }

    wl_surface* currentSurface() const {
        if (!m_window || !m_window->handle() || !m_window->isVisible())
            return nullptr;
        auto* native = QGuiApplication::platformNativeInterface();
        return native
                   ? static_cast<wl_surface*>(native->nativeResourceForWindow(QByteArrayLiteral("surface"), m_window))
                   : nullptr;
    }

    void dropSurface() {
        if (!m_core || !m_surface)
            return;
        wl_surface* gone = m_surface;
        m_surface = nullptr;
        const bool hadLock = m_core->lockedSurface() == gone;
        m_core->surfaceGone(gone);
        if (hadLock) {  // a capture cannot outlive its surface
            m_wantLock = m_wantRelative = false;
            sync();
            if (onPointerLockRevoked)
                onPointerLockRevoked();
        }
    }

    // Brings the inhibitor in line with what is wanted. Shortcuts are only inhibited for the focused window:
    // losing focus withdraws the request, regaining it asks again.
    void apply() {
        if (!ensureCore())
            return;
        wl_surface* surface = currentSurface();
        if (m_surface && surface != m_surface)
            dropSurface();  // Qt recreated the surface
        const bool focused = m_window && QGuiApplication::focusWindow() == m_window;
        auto* app = waylandApp();
        wl_seat* seat = app ? (app->lastInputSeat() ? app->lastInputSeat() : app->seat()) : nullptr;
        if (m_wantInhibit && surface && seat && focused && m_core->hasShortcutsInhibit()) {
            if (auto st = m_core->inhibitShortcuts(surface, seat); !st)
                m_inhibitError = st.error().message;
            else
                m_surface = surface;
        } else {
            m_core->releaseShortcuts();
        }
        if (!m_wantLock)
            m_core->unlockPointer();
        sync();
    }

    void showCursor() {
        if (m_cursorHidden) {
            QGuiApplication::restoreOverrideCursor();
            m_cursorHidden = false;
        }
    }

    void sync() {
        // A locked pointer does not move; the client is expected to hide its cursor.
        const bool hide = m_core && m_core->lockPhase() == WaylandCapture::Phase::Active && m_core->relativeMotion();
        if (hide && !m_cursorHidden) {
            QGuiApplication::setOverrideCursor(Qt::BlankCursor);
            m_cursorHidden = true;
        } else if (!hide) {
            showCursor();
        }
        const NativeCaptureState now = state();
        if (now == m_reported)
            return;
        m_reported = now;
        if (onStateChanged)
            onStateChanged();
    }

    std::unique_ptr<WaylandCapture> m_core;
    QPointer<QWindow> m_window;
    wl_surface* m_surface = nullptr;  // surface our protocol objects are attached to
    bool m_wantInhibit = false, m_wantLock = false, m_wantRelative = false, m_cursorHidden = false;
    std::string m_inhibitError;
    NativeCaptureState m_reported;
};

}  // namespace

bool waylandCaptureCompiledIn() noexcept {
    return true;
}

std::unique_ptr<NativeCaptureBackend> createWaylandCaptureBackend() {
    if (!qGuiApp || !QGuiApplication::platformName().startsWith(QLatin1String("wayland")))
        return nullptr;
    if (!qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>())
        return nullptr;
    return std::make_unique<WaylandCaptureBackend>();
}

}  // namespace remotewm::shell::platform
