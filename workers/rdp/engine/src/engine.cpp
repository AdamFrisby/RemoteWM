// FreeRDP 3 compatibility module (design §25.1): the ONLY translation unit that touches
// FreeRDP/WinPR objects. Pinned/tested against FreeRDP 3.33.1.
#include "rws/rdp/engine.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include <freerdp/channels/channels.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/disp.h>
#include <freerdp/codec/color.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/error.h>
#include <freerdp/event.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/input.h>
#include <freerdp/settings.h>
#include <freerdp/version.h>
#include <winpr/synch.h>
#include <winpr/user.h>
#include <winpr/wlog.h>

#include "rws/base/log.h"
#include "rws/rdp/logic.h"

namespace rws::rdp {

namespace {
constexpr const char* kLog = "rdp.engine";

struct RwsContext {
    rdpClientContext common;  // must be first
    RdpEngine::Impl* impl;
};
struct RwsPointer {
    rdpPointer base;  // must be first
    BYTE* bgra;
};

std::string cstr(const char* s) { return s ? std::string(s) : std::string(); }
std::string takeStr(char* s) {
    std::string r = cstr(s);
    free(s);
    return r;
}
}  // namespace

struct RdpEngine::Impl {
    IFrameSink& sink;
    RdpCallbacks cb;
    RdpConnectParams params;
    SettingsPlan plan;

    std::thread thread;
    std::atomic<bool> started{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<ConnectionState> state{ConnectionState::Idle};
    HANDLE wake = nullptr;

    mutable std::mutex mu;  // guards queue, caps, metrics, lastError, keys, clipboard
    std::deque<std::function<void()>> queue;
    RdpCapabilities caps;
    RdpMetrics metrics;
    std::optional<RdpError> lastError;
    PressedKeyTracker keys;
    std::vector<std::uint8_t> localClipUtf16;  // CF_UNICODETEXT payload we offer
    bool localClipSet = false;

    // engine-thread state
    rdpContext* ctx = nullptr;
    freerdp* instance = nullptr;
    std::optional<RdpError> overrideError;  // set by callbacks; wins over freerdp_get_last_error
    FrameBuffer dst{};
    bool gdiReady = false;
    std::uint64_t frameSeq = 0;
    std::chrono::steady_clock::time_point lastStats{};
    DispClientContext* disp = nullptr;
    CliprdrClientContext* clip = nullptr;
    bool clipReady = false;
    ResizeDebouncer debouncer;
    std::mutex abortMu;
    rdpContext* abortCtx = nullptr;  // guarded by abortMu
    // Recursive: gdi_resize() re-enters EndPaint from inside DesktopResize (deadlocked with a plain mutex
    // whenever the server-dictated size differed from the requested one).
    std::recursive_mutex paintMu;

    Impl(IFrameSink& s, RdpCallbacks c) : sink(s), cb(std::move(c)) {}

    static Impl* of(rdpContext* c) { return c ? reinterpret_cast<RwsContext*>(c)->impl : nullptr; }
    static Impl* of(freerdp* i) { return i ? of(i->context) : nullptr; }

    // ---------- helpers ----------
    void setState(ConnectionState s, const std::optional<RdpError>& err = std::nullopt) {
        state.store(s);
        log::info(kLog, "rdp.state", {{"state", toString(s)},
                                      {"error", err ? rws::toString(err->error.code) : "none"},
                                      {"kind", err ? toString(err->kind) : "none"}});
        if (cb.onState) cb.onState(s, err);
    }
    void post(std::function<void()> fn) {
        {
            std::lock_guard lk(mu);
            queue.push_back(std::move(fn));
        }
        if (wake) SetEvent(wake);
    }
    Status postIfConnected(std::function<void()> fn) {
        if (state.load() != ConnectionState::Connected) return fail(ErrorCode::Unavailable, "not connected");
        post(std::move(fn));
        return {};
    }
    void drain() {
        for (;;) {
            std::function<void()> fn;
            {
                std::lock_guard lk(mu);
                if (queue.empty()) break;
                fn = std::move(queue.front());
                queue.pop_front();
            }
            fn();
        }
    }
    void publishCaps() {
        RdpCapabilities c;
        {
            std::lock_guard lk(mu);
            c = caps;
        }
        if (cb.onCapabilities) cb.onCapabilities(c);
    }
    rdpSettings* settings() const { return ctx->settings; }

    // ---------- settings ----------
    bool applyPlan() {
        rdpSettings* s = settings();
        bool ok = true;
        auto B = [&](FreeRDP_Settings_Keys_Bool k, bool v) { ok = freerdp_settings_set_bool(s, k, v ? TRUE : FALSE) && ok; };
        auto U = [&](FreeRDP_Settings_Keys_UInt32 k, std::uint32_t v) { ok = freerdp_settings_set_uint32(s, k, v) && ok; };
        auto S = [&](FreeRDP_Settings_Keys_String k, const std::string& v) {
            ok = freerdp_settings_set_string(s, k, v.empty() ? nullptr : v.c_str()) && ok;
        };
        S(FreeRDP_ServerHostname, plan.host);
        U(FreeRDP_ServerPort, plan.port);
        S(FreeRDP_Username, plan.username);
        S(FreeRDP_Domain, plan.domain);
        S(FreeRDP_Password, {});  // never preloaded: delivered through AuthenticateEx only
        U(FreeRDP_DesktopWidth, plan.width);
        U(FreeRDP_DesktopHeight, plan.height);
        U(FreeRDP_DesktopScaleFactor, plan.desktopScaleFactor);
        U(FreeRDP_DeviceScaleFactor, plan.deviceScaleFactor);
        U(FreeRDP_ColorDepth, plan.colorDepth);
        B(FreeRDP_NlaSecurity, plan.nla);
        B(FreeRDP_TlsSecurity, plan.tls);
        B(FreeRDP_RdpSecurity, plan.rdpSecurity);
        B(FreeRDP_ExtSecurity, false);
        B(FreeRDP_NegotiateSecurityLayer, plan.negotiate);
        B(FreeRDP_SoftwareGdi, true);
        B(FreeRDP_SupportGraphicsPipeline, plan.gfx);
        B(FreeRDP_GfxH264, plan.gfxH264);
        B(FreeRDP_GfxAVC444, plan.gfxH264);
        B(FreeRDP_GfxAVC444v2, plan.gfxH264);
        B(FreeRDP_RemoteFxCodec, plan.remoteFx);
        B(FreeRDP_NSCodec, plan.nsCodec);
        B(FreeRDP_SupportDisplayControl, plan.displayControl);
        B(FreeRDP_DynamicResolutionUpdate, plan.displayControl);
        B(FreeRDP_RedirectClipboard, plan.clipboard);
        B(FreeRDP_AudioPlayback, plan.audioPlayback);
        B(FreeRDP_AudioCapture, false);
        B(FreeRDP_DeviceRedirection, false);
        B(FreeRDP_UseMultimon, false);
        B(FreeRDP_AutoReconnectionEnabled, plan.autoReconnect);
        B(FreeRDP_ExternalCertificateManagement, plan.externalCertificateManagement);
        B(FreeRDP_IgnoreCertificate, plan.ignoreCertificate);
        B(FreeRDP_AutoAcceptCertificate, false);
        B(FreeRDP_CredentialsFromStdin, false);
        B(FreeRDP_GatewayEnabled, false);
        B(FreeRDP_SuppressOutput, true);
        B(FreeRDP_UnicodeInput, true);
        B(FreeRDP_HasHorizontalWheel, true);
        B(FreeRDP_HasExtendedMouseEvent, true);
        B(FreeRDP_HasRelativeMouseEvent, true);
        B(FreeRDP_SupportHeartbeatPdu, true);
        B(FreeRDP_NetworkAutoDetect, true);
        U(FreeRDP_ConnectionType, CONNECTION_TYPE_LAN);
        U(FreeRDP_TcpConnectTimeout, plan.connectTimeoutMs);
        if (plan.keyboardLayout) U(FreeRDP_KeyboardLayout, plan.keyboardLayout);
        // Keep channel callbacks on the engine thread (one-thread ownership of all engine state).
        B(FreeRDP_SynchronousStaticChannels, true);
        B(FreeRDP_SynchronousDynamicChannels, true);
        return ok;
    }

    void wipePassword() {
        if (!ctx) return;
        rdpSettings* s = settings();
        for (FreeRDP_Settings_Keys_String key : {FreeRDP_Password, FreeRDP_GatewayPassword}) {
            if (char* p = freerdp_settings_get_string_writable(s, key)) {
                volatile char* v = p;
                for (std::size_t i = 0, n = std::strlen(p); i < n; ++i) v[i] = 0;
            }
            (void)freerdp_settings_set_string(s, key, nullptr);
        }
    }

    // ---------- FreeRDP callbacks (static trampolines; no exceptions escape) ----------
    static BOOL cbGlobalInit() { return TRUE; }
    static void cbGlobalUninit() {}
    static BOOL cbClientNew(freerdp*, rdpContext*) { return TRUE; }
    static void cbClientFree(freerdp*, rdpContext*) {}
    static int cbClientStart(rdpContext*) { return 0; }
    static int cbClientStop(rdpContext*) { return 0; }

    static BOOL cbPreConnect(freerdp* instance) {
        Impl* self = of(instance);
        if (!self) return FALSE;
        rdpContext* c = instance->context;
        if (!freerdp_settings_set_uint32(c->settings, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX)) return FALSE;
        if (!freerdp_settings_set_uint32(c->settings, FreeRDP_OsMinorType, OSMINORTYPE_NATIVE_XSERVER)) return FALSE;
        if (PubSub_SubscribeChannelConnected(c->pubSub, cbChannelConnected) < 0) return FALSE;
        if (PubSub_SubscribeChannelDisconnected(c->pubSub, cbChannelDisconnected) < 0) return FALSE;
        return TRUE;
    }

    static BOOL cbPostConnect(freerdp* instance) {
        Impl* self = of(instance);
        if (!self) return FALSE;
        try {
            return self->postConnect() ? TRUE : FALSE;
        } catch (...) {
            return FALSE;
        }
    }

    bool acquireDst(std::uint32_t w, std::uint32_t h) {
        if (!validDesktopSize(w, h)) {
            overrideError = RdpError{{ErrorCode::ResourceExhausted, "server desktop size out of range"},
                                     RdpErrorKind::Other, 0};
            return false;
        }
        auto r = sink.resize(w, h, PixelFormat::Bgrx32);
        if (!r || !r->data || r->width != w || r->height != h || r->stride < static_cast<std::uint64_t>(w) * 4) {
            overrideError = RdpError{{ErrorCode::ResourceExhausted, "frame sink rejected desktop size"},
                                     RdpErrorKind::Other, 0};
            dst = {};
            return false;
        }
        dst = *r;
        return true;
    }

    bool postConnect() {
        if (!gdi_init(instance, PIXEL_FORMAT_BGRX32)) return false;
        gdiReady = true;
        rdpGdi* gdi = ctx->gdi;
        if (!gdi || !gdi->primary_buffer || gdi->width <= 0 || gdi->height <= 0) return false;
        {
            std::lock_guard pl(paintMu);
            if (!acquireDst(static_cast<std::uint32_t>(gdi->width), static_cast<std::uint32_t>(gdi->height)))
                return false;
        }
        rdpPointer proto{};
        proto.size = sizeof(RwsPointer);
        proto.New = cbPointerNew;
        proto.Free = cbPointerFree;
        proto.Set = cbPointerSet;
        proto.SetNull = cbPointerSetNull;
        proto.SetDefault = cbPointerSetDefault;
        proto.SetPosition = cbPointerSetPosition;
        graphics_register_pointer(ctx->graphics, &proto);

        ctx->update->BeginPaint = cbBeginPaint;
        ctx->update->EndPaint = cbEndPaint;
        ctx->update->DesktopResize = cbDesktopResize;

        wipePassword();
        refreshCaps();
        return true;
    }

    void refreshCaps() {
        rdpSettings* s = settings();
        std::lock_guard lk(mu);
        caps.freerdpVersion = cstr(freerdp_get_version_string());
        caps.securityProtocol = securityProtocolName(freerdp_settings_get_uint32(s, FreeRDP_SelectedProtocol));
        caps.desktopWidth = freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth);
        caps.desktopHeight = freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight);
        caps.colorDepth = freerdp_settings_get_uint32(s, FreeRDP_ColorDepth);
        caps.suppressOutput = freerdp_settings_get_bool(s, FreeRDP_SuppressOutput);
        caps.unicodeInput = freerdp_settings_get_bool(s, FreeRDP_UnicodeInput);
        caps.relativeMouse = freerdp_settings_get_bool(s, FreeRDP_HasRelativeMouseEvent);
        caps.horizontalWheel = freerdp_settings_get_bool(s, FreeRDP_HasHorizontalWheel);
        caps.extendedMouseButtons = freerdp_settings_get_bool(s, FreeRDP_HasExtendedMouseEvent);
        caps.multiMonitor = false;
        caps.audioPlayback = false;
    }

    static void cbPostDisconnect(freerdp* instance) {
        Impl* self = of(instance);
        if (!self) return;
        rdpContext* c = instance->context;
        PubSub_UnsubscribeChannelConnected(c->pubSub, cbChannelConnected);
        PubSub_UnsubscribeChannelDisconnected(c->pubSub, cbChannelDisconnected);
        if (self->gdiReady) {
            gdi_free(instance);
            self->gdiReady = false;
        }
    }

    // ---- authentication: credentials only ever enter here ----
    static BOOL cbAuthenticate(freerdp* instance, char** username, char** password, char** domain,
                               rdp_auth_reason reason) {
        Impl* self = of(instance);
        if (!self || !username || !password || !domain) return FALSE;
        try {
            CredentialRequest req;
            switch (reason) {
                case AUTH_NLA: req.reason = AuthReason::Nla; break;
                case AUTH_TLS: req.reason = AuthReason::Tls; break;
                case AUTH_RDP: req.reason = AuthReason::Rdp; break;
                default:
                    // gateway / smartcard / FIDO prompts: not supported, fail honestly
                    self->overrideError = RdpError{{ErrorCode::Unsupported, "unsupported authentication method requested"},
                                                   RdpErrorKind::Authentication, 0};
                    return FALSE;
            }
            req.usernameHint = cstr(*username);
            req.domainHint = cstr(*domain);
            log::info(kLog, "rdp.credentials_requested", {{"reason", static_cast<int>(reason)}});
            std::optional<Credentials> c;
            if (self->cb.onCredentials) c = self->cb.onCredentials(req);
            if (!c) {
                self->overrideError = RdpError{{ErrorCode::Cancelled, "credentials not provided"},
                                               RdpErrorKind::Cancelled, 0};
                return FALSE;
            }
            char* u = strdup(c->username.c_str());
            char* d = strdup(c->domain.c_str());
            char* p = static_cast<char*>(calloc(c->password.size() + 1, 1));
            if (p && c->password.size()) std::memcpy(p, c->password.data(), c->password.size());
            c->password.wipe();
            if (!u || !d || !p) {
                free(u);
                free(d);
                if (p) {
                    volatile char* v = p;
                    for (std::size_t i = 0, n = std::strlen(p); i < n; ++i) v[i] = 0;
                }
                free(p);
                return FALSE;
            }
            free(*username);
            free(*domain);
            if (*password) {
                volatile char* v = *password;
                for (std::size_t i = 0, n = std::strlen(*password); i < n; ++i) v[i] = 0;
                free(*password);
            }
            *username = u;
            *domain = d;
            *password = p;  // FreeRDP takes ownership; wiped from settings in postConnect/teardown
            return TRUE;
        } catch (...) {
            return FALSE;
        }
    }

    // ---- certificates ----
    // Returns true to accept. Never persists anything: pin storage is the host's job.
    bool decideCertificate(CertificateInfo info) {
        info.fingerprintSha256 = normalizeFingerprint(info.fingerprintSha256);
        if (info.fingerprintSha256.size() != 64) {
            overrideError = RdpError{{ErrorCode::IdentityMismatch, "server certificate fingerprint unavailable"},
                                     RdpErrorKind::Identity, 0};
            return false;
        }
        info.pin = checkPin(params.pinnedCertSha256, info.fingerprintSha256);
        log::info(kLog, "rdp.certificate", {{"fingerprint", info.fingerprintSha256},
                                            {"pin", info.pin == PinStatus::Match ? "match"
                                                    : info.pin == PinStatus::Mismatch ? "mismatch" : "none"}});
        CertDecision d = CertDecision::Reject;
        if (cb.onCertificate) d = cb.onCertificate(info);
        switch (info.pin) {
            case PinStatus::Match: return true;
            case PinStatus::Mismatch:
                overrideError = RdpError{{ErrorCode::IdentityMismatch,
                                          "server certificate does not match the pinned fingerprint"},
                                         RdpErrorKind::Identity, 0};
                return false;
            case PinStatus::NoPin:
                if (d == CertDecision::AcceptOnce) return true;
                // First-use identity that nobody vouched for: NOT a mismatch (nothing was pinned).
                overrideError = RdpError{{ErrorCode::PermissionDenied, "server identity unverified: not trusted"},
                                         RdpErrorKind::Identity, 0};
                return false;
        }
        return false;
    }

    // Primary path (FreeRDP_ExternalCertificateManagement): called for every TLS handshake with
    // the PEM chain, bypassing FreeRDP's known_hosts store and system-CA shortcut.
    static int cbVerifyX509(freerdp* instance, const BYTE* data, size_t length, const char* hostname,
                            UINT16 port, DWORD flags) {
        Impl* self = of(instance);
        if (!self || !data || length == 0 || length > (1u << 20)) return 0;
        try {
            if (flags & (VERIFY_CERT_FLAG_GATEWAY | VERIFY_CERT_FLAG_REDIRECT)) {
                self->overrideError = RdpError{{ErrorCode::Unsupported, "gateway/redirect certificates are not supported"},
                                               RdpErrorKind::Identity, 0};
                return 0;
            }
            std::string pem(reinterpret_cast<const char*>(data), length);  // ensure NUL termination
            rdpCertificate* cert = freerdp_certificate_new_from_pem(pem.c_str());
            if (!cert) return 0;
            CertificateInfo info;
            info.host = cstr(hostname);
            info.port = port;
            info.fingerprintSha256 = takeStr(freerdp_certificate_get_fingerprint_by_hash(cert, "sha256"));
            info.subject = takeStr(freerdp_certificate_get_subject(cert));
            info.issuer = takeStr(freerdp_certificate_get_issuer(cert));
            size_t cnLen = 0;
            info.commonName = takeStr(freerdp_certificate_get_common_name(cert, &cnLen));
            freerdp_certificate_free(cert);
            return self->decideCertificate(std::move(info)) ? 1 : 0;
        } catch (...) {
            return 0;
        }
    }

    // Secondary path (only reachable if external certificate management were disabled).
    // Return 2 == accept for this session only; 0 == reject.
    static DWORD cbVerifyCertEx(freerdp* instance, const char* host, UINT16 port, const char* commonName,
                                const char* subject, const char* issuer, const char* fingerprint, DWORD flags) {
        Impl* self = of(instance);
        if (!self) return 0;
        try {
            if (flags & (VERIFY_CERT_FLAG_FP_IS_PEM | VERIFY_CERT_FLAG_GATEWAY | VERIFY_CERT_FLAG_REDIRECT)) return 0;
            CertificateInfo info;
            info.host = cstr(host);
            info.port = port;
            info.commonName = cstr(commonName);
            info.subject = cstr(subject);
            info.issuer = cstr(issuer);
            info.fingerprintSha256 = cstr(fingerprint);
            return self->decideCertificate(std::move(info)) ? 2 : 0;
        } catch (...) {
            return 0;
        }
    }

    // A certificate that differs from FreeRDP's own store: fail closed unless it equals OUR pin.
    static DWORD cbVerifyChangedCertEx(freerdp* instance, const char* host, UINT16 port, const char* commonName,
                                       const char* subject, const char* issuer, const char* newFingerprint,
                                       const char*, const char*, const char*, DWORD flags) {
        Impl* self = of(instance);
        if (!self) return 0;
        try {
            if (flags & (VERIFY_CERT_FLAG_FP_IS_PEM | VERIFY_CERT_FLAG_GATEWAY | VERIFY_CERT_FLAG_REDIRECT)) return 0;
            CertificateInfo info;
            info.host = cstr(host);
            info.port = port;
            info.commonName = cstr(commonName);
            info.subject = cstr(subject);
            info.issuer = cstr(issuer);
            info.fingerprintSha256 = normalizeFingerprint(cstr(newFingerprint));
            info.pin = checkPin(self->params.pinnedCertSha256, info.fingerprintSha256);
            if (info.pin == PinStatus::Match && info.fingerprintSha256.size() == 64) {
                if (self->cb.onCertificate) (void)self->cb.onCertificate(info);
                return 2;
            }
            info.pin = PinStatus::Mismatch;
            if (self->cb.onCertificate) (void)self->cb.onCertificate(info);
            self->overrideError = RdpError{{ErrorCode::IdentityMismatch, "server certificate changed"},
                                           RdpErrorKind::Identity, 0};
            return 0;
        } catch (...) {
            return 0;
        }
    }

    static int cbLogonErrorInfo(freerdp* instance, UINT32 data, UINT32 type) {
        (void)instance;
        log::info(kLog, "rdp.logon_error_info", {{"data", data}, {"type", type}});
        return 1;
    }

    // ---- paint ----
    static BOOL cbBeginPaint(rdpContext* c) {
        rdpGdi* gdi = c ? c->gdi : nullptr;
        if (!gdi || !gdi->primary || !gdi->primary->hdc || !gdi->primary->hdc->hwnd) return FALSE;
        HGDI_WND hwnd = gdi->primary->hdc->hwnd;
        if (!hwnd->invalid) return FALSE;
        hwnd->invalid->null = TRUE;
        hwnd->ninvalid = 0;
        return TRUE;
    }

    static BOOL cbEndPaint(rdpContext* c) {
        Impl* self = of(c);
        if (!self) return FALSE;
        try {
            self->endPaint();
        } catch (...) {
        }
        return TRUE;
    }

    void endPaint() {
        std::lock_guard pl(paintMu);
        rdpGdi* gdi = ctx->gdi;
        if (!gdi || !gdi->primary || !gdi->primary->hdc || !gdi->primary->hdc->hwnd || !gdi->primary_buffer) return;
        HGDI_WND hwnd = gdi->primary->hdc->hwnd;
        if (!hwnd->invalid || hwnd->invalid->null || hwnd->ninvalid <= 0 || !hwnd->cinvalid) return;
        if (gdi->width <= 0 || gdi->height <= 0 || !dst.data) return;
        const auto w = static_cast<std::uint32_t>(gdi->width), h = static_cast<std::uint32_t>(gdi->height);
        std::uint32_t rects = 0, dropped = 0;
        std::uint64_t pixels = 0;
        if (w == dst.width && h == dst.height) {
            FrameBuffer target = dst;
            if (FrameBuffer fb = sink.beginFrame(); fb.data) target = fb;
            const INT32 n = hwnd->ninvalid;
            for (INT32 i = 0; i < n; ++i) {
                const GDI_RGN& rg = hwnd->cinvalid[i];
                const auto clamped = clampRect(Rect{rg.x, rg.y, rg.w, rg.h}, w, h);
                if (!clamped || !copyRect32(gdi->primary_buffer, w, h, gdi->stride, target, *clamped)) {
                    ++dropped;
                    continue;
                }
                sink.damage(*clamped);
                ++rects;
                pixels += static_cast<std::uint64_t>(clamped->w) * static_cast<std::uint64_t>(clamped->h);
            }
        } else {
            dropped = static_cast<std::uint32_t>(hwnd->ninvalid);  // size mismatch: resize pending
        }
        hwnd->invalid->null = TRUE;
        hwnd->ninvalid = 0;
        {
            std::lock_guard lk(mu);
            metrics.droppedRects += dropped;
            if (rects) {
                ++metrics.frames;
                metrics.damageRects += rects;
                metrics.damagePixels += pixels;
            }
        }
        if (rects) sink.frameComplete(FrameInfo{++frameSeq, w, h, rects});
    }

    static BOOL cbDesktopResize(rdpContext* c) {
        Impl* self = of(c);
        if (!self) return FALSE;
        try {
            return self->desktopResize() ? TRUE : FALSE;
        } catch (...) {
            return FALSE;
        }
    }

    bool desktopResize() {
        rdpSettings* s = settings();
        const std::uint32_t w = freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth);
        const std::uint32_t h = freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight);
        {
            std::lock_guard pl(paintMu);
            if (!validDesktopSize(w, h)) {
                overrideError = RdpError{{ErrorCode::ResourceExhausted, "server desktop size out of range"},
                                         RdpErrorKind::Other, 0};
                return false;
            }
            if (!gdi_resize(ctx->gdi, w, h)) return false;
            if (!acquireDst(w, h)) return false;
        }
        debouncer.applied();
        sink.desktopResized(w, h);
        refreshCaps();
        publishCaps();
        return true;
    }

    // ---- pointer ----
    static BOOL cbPointerNew(rdpContext* c, rdpPointer* p) {
        auto* rp = reinterpret_cast<RwsPointer*>(p);
        rp->bgra = nullptr;
        if (!c || !c->gdi) return FALSE;
        if (p->width == 0 || p->height == 0 || p->width > kMaxPointerDim || p->height > kMaxPointerDim) return TRUE;
        const std::size_t size = static_cast<std::size_t>(p->width) * p->height * 4;
        BYTE* buf = static_cast<BYTE*>(calloc(1, size));
        if (!buf) return FALSE;
        if (!freerdp_image_copy_from_pointer_data(buf, PIXEL_FORMAT_BGRA32, p->width * 4, 0, 0, p->width, p->height,
                                                  p->xorMaskData, p->lengthXorMask, p->andMaskData,
                                                  p->lengthAndMask, p->xorBpp, &c->gdi->palette)) {
            free(buf);
            return TRUE;  // undecodable shape: keep the session, Set() will report nothing
        }
        rp->bgra = buf;
        return TRUE;
    }
    static void cbPointerFree(rdpContext*, rdpPointer* p) {
        auto* rp = reinterpret_cast<RwsPointer*>(p);
        free(rp->bgra);
        rp->bgra = nullptr;
    }
    static BOOL cbPointerSet(rdpContext* c, rdpPointer* p) {
        Impl* self = of(c);
        auto* rp = reinterpret_cast<RwsPointer*>(p);
        if (!self || !rp->bgra || !self->cb.onPointerShape) return TRUE;
        try {
            PointerShape s;
            s.width = p->width;
            s.height = p->height;
            s.hotX = std::min(p->xPos, p->width - 1);
            s.hotY = std::min(p->yPos, p->height - 1);
            s.bgra.assign(rp->bgra, rp->bgra + static_cast<std::size_t>(p->width) * p->height * 4);
            self->cb.onPointerShape(s);
        } catch (...) {
        }
        return TRUE;
    }
    static BOOL cbPointerSetNull(rdpContext* c) {
        Impl* self = of(c);
        if (self && self->cb.onPointerMode) self->cb.onPointerMode(PointerMode::Hidden);
        return TRUE;
    }
    static BOOL cbPointerSetDefault(rdpContext* c) {
        Impl* self = of(c);
        if (self && self->cb.onPointerMode) self->cb.onPointerMode(PointerMode::SystemDefault);
        return TRUE;
    }
    static BOOL cbPointerSetPosition(rdpContext* c, UINT32 x, UINT32 y) {
        Impl* self = of(c);
        if (self && self->cb.onPointerPosition) self->cb.onPointerPosition(x, y);
        return TRUE;
    }

    // ---- channels ----
    static void cbChannelConnected(void* context, const ChannelConnectedEventArgs* e) {
        Impl* self = of(static_cast<rdpContext*>(context));
        if (!self || !e || !e->name) return;
        try {
            if (std::strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) {
                auto* disp = static_cast<DispClientContext*>(e->pInterface);
                disp->custom = self;
                disp->DisplayControlCaps = cbDispCaps;
                self->disp = disp;
            } else if (std::strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
                auto* clip = static_cast<CliprdrClientContext*>(e->pInterface);
                clip->custom = self;
                clip->MonitorReady = cbClipMonitorReady;
                clip->ServerCapabilities = cbClipServerCaps;
                clip->ServerFormatList = cbClipServerFormatList;
                clip->ServerFormatListResponse = cbClipServerFormatListResponse;
                clip->ServerFormatDataRequest = cbClipServerFormatDataRequest;
                clip->ServerFormatDataResponse = cbClipServerFormatDataResponse;
                self->clip = clip;
            } else {
                // rdpgfx (software GDI pipeline) and friends are handled by the common handler
                freerdp_client_OnChannelConnectedEventHandler(context, e);
                if (std::strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0) {
                    {
                        std::lock_guard lk(self->mu);
                        self->caps.gfxPipeline = true;
                    }
                    self->post([self] { self->publishCaps(); });
                }
            }
            log::debug(kLog, "rdp.channel_connected", {{"name", e->name}});
        } catch (...) {
        }
    }

    static void cbChannelDisconnected(void* context, const ChannelDisconnectedEventArgs* e) {
        Impl* self = of(static_cast<rdpContext*>(context));
        if (!self || !e || !e->name) return;
        try {
            if (std::strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) {
                self->disp = nullptr;
                std::lock_guard lk(self->mu);
                self->caps.dynamicResolution = false;
            } else if (std::strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
                self->clip = nullptr;
                self->clipReady = false;
                std::lock_guard lk(self->mu);
                self->caps.clipboardText = false;
            } else {
                if (std::strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0) {
                    std::lock_guard lk(self->mu);
                    self->caps.gfxPipeline = false;
                }
                freerdp_client_OnChannelDisconnectedEventHandler(context, e);
            }
        } catch (...) {
        }
    }

    static UINT cbDispCaps(DispClientContext* disp, UINT32 maxMonitors, UINT32 factorA, UINT32 factorB) {
        Impl* self = disp ? static_cast<Impl*>(disp->custom) : nullptr;
        if (!self) return CHANNEL_RC_OK;
        {
            std::lock_guard lk(self->mu);
            self->caps.dynamicResolution = true;
            self->caps.dispMaxMonitors = maxMonitors;
            self->caps.dispMaxMonitorArea = static_cast<std::uint64_t>(factorA) * factorB;
        }
        self->post([self] { self->publishCaps(); });
        return CHANNEL_RC_OK;
    }

    // ---- clipboard (text only, §25.7) ----
    UINT clipSendFormatList() {
        if (!clip) return CHANNEL_RC_OK;
        bool have;
        {
            std::lock_guard lk(mu);
            have = localClipSet;
        }
        CLIPRDR_FORMAT fmt{};
        fmt.formatId = CF_UNICODETEXT;
        CLIPRDR_FORMAT_LIST list{};
        list.common.msgType = CB_FORMAT_LIST;
        list.numFormats = have ? 1u : 0u;
        list.formats = have ? &fmt : nullptr;
        return clip->ClientFormatList(clip, &list);
    }

    static UINT cbClipMonitorReady(CliprdrClientContext* clip, const CLIPRDR_MONITOR_READY*) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self) return CHANNEL_RC_OK;
        CLIPRDR_GENERAL_CAPABILITY_SET general{};
        general.capabilitySetType = CB_CAPSTYPE_GENERAL;
        general.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
        general.version = CB_CAPS_VERSION_2;
        general.generalFlags = CB_USE_LONG_FORMAT_NAMES;
        CLIPRDR_CAPABILITIES capsPdu{};
        capsPdu.cCapabilitiesSets = 1;
        capsPdu.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&general);
        UINT rc = clip->ClientCapabilities(clip, &capsPdu);
        if (rc != CHANNEL_RC_OK) return rc;
        self->clipReady = true;
        {
            std::lock_guard lk(self->mu);
            self->caps.clipboardText = true;
        }
        self->post([self] { self->publishCaps(); });
        return self->clipSendFormatList();
    }
    static UINT cbClipServerCaps(CliprdrClientContext*, const CLIPRDR_CAPABILITIES*) { return CHANNEL_RC_OK; }

    static UINT cbClipServerFormatList(CliprdrClientContext* clip, const CLIPRDR_FORMAT_LIST* list) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !list) return CHANNEL_RC_OK;
        bool hasText = false;
        const UINT32 n = list->formats ? std::min<UINT32>(list->numFormats, 256) : 0;
        for (UINT32 i = 0; i < n; ++i)
            if (list->formats[i].formatId == CF_UNICODETEXT) hasText = true;
        CLIPRDR_FORMAT_LIST_RESPONSE resp{};
        resp.common.msgType = CB_FORMAT_LIST_RESPONSE;
        resp.common.msgFlags = CB_RESPONSE_OK;
        UINT rc = clip->ClientFormatListResponse(clip, &resp);
        if (rc != CHANNEL_RC_OK) return rc;
        self->post([self, hasText] {
            if (self->cb.onRemoteClipboardFormats) self->cb.onRemoteClipboardFormats(hasText);
        });
        if (hasText) {
            // Eager fetch keeps the host free of delayed-rendering round trips; size is capped
            // when the response arrives.
            CLIPRDR_FORMAT_DATA_REQUEST req{};
            req.common.msgType = CB_FORMAT_DATA_REQUEST;
            req.requestedFormatId = CF_UNICODETEXT;
            rc = clip->ClientFormatDataRequest(clip, &req);
        }
        return rc;
    }
    static UINT cbClipServerFormatListResponse(CliprdrClientContext*, const CLIPRDR_FORMAT_LIST_RESPONSE*) {
        return CHANNEL_RC_OK;
    }
    static UINT cbClipServerFormatDataRequest(CliprdrClientContext* clip, const CLIPRDR_FORMAT_DATA_REQUEST* req) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !req) return CHANNEL_RC_OK;
        std::vector<std::uint8_t> data;
        bool ok = false;
        if (req->requestedFormatId == CF_UNICODETEXT) {
            std::lock_guard lk(self->mu);
            if (self->localClipSet) {
                data = self->localClipUtf16;
                ok = true;
            }
        }
        CLIPRDR_FORMAT_DATA_RESPONSE resp{};
        resp.common.msgType = CB_FORMAT_DATA_RESPONSE;
        resp.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
        resp.common.dataLen = ok ? static_cast<UINT32>(data.size()) : 0;
        resp.requestedFormatData = ok ? data.data() : nullptr;
        const UINT rc = clip->ClientFormatDataResponse(clip, &resp);
        volatile std::uint8_t* v = data.data();
        for (std::size_t i = 0; i < data.size(); ++i) v[i] = 0;
        return rc;
    }
    static UINT cbClipServerFormatDataResponse(CliprdrClientContext* clip, const CLIPRDR_FORMAT_DATA_RESPONSE* resp) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !resp) return CHANNEL_RC_OK;
        try {
            if (!(resp->common.msgFlags & CB_RESPONSE_OK) || !resp->requestedFormatData) return CHANNEL_RC_OK;
            if (resp->common.dataLen > self->params.clipboardCapBytes) {
                log::warn(kLog, "rdp.clipboard_oversize", {{"bytes", resp->common.dataLen}});
                return CHANNEL_RC_OK;
            }
            auto text = clipboardUtf16ToUtf8({resp->requestedFormatData, resp->common.dataLen},
                                             self->params.clipboardCapBytes);
            if (!text) return CHANNEL_RC_OK;
            self->post([self, t = std::move(*text)]() mutable {
                if (self->cb.onRemoteClipboardText) self->cb.onRemoteClipboardText(std::move(t));
            });
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }

    // ---------- engine thread ----------
    void run() {
        setState(ConnectionState::Connecting);
        bool connected = false;
        std::optional<RdpError> err;

        RDP_CLIENT_ENTRY_POINTS ep{};
        ep.Size = sizeof(ep);
        ep.Version = RDP_CLIENT_INTERFACE_VERSION;
        ep.ContextSize = sizeof(RwsContext);
        ep.GlobalInit = cbGlobalInit;
        ep.GlobalUninit = cbGlobalUninit;
        ep.ClientNew = cbClientNew;
        ep.ClientFree = cbClientFree;
        ep.ClientStart = cbClientStart;
        ep.ClientStop = cbClientStop;

        if (params.quietFreeRdpLog) (void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_ERROR);
        ctx = freerdp_client_context_new(&ep);
        if (!ctx) {
            err = RdpError{{ErrorCode::Internal, "freerdp_client_context_new failed"}, RdpErrorKind::Other, 0};
        } else {
            reinterpret_cast<RwsContext*>(ctx)->impl = this;
            {
                std::lock_guard lk(abortMu);
                abortCtx = ctx;
            }
            instance = ctx->instance;
            instance->PreConnect = cbPreConnect;
            instance->PostConnect = cbPostConnect;
            instance->PostDisconnect = cbPostDisconnect;
            instance->AuthenticateEx = cbAuthenticate;
            instance->VerifyX509Certificate = cbVerifyX509;
            instance->VerifyCertificateEx = cbVerifyCertEx;
            instance->VerifyChangedCertificateEx = cbVerifyChangedCertEx;
            instance->LogonErrorInfo = cbLogonErrorInfo;
            instance->ChooseSmartcard = nullptr;
            instance->GetAccessToken = nullptr;
            instance->PresentGatewayMessage = nullptr;

            if (!applyPlan()) {
                err = RdpError{{ErrorCode::Internal, "failed to apply RDP settings"}, RdpErrorKind::Other, 0};
            } else if (stopRequested.load()) {
                err = RdpError{{ErrorCode::Cancelled, "stopped"}, RdpErrorKind::Cancelled, 0};
            } else if (!freerdp_connect(instance)) {
                const UINT32 code = freerdp_get_last_error(ctx);
                if (overrideError) err = overrideError;
                else if (stopRequested.load())
                    err = RdpError{{ErrorCode::Cancelled, "stopped"}, RdpErrorKind::Cancelled, code};
                else if (code == FREERDP_ERROR_SUCCESS)
                    err = RdpError{{ErrorCode::Unavailable, "connect failed"}, RdpErrorKind::Network, 0};
                else err = mapFreeRdpError(code);
            } else {
                connected = true;
            }
        }

        if (connected) {
            setState(ConnectionState::Connected);
            publishCaps();
            while (!stopRequested.load() && !freerdp_shall_disconnect_context(ctx)) {
                HANDLE handles[MAXIMUM_WAIT_OBJECTS] = {};
                handles[0] = wake;
                const DWORD n = freerdp_get_event_handles(ctx, &handles[1], MAXIMUM_WAIT_OBJECTS - 1);
                if (n == 0) {
                    err = RdpError{{ErrorCode::Internal, "freerdp_get_event_handles failed"}, RdpErrorKind::Other, 0};
                    break;
                }
                const DWORD rc = WaitForMultipleObjects(n + 1, handles, FALSE, 250);
                if (rc == WAIT_FAILED) {
                    err = RdpError{{ErrorCode::Internal, "wait failed"}, RdpErrorKind::Other, 0};
                    break;
                }
                ResetEvent(wake);
                drain();
                if (const auto nowT = std::chrono::steady_clock::now(); nowT - lastStats >= std::chrono::milliseconds(500)) {
                    lastStats = nowT;
                    updateByteStats();
                }
                if (stopRequested.load()) break;
                if (!freerdp_check_event_handles(ctx)) {
                    const UINT32 code = freerdp_get_last_error(ctx);
                    if (overrideError) err = overrideError;
                    else if (code == FREERDP_ERROR_SUCCESS)
                        err = RdpError{{ErrorCode::Unavailable, "connection lost"}, RdpErrorKind::Network, 0};
                    else err = mapFreeRdpError(code);
                    break;
                }
            }
            if (!err && !stopRequested.load()) {
                const UINT32 code = freerdp_get_last_error(ctx);
                err = code == FREERDP_ERROR_SUCCESS
                          ? RdpError{{ErrorCode::Unavailable, "session ended by server"},
                                     RdpErrorKind::ServerDisconnect, 0}
                          : mapFreeRdpError(code);
            }
            updateByteStats();
            state.store(ConnectionState::Disconnecting);
        }

        // teardown (always on this thread)
        if (ctx) {
            {
                std::lock_guard lk(abortMu);
                abortCtx = nullptr;
            }
            wipePassword();
            if (connected) freerdp_disconnect(instance);
            if (gdiReady) {
                gdi_free(instance);
                gdiReady = false;
            }
            disp = nullptr;
            clip = nullptr;
            freerdp_client_context_free(ctx);
            ctx = nullptr;
            instance = nullptr;
        }
        {
            std::lock_guard lk(mu);
            queue.clear();
            keys.drain();
            volatile std::uint8_t* v = localClipUtf16.data();
            for (std::size_t i = 0; i < localClipUtf16.size(); ++i) v[i] = 0;
            localClipUtf16.clear();
            localClipSet = false;
            lastError = err;
        }
        setState(ConnectionState::Disconnected, err);
    }

    void updateByteStats() {
        if (!ctx || !ctx->rdp) return;
        UINT64 in = 0, out = 0, inP = 0, outP = 0;
        if (freerdp_get_stats(ctx->rdp, &in, &out, &inP, &outP)) {
            std::lock_guard lk(mu);
            metrics.bytesIn = in;
            metrics.bytesOut = out;
        }
    }

    // ---------- input (engine thread) ----------
    void doKey(KeyId k, bool down) {
        (void)freerdp_input_send_keyboard_event(
            ctx->input, static_cast<UINT16>((down ? KBD_FLAGS_DOWN : KBD_FLAGS_RELEASE) | (k.extended ? KBD_FLAGS_EXTENDED : 0)),
            k.scancode);
    }
};

RdpEngine::RdpEngine(IFrameSink& sink, RdpCallbacks callbacks) : impl_(std::make_unique<Impl>(sink, std::move(callbacks))) {}

RdpEngine::~RdpEngine() { stop(); }

Status RdpEngine::start(const RdpConnectParams& params) {
    auto plan = buildSettingsPlan(params);
    if (!plan) return std::unexpected(plan.error());
    bool expected = false;
    if (!impl_->started.compare_exchange_strong(expected, true))
        return fail(ErrorCode::AlreadyExists, "engine already started; create a new engine to reconnect");
    impl_->params = params;
    impl_->plan = *plan;
    impl_->wake = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->wake) return fail(ErrorCode::Internal, "cannot create wake event");
    try {
        impl_->thread = std::thread([impl = impl_.get()] {
            try {
                impl->run();
            } catch (...) {
                impl->state.store(ConnectionState::Disconnected);
            }
        });
    } catch (...) {
        return fail(ErrorCode::Internal, "cannot start engine thread");
    }
    return {};
}

void RdpEngine::stop() {
    Impl& d = *impl_;
    if (!d.thread.joinable()) return;
    d.stopRequested.store(true);
    if (d.wake) SetEvent(d.wake);
    {
        // ctx is created/freed on the engine thread; abortCtx is only non-null while it is alive.
        std::lock_guard lk(d.abortMu);
        if (d.abortCtx) (void)freerdp_abort_connect_context(d.abortCtx);
    }
    d.thread.join();
    if (d.wake) {
        CloseHandle(d.wake);
        d.wake = nullptr;
    }
}

ConnectionState RdpEngine::state() const { return impl_->state.load(); }
std::optional<RdpError> RdpEngine::lastError() const {
    std::lock_guard lk(impl_->mu);
    return impl_->lastError;
}
RdpCapabilities RdpEngine::capabilities() const {
    std::lock_guard lk(impl_->mu);
    return impl_->caps;
}
RdpMetrics RdpEngine::metrics() const {
    std::lock_guard lk(impl_->mu);
    return impl_->metrics;
}
std::size_t RdpEngine::pressedKeyCount() const {
    std::lock_guard lk(impl_->mu);
    return impl_->keys.size();
}

Status RdpEngine::sendKey(std::uint8_t scancode, bool extended, bool down) {
    if (scancode == 0) return fail(ErrorCode::InvalidArgument, "scancode 0");
    Impl* d = impl_.get();
    const KeyId k{scancode, extended};
    auto st = d->postIfConnected([d, k, down] { d->doKey(k, down); });
    if (st) {
        std::lock_guard lk(d->mu);
        d->keys.onKey(k, down);
    }
    return st;
}

Status RdpEngine::sendUnicode(char16_t cu, bool down) {
    Impl* d = impl_.get();
    {
        std::lock_guard lk(d->mu);
        if (d->state.load() == ConnectionState::Connected && !d->caps.unicodeInput)
            return fail(ErrorCode::Unsupported, "unicode input not negotiated");
    }
    return d->postIfConnected([d, cu, down] {
        (void)freerdp_input_send_unicode_keyboard_event(d->ctx->input, down ? 0 : KBD_FLAGS_RELEASE,
                                                        static_cast<UINT16>(cu));
    });
}

Status RdpEngine::sendMouseMove(std::uint16_t x, std::uint16_t y) {
    Impl* d = impl_.get();
    return d->postIfConnected([d, x, y] { (void)freerdp_input_send_mouse_event(d->ctx->input, PTR_FLAGS_MOVE, x, y); });
}

Status RdpEngine::sendMouseButton(MouseButton b, bool down, std::uint16_t x, std::uint16_t y) {
    Impl* d = impl_.get();
    if (b == MouseButton::X1 || b == MouseButton::X2) {
        {
            std::lock_guard lk(d->mu);
            if (d->state.load() == ConnectionState::Connected && !d->caps.extendedMouseButtons)
                return fail(ErrorCode::Unsupported, "extended mouse buttons not negotiated");
        }
        const UINT16 flags = static_cast<UINT16>((b == MouseButton::X1 ? PTR_XFLAGS_BUTTON1 : PTR_XFLAGS_BUTTON2) |
                                                 (down ? PTR_XFLAGS_DOWN : 0));
        return d->postIfConnected(
            [d, flags, x, y] { (void)freerdp_input_send_extended_mouse_event(d->ctx->input, flags, x, y); });
    }
    UINT16 flags = b == MouseButton::Left ? PTR_FLAGS_BUTTON1 : b == MouseButton::Right ? PTR_FLAGS_BUTTON2 : PTR_FLAGS_BUTTON3;
    if (down) flags = static_cast<UINT16>(flags | PTR_FLAGS_DOWN);
    return d->postIfConnected([d, flags, x, y] { (void)freerdp_input_send_mouse_event(d->ctx->input, flags, x, y); });
}

Status RdpEngine::sendWheel(std::int32_t delta, bool horizontal, std::uint16_t x, std::uint16_t y) {
    if (delta == 0) return {};
    Impl* d = impl_.get();
    if (horizontal) {
        std::lock_guard lk(d->mu);
        if (d->state.load() == ConnectionState::Connected && !d->caps.horizontalWheel)
            return fail(ErrorCode::Unsupported, "horizontal wheel not negotiated");
    }
    return d->postIfConnected([d, delta, horizontal, x, y] {
        std::int32_t remaining = delta;
        int guard = 0;
        while (remaining != 0 && guard++ < 16) {  // split into <=255-unit steps
            const std::int32_t step = std::clamp(remaining, -255, 255);
            remaining -= step;
            UINT16 flags = horizontal ? PTR_FLAGS_HWHEEL : PTR_FLAGS_WHEEL;
            if (step < 0) flags = static_cast<UINT16>(flags | PTR_FLAGS_WHEEL_NEGATIVE | ((0x100 + step) & 0xFF));
            else flags = static_cast<UINT16>(flags | (step & 0xFF));
            (void)freerdp_input_send_mouse_event(d->ctx->input, flags, x, y);
        }
    });
}

Status RdpEngine::sendRelativeMouse(std::int16_t dx, std::int16_t dy) {
    Impl* d = impl_.get();
    {
        std::lock_guard lk(d->mu);
        if (d->state.load() == ConnectionState::Connected && !d->caps.relativeMouse)
            return fail(ErrorCode::Unsupported, "relative mouse not negotiated");
    }
    return d->postIfConnected(
        [d, dx, dy] { (void)freerdp_input_send_rel_mouse_event(d->ctx->input, PTR_FLAGS_MOVE, dx, dy); });
}

Status RdpEngine::releaseAllKeys() {
    Impl* d = impl_.get();
    std::vector<KeyId> held;
    {
        std::lock_guard lk(d->mu);
        held = d->keys.drain();
    }
    if (held.empty()) return {};
    return d->postIfConnected([d, held] {
        for (const KeyId& k : held) d->doKey(k, false);
    });
}

Status RdpEngine::sendCtrlAltDel() {
    Impl* d = impl_.get();
    return d->postIfConnected([d] {
        const KeyId ctrl{0x1D, false}, alt{0x38, false}, del{0x53, true};
        d->doKey(ctrl, true);
        d->doKey(alt, true);
        d->doKey(del, true);
        d->doKey(del, false);
        d->doKey(alt, false);
        d->doKey(ctrl, false);
    });
}

Status RdpEngine::requestResize(std::uint32_t width, std::uint32_t height, std::uint32_t scalePercent, bool force) {
    Impl* d = impl_.get();
    width &= ~1u;
    if (!validDesktopSize(width, height) || scalePercent < 100 || scalePercent > 500)
        return fail(ErrorCode::InvalidArgument, "resize out of range");
    if (d->state.load() != ConnectionState::Connected) return fail(ErrorCode::Unavailable, "not connected");
    RdpCapabilities caps = capabilities();
    if (!caps.dynamicResolution) return fail(ErrorCode::Unsupported, "display control not negotiated");
    if (caps.dispMaxMonitorArea && static_cast<std::uint64_t>(width) * height > caps.dispMaxMonitorArea)
        return fail(ErrorCode::ResourceExhausted, "requested size exceeds server monitor area limit");
    // Run the guard + send on the engine thread and wait for the verdict.
    struct Reply {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        Status st;
    };
    auto reply = std::make_shared<Reply>();
    auto posted = d->postIfConnected([d, width, height, scalePercent, force, reply] {
        Status st;
        const auto now = ResizeDebouncer::Clock::now();
        rdpSettings* s = d->settings();
        st = d->debouncer.admit(width, height, freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth),
                                freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight), now, force);
        if (st && !d->disp) st = fail(ErrorCode::Unsupported, "display control not negotiated");
        if (st) {
            DISPLAY_CONTROL_MONITOR_LAYOUT m{};
            m.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
            m.Width = width;
            m.Height = height;
            m.Orientation = ORIENTATION_LANDSCAPE;
            m.DesktopScaleFactor = scalePercent;
            m.DeviceScaleFactor = scalePercent >= 180 ? 180 : (scalePercent >= 140 ? 140 : 100);
            if (d->disp->SendMonitorLayout(d->disp, 1, &m) == CHANNEL_RC_OK) d->debouncer.sent(now);
            else st = fail(ErrorCode::IoError, "display control send failed");
        }
        std::lock_guard lk(reply->m);
        reply->st = st;
        reply->done = true;
        reply->cv.notify_all();
    });
    if (!posted) return posted;
    std::unique_lock lk(reply->m);
    if (!reply->cv.wait_for(lk, std::chrono::seconds(2), [&] { return reply->done; }))
        return fail(ErrorCode::Timeout, "engine did not process resize request");
    return reply->st;
}

Status RdpEngine::requestMonitorLayout(const std::vector<MonitorRequest>& monitors) {
    if (monitors.empty()) return fail(ErrorCode::InvalidArgument, "no monitors");
    if (monitors.size() > 1)
        return fail(ErrorCode::Unsupported, "RDP multi-monitor layouts are not supported by this build");
    const MonitorRequest& m = monitors.front();
    if (m.rect.w <= 0 || m.rect.h <= 0) return fail(ErrorCode::InvalidArgument, "invalid monitor rect");
    return requestResize(static_cast<std::uint32_t>(m.rect.w), static_cast<std::uint32_t>(m.rect.h), m.scalePercent, true);
}

Status RdpEngine::setOutputSuppressed(bool suppressed) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected) return fail(ErrorCode::Unavailable, "not connected");
    if (!capabilities().suppressOutput) return fail(ErrorCode::Unsupported, "suppress output not negotiated");
    return d->postIfConnected([d, suppressed] {
        if (d->ctx->gdi) (void)gdi_send_suppress_output(d->ctx->gdi, suppressed ? TRUE : FALSE);
    });
}

Status RdpEngine::requestRefresh() {
    Impl* d = impl_.get();
    return d->postIfConnected([d] {
        rdpSettings* s = d->settings();
        RECTANGLE_16 r{};
        r.right = static_cast<UINT16>(std::min<UINT32>(freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth), 0xFFFF));
        r.bottom = static_cast<UINT16>(std::min<UINT32>(freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight), 0xFFFF));
        if (d->ctx->update && d->ctx->update->RefreshRect) (void)d->ctx->update->RefreshRect(d->ctx, 1, &r);
    });
}

Status RdpEngine::setClipboardText(std::string_view utf8) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected) return fail(ErrorCode::Unavailable, "not connected");
    if (!capabilities().clipboardText) return fail(ErrorCode::Unsupported, "clipboard channel not negotiated");
    auto data = utf8ToClipboardUtf16(utf8, d->params.clipboardCapBytes);
    if (!data) return std::unexpected(data.error());
    {
        std::lock_guard lk(d->mu);
        d->localClipUtf16 = std::move(*data);
        d->localClipSet = true;
    }
    return d->postIfConnected([d] { (void)d->clipSendFormatList(); });
}

Status RdpEngine::clearClipboard() {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected) return fail(ErrorCode::Unavailable, "not connected");
    {
        std::lock_guard lk(d->mu);
        d->localClipUtf16.clear();
        d->localClipSet = false;
    }
    return d->postIfConnected([d] { (void)d->clipSendFormatList(); });
}

std::string RdpEngine::freerdpVersion() { return cstr(freerdp_get_version_string()); }
std::string RdpEngine::freerdpBuildVersion() { return FREERDP_VERSION_FULL; }

}  // namespace rws::rdp
