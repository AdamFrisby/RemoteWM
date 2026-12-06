// FreeRDP 3 compatibility module (design §25.1): the ONLY translation unit that touches
// FreeRDP/WinPR objects. Pinned/tested against FreeRDP 3.33.1.
#include "remotewm/rdp/engine.h"

#include <freerdp/addin.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/rdpdr.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/rail.h>
#include <freerdp/client/rdpsnd.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/h264.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/error.h>
#include <freerdp/event.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/gdi/region.h>
#include <freerdp/input.h>
#include <freerdp/settings.h>
#include <freerdp/update.h>
#include <freerdp/version.h>
#include <freerdp/window.h>
#include <winpr/nt.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/user.h>
#include <winpr/wlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "remotewm/base/log.h"
#include "remotewm/rdp/logic.h"
#include "settings_apply.h"

namespace remotewm::rdp {

namespace {
constexpr const char* kLog = "rdp.engine";

struct RemoteWMContext {
    rdpClientContext common;  // must be first
    RdpEngine::Impl* impl;
};
struct RemoteWMPointer {
    rdpPointer base;  // must be first
    BYTE* bgra;
};

struct RemoteWMSndDevice {
    rdpsndDevicePlugin base;  // must be first
    RdpEngine::Impl* impl;
};

// Locally registered clipboard format ids (0xC000..0xFFFF is the registered-format range).
constexpr UINT32 kLocalFmtHtml = 0xC0F0, kLocalFmtPng = 0xC0F1;
constexpr UINT32 kLocalFmtFileGroup = 0xC0F2, kLocalFmtDropEffect = 0xC0F3;  // clipboard files (ADR 0012)
constexpr const char* kFmtNameHtml = "HTML Format";
constexpr const char* kFmtNamePng = "PNG";
constexpr const char* kFmtNamePngMime = "image/png";
constexpr std::size_t kMaxRawClipboardImage = static_cast<std::size_t>(kMaxClipboardImagePixels) * 4 + 4096;

void wipeBytes(std::vector<std::uint8_t>& v) {
    volatile std::uint8_t* p = v.data();
    for (std::size_t i = 0; i < v.size(); ++i)
        p[i] = 0;
    v.clear();
}

std::string cstr(const char* s) {
    return s ? std::string(s) : std::string();
}
std::string takeStr(char* s) {
    std::string r = cstr(s);
    free(s);
    return r;
}
}  // namespace

struct RdpEngine::Impl {
    IFrameSink& sink;
    RdpCallbacks cb;
    IAudioSink* audio = nullptr;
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
    std::vector<std::uint8_t> localClipUtf16;  // eager CF_UNICODETEXT payload (setClipboardText)
    bool localClipSet = false;
    ClipFormatSet localOffer;  // lazily provided formats (setClipboardOffer)
    MonitorLayout layout;      // layout in effect
    std::atomic<std::uint64_t> nextClipId{0};
    std::atomic<bool> driveActive{false};  // server started using our redirected drive
    std::atomic<std::uint64_t> driveDenied{0};

    // engine-thread state
    rdpContext* ctx = nullptr;
    freerdp* instance = nullptr;
    std::optional<RdpError> overrideError;  // set by callbacks; wins over freerdp_get_last_error
    // RDPGFX capability exchange (classifyCapabilityRefusal)
    std::atomic<bool> gfxOpened{false}, gfxConfirmed{false};
    std::chrono::steady_clock::time_point gfxOpenedAt{};
    pcRdpgfxCapsConfirm gfxPrevCapsConfirm = nullptr;
    FrameBuffer dst{};
    bool gdiReady = false;
    std::uint64_t frameSeq = 0;
    std::chrono::steady_clock::time_point lastStats{};
    DispClientContext* disp = nullptr;
    CliprdrClientContext* clip = nullptr;
    bool clipReady = false;
    ResizeDebouncer debouncer;
    // clipboard (engine thread)
    struct RemoteClipReq {
        std::uint64_t id = 0;
        ClipFormat fmt = ClipFormat::Text;
        UINT32 formatId = 0;
        bool png = false;       // image delivered as PNG (else CF_DIB)
        bool fileList = false;  // the server's FileGroupDescriptorW (id 0: no caller waits; onRemoteClipboardFiles)
    };
    std::map<ClipFormat, std::pair<UINT32, bool>> remoteFormats;  // format -> (server format id, isPng)
    std::deque<RemoteClipReq> remoteQueue;
    std::optional<RemoteClipReq> remoteInFlight;
    std::chrono::steady_clock::time_point remoteSentAt{};
    int staleRemoteResponses = 0;  // responses still owed by the server for requests we gave up on
    struct LocalClipReq {
        std::uint64_t id = 0;
        UINT32 formatId = 0;
        ClipFormat fmt = ClipFormat::Text;
        std::chrono::steady_clock::time_point at{};
    };
    std::optional<LocalClipReq> localPending;
    // clipboard files (ADR 0012; engine thread)
    struct LocalFiles {
        std::uint64_t offerId = 0;
        std::vector<ClipFileEntry> entries;
        std::shared_ptr<ClipFileSource> source;
        FileServeTracker tracker;
        bool announcePending = false;
        std::chrono::steady_clock::time_point lastProgress{};
    };
    std::optional<LocalFiles> localFiles;
    UINT32 serverClipFlags = 0;
    std::uint64_t remoteListSerial = 0;
    bool remoteHadFiles = false;
    struct RemoteFileReq {
        std::uint64_t id = 0, list = 0;
        std::uint32_t index = 0;
        std::uint64_t offset = 0;
        std::uint32_t length = 0;
        std::vector<std::uint8_t> buf;
        UINT32 streamId = 0;
    };
    std::deque<RemoteFileReq> fileQueue;
    std::optional<RemoteFileReq> fileInFlight;
    std::chrono::steady_clock::time_point fileSentAt{};
    UINT32 nextStreamId = 1;
    std::atomic<std::uint64_t> nextFileReqId{0};
    // display (engine thread)
    std::optional<MonitorPlan> requestedPlan;  // last multi-monitor layout the server was asked for
    struct PendingDisplay {
        std::uint32_t width = 0, height = 0;
        std::optional<MonitorPlan> plan;
        std::chrono::steady_clock::time_point sentAt{};
    };
    std::optional<PendingDisplay> pendingDisplay;
    static constexpr std::chrono::milliseconds kDisplayRequestTimeout{5000};
    // RemoteApp (RAIL, ADR 0011), engine thread
    RailClientContext* rail = nullptr;
    pcRailServerHandshake railDefaultHandshake = nullptr;  // FreeRDP's own: answers with the client handshake
    pcRailServerHandshakeEx railDefaultHandshakeEx = nullptr;
    RailWindowTracker railTracker;
    RailState railState = RailState::Off;
    std::uint32_t railServerBuild = 0;
    std::chrono::steady_clock::time_point connectedAt{};
    struct RailPendingExec {
        std::uint64_t id = 0;
        std::string program;
    };
    std::deque<RailPendingExec> railExecs;
    bool railInitialPending = false;  // the initial program decides Active / Refused
    struct RailIcon {
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> bgra;
    };
    std::map<std::uint32_t, RailIcon> railIconCache;  // (cacheId << 16 | cacheEntry) -> icon
    std::map<std::uint32_t, bool> railBigIcon;        // window -> has a big icon (small ones are then ignored)
    struct RailPixels {  // a RAIL window's own pixels (its GFX surface, cropped to the visible part)
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> bgrx;
    };
    std::map<std::uint32_t, RailPixels> railPixels;
    std::uint32_t railIconSerial = 0;
    std::uint64_t railOrdersDropped = 0;
    std::mutex abortMu;
    rdpContext* abortCtx = nullptr;  // guarded by abortMu
    // Recursive: gdi_resize() re-enters EndPaint from inside DesktopResize (deadlocked with a plain mutex
    // whenever the server-dictated size differed from the requested one).
    std::recursive_mutex paintMu;

    Impl(IFrameSink& s, RdpCallbacks c, IAudioSink* a) : sink(s), cb(std::move(c)), audio(a) {}

    static Impl* of(rdpContext* c) { return c ? reinterpret_cast<RemoteWMContext*>(c)->impl : nullptr; }
    static Impl* of(freerdp* i) { return i ? of(i->context) : nullptr; }

    // ---------- helpers ----------
    void setState(ConnectionState s, const std::optional<RdpError>& err = std::nullopt) {
        state.store(s);
        log::info(kLog, "rdp.state",
                  {{"state", toString(s)},
                   {"error", err ? remotewm::toString(err->error.code) : "none"},
                   {"kind", err ? toString(err->kind) : "none"}});
        if (cb.onState)
            cb.onState(s, err);
    }
    void post(std::function<void()> fn) {
        {
            std::lock_guard lk(mu);
            queue.push_back(std::move(fn));
        }
        if (wake)
            SetEvent(wake);
    }
    Status postIfConnected(std::function<void()> fn) {
        if (state.load() != ConnectionState::Connected)
            return fail(ErrorCode::Unavailable, "not connected");
        post(std::move(fn));
        return {};
    }
    void drain() {
        for (;;) {
            std::function<void()> fn;
            {
                std::lock_guard lk(mu);
                if (queue.empty())
                    break;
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
        if (cb.onCapabilities)
            cb.onCapabilities(c);
    }
    rdpSettings* settings() const { return ctx->settings; }

    // ---------- settings ----------
    bool applyPlan() { return applySettingsPlan(settings(), plan); }

    void wipePassword() {
        if (!ctx)
            return;
        rdpSettings* s = settings();
        for (FreeRDP_Settings_Keys_String key : {FreeRDP_Password, FreeRDP_GatewayPassword}) {
            if (char* p = freerdp_settings_get_string_writable(s, key)) {
                volatile char* v = p;
                for (std::size_t i = 0, n = std::strlen(p); i < n; ++i)
                    v[i] = 0;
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
        if (!self)
            return FALSE;
        rdpContext* c = instance->context;
        if (!freerdp_settings_set_uint32(c->settings, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX))
            return FALSE;
        if (!freerdp_settings_set_uint32(c->settings, FreeRDP_OsMinorType, OSMINORTYPE_NATIVE_XSERVER))
            return FALSE;
        if (PubSub_SubscribeChannelConnected(c->pubSub, cbChannelConnected) < 0)
            return FALSE;
        if (PubSub_SubscribeChannelDisconnected(c->pubSub, cbChannelDisconnected) < 0)
            return FALSE;
        return TRUE;
    }

    static BOOL cbPostConnect(freerdp* instance) {
        Impl* self = of(instance);
        if (!self)
            return FALSE;
        try {
            return self->postConnect() ? TRUE : FALSE;
        } catch (...) {
            return FALSE;
        }
    }

    bool acquireDst(std::uint32_t w, std::uint32_t h) {
        if (!validDesktopSize(w, h)) {
            overrideError =
                RdpError{{ErrorCode::ResourceExhausted, "server desktop size out of range"}, RdpErrorKind::Other, 0};
            return false;
        }
        auto r = sink.resize(w, h, PixelFormat::Bgrx32);
        if (!r || !r->data || r->width != w || r->height != h || r->stride < static_cast<std::uint64_t>(w) * 4) {
            overrideError =
                RdpError{{ErrorCode::ResourceExhausted, "frame sink rejected desktop size"}, RdpErrorKind::Other, 0};
            dst = {};
            return false;
        }
        dst = *r;
        return true;
    }

    bool postConnect() {
        if (!gdi_init(instance, PIXEL_FORMAT_BGRX32))
            return false;
        gdiReady = true;
        rdpGdi* gdi = ctx->gdi;
        if (!gdi || !gdi->primary_buffer || gdi->width <= 0 || gdi->height <= 0)
            return false;
        {
            std::lock_guard pl(paintMu);
            if (!acquireDst(static_cast<std::uint32_t>(gdi->width), static_cast<std::uint32_t>(gdi->height)))
                return false;
        }
        rdpPointer proto{};
        proto.size = sizeof(RemoteWMPointer);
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
        if (plan.remoteApp && ctx->update->window) {
            rdpWindowUpdate* wu = ctx->update->window;
            wu->WindowCreate = cbWindowCreate;
            wu->WindowUpdate = cbWindowUpdate;
            wu->WindowDelete = cbWindowDelete;
            wu->WindowIcon = cbWindowIcon;
            wu->WindowCachedIcon = cbWindowCachedIcon;
            wu->NotifyIconCreate = cbNotifyIcon;
            wu->NotifyIconUpdate = cbNotifyIcon;
            wu->NotifyIconDelete = cbNotifyIconDelete;
            wu->MonitoredDesktop = cbMonitoredDesktop;
            wu->NonMonitoredDesktop = cbNonMonitoredDesktop;
        }

        wipePassword();
        refreshCaps();
        if (plan.monitors.size() > 1)
            if (auto mp = planMonitorLayout(plan.monitors))
                requestedPlan = std::move(*mp);
        updateLayout(false);
        return true;
    }

    // Recomputes the layout in effect from the desktop size FreeRDP reports; notifies on change.
    void updateLayout(bool notify) {
        rdpSettings* s = settings();
        MonitorLayout l;
        bool changed = false;
        {
            std::lock_guard lk(mu);
            l = effectiveMonitorLayout(
                requestedPlan ? &*requestedPlan : nullptr, freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth),
                freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight),
                freerdp_settings_get_uint32(s, FreeRDP_DesktopScaleFactor), caps.dispMaxMonitors);
            changed = !(l == layout);
            layout = l;
            caps.multiMonitor = (l.matchesRequest && l.monitors.size() > 1) || caps.dispMaxMonitors > 1;
        }
        if (notify && changed && cb.onMonitorLayout)
            cb.onMonitorLayout(l);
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
        caps.gateway = plan.gatewayEnabled;
        caps.gfxH264 = plan.gfx && plan.gfxH264;
        caps.driveRedirection = plan.driveRedirection && driveActive.load();
        caps.driveReadOnly = caps.driveRedirection && plan.driveReadOnly;
    }

    static void cbPostDisconnect(freerdp* instance) {
        Impl* self = of(instance);
        if (!self)
            return;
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
        if (!self || !username || !password || !domain)
            return FALSE;
        try {
            CredentialRequest req;
            switch (reason) {
                case AUTH_NLA:
                    req.reason = AuthReason::Nla;
                    break;
                case AUTH_TLS:
                    req.reason = AuthReason::Tls;
                    break;
                case AUTH_RDP:
                    req.reason = AuthReason::Rdp;
                    break;
                case GW_AUTH_HTTP:
                case GW_AUTH_RDG:
                case GW_AUTH_RPC:
                    if (!self->plan.gatewayEnabled) {
                        self->overrideError =
                            RdpError{{ErrorCode::Unsupported, "gateway authentication without a configured gateway"},
                                     RdpErrorKind::Authentication,
                                     0};
                        return FALSE;
                    }
                    req.reason = AuthReason::Gateway;
                    break;
                default:
                    // smartcard / FIDO prompts: not supported, fail honestly
                    self->overrideError =
                        RdpError{{ErrorCode::Unsupported, "unsupported authentication method requested"},
                                 RdpErrorKind::Authentication,
                                 0};
                    return FALSE;
            }
            req.usernameHint = cstr(*username);
            req.domainHint = cstr(*domain);
            log::info(kLog, "rdp.credentials_requested", {{"reason", static_cast<int>(reason)}});
            std::optional<Credentials> c;
            if (self->cb.onCredentials)
                c = self->cb.onCredentials(req);
            if (!c) {
                self->overrideError =
                    RdpError{{ErrorCode::Cancelled, "credentials not provided"}, RdpErrorKind::Cancelled, 0};
                return FALSE;
            }
            char* u = strdup(c->username.c_str());
            char* d = strdup(c->domain.c_str());
            char* p = static_cast<char*>(calloc(c->password.size() + 1, 1));
            if (p && c->password.size())
                std::memcpy(p, c->password.data(), c->password.size());
            c->password.wipe();
            if (!u || !d || !p) {
                free(u);
                free(d);
                if (p) {
                    volatile char* v = p;
                    for (std::size_t i = 0, n = std::strlen(p); i < n; ++i)
                        v[i] = 0;
                }
                free(p);
                return FALSE;
            }
            free(*username);
            free(*domain);
            if (*password) {
                volatile char* v = *password;
                for (std::size_t i = 0, n = std::strlen(*password); i < n; ++i)
                    v[i] = 0;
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
            overrideError = RdpError{
                {ErrorCode::IdentityMismatch, "server certificate fingerprint unavailable"}, RdpErrorKind::Identity, 0};
            return false;
        }
        if (info.gateway && !plan.gatewayEnabled) {
            overrideError =
                RdpError{{ErrorCode::IdentityMismatch, "unexpected gateway certificate"}, RdpErrorKind::Identity, 0};
            return false;
        }
        // The gateway has its own pin: the target's pin never vouches for the gateway or vice versa.
        info.pin =
            checkPin(info.gateway ? params.gateway.pinnedCertSha256 : params.pinnedCertSha256, info.fingerprintSha256);
        log::info(kLog, "rdp.certificate",
                  {{"fingerprint", info.fingerprintSha256},
                   {"gateway", info.gateway},
                   {"pin", info.pin == PinStatus::Match      ? "match"
                           : info.pin == PinStatus::Mismatch ? "mismatch"
                                                             : "none"}});
        CertDecision d = CertDecision::Reject;
        if (cb.onCertificate)
            d = cb.onCertificate(info);
        switch (info.pin) {
            case PinStatus::Match:
                return true;
            case PinStatus::Mismatch:
                overrideError = RdpError{{ErrorCode::IdentityMismatch,
                                          info.gateway ? "gateway certificate does not match the pinned fingerprint"
                                                       : "server certificate does not match the pinned fingerprint"},
                                         RdpErrorKind::Identity,
                                         0};
                return false;
            case PinStatus::NoPin:
                if (d == CertDecision::AcceptOnce)
                    return true;
                // First-use identity that nobody vouched for: NOT a mismatch (nothing was pinned).
                overrideError =
                    RdpError{{ErrorCode::PermissionDenied, info.gateway ? "gateway identity unverified: not trusted"
                                                                        : "server identity unverified: not trusted"},
                             RdpErrorKind::Identity,
                             0};
                return false;
        }
        return false;
    }

    // Primary path (FreeRDP_ExternalCertificateManagement): called for every TLS handshake with
    // the PEM chain, bypassing FreeRDP's known_hosts store and system-CA shortcut.
    static int cbVerifyX509(freerdp* instance, const BYTE* data, size_t length, const char* hostname, UINT16 port,
                            DWORD flags) {
        Impl* self = of(instance);
        if (!self || !data || length == 0 || length > (1u << 20))
            return 0;
        try {
            if (flags & VERIFY_CERT_FLAG_REDIRECT) {
                self->overrideError = RdpError{
                    {ErrorCode::Unsupported, "redirect certificates are not supported"}, RdpErrorKind::Identity, 0};
                return 0;
            }
            std::string pem(reinterpret_cast<const char*>(data), length);  // ensure NUL termination
            rdpCertificate* cert = freerdp_certificate_new_from_pem(pem.c_str());
            if (!cert)
                return 0;
            CertificateInfo info;
            info.host = cstr(hostname);
            info.port = port;
            info.gateway = (flags & VERIFY_CERT_FLAG_GATEWAY) != 0;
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
        if (!self)
            return 0;
        try {
            if (flags & (VERIFY_CERT_FLAG_FP_IS_PEM | VERIFY_CERT_FLAG_GATEWAY | VERIFY_CERT_FLAG_REDIRECT))
                return 0;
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
                                       const char* subject, const char* issuer, const char* newFingerprint, const char*,
                                       const char*, const char*, DWORD flags) {
        Impl* self = of(instance);
        if (!self)
            return 0;
        try {
            if (flags & (VERIFY_CERT_FLAG_FP_IS_PEM | VERIFY_CERT_FLAG_GATEWAY | VERIFY_CERT_FLAG_REDIRECT))
                return 0;
            CertificateInfo info;
            info.host = cstr(host);
            info.port = port;
            info.commonName = cstr(commonName);
            info.subject = cstr(subject);
            info.issuer = cstr(issuer);
            info.fingerprintSha256 = normalizeFingerprint(cstr(newFingerprint));
            info.pin = checkPin(self->params.pinnedCertSha256, info.fingerprintSha256);
            if (info.pin == PinStatus::Match && info.fingerprintSha256.size() == 64) {
                if (self->cb.onCertificate)
                    (void)self->cb.onCertificate(info);
                return 2;
            }
            info.pin = PinStatus::Mismatch;
            if (self->cb.onCertificate)
                (void)self->cb.onCertificate(info);
            self->overrideError =
                RdpError{{ErrorCode::IdentityMismatch, "server certificate changed"}, RdpErrorKind::Identity, 0};
            return 0;
        } catch (...) {
            return 0;
        }
    }

    // Gateway messages: informational ones are accepted (never logged verbatim); a message that
    // demands the user's consent cannot be answered by a headless worker => fail honestly.
    static BOOL cbGatewayMessage(freerdp* instance, UINT32 type, BOOL, BOOL isConsentMandatory, size_t length,
                                 const WCHAR*) {
        Impl* self = of(instance);
        if (!self)
            return FALSE;
        log::info(kLog, "rdp.gateway_message",
                  {{"type", type},
                   {"length", static_cast<std::uint64_t>(length)},
                   {"consent", isConsentMandatory ? true : false}});
        if (isConsentMandatory) {
            self->overrideError = RdpError{
                {ErrorCode::Unsupported, "RDP Gateway requires interactive consent"}, RdpErrorKind::AccessDenied, 0};
            return FALSE;
        }
        return TRUE;
    }

    static int cbLogonErrorInfo(freerdp* instance, UINT32 data, UINT32 type) {
        (void)instance;
        log::info(kLog, "rdp.logon_error_info", {{"data", data}, {"type", type}});
        return 1;
    }

    // ---- paint ----
    static BOOL cbBeginPaint(rdpContext* c) {
        rdpGdi* gdi = c ? c->gdi : nullptr;
        if (!gdi || !gdi->primary || !gdi->primary->hdc || !gdi->primary->hdc->hwnd)
            return FALSE;
        HGDI_WND hwnd = gdi->primary->hdc->hwnd;
        if (!hwnd->invalid)
            return FALSE;
        hwnd->invalid->null = TRUE;
        hwnd->ninvalid = 0;
        return TRUE;
    }

    static BOOL cbEndPaint(rdpContext* c) {
        Impl* self = of(c);
        if (!self)
            return FALSE;
        try {
            self->endPaint();
        } catch (...) {
        }
        return TRUE;
    }

    void endPaint() {
        std::lock_guard pl(paintMu);
        rdpGdi* gdi = ctx->gdi;
        if (!gdi || !gdi->primary || !gdi->primary->hdc || !gdi->primary->hdc->hwnd || !gdi->primary_buffer)
            return;
        HGDI_WND hwnd = gdi->primary->hdc->hwnd;
        if (!hwnd->invalid || hwnd->invalid->null || hwnd->ninvalid <= 0 || !hwnd->cinvalid)
            return;
        if (gdi->width <= 0 || gdi->height <= 0 || !dst.data)
            return;
        const auto w = static_cast<std::uint32_t>(gdi->width), h = static_cast<std::uint32_t>(gdi->height);
        std::uint32_t rects = 0, dropped = 0;
        std::uint64_t pixels = 0;
        if (w == dst.width && h == dst.height) {
            FrameBuffer target = dst;
            if (FrameBuffer fb = sink.beginFrame(); fb.data)
                target = fb;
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
        if (rects)
            sink.frameComplete(FrameInfo{++frameSeq, w, h, rects});
    }

    static BOOL cbDesktopResize(rdpContext* c) {
        Impl* self = of(c);
        if (!self)
            return FALSE;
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
        const std::uint32_t prevW = dst.width, prevH = dst.height;
        {
            std::lock_guard pl(paintMu);
            if (!validDesktopSize(w, h)) {
                overrideError = RdpError{
                    {ErrorCode::ResourceExhausted, "server desktop size out of range"}, RdpErrorKind::Other, 0};
                return false;
            }
            if (!gdi_resize(ctx->gdi, w, h))
                return false;
            if (!acquireDst(w, h))
                return false;
        }
        // A re-activation that keeps the old size while a different one is pending is not the
        // answer to our request yet (servers may deactivate/reactivate more than once).
        const bool unchanged = w == prevW && h == prevH;
        const bool answersPending =
            pendingDisplay && (!unchanged || (pendingDisplay->width == w && pendingDisplay->height == h));
        if (!pendingDisplay || answersPending)
            debouncer.applied();
        if (!unchanged)
            sink.desktopResized(w, h);
        if (answersPending) {
            // The server reacted to our request (possibly with a size of its own choosing).
            PendingDisplay pd = std::move(*pendingDisplay);
            pendingDisplay.reset();
            requestedPlan = std::move(pd.plan);
            DisplayRequestResult r;
            r.applied = pd.width == w && pd.height == h;
            if (!r.applied)
                r.status = fail(ErrorCode::Unavailable, "server applied a different desktop size");
            r.width = w;
            r.height = h;
            if (cb.onDisplayRequestResult)
                cb.onDisplayRequestResult(r);
        }
        refreshCaps();
        updateLayout(true);
        publishCaps();
        return true;
    }

    // Called from the engine loop: a display request the server never answered (§25.4 recovery).
    void checkDisplayTimeout(std::chrono::steady_clock::time_point now) {
        if (!pendingDisplay || now - pendingDisplay->sentAt < kDisplayRequestTimeout)
            return;
        pendingDisplay.reset();
        debouncer.applied();  // allow the next request
        DisplayRequestResult r;
        r.status = fail(ErrorCode::Timeout, "server did not apply the display request");
        r.width = freerdp_settings_get_uint32(settings(), FreeRDP_DesktopWidth);
        r.height = freerdp_settings_get_uint32(settings(), FreeRDP_DesktopHeight);
        log::warn(kLog, "rdp.display_request_timeout", {{"width", r.width}, {"height", r.height}});
        if (cb.onDisplayRequestResult)
            cb.onDisplayRequestResult(r);
        // Recovery attempt: the server may have paused or dropped updates around its failed
        // transition; ask for a full repaint of the size that is still in effect.
        RECTANGLE_16 rect{};
        rect.right = static_cast<UINT16>(std::min<UINT32>(r.width, 0xFFFF));
        rect.bottom = static_cast<UINT16>(std::min<UINT32>(r.height, 0xFFFF));
        if (ctx->update && ctx->update->RefreshRect)
            (void)ctx->update->RefreshRect(ctx, 1, &rect);
    }

    // Validates + sends a monitor layout on the engine thread. `plan` has >= 1 monitors.
    Status sendDisplayLayout(const MonitorPlan& mp, bool force) {
        const auto now = ResizeDebouncer::Clock::now();
        rdpSettings* s = settings();
        const std::uint32_t curW = freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth);
        const std::uint32_t curH = freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight);
        const bool sameArrangement =
            mp.rdp.size() == 1 ? !requestedPlan.has_value() : (requestedPlan && *requestedPlan == mp);
        if (mp.width == curW && mp.height == curH && sameArrangement)
            return fail(ErrorCode::AlreadyExists, "requested layout is already in effect");
        // A rearrangement with an unchanged bounding box is a topology change, not a resize: the
        // area guard does not apply to it.
        const bool topologyChange = mp.width == curW && mp.height == curH;
        if (topologyChange) {
            if (debouncer.outstanding(now))
                return fail(ErrorCode::Unavailable, "a resize is already outstanding");
        } else if (auto st = debouncer.admit(mp.width, mp.height, curW, curH, now, force); !st) {
            return st;
        }
        if (!disp)
            return fail(ErrorCode::Unsupported, "display control not negotiated");
        std::vector<DISPLAY_CONTROL_MONITOR_LAYOUT> ms;
        for (const auto& m : mp.rdp) {
            DISPLAY_CONTROL_MONITOR_LAYOUT d{};
            d.Flags = m.primary ? DISPLAY_CONTROL_MONITOR_PRIMARY : 0;
            d.Left = m.rect.x;
            d.Top = m.rect.y;
            d.Width = static_cast<UINT32>(m.rect.w);
            d.Height = static_cast<UINT32>(m.rect.h);
            d.Orientation = m.rect.h > m.rect.w ? ORIENTATION_PORTRAIT : ORIENTATION_LANDSCAPE;
            d.DesktopScaleFactor = m.scalePercent;
            d.DeviceScaleFactor = m.scalePercent >= 180 ? 180 : (m.scalePercent >= 140 ? 140 : 100);
            ms.push_back(d);
        }
        if (disp->SendMonitorLayout(disp, static_cast<UINT32>(ms.size()), ms.data()) != CHANNEL_RC_OK)
            return fail(ErrorCode::IoError, "display control send failed");
        debouncer.sent(now);
        PendingDisplay pd;
        pd.width = mp.width;
        pd.height = mp.height;
        if (mp.rdp.size() > 1)
            pd.plan = mp;
        pd.sentAt = now;
        pendingDisplay = std::move(pd);
        return {};
    }

    // ---- pointer ----
    static BOOL cbPointerNew(rdpContext* c, rdpPointer* p) {
        auto* rp = reinterpret_cast<RemoteWMPointer*>(p);
        rp->bgra = nullptr;
        if (!c || !c->gdi)
            return FALSE;
        if (p->width == 0 || p->height == 0 || p->width > kMaxPointerDim || p->height > kMaxPointerDim)
            return TRUE;
        const std::size_t size = static_cast<std::size_t>(p->width) * p->height * 4;
        BYTE* buf = static_cast<BYTE*>(calloc(1, size));
        if (!buf)
            return FALSE;
        if (!freerdp_image_copy_from_pointer_data(buf, PIXEL_FORMAT_BGRA32, p->width * 4, 0, 0, p->width, p->height,
                                                  p->xorMaskData, p->lengthXorMask, p->andMaskData, p->lengthAndMask,
                                                  p->xorBpp, &c->gdi->palette)) {
            free(buf);
            return TRUE;  // undecodable shape: keep the session, Set() will report nothing
        }
        rp->bgra = buf;
        return TRUE;
    }
    static void cbPointerFree(rdpContext*, rdpPointer* p) {
        auto* rp = reinterpret_cast<RemoteWMPointer*>(p);
        free(rp->bgra);
        rp->bgra = nullptr;
    }
    static BOOL cbPointerSet(rdpContext* c, rdpPointer* p) {
        Impl* self = of(c);
        auto* rp = reinterpret_cast<RemoteWMPointer*>(p);
        if (!self || !rp->bgra || !self->cb.onPointerShape)
            return TRUE;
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
        if (self && self->cb.onPointerMode)
            self->cb.onPointerMode(PointerMode::Hidden);
        return TRUE;
    }
    static BOOL cbPointerSetDefault(rdpContext* c) {
        Impl* self = of(c);
        if (self && self->cb.onPointerMode)
            self->cb.onPointerMode(PointerMode::SystemDefault);
        return TRUE;
    }
    static BOOL cbPointerSetPosition(rdpContext* c, UINT32 x, UINT32 y) {
        Impl* self = of(c);
        if (self && self->cb.onPointerPosition)
            self->cb.onPointerPosition(x, y);
        return TRUE;
    }

    // ---- channels ----
    static void cbChannelConnected(void* context, const ChannelConnectedEventArgs* e) {
        Impl* self = of(static_cast<rdpContext*>(context));
        if (!self || !e || !e->name)
            return;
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
                clip->ServerFileContentsRequest = cbClipServerFileContentsRequest;
                clip->ServerFileContentsResponse = cbClipServerFileContentsResponse;
                self->clip = clip;
            } else if (std::strcmp(e->name, RAIL_SVC_CHANNEL_NAME) == 0) {
                auto* rail = static_cast<RailClientContext*>(e->pInterface);
                rail->custom = self;
                self->railDefaultHandshake = rail->ServerHandshake;
                self->railDefaultHandshakeEx = rail->ServerHandshakeEx;
                rail->ServerHandshake = cbRailHandshake;
                rail->ServerHandshakeEx = cbRailHandshakeEx;
                rail->ServerExecuteResult = cbRailExecResult;
                rail->ServerSystemParam = cbRailSysParam;
                rail->ServerLocalMoveSize = cbRailLocalMoveSize;
                rail->ServerMinMaxInfo = cbRailMinMax;
                rail->ServerLanguageBarInfo = cbRailLangBar;
                rail->ServerGetAppIdResponse = cbRailAppId;
                rail->ServerGetAppidResponseExtended = cbRailAppIdEx;
                rail->ServerZOrderSync = cbRailZOrderSync;
                rail->ServerCloak = cbRailCloak;
                rail->ServerPowerDisplayRequest = cbRailPower;
                rail->ServerTaskBarInfo = cbRailTaskBar;
                self->rail = rail;
            } else {
                // rdpgfx (software GDI pipeline) and friends are handled by the common handler
                freerdp_client_OnChannelConnectedEventHandler(context, e);
                if (std::strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0) {
                    auto* gfx = static_cast<RdpgfxClientContext*>(e->pInterface);
                    self->gfxOpenedAt = std::chrono::steady_clock::now();
                    self->gfxOpened.store(true);
                    if (gfx && gfx->CapsConfirm != cbGfxCapsConfirm) {
                        self->gfxPrevCapsConfirm = gfx->CapsConfirm;
                        gfx->CapsConfirm = cbGfxCapsConfirm;
                    }
                    // RemoteApp over RDPGFX: window-mapped surfaces are drawn into the desktop surface at their
                    // window's position (the classic path is not accepted by Windows 11 RemoteApp sessions).
                    if (self->plan.remoteApp)
                        static_cast<RdpgfxClientContext*>(e->pInterface)->UpdateWindowFromSurface = cbGfxWindowUpdate;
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
        if (!self || !e || !e->name)
            return;
        try {
            if (std::strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) {
                self->disp = nullptr;
                std::lock_guard lk(self->mu);
                self->caps.dynamicResolution = false;
                self->caps.dispMaxMonitors = 0;
            } else if (std::strcmp(e->name, RAIL_SVC_CHANNEL_NAME) == 0) {
                self->rail = nullptr;
                self->railLost("RemoteApp channel closed");
            } else if (std::strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
                self->clip = nullptr;
                self->clipReady = false;
                self->failClipboardRequests("clipboard channel closed");
                std::lock_guard lk(self->mu);
                self->caps.clipboardText = self->caps.clipboardHtml = self->caps.clipboardImages =
                    self->caps.clipboardFiles = false;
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
        if (!self)
            return CHANNEL_RC_OK;
        {
            std::lock_guard lk(self->mu);
            self->caps.dynamicResolution = true;
            self->caps.dispMaxMonitors = maxMonitors;
            self->caps.dispMaxMonitorArea = static_cast<std::uint64_t>(factorA) * factorB;
        }
        self->post([self] {
            self->updateLayout(true);
            self->publishCaps();
        });
        return CHANNEL_RC_OK;
    }

    // ---- clipboard (§16.5, §25.7): text, HTML Format, images; lazy in both directions ----
    UINT clipSendFormatList() {
        if (!clip)
            return CHANNEL_RC_OK;
        if (localFiles) {
            std::string groupName = kFmtNameFileGroupW, effectName = kFmtNameDropEffect;
            CLIPRDR_FORMAT fmts[2] = {{kLocalFmtFileGroup, groupName.data()}, {kLocalFmtDropEffect, effectName.data()}};
            CLIPRDR_FORMAT_LIST list{};
            list.common.msgType = CB_FORMAT_LIST;
            list.numFormats = 2;
            list.formats = fmts;
            localFiles->announcePending = true;
            return clip->ClientFormatList(clip, &list);
        }
        ClipFormatSet offer;
        {
            std::lock_guard lk(mu);
            offer = localOffer;
            if (localClipSet)
                offer.text = true;
        }
        if (!pngCodecBuilt())
            offer.image = false;
        std::vector<CLIPRDR_FORMAT> fmts;
        std::string htmlName = kFmtNameHtml, pngName = kFmtNamePng;
        if (offer.text)
            fmts.push_back(CLIPRDR_FORMAT{CF_UNICODETEXT, nullptr});
        if (offer.html)
            fmts.push_back(CLIPRDR_FORMAT{kLocalFmtHtml, htmlName.data()});
        if (offer.image) {
            fmts.push_back(CLIPRDR_FORMAT{CF_DIB, nullptr});
            fmts.push_back(CLIPRDR_FORMAT{kLocalFmtPng, pngName.data()});
        }
        CLIPRDR_FORMAT_LIST list{};
        list.common.msgType = CB_FORMAT_LIST;
        list.numFormats = static_cast<UINT32>(fmts.size());
        list.formats = fmts.empty() ? nullptr : fmts.data();
        return clip->ClientFormatList(clip, &list);
    }

    UINT clipRespond(bool ok, std::vector<std::uint8_t>& data) {
        if (!clip)
            return CHANNEL_RC_OK;
        CLIPRDR_FORMAT_DATA_RESPONSE resp{};
        resp.common.msgType = CB_FORMAT_DATA_RESPONSE;
        resp.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
        resp.common.dataLen = ok ? static_cast<UINT32>(data.size()) : 0;
        resp.requestedFormatData = ok ? data.data() : nullptr;
        const UINT rc = clip->ClientFormatDataResponse(clip, &resp);
        wipeBytes(data);
        return rc;
    }

    void deliverRemote(std::uint64_t id, ClipFormat fmt, Result<std::vector<std::uint8_t>> r) {
        if (id == 0)
            return;  // internal request (the server's file list): nobody waits on it
        post([this, id, fmt, r = std::move(r)]() mutable {
            if (cb.onRemoteClipboardData)
                cb.onRemoteClipboardData(id, fmt, std::move(r));
        });
    }
    void pumpRemoteClip() {
        while (clip && clipReady && !remoteInFlight && !remoteQueue.empty()) {
            RemoteClipReq rq = remoteQueue.front();
            remoteQueue.pop_front();
            CLIPRDR_FORMAT_DATA_REQUEST req{};
            req.common.msgType = CB_FORMAT_DATA_REQUEST;
            req.requestedFormatId = rq.formatId;
            if (clip->ClientFormatDataRequest(clip, &req) != CHANNEL_RC_OK) {
                deliverRemote(rq.id, rq.fmt, fail(ErrorCode::IoError, "clipboard request could not be sent"));
                continue;
            }
            remoteInFlight = rq;
            remoteSentAt = std::chrono::steady_clock::now();
        }
    }
    void failClipboardRequests(const char* why) {
        if (remoteInFlight) {
            deliverRemote(remoteInFlight->id, remoteInFlight->fmt, fail(ErrorCode::Unavailable, why));
            remoteInFlight.reset();
        }
        for (const auto& rq : remoteQueue)
            deliverRemote(rq.id, rq.fmt, fail(ErrorCode::Unavailable, why));
        remoteQueue.clear();
        remoteFormats.clear();
        localPending.reset();
        staleRemoteResponses = 0;
        dropLocalFiles();
        failRemoteFiles(why);
        if (remoteHadFiles) {
            remoteHadFiles = false;
            const std::uint64_t serial = ++remoteListSerial;
            post([this, serial] {
                if (cb.onRemoteClipboardFiles)
                    cb.onRemoteClipboardFiles(serial, {}, {});
            });
        }
    }

    // ---- clipboard files (ADR 0012) ----
    void filesEvent(ClipFilesEvent ev) {
        if (!localFiles)
            return;
        const auto id = localFiles->offerId;
        const auto bytes = localFiles->tracker.bytes(), reads = localFiles->tracker.reads();
        const auto touched = localFiles->tracker.touched();
        post([this, id, ev, bytes, reads, touched] {
            if (cb.onClipboardFilesEvent)
                cb.onClipboardFilesEvent(id, ev, bytes, reads, touched);
        });
    }
    void dropLocalFiles() {
        if (!localFiles)
            return;
        filesEvent(ClipFilesEvent::Replaced);
        localFiles.reset();
    }
    void deliverFile(std::uint64_t id, Result<std::vector<std::uint8_t>> r) {
        auto shared = std::make_shared<Result<std::vector<std::uint8_t>>>(std::move(r));
        post([this, id, shared] {
            if (cb.onRemoteFileData)
                cb.onRemoteFileData(id, std::move(*shared));
        });
    }
    void failRemoteFiles(const char* why) {
        if (fileInFlight)
            deliverFile(fileInFlight->id, fail(ErrorCode::Unavailable, why));
        fileInFlight.reset();
        for (const auto& rq : fileQueue)
            deliverFile(rq.id, fail(ErrorCode::Unavailable, why));
        fileQueue.clear();
    }
    bool sendFileRequest(RemoteFileReq& rq) {
        CLIPRDR_FILE_CONTENTS_REQUEST r{};
        r.common.msgType = CB_FILECONTENTS_REQUEST;
        rq.streamId = nextStreamId++;
        r.streamId = rq.streamId;
        r.listIndex = rq.index;
        r.dwFlags = FILECONTENTS_RANGE;
        const std::uint64_t pos = rq.offset + rq.buf.size();
        r.nPositionLow = static_cast<UINT32>(pos);
        r.nPositionHigh = static_cast<UINT32>(pos >> 32);
        r.cbRequested = rq.length - static_cast<UINT32>(rq.buf.size());
        r.haveClipDataId = FALSE;
        fileSentAt = std::chrono::steady_clock::now();
        return clip && clip->ClientFileContentsRequest && clip->ClientFileContentsRequest(clip, &r) == CHANNEL_RC_OK;
    }
    void pumpRemoteFiles() {
        while (clip && clipReady && !fileInFlight && !fileQueue.empty()) {
            RemoteFileReq rq = std::move(fileQueue.front());
            fileQueue.pop_front();
            if (rq.list != remoteListSerial || !remoteHadFiles) {
                deliverFile(rq.id, fail(ErrorCode::Unavailable, "remote clipboard changed"));
                continue;
            }
            if (!sendFileRequest(rq)) {
                deliverFile(rq.id, fail(ErrorCode::IoError, "file request could not be sent"));
                continue;
            }
            fileInFlight = std::move(rq);
        }
    }
    // Engine thread: setClipboardFiles().
    void offerFiles(std::uint64_t offerId, std::vector<ClipFileEntry> entries, std::shared_ptr<ClipFileSource> source) {
        dropLocalFiles();
        {
            std::lock_guard lk(mu);
            wipeBytes(localClipUtf16);
            localClipSet = false;
            localOffer = {};
        }
        LocalFiles lf;
        lf.offerId = offerId;
        std::vector<std::uint64_t> sizes;
        std::vector<bool> dirs;
        for (const auto& e : entries) {
            sizes.push_back(e.directory ? 0 : e.size);
            dirs.push_back(e.directory);
        }
        lf.tracker = FileServeTracker(std::move(sizes), std::move(dirs));
        lf.entries = std::move(entries);
        lf.source = std::move(source);
        localFiles = std::move(lf);
        if (clipSendFormatList() != CHANNEL_RC_OK) {
            filesEvent(ClipFilesEvent::AnnounceFailed);
            localFiles.reset();
        }
    }
    // Engine thread: requestRemoteFile().
    void queueRemoteFile(std::uint64_t id, std::uint64_t listSerial, std::uint32_t index, std::uint64_t offset,
                         std::uint32_t length) {
        if (fileQueue.size() >= 64) {
            deliverFile(id, fail(ErrorCode::ResourceExhausted, "too many pending file reads"));
            return;
        }
        RemoteFileReq rq;
        rq.id = id;
        rq.list = listSerial;
        rq.index = index;
        rq.offset = offset;
        rq.length = length;
        rq.buf.reserve(length);
        fileQueue.push_back(std::move(rq));
        pumpRemoteFiles();
    }
    static UINT cbClipServerFileContentsRequest(CliprdrClientContext* clip, const CLIPRDR_FILE_CONTENTS_REQUEST* req) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !req)
            return CHANNEL_RC_OK;
        CLIPRDR_FILE_CONTENTS_RESPONSE resp{};
        resp.common.msgType = CB_FILECONTENTS_RESPONSE;
        resp.streamId = req->streamId;
        auto failed = [&] {
            resp.common.msgFlags = CB_RESPONSE_FAIL;
            return clip->ClientFileContentsResponse(clip, &resp);
        };
        try {
            if (!self->localFiles || req->listIndex >= self->localFiles->entries.size())
                return failed();
            auto& lf = *self->localFiles;
            const ClipFileEntry& e = lf.entries[req->listIndex];
            bool touchedNow = false;
            std::vector<std::uint8_t> buf;
            if (req->dwFlags & FILECONTENTS_SIZE) {
                const std::uint64_t size = e.directory ? 0 : e.size;
                buf.resize(8);
                for (int i = 0; i < 8; ++i)
                    buf[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(size >> (8 * i));
                touchedNow = lf.tracker.sized(req->listIndex);
            } else if (req->dwFlags & FILECONTENTS_RANGE) {
                if (e.directory || !lf.source)
                    return failed();
                const std::uint64_t offset = (static_cast<std::uint64_t>(req->nPositionHigh) << 32) | req->nPositionLow;
                auto r = clampFileRange(e.size, offset, req->cbRequested);
                if (!r)
                    return failed();
                buf.resize(r->length);
                if (r->length)
                    if (auto st = lf.source->read(req->listIndex, r->offset, buf); !st) {
                        log::warn(kLog, "rdp.clipboard_file_read_failed",
                                  {{"code", remotewm::toString(st.error().code)}});
                        return failed();
                    }
                touchedNow = lf.tracker.served(req->listIndex, r->offset, r->length);
            } else {
                return failed();
            }
            resp.common.msgFlags = CB_RESPONSE_OK;
            resp.common.dataLen = static_cast<UINT32>(4 + buf.size());
            resp.cbRequested = static_cast<UINT32>(buf.size());
            resp.requestedData = buf.data();
            const UINT rc = clip->ClientFileContentsResponse(clip, &resp);
            const auto now = std::chrono::steady_clock::now();
            if (touchedNow || now - lf.lastProgress > std::chrono::milliseconds(100)) {
                lf.lastProgress = now;
                self->filesEvent(ClipFilesEvent::Progress);
            }
            return rc;
        } catch (...) {
            return failed();
        }
    }
    static UINT cbClipServerFileContentsResponse(CliprdrClientContext* clip,
                                                 const CLIPRDR_FILE_CONTENTS_RESPONSE* resp) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !resp || !self->fileInFlight || resp->streamId != self->fileInFlight->streamId)
            return CHANNEL_RC_OK;
        try {
            auto& rq = *self->fileInFlight;
            if (!(resp->common.msgFlags & CB_RESPONSE_OK)) {
                self->deliverFile(rq.id, fail(ErrorCode::IoError, "the server could not read the file"));
                self->fileInFlight.reset();
                self->pumpRemoteFiles();
                return CHANNEL_RC_OK;
            }
            const std::size_t want = rq.length - rq.buf.size();
            const std::size_t got = resp->requestedData ? std::min<std::size_t>(resp->cbRequested, want) : 0;
            if (resp->cbRequested > want)
                log::warn(kLog, "rdp.clipboard_file_oversized_answer",
                          {{"bytes", static_cast<std::uint64_t>(resp->cbRequested)}});
            rq.buf.insert(rq.buf.end(), resp->requestedData, resp->requestedData + got);
            if (got == 0 || rq.buf.size() == rq.length) {
                self->deliverFile(rq.id, std::move(rq.buf));
                self->fileInFlight.reset();
            } else if (!self->sendFileRequest(rq)) {  // a short answer: ask for the rest
                self->deliverFile(rq.id, fail(ErrorCode::IoError, "file request could not be sent"));
                self->fileInFlight.reset();
            }
            self->pumpRemoteFiles();
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    // Engine loop: nobody may wait forever on the other side of a clipboard exchange.
    void checkClipboardTimeouts(std::chrono::steady_clock::time_point now) {
        if (remoteInFlight && now - remoteSentAt >= kRemoteClipboardAnswerTimeout) {
            deliverRemote(remoteInFlight->id, remoteInFlight->fmt,
                          fail(ErrorCode::Timeout, "remote did not deliver clipboard data"));
            remoteInFlight.reset();
            ++staleRemoteResponses;  // its answer may still arrive: must not be matched to the next request
            pumpRemoteClip();
        }
        if (fileInFlight && now - fileSentAt >= kRemoteClipboardAnswerTimeout) {
            deliverFile(fileInFlight->id, fail(ErrorCode::Timeout, "remote did not deliver file data"));
            fileInFlight.reset();  // a late answer carries an old stream id and is ignored
            pumpRemoteFiles();
        }
        if (localPending && now - localPending->at >= kLocalClipboardAnswerTimeout) {
            localPending.reset();
            std::vector<std::uint8_t> none;
            (void)clipRespond(false, none);
        }
    }

    static UINT cbClipMonitorReady(CliprdrClientContext* clip, const CLIPRDR_MONITOR_READY*) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self)
            return CHANNEL_RC_OK;
        CLIPRDR_GENERAL_CAPABILITY_SET general{};
        general.capabilitySetType = CB_CAPSTYPE_GENERAL;
        general.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
        general.version = CB_CAPS_VERSION_2;
        // File streams (ADR 0012): FileGroupDescriptorW without local paths, 64-bit offsets.
        general.generalFlags = CB_USE_LONG_FORMAT_NAMES | CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS |
                               CB_HUGE_FILE_SUPPORT_ENABLED;
        CLIPRDR_CAPABILITIES capsPdu{};
        capsPdu.cCapabilitiesSets = 1;
        capsPdu.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&general);
        UINT rc = clip->ClientCapabilities(clip, &capsPdu);
        if (rc != CHANNEL_RC_OK)
            return rc;
        self->clipReady = true;
        {
            std::lock_guard lk(self->mu);
            self->caps.clipboardText = true;
            self->caps.clipboardHtml = true;  // a registered format: any cliprdr peer can carry it
            self->caps.clipboardImages = pngCodecBuilt();
            self->caps.clipboardFiles = (self->serverClipFlags & CB_STREAM_FILECLIP_ENABLED) != 0;
        }
        self->post([self] { self->publishCaps(); });
        return self->clipSendFormatList();
    }
    static UINT cbClipServerCaps(CliprdrClientContext* clip, const CLIPRDR_CAPABILITIES* caps) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !caps || !caps->capabilitySets)
            return CHANNEL_RC_OK;
        const auto* set = reinterpret_cast<const BYTE*>(caps->capabilitySets);
        for (UINT32 i = 0; i < std::min<UINT32>(caps->cCapabilitiesSets, 8); ++i) {
            const auto* cs = reinterpret_cast<const CLIPRDR_CAPABILITY_SET*>(set);
            if (cs->capabilitySetType == CB_CAPSTYPE_GENERAL) {
                self->serverClipFlags = reinterpret_cast<const CLIPRDR_GENERAL_CAPABILITY_SET*>(cs)->generalFlags;
                break;
            }
            set += sizeof(CLIPRDR_GENERAL_CAPABILITY_SET);
        }
        if (self->clipReady) {
            {
                std::lock_guard lk(self->mu);
                self->caps.clipboardFiles = (self->serverClipFlags & CB_STREAM_FILECLIP_ENABLED) != 0;
            }
            self->post([self] { self->publishCaps(); });
        }
        return CHANNEL_RC_OK;
    }

    static UINT cbClipServerFormatList(CliprdrClientContext* clip, const CLIPRDR_FORMAT_LIST* list) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !list)
            return CHANNEL_RC_OK;
        try {
            // New remote clipboard content: queued requests refer to the old one.
            for (const auto& rq : self->remoteQueue)
                self->deliverRemote(rq.id, rq.fmt, fail(ErrorCode::Unavailable, "remote clipboard changed"));
            self->remoteQueue.clear();
            self->remoteFormats.clear();
            const UINT32 n = list->formats ? std::min<UINT32>(list->numFormats, 256) : 0;
            bool dib = false;
            UINT32 pngId = 0, fileGroupId = 0;
            // Our files are no longer on the remote clipboard; queued file reads refer to the old list.
            self->dropLocalFiles();
            self->failRemoteFiles("remote clipboard changed");
            for (UINT32 i = 0; i < n; ++i) {
                const CLIPRDR_FORMAT& f = list->formats[i];
                const char* name = f.formatName;
                if (name && std::strcmp(name, kFmtNameFileGroupW) == 0)
                    fileGroupId = f.formatId;
                if (f.formatId == CF_UNICODETEXT)
                    self->remoteFormats[ClipFormat::Text] = {CF_UNICODETEXT, false};
                else if (f.formatId == CF_DIB)
                    dib = true;
                else if (name && std::strcmp(name, kFmtNameHtml) == 0)
                    self->remoteFormats[ClipFormat::Html] = {f.formatId, false};
                else if (name && !pngId &&
                         (std::strcmp(name, kFmtNamePng) == 0 || std::strcmp(name, kFmtNamePngMime) == 0))
                    pngId = f.formatId;
            }
            if (pngCodecBuilt()) {
                if (pngId)
                    self->remoteFormats[ClipFormat::Png] = {pngId, true};
                else if (dib)
                    self->remoteFormats[ClipFormat::Png] = {CF_DIB, false};
            }
            ClipFormatSet set;
            set.text = self->remoteFormats.contains(ClipFormat::Text);
            set.html = self->remoteFormats.contains(ClipFormat::Html);
            set.image = self->remoteFormats.contains(ClipFormat::Png);
            CLIPRDR_FORMAT_LIST_RESPONSE resp{};
            resp.common.msgType = CB_FORMAT_LIST_RESPONSE;
            resp.common.msgFlags = CB_RESPONSE_OK;
            const UINT rc = clip->ClientFormatListResponse(clip, &resp);
            self->post([self, set] {
                if (self->cb.onRemoteClipboardFormats)
                    self->cb.onRemoteClipboardFormats(set);
            });
            // Files on the server's clipboard: fetch the descriptor list now (metadata only; content stays lazy).
            if (fileGroupId && (self->serverClipFlags & CB_STREAM_FILECLIP_ENABLED)) {
                self->remoteQueue.push_back(RemoteClipReq{0, ClipFormat::Text, fileGroupId, false, true});
                self->pumpRemoteClip();
            } else if (self->remoteHadFiles) {
                self->remoteHadFiles = false;
                const std::uint64_t serial = ++self->remoteListSerial;
                self->post([self, serial] {
                    if (self->cb.onRemoteClipboardFiles)
                        self->cb.onRemoteClipboardFiles(serial, {}, {});
                });
            }
            return rc;
        } catch (...) {
            return CHANNEL_RC_OK;
        }
    }
    static UINT cbClipServerFormatListResponse(CliprdrClientContext* clip, const CLIPRDR_FORMAT_LIST_RESPONSE* resp) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !resp || !self->localFiles || !self->localFiles->announcePending)
            return CHANNEL_RC_OK;
        self->localFiles->announcePending = false;
        const bool ok = (resp->common.msgFlags & CB_RESPONSE_OK) != 0;
        self->filesEvent(ok ? ClipFilesEvent::Announced : ClipFilesEvent::AnnounceFailed);
        if (!ok)
            self->localFiles.reset();
        return CHANNEL_RC_OK;
    }
    static UINT cbClipServerFormatDataRequest(CliprdrClientContext* clip, const CLIPRDR_FORMAT_DATA_REQUEST* req) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !req)
            return CHANNEL_RC_OK;
        try {
            std::vector<std::uint8_t> data;
            const UINT32 id = req->requestedFormatId;
            if (self->localFiles) {  // only the file formats are on offer
                if (id == kLocalFmtFileGroup) {
                    auto list = encodeFileGroupDescriptor(self->localFiles->entries);
                    if (!list)
                        return self->clipRespond(false, data);
                    self->filesEvent(ClipFilesEvent::ListRequested);
                    return self->clipRespond(true, *list);
                }
                if (id == kLocalFmtDropEffect) {
                    data = {static_cast<std::uint8_t>(kDropEffectCopy), 0, 0, 0};
                    return self->clipRespond(true, data);
                }
                return self->clipRespond(false, data);
            }
            ClipFormatSet offer;
            {
                std::lock_guard lk(self->mu);
                if (id == CF_UNICODETEXT && self->localClipSet)
                    data = self->localClipUtf16;
                offer = self->localOffer;
            }
            if (!data.empty())
                return self->clipRespond(true, data);
            std::optional<ClipFormat> fmt;
            if (id == CF_UNICODETEXT)
                fmt = ClipFormat::Text;
            else if (id == kLocalFmtHtml)
                fmt = ClipFormat::Html;
            else if (id == CF_DIB || id == kLocalFmtPng)
                fmt = ClipFormat::Png;
            if (!fmt || !offer.has(*fmt) || !self->cb.onLocalClipboardRequest ||
                (*fmt == ClipFormat::Png && !pngCodecBuilt()))
                return self->clipRespond(false, data);
            if (self->localPending)
                (void)self->clipRespond(false, data);  // protocol is serial; never leave one unanswered
            LocalClipReq lr;
            lr.id = ++self->nextClipId;
            lr.formatId = id;
            lr.fmt = *fmt;
            lr.at = std::chrono::steady_clock::now();
            self->localPending = lr;
            self->post([self, lr] {
                if (self->cb.onLocalClipboardRequest)
                    self->cb.onLocalClipboardRequest(lr.id, lr.fmt);
            });
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    // Engine thread: the host answered onLocalClipboardRequest.
    void answerLocalClip(std::uint64_t id, Result<std::vector<std::uint8_t>> data) {
        if (!localPending || localPending->id != id) {
            if (data)
                wipeBytes(*data);
            return;  // timed out / superseded
        }
        const LocalClipReq lr = *localPending;
        localPending.reset();
        Result<std::vector<std::uint8_t>> wire = fail(ErrorCode::Unavailable, "no data");
        if (data) {
            const std::string_view sv(reinterpret_cast<const char*>(data->data()), data->size());
            switch (lr.fmt) {
                case ClipFormat::Text:
                    wire = utf8ToClipboardUtf16(sv, params.clipboardCapBytes);
                    break;
                case ClipFormat::Html:
                    wire = htmlToClipboardHtmlFormat(sv, params.clipboardCapBytes);
                    break;
                case ClipFormat::Png: {
                    if (data->size() > params.clipboardImageCapBytes) {
                        wire = fail(ErrorCode::ResourceExhausted, "image exceeds clipboard cap");
                        break;
                    }
                    auto img = pngToBgra(*data);  // decode + re-encode: never forward unparsed bytes
                    if (!img)
                        wire = std::unexpected(img.error());
                    else
                        wire = lr.formatId == CF_DIB ? bgraToDib(*img, kMaxRawClipboardImage)
                                                     : bgraToPng(*img, params.clipboardImageCapBytes);
                    break;
                }
            }
            wipeBytes(*data);
        }
        if (!wire)
            log::info(kLog, "rdp.clipboard_not_provided", {{"code", remotewm::toString(wire.error().code)}});
        std::vector<std::uint8_t> none;
        (void)clipRespond(wire.has_value(), wire ? *wire : none);
    }

    static UINT cbClipServerFormatDataResponse(CliprdrClientContext* clip, const CLIPRDR_FORMAT_DATA_RESPONSE* resp) {
        Impl* self = clip ? static_cast<Impl*>(clip->custom) : nullptr;
        if (!self || !resp)
            return CHANNEL_RC_OK;
        try {
            if (self->staleRemoteResponses > 0 && !self->remoteInFlight) {
                --self->staleRemoteResponses;
                return CHANNEL_RC_OK;
            }
            if (!self->remoteInFlight)
                return CHANNEL_RC_OK;  // unsolicited
            if (self->staleRemoteResponses > 0) {
                // This answer belongs to a request we already gave up on; the in-flight one is next.
                --self->staleRemoteResponses;
                return CHANNEL_RC_OK;
            }
            const RemoteClipReq rq = *self->remoteInFlight;
            self->remoteInFlight.reset();
            if (rq.fileList) {
                Result<std::vector<ClipFileEntry>> files =
                    fail(ErrorCode::Unavailable, "the server did not deliver its file list");
                if ((resp->common.msgFlags & CB_RESPONSE_OK) && resp->requestedFormatData)
                    files = decodeFileGroupDescriptor(
                        std::span<const std::uint8_t>(resp->requestedFormatData, resp->common.dataLen));
                const std::uint64_t serial = ++self->remoteListSerial;
                self->remoteHadFiles = files.has_value() && !files->empty();
                auto shared = std::make_shared<Result<std::vector<ClipFileEntry>>>(std::move(files));
                self->post([self, serial, shared] {
                    if (!self->cb.onRemoteClipboardFiles)
                        return;
                    if (*shared)
                        self->cb.onRemoteClipboardFiles(serial, std::move(**shared), {});
                    else
                        self->cb.onRemoteClipboardFiles(serial, {}, shared->error().message);
                });
                self->pumpRemoteClip();
                return CHANNEL_RC_OK;
            }
            Result<std::vector<std::uint8_t>> out = fail(ErrorCode::Unavailable, "remote clipboard data unavailable");
            const std::size_t len = resp->common.dataLen;
            if ((resp->common.msgFlags & CB_RESPONSE_OK) && resp->requestedFormatData) {
                const std::span<const std::uint8_t> in(resp->requestedFormatData, len);
                auto fromString = [](Result<std::string> s) -> Result<std::vector<std::uint8_t>> {
                    if (!s)
                        return std::unexpected(s.error());
                    return std::vector<std::uint8_t>(s->begin(), s->end());
                };
                switch (rq.fmt) {
                    case ClipFormat::Text:
                        if (len > self->params.clipboardCapBytes)
                            out = fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
                        else
                            out = fromString(clipboardUtf16ToUtf8(in, self->params.clipboardCapBytes));
                        break;
                    case ClipFormat::Html:
                        if (len > self->params.clipboardCapBytes)
                            out = fail(ErrorCode::ResourceExhausted, "clipboard HTML exceeds cap");
                        else
                            out = fromString(clipboardHtmlFormatToHtml(in, self->params.clipboardCapBytes));
                        break;
                    case ClipFormat::Png: {
                        if (len > kMaxRawClipboardImage) {
                            out = fail(ErrorCode::ResourceExhausted, "clipboard image exceeds cap");
                            break;
                        }
                        auto img = rq.png ? pngToBgra(in) : dibToBgra(in);
                        if (!img)
                            out = std::unexpected(img.error());
                        else
                            out = bgraToPng(*img, self->params.clipboardImageCapBytes);
                        break;
                    }
                }
            }
            if (!out)
                log::info(kLog, "rdp.clipboard_fetch_failed",
                          {{"code", remotewm::toString(out.error().code)}, {"bytes", static_cast<std::uint64_t>(len)}});
            self->deliverRemote(rq.id, rq.fmt, std::move(out));
            self->pumpRemoteClip();
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }

    // ---- RemoteApp (RAIL, MS-RDPERP; ADR 0011) ----
    void setRailState(RailState st, const std::string& detail) {
        if (st == railState && st != RailState::Refused)
            return;
        railState = st;
        {
            std::lock_guard lk(mu);
            caps.remoteApp = st == RailState::Active;
        }
        log::info(kLog, "rdp.rail_state",
                  {{"state", toString(st)}, {"detail", detail}, {"server_build", railServerBuild}});
        if (cb.onRailState)
            cb.onRailState(st, detail, railServerBuild);
        publishCaps();
    }
    void emitRail(std::vector<RailChange> cs) {
        if (cs.empty())
            return;
        // Windows 11 sends Execute Result only on failure: a new top-level window answers the oldest pending
        // launch (and, for the initial program, completes the negotiation).
        for (const RailChange& c : cs) {
            if (c.kind == RailChangeKind::Added && c.view.role == RailRole::TopLevel)
                railExecSucceeded();
            if (c.kind == RailChangeKind::Removed)
                railDropPixels(c.view.id);
        }
        if (cb.onRailWindows)
            cb.onRailWindows(cs);
    }
    void railExecSucceeded() {
        if (railState == RailState::Negotiating) {
            railInitialPending = false;
            setRailState(RailState::Active, "RemoteApp running");
        }
        if (railExecs.empty())
            return;
        const RailPendingExec e = railExecs.front();
        railExecs.pop_front();
        log::info(kLog, "rdp.rail_exec_assumed_ok", {{"request", e.id}});
        if (cb.onRailExecResult)
            cb.onRailExecResult(e.id, rail::kExecOk, 0);
    }
    void railLost(const char* why) {
        emitRail(railTracker.clear());
        railExecs.clear();
        railIconCache.clear();
        railBigIcon.clear();
        if (railState == RailState::Active || railState == RailState::Negotiating)
            setRailState(RailState::Refused, why);
    }
    // Engine loop: no handshake in time => the server does not serve RemoteApps to us.
    void checkRailTimeout(std::chrono::steady_clock::time_point now) {
        if (railState != RailState::Negotiating)
            return;
        if (now - connectedAt < std::chrono::milliseconds(params.railHandshakeTimeoutMs))
            return;
        setRailState(RailState::Refused, rail ? "the server opened the RemoteApp channel but never sent its handshake"
                                              : "the server did not open the RemoteApp channel");
    }
    static Impl* railSelf(RailClientContext* r) { return r ? static_cast<Impl*>(r->custom) : nullptr; }
    static std::string fromWide(const WCHAR* w, std::size_t chars) {
        if (!w || chars == 0)
            return {};
        const auto* b = reinterpret_cast<const std::uint8_t*>(w);
        auto r = clipboardUtf16ToUtf8(std::span<const std::uint8_t>(b, chars * 2), 4096);
        return r ? *r : std::string();
    }
    static std::string fromRailString(const RAIL_UNICODE_STRING& s) { return fromWide(s.string, s.length / 2); }

    // Handshake / HandshakeEx: answered with the client handshake (overriding the default means sending it
    // ourselves), then our start sequence: client status, system parameters, the initial program.
    // FreeRDP's default handshake handler (called first by our callbacks) answers with the client handshake and
    // client status. Then the standard start sequence (client_rail_server_start_cmd: status, language bar hidden,
    // system parameters, Execute of the initial program) - the sequence Windows accepts from xfreerdp. Windows ends
    // a RemoteApp session that runs no program, so core always names an initial one.
    UINT railStart(std::uint32_t build) {
        railServerBuild = build;
        if (!rail)
            return CHANNEL_RC_OK;
        if (params.railInitialProgram.empty()) {
            setRailState(RailState::Active, "RemoteApp handshake done (no initial program)");
            return CHANNEL_RC_OK;
        }
        if (auto st = validateRailExec(
                {params.railInitialProgram, params.railInitialWorkingDir, params.railInitialArguments});
            !st) {
            setRailState(RailState::Refused, "initial RemoteApp is invalid: " + st.error().message);
            return CHANNEL_RC_OK;
        }
        rdpSettings* st = settings();
        (void)freerdp_settings_set_string(st, FreeRDP_RemoteApplicationProgram, params.railInitialProgram.c_str());
        (void)freerdp_settings_set_string(
            st, FreeRDP_ShellWorkingDirectory,
            params.railInitialWorkingDir.empty() ? nullptr : params.railInitialWorkingDir.c_str());
        (void)freerdp_settings_set_string(
            st, FreeRDP_RemoteApplicationCmdLine,
            params.railInitialArguments.empty() ? nullptr : params.railInitialArguments.c_str());
        (void)freerdp_settings_set_string(st, FreeRDP_RemoteApplicationFile, nullptr);
        railInitialPending = true;
        railExecs.push_back({0, params.railInitialProgram});
        const UINT rc = client_rail_server_start_cmd(rail);
        log::info(kLog, "rdp.rail_start", {{"rc", rc}, {"build", build}});
        if (rc != CHANNEL_RC_OK) {
            railInitialPending = false;
            railExecs.clear();
            setRailState(RailState::Refused, "RemoteApp start sequence failed (" + std::to_string(rc) + ")");
        }
        return CHANNEL_RC_OK;
    }
    static UINT cbRailHandshake(RailClientContext* r, const RAIL_HANDSHAKE_ORDER* h) {
        Impl* self = railSelf(r);
        if (!self || !h)
            return CHANNEL_RC_OK;
        try {
            if (self->railDefaultHandshake)
                if (const UINT rc = self->railDefaultHandshake(r, h); rc != CHANNEL_RC_OK)
                    return rc;
            return self->railStart(h->buildNumber);
        } catch (...) {
            return CHANNEL_RC_OK;
        }
    }
    static UINT cbRailHandshakeEx(RailClientContext* r, const RAIL_HANDSHAKE_EX_ORDER* h) {
        Impl* self = railSelf(r);
        if (!self || !h)
            return CHANNEL_RC_OK;
        try {
            if (self->railDefaultHandshakeEx)
                if (const UINT rc = self->railDefaultHandshakeEx(r, h); rc != CHANNEL_RC_OK)
                    return rc;
            return self->railStart(h->buildNumber);
        } catch (...) {
            return CHANNEL_RC_OK;
        }
    }
    Status doRailExec(std::uint64_t id, const RailExec& e) {
        if (auto st = validateRailExec(e); !st)
            return st;
        if (!rail)
            return fail(ErrorCode::Unavailable, "RemoteApp channel not open");
        if (railExecs.size() >= 32)
            return fail(ErrorCode::ResourceExhausted, "too many RemoteApp launches pending");
        RAIL_EXEC_ORDER ex{};
        ex.flags = e.workingDir.find('%') != std::string::npos ? TS_RAIL_EXEC_FLAG_EXPAND_WORKINGDIRECTORY : 0;
        ex.RemoteApplicationProgram = e.program.c_str();
        ex.RemoteApplicationWorkingDir = e.workingDir.empty() ? nullptr : e.workingDir.c_str();
        ex.RemoteApplicationArguments = e.arguments.empty() ? nullptr : e.arguments.c_str();
        if (rail->ClientExecute(rail, &ex) != CHANNEL_RC_OK)
            return fail(ErrorCode::IoError, "RemoteApp request could not be sent");
        railExecs.push_back({id, e.program});
        log::info(kLog, "rdp.rail_exec", {{"request", id}, {"alias", e.program.starts_with("||")}});
        return {};
    }
    static UINT cbRailExecResult(RailClientContext* r, const RAIL_EXEC_RESULT_ORDER* res) {
        Impl* self = railSelf(r);
        if (!self || !res)
            return CHANNEL_RC_OK;
        try {
            self->railExecResult(*res);
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    void railExecResult(const RAIL_EXEC_RESULT_ORDER& res) {
        const std::string exe = fromRailString(res.exeOrFile);
        // Results come back in request order; the program name confirms the pairing when the server echoes it.
        std::optional<RailPendingExec> match;
        for (auto it = railExecs.begin(); it != railExecs.end(); ++it)
            if (!exe.empty() && it->program == exe) {
                match = *it;
                railExecs.erase(it);
                break;
            }
        if (!match && !railExecs.empty()) {
            match = railExecs.front();
            railExecs.pop_front();
        }
        log::info(kLog, "rdp.rail_exec_result",
                  {{"result", res.execResult}, {"raw", res.rawResult}, {"matched", match.has_value()}});
        if (!match)
            return;
        if (match->id == 0 && railInitialPending) {
            railInitialPending = false;
            const auto code = res.execResult;
            if (code == rail::kExecHookNotLoaded || code == rail::kExecNotInAllowList ||
                code == rail::kExecDecodeFailed)
                setRailState(RailState::Refused, railExecResultText(code, res.rawResult));
            else
                setRailState(RailState::Active, "RemoteApp handshake done");
        }
        if (cb.onRailExecResult)
            cb.onRailExecResult(match->id, res.execResult, res.rawResult);
    }
    static UINT cbRailSysParam(RailClientContext*, const RAIL_SYSPARAM_ORDER*) { return CHANNEL_RC_OK; }
    static UINT cbRailLocalMoveSize(RailClientContext*, const RAIL_LOCALMOVESIZE_ORDER*) { return CHANNEL_RC_OK; }
    static UINT cbRailMinMax(RailClientContext* r, const RAIL_MINMAXINFO_ORDER* m) {
        Impl* self = railSelf(r);
        if (!self || !m)
            return CHANNEL_RC_OK;
        try {
            self->emitRail(self->railTracker.setMinMax(m->windowId, m->minTrackWidth, m->minTrackHeight,
                                                       m->maxTrackWidth, m->maxTrackHeight));
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    static UINT cbRailLangBar(RailClientContext*, const RAIL_LANGBAR_INFO_ORDER*) { return CHANNEL_RC_OK; }
    static UINT cbRailAppId(RailClientContext* r, const RAIL_GET_APPID_RESP_ORDER* a) {
        Impl* self = railSelf(r);
        if (!self || !a)
            return CHANNEL_RC_OK;
        try {
            std::size_t n = 0;
            while (n < 260 && a->applicationId[n])
                ++n;
            self->emitRail(self->railTracker.setAppId(a->windowId, fromWide(a->applicationId, n)));
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    static UINT cbRailAppIdEx(RailClientContext* r, const RAIL_GET_APPID_RESP_EX* a) {
        Impl* self = railSelf(r);
        if (!self || !a)
            return CHANNEL_RC_OK;
        try {
            const std::size_t max = 520 / sizeof(WCHAR);
            std::size_t n = 0, m = 0;
            while (n < max && a->applicationID[n])
                ++n;
            while (m < max && a->processImageName[m])
                ++m;
            // Prefer the executable path (stable across Store packaging); fall back to the AppUserModelID.
            std::string id = fromWide(a->processImageName, m);
            const std::string aumid = fromWide(a->applicationID, n);
            if (!aumid.empty() && aumid.find('!') != std::string::npos)
                id = aumid;
            if (id.empty())
                id = aumid;
            self->emitRail(self->railTracker.setAppId(a->windowID, id));
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    static UINT cbRailZOrderSync(RailClientContext*, const RAIL_ZORDER_SYNC*) { return CHANNEL_RC_OK; }
    static UINT cbRailCloak(RailClientContext*, const RAIL_CLOAK*) { return CHANNEL_RC_OK; }
    static UINT cbRailPower(RailClientContext*, const RAIL_POWER_DISPLAY_REQUEST*) { return CHANNEL_RC_OK; }
    static UINT cbRailTaskBar(RailClientContext*, const RAIL_TASKBAR_INFO_ORDER*) { return CHANNEL_RC_OK; }

    // ---- RDPGFX window-mapped surfaces (RemoteApp) ----
    static UINT cbGfxCapsConfirm(RdpgfxClientContext* gfx, const RDPGFX_CAPS_CONFIRM_PDU* pdu) {
        rdpGdi* gdi = gfx ? static_cast<rdpGdi*>(gfx->custom) : nullptr;
        Impl* self = gdi ? of(gdi->context) : nullptr;
        if (!self)
            return CHANNEL_RC_OK;
        self->gfxConfirmed.store(true);
        if (pdu && pdu->capsSet)
            log::info(kLog, "rdp.gfx_caps_confirm",
                      {{"version", static_cast<std::uint64_t>(pdu->capsSet->version)},
                       {"flags", static_cast<std::uint64_t>(pdu->capsSet->flags)},
                       {"h264_offered", self->plan.gfxH264}});
        return self->gfxPrevCapsConfirm ? self->gfxPrevCapsConfirm(gfx, pdu) : CHANNEL_RC_OK;
    }

    // FreeRDP last error -> RdpError, with capability refusals (non-retryable) recognised first.
    RdpError mapDisconnect(UINT32 code) {
        GfxNegotiation g;
        g.channelOpened = gfxOpened.load();
        g.capsConfirmed = gfxConfirmed.load();
        g.offeredH264 = plan.gfx && plan.gfxH264;
        g.h264Available = RdpEngine::h264Support().available();
        if (g.channelOpened) {
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - gfxOpenedAt)
                    .count();
            g.msSinceChannelOpen = static_cast<std::uint32_t>(std::clamp<long long>(ms, 0, 0x7fffffff));
        }
        if (auto r = classifyCapabilityRefusal(code, g)) {
            log::warn(kLog, "rdp.capability_refused",
                      {{"code", static_cast<std::uint64_t>(code)},
                       {"gfx_confirmed", g.capsConfirmed},
                       {"ms_after_gfx_open", static_cast<std::uint64_t>(g.msSinceChannelOpen)},
                       {"h264_offered", g.offeredH264}});
            return *r;
        }
        return mapFreeRdpError(code);
    }

    static UINT cbGfxWindowUpdate(RdpgfxClientContext* gfx, gdiGfxSurface* surface) {
        rdpGdi* gdi = gfx ? static_cast<rdpGdi*>(gfx->custom) : nullptr;
        Impl* self = gdi ? of(gdi->context) : nullptr;
        if (!self || !surface)
            return CHANNEL_RC_OK;
        try {
            self->gfxWindowUpdate(gdi, surface);
        } catch (...) {
        }
        region16_clear(&surface->invalidRegion);
        return CHANNEL_RC_OK;
    }
    void gfxWindowUpdate(rdpGdi* gdi, gdiGfxSurface* surface) {
        if (gdi->suppressOutput || !surface->data || !gdi->primary_buffer)
            return;
        const RailWindow* w =
            railTracker.find(static_cast<std::uint32_t>(std::min<UINT64>(surface->windowId, 0xFFFFFFFFu)));
        if (!w)
            return;
        RECTANGLE_16 bounds{0, 0, static_cast<UINT16>(std::min<UINT32>(surface->mappedWidth, surface->width)),
                            static_cast<UINT16>(std::min<UINT32>(surface->mappedHeight, surface->height))};
        if (!region16_intersect_rect(&surface->invalidRegion, &surface->invalidRegion, &bounds))
            return;
        UINT32 n = 0;
        const RECTANGLE_16* rects = region16_rects(&surface->invalidRegion, &n);
        if (!rects || n == 0)
            return;
        rdpUpdate* update = gdi->context->update;
        (void)update;
        railWindowPixels(*w, surface, rects, n);
        if (!cbBeginPaint(gdi->context))
            return;
        for (UINT32 i = 0; i < n; ++i) {
            // Window rect in desktop pixels; the surface's (0,0) is the window's top-left corner.
            std::int64_t dx = std::int64_t{w->window.x} + rects[i].left, dy = std::int64_t{w->window.y} + rects[i].top;
            std::int64_t sx = rects[i].left, sy = rects[i].top;
            std::int64_t cw = rects[i].right - rects[i].left, ch = rects[i].bottom - rects[i].top;
            if (dx < 0) {
                sx -= dx;
                cw += dx;
                dx = 0;
            }
            if (dy < 0) {
                sy -= dy;
                ch += dy;
                dy = 0;
            }
            cw = std::min<std::int64_t>(cw, gdi->width - dx);
            ch = std::min<std::int64_t>(ch, gdi->height - dy);
            if (cw <= 0 || ch <= 0)
                continue;
            if (!freerdp_image_copy_no_overlap(
                    gdi->primary_buffer, gdi->dstFormat, gdi->stride, static_cast<UINT32>(dx), static_cast<UINT32>(dy),
                    static_cast<UINT32>(cw), static_cast<UINT32>(ch), surface->data, surface->format, surface->scanline,
                    static_cast<UINT32>(sx), static_cast<UINT32>(sy), &gdi->palette, FREERDP_FLIP_NONE))
                continue;
            (void)gdi_InvalidateRegion(gdi->primary->hdc, static_cast<INT32>(dx), static_cast<INT32>(dy),
                                       static_cast<INT32>(cw), static_cast<INT32>(ch));
        }
        (void)cbEndPaint(gdi->context);
    }

    // The visible part of the window, from its own surface: no other window ever covers it.
    void railWindowPixels(const RailWindow& w, gdiGfxSurface* surface, const RECTANGLE_16* rects, UINT32 n) {
        if (!cb.onRailWindowPixels)
            return;
        const std::int32_t ox = w.visible.x - w.window.x, oy = w.visible.y - w.window.y;
        // Both mins are bounded by visible.w/h above and by -INT32_MAX below (mapped size >= 0), so they fit.
        const auto vw =
            static_cast<std::int32_t>(std::min<std::int64_t>(w.visible.w, std::int64_t{surface->mappedWidth} - ox));
        const auto vh =
            static_cast<std::int32_t>(std::min<std::int64_t>(w.visible.h, std::int64_t{surface->mappedHeight} - oy));
        if (ox < 0 || oy < 0 || vw <= 0 || vh <= 0 || vw > 8192 || vh > 8192)
            return;
        RailPixels& px = railPixels[w.id];
        const bool fresh = px.w != static_cast<std::uint32_t>(vw) || px.h != static_cast<std::uint32_t>(vh);
        if (fresh) {
            log::debug(kLog, "rdp.rail_window_surface",
                       {{"window", w.id},
                        {"wx", w.window.x},
                        {"wy", w.window.y},
                        {"ww", w.window.w},
                        {"wh", w.window.h},
                        {"vx", w.visible.x},
                        {"vy", w.visible.y},
                        {"vw", w.visible.w},
                        {"vh", w.visible.h},
                        {"sw", surface->mappedWidth},
                        {"sh", surface->mappedHeight},
                        {"tw", surface->width},
                        {"th", surface->height}});
            px.w = static_cast<std::uint32_t>(vw);
            px.h = static_cast<std::uint32_t>(vh);
            px.bgrx.assign(static_cast<std::size_t>(vw) * vh * 4, 0);
        }
        std::vector<Rect> damage;
        // A new size re-reads the whole visible area from the surface (it holds the full window).
        std::vector<RECTANGLE_16> todo;
        if (fresh)
            todo.push_back(RECTANGLE_16{static_cast<UINT16>(ox), static_cast<UINT16>(oy), static_cast<UINT16>(ox + vw),
                                        static_cast<UINT16>(oy + vh)});
        else
            todo.assign(rects, rects + n);
        for (const RECTANGLE_16& r : todo) {
            const std::int32_t l = std::max<std::int32_t>(r.left, ox), t = std::max<std::int32_t>(r.top, oy);
            const std::int32_t rr = std::min<std::int32_t>(r.right, ox + vw),
                               b = std::min<std::int32_t>(r.bottom, oy + vh);
            if (rr <= l || b <= t)
                continue;
            if (!freerdp_image_copy_no_overlap(px.bgrx.data(), PIXEL_FORMAT_BGRX32, px.w * 4,
                                               static_cast<UINT32>(l - ox), static_cast<UINT32>(t - oy),
                                               static_cast<UINT32>(rr - l), static_cast<UINT32>(b - t), surface->data,
                                               surface->format, surface->scanline, static_cast<UINT32>(l),
                                               static_cast<UINT32>(t), nullptr, FREERDP_FLIP_NONE))
                continue;
            damage.push_back(Rect{l - ox, t - oy, rr - l, b - t});
        }
        if (!damage.empty())
            cb.onRailWindowPixels(w.id, px.w, px.h, damage, px.bgrx.data(), px.w * 4);
    }
    void railDropPixels(std::uint32_t id) {
        if (railPixels.erase(id) && cb.onRailWindowPixels)
            cb.onRailWindowPixels(id, 0, 0, {}, nullptr, 0);
    }

    // ---- RAIL window orders (update->window), engine thread ----
    static std::vector<Rect> railRects(const RECTANGLE_16* rs, UINT32 n) {
        std::vector<Rect> out;
        if (!rs)
            return out;
        const UINT32 take = std::min<UINT32>(n, kMaxRailRects + 1);  // one more than allowed: the tracker rejects it
        out.reserve(take);
        for (UINT32 i = 0; i < take; ++i)
            out.push_back(Rect{rs[i].left, rs[i].top, std::max(0, rs[i].right - rs[i].left),
                               std::max(0, rs[i].bottom - rs[i].top)});
        return out;
    }
    BOOL railWindowOrder(const WINDOW_ORDER_INFO* oi, const WINDOW_STATE_ORDER* ws, bool isNew) {
        if (!oi || !ws)
            return TRUE;
        RailWindowOrder o;
        o.windowId = oi->windowId;
        o.fieldFlags = oi->fieldFlags;
        o.isNew = isNew || (oi->fieldFlags & WINDOW_ORDER_STATE_NEW);
        o.ownerWindowId = ws->ownerWindowId;
        o.style = ws->style;
        o.extendedStyle = ws->extendedStyle;
        o.showState = ws->showState;
        if (oi->fieldFlags & WINDOW_ORDER_FIELD_TITLE)
            o.title = fromRailString(ws->titleInfo);
        o.clientOffsetX = ws->clientOffsetX;
        o.clientOffsetY = ws->clientOffsetY;
        o.clientAreaWidth = ws->clientAreaWidth;
        o.clientAreaHeight = ws->clientAreaHeight;
        o.windowOffsetX = ws->windowOffsetX;
        o.windowOffsetY = ws->windowOffsetY;
        o.windowWidth = ws->windowWidth;
        o.windowHeight = ws->windowHeight;
        if (oi->fieldFlags & WINDOW_ORDER_FIELD_WND_RECTS)
            o.windowRects = railRects(ws->windowRects, ws->numWindowRects);
        o.visibleOffsetX = ws->visibleOffsetX;
        o.visibleOffsetY = ws->visibleOffsetY;
        if (oi->fieldFlags & WINDOW_ORDER_FIELD_VISIBILITY)
            o.visibilityRects = railRects(ws->visibilityRects, ws->numVisibilityRects);
        o.taskbarButton = ws->TaskbarButton;
        const std::size_t droppedBefore = railTracker.droppedOrders();
        auto cs = railTracker.apply(o);
        if (railTracker.droppedOrders() != droppedBefore && (++railOrdersDropped % 64) == 1)
            log::warn(kLog, "rdp.rail_order_dropped", {{"window", o.windowId}, {"total", railOrdersDropped}});
        // Ask for the application id of every window that becomes visible (taskbar grouping, placement history).
        for (const RailChange& c : cs)
            if (c.kind == RailChangeKind::Added && c.view.appId.empty() && rail) {
                RAIL_GET_APPID_REQ_ORDER req{};
                req.windowId = c.view.id;
                (void)rail->ClientGetAppIdRequest(rail, &req);
            }
        emitRail(std::move(cs));
        return TRUE;
    }
    static BOOL cbWindowCreate(rdpContext* c, const WINDOW_ORDER_INFO* oi, const WINDOW_STATE_ORDER* ws) {
        Impl* self = of(c);
        if (!self)
            return TRUE;
        try {
            return self->railWindowOrder(oi, ws, true);
        } catch (...) {
            return TRUE;
        }
    }
    static BOOL cbWindowUpdate(rdpContext* c, const WINDOW_ORDER_INFO* oi, const WINDOW_STATE_ORDER* ws) {
        Impl* self = of(c);
        if (!self)
            return TRUE;
        try {
            return self->railWindowOrder(oi, ws, false);
        } catch (...) {
            return TRUE;
        }
    }
    static BOOL cbWindowDelete(rdpContext* c, const WINDOW_ORDER_INFO* oi) {
        Impl* self = of(c);
        if (!self || !oi)
            return TRUE;
        try {
            self->railBigIcon.erase(oi->windowId);
            self->emitRail(self->railTracker.remove(oi->windowId));
        } catch (...) {
        }
        return TRUE;
    }
    void railIcon(std::uint32_t windowId, bool big, RailIcon icon) {
        if (!railTracker.find(windowId))
            return;
        if (!big && railBigIcon[windowId])
            return;  // keep the large one
        if (big)
            railBigIcon[windowId] = true;
        const std::uint32_t serial = ++railIconSerial;
        auto cs = railTracker.setIconSerial(windowId, serial);
        if (cb.onRailIcon)
            cb.onRailIcon(windowId, serial, icon.w, icon.h, icon.bgra);
        emitRail(std::move(cs));
    }
    static BOOL cbWindowIcon(rdpContext* c, const WINDOW_ORDER_INFO* oi, const WINDOW_ICON_ORDER* wi) {
        Impl* self = of(c);
        if (!self || !oi || !wi || !wi->iconInfo)
            return TRUE;
        try {
            const ICON_INFO& ii = *wi->iconInfo;
            RailIconBits bits;
            bits.bpp = ii.bpp;
            bits.width = ii.width;
            bits.height = ii.height;
            bits.colorTable = std::span<const std::uint8_t>(ii.colorTable, ii.colorTable ? ii.cbColorTable : 0);
            bits.bitsMask = std::span<const std::uint8_t>(ii.bitsMask, ii.bitsMask ? ii.cbBitsMask : 0);
            bits.bitsColor = std::span<const std::uint8_t>(ii.bitsColor, ii.bitsColor ? ii.cbBitsColor : 0);
            auto bgra = railIconToBgra(bits);
            if (!bgra)
                return TRUE;  // unusable icon: keep the window, report no icon
            RailIcon icon{ii.width, ii.height, std::move(*bgra)};
            if (ii.cacheEntry != 0xFFFF && ii.cacheId != 0xFF && self->railIconCache.size() < 256)
                self->railIconCache[(ii.cacheId << 16) | (ii.cacheEntry & 0xFFFF)] = icon;
            self->railIcon(oi->windowId, (oi->fieldFlags & WINDOW_ORDER_FIELD_ICON_BIG) != 0, std::move(icon));
        } catch (...) {
        }
        return TRUE;
    }
    static BOOL cbWindowCachedIcon(rdpContext* c, const WINDOW_ORDER_INFO* oi, const WINDOW_CACHED_ICON_ORDER* ci) {
        Impl* self = of(c);
        if (!self || !oi || !ci)
            return TRUE;
        try {
            auto it = self->railIconCache.find((ci->cachedIcon.cacheId << 16) | (ci->cachedIcon.cacheEntry & 0xFFFF));
            if (it != self->railIconCache.end())
                self->railIcon(oi->windowId, (oi->fieldFlags & WINDOW_ORDER_FIELD_ICON_BIG) != 0, it->second);
        } catch (...) {
        }
        return TRUE;
    }
    static BOOL cbNotifyIcon(rdpContext*, const WINDOW_ORDER_INFO*, const NOTIFY_ICON_STATE_ORDER*) { return TRUE; }
    static BOOL cbNotifyIconDelete(rdpContext*, const WINDOW_ORDER_INFO*) { return TRUE; }
    static BOOL cbMonitoredDesktop(rdpContext* c, const WINDOW_ORDER_INFO* oi, const MONITORED_DESKTOP_ORDER* md) {
        Impl* self = of(c);
        if (!self || !oi || !md)
            return TRUE;
        try {
            std::optional<std::uint32_t> active;
            if (oi->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_ACTIVE_WND)
                active = md->activeWindowId;
            std::vector<std::uint32_t> z;
            const bool hasZ = (oi->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_ZORDER) && md->windowIds;
            if (hasZ)
                z.assign(md->windowIds, md->windowIds + std::min<UINT32>(md->numWindowIds, kMaxRailWindows));
            // The server's shell hook monitors the desktop: RemoteApp is up even before a window appeared.
            if (self->railState == RailState::Negotiating && (oi->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_HOOKED)) {
                self->railInitialPending = false;
                self->setRailState(RailState::Active, "RemoteApp desktop hooked");
            }
            self->emitRail(self->railTracker.setDesktop(active, hasZ ? &z : nullptr));
        } catch (...) {
        }
        return TRUE;
    }
    static BOOL cbNonMonitoredDesktop(rdpContext*, const WINDOW_ORDER_INFO*) {
        log::info(kLog, "rdp.rail_desktop_not_monitored");
        return TRUE;
    }

    // ---- audio (§25.8): our rdpsnd device plugin ("sys:remotewm"); PCM goes to the IAudioSink ----
    static RemoteWMSndDevice* snd(rdpsndDevicePlugin* d) { return reinterpret_cast<RemoteWMSndDevice*>(d); }
    static BOOL sndFormatSupported(rdpsndDevicePlugin*, const AUDIO_FORMAT* f) {
        // Anything else is decoded to 16-bit PCM by FreeRDP's DSP before it reaches Play().
        return (f && f->wFormatTag == WAVE_FORMAT_PCM && f->wBitsPerSample == 16 && f->nChannels >= 1 &&
                f->nChannels <= 8 && f->nSamplesPerSec >= 8000 && f->nSamplesPerSec <= 192000)
                   ? TRUE
                   : FALSE;
    }
    static BOOL sndOpen(rdpsndDevicePlugin* d, const AUDIO_FORMAT* f, UINT32) {
        Impl* self = snd(d)->impl;
        if (!self || !self->audio || !f)
            return FALSE;
        try {
            AudioFormat af{f->nSamplesPerSec, f->nChannels, f->wBitsPerSample};
            if (f->wFormatTag != WAVE_FORMAT_PCM || !af.valid())
                return FALSE;  // playback of this stream is skipped
            self->audio->audioOpen(af);
            return TRUE;
        } catch (...) {
            return FALSE;
        }
    }
    static UINT sndPlay(rdpsndDevicePlugin* d, const BYTE* data, size_t size) {
        Impl* self = snd(d)->impl;
        if (!self || !self->audio || !data || size == 0 || size > (64u << 20))
            return 0;
        try {
            return self->audio->audioPlay({data, size});  // never blocks; returns queued latency in ms
        } catch (...) {
            return 0;
        }
    }
    static void sndClose(rdpsndDevicePlugin* d) {
        Impl* self = snd(d)->impl;
        try {
            if (self && self->audio)
                self->audio->audioClose();
        } catch (...) {
        }
    }
    static void sndFree(rdpsndDevicePlugin* d) { free(snd(d)); }
    static UINT32 sndGetVolume(rdpsndDevicePlugin*) { return 0xFFFFFFFFu; }
    static BOOL sndSetVolume(rdpsndDevicePlugin*, UINT32) { return TRUE; }  // gain is local policy, not the remote's
    static UINT sndServerFormats(rdpsndDevicePlugin* d, const AUDIO_FORMAT*, size_t count) {
        Impl* self = snd(d)->impl;
        if (!self || !self->audio || count == 0)
            return CHANNEL_RC_OK;
        try {
            // The server spoke rdpsnd to us: only now is audio playback really negotiated.
            self->audio->audioNegotiated();
            bool changed = false;
            {
                std::lock_guard lk(self->mu);
                changed = !self->caps.audioPlayback;
                self->caps.audioPlayback = true;
            }
            if (changed)
                self->post([self] { self->publishCaps(); });
        } catch (...) {
        }
        return CHANNEL_RC_OK;
    }
    static UINT VCAPITYPE sndEntry(PFREERDP_RDPSND_DEVICE_ENTRY_POINTS ep) {
        if (!ep || !ep->rdpsnd || !ep->pRegisterRdpsndDevice)
            return ERROR_INVALID_PARAMETER;
        Impl* self = of(freerdp_rdpsnd_get_context(ep->rdpsnd));
        if (!self || !self->audio)
            return ERROR_INVALID_PARAMETER;
        auto* d = static_cast<RemoteWMSndDevice*>(calloc(1, sizeof(RemoteWMSndDevice)));
        if (!d)
            return CHANNEL_RC_NO_MEMORY;
        d->impl = self;
        d->base.FormatSupported = sndFormatSupported;
        d->base.Open = sndOpen;
        d->base.GetVolume = sndGetVolume;
        d->base.SetVolume = sndSetVolume;
        d->base.Play = sndPlay;
        d->base.Close = sndClose;
        d->base.Free = sndFree;
        d->base.ServerFormatAnnounce = sndServerFormats;
        ep->pRegisterRdpsndDevice(ep->rdpsnd, &d->base);
        return CHANNEL_RC_OK;
    }

    // ---- drive redirection (§16.6): FreeRDP's drive device behind our guard ----
    struct DriveHooks {
        Impl* impl = nullptr;
        pcIRPRequest irp = nullptr;
        pcInitDevice init = nullptr;
        pcFreeDevice free = nullptr;
        bool readOnly = true;
    };
    static std::mutex& driveMu() {
        static std::mutex m;
        return m;
    }
    static std::unordered_map<DEVICE*, DriveHooks>& driveHooks() {
        static std::unordered_map<DEVICE*, DriveHooks> m;
        return m;
    }
    static std::optional<DriveHooks> hooksOf(DEVICE* d) {
        std::lock_guard lk(driveMu());
        auto it = driveHooks().find(d);
        if (it == driveHooks().end())
            return std::nullopt;
        return it->second;
    }
    void markDriveActive() {
        if (driveActive.exchange(true))
            return;
        post([this] {
            refreshCaps();
            publishCaps();
        });
    }
    static UINT driveInit(DEVICE* d) {
        const auto h = hooksOf(d);
        if (!h)
            return ERROR_INVALID_PARAMETER;
        // rdpdr initialises devices when the server reports the user logged on: the server is
        // really speaking device redirection to us.
        if (h->impl)
            h->impl->markDriveActive();
        return h->init ? h->init(d) : CHANNEL_RC_OK;
    }
    static UINT driveFree(DEVICE* d) {
        std::optional<DriveHooks> h;
        {
            std::lock_guard lk(driveMu());
            auto it = driveHooks().find(d);
            if (it != driveHooks().end()) {
                h = it->second;
                driveHooks().erase(it);
            }
        }
        return (h && h->free) ? h->free(d) : CHANNEL_RC_OK;
    }
    static UINT driveIrp(DEVICE* d, IRP* irp) {
        const auto h = hooksOf(d);
        if (!h || !h->irp || !irp)
            return ERROR_INVALID_PARAMETER;
        if (h->impl)
            h->impl->markDriveActive();
        if (!h->readOnly)
            return h->irp(d, irp);
        DriveIrpAction action = DriveIrpAction::DenyOther;
        if (irp->input)
            action = filterReadOnlyDriveIrp(
                irp->MajorFunction, std::span<std::uint8_t>(static_cast<std::uint8_t*>(Stream_Pointer(irp->input)),
                                                            Stream_GetRemainingLength(irp->input)));
        if (action == DriveIrpAction::Forward)
            return h->irp(d, irp);
        if (h->impl)
            h->impl->driveDenied.fetch_add(1);
        if (!irp->output || !Stream_EnsureRemainingCapacity(irp->output, 8))
            return irp->Discard ? irp->Discard(irp) : ERROR_INTERNAL_ERROR;
        irp->IoStatus = action == DriveIrpAction::DenyCreate ? STATUS_ACCESS_DENIED : STATUS_MEDIA_WRITE_PROTECTED;
        switch (action) {
            case DriveIrpAction::DenyCreate:  // DR_CREATE_RSP: FileId, Information
            case DriveIrpAction::DenyWrite:   // DR_WRITE_RSP: Length, Padding
                Stream_Write_UINT32(irp->output, 0);
                Stream_Write_UINT8(irp->output, 0);
                break;
            default:  // DR_DRIVE_SET_INFORMATION_RSP and friends: Length
                Stream_Write_UINT32(irp->output, 0);
                break;
        }
        return irp->Complete(irp);
    }
    struct DriveRegisterTls {
        Impl* impl = nullptr;
        pcRegisterDevice original = nullptr;
    };
    static DriveRegisterTls& driveTls() {
        static thread_local DriveRegisterTls t;
        return t;
    }
    static UINT driveRegister(DEVMAN* devman, DEVICE* device) {
        DriveRegisterTls& t = driveTls();
        if (!t.impl || !t.original || !device)
            return ERROR_INVALID_PARAMETER;
        {
            std::lock_guard lk(driveMu());
            driveHooks()[device] =
                DriveHooks{t.impl, device->IRPRequest, device->Init, device->Free, t.impl->plan.driveReadOnly};
        }
        device->IRPRequest = driveIrp;
        device->Init = driveInit;
        device->Free = driveFree;
        const UINT rc = t.original(devman, device);
        if (rc != CHANNEL_RC_OK) {
            std::lock_guard lk(driveMu());
            driveHooks().erase(device);
        }
        return rc;
    }
    static UINT VCAPITYPE driveEntry(PDEVICE_SERVICE_ENTRY_POINTS ep) {
        if (!ep || !ep->device || !ep->rdpcontext || !ep->RegisterDevice)
            return ERROR_INVALID_PARAMETER;
        Impl* self = of(ep->rdpcontext);
        const auto* drive = reinterpret_cast<const RDPDR_DRIVE*>(ep->device);
        // Exactly the one directory core asked for: anything FreeRDP might add on its own
        // (hot-plugged media, home directory, ...) is refused here.
        if (!self || !self->plan.driveRedirection || ep->device->Type != RDPDR_DTYP_FILESYSTEM || !drive->Path ||
            self->plan.drivePath != drive->Path) {
            log::warn(kLog, "rdp.drive_refused");
            return ERROR_ACCESS_DENIED;
        }
        auto real = reinterpret_cast<PDEVICE_SERVICE_ENTRY>(
            freerdp_channels_load_static_addin_entry("drive", nullptr, "DeviceServiceEntry", 0));
        if (!real)
            return ERROR_NOT_SUPPORTED;
        DEVICE_SERVICE_ENTRY_POINTS wrapped = *ep;
        DriveRegisterTls& t = driveTls();
        const DriveRegisterTls saved = t;
        t = DriveRegisterTls{self, ep->RegisterDevice};
        wrapped.RegisterDevice = driveRegister;
        const UINT rc = real(&wrapped);
        t = saved;
        return rc;
    }

    // FreeRDP resolves channel sub-plugins through ONE process-wide provider; ours adds the rdpsnd
    // device and the guarded drive service and defers everything else to the built-in table.
    static PVIRTUALCHANNELENTRY addinProvider(LPCSTR name, LPCSTR subsystem, LPCSTR type, DWORD flags) {
        if (name && subsystem && std::strcmp(name, RDPSND_CHANNEL_NAME) == 0 &&
            std::strcmp(subsystem, kRdpsndSubsystem) == 0)
            return reinterpret_cast<PVIRTUALCHANNELENTRY>(reinterpret_cast<void (*)()>(sndEntry));
        if (name && type && !subsystem && std::strcmp(name, "drive") == 0 &&
            std::strcmp(type, "DeviceServiceEntry") == 0)
            return reinterpret_cast<PVIRTUALCHANNELENTRY>(reinterpret_cast<void (*)()>(driveEntry));
        return freerdp_channels_load_static_addin_entry(name, subsystem, type, flags);
    }

    // ---------- engine thread ----------
    void run() {
        setState(ConnectionState::Connecting);
        bool connected = false;
        std::optional<RdpError> err;

        RDP_CLIENT_ENTRY_POINTS ep{};
        ep.Size = sizeof(ep);
        ep.Version = RDP_CLIENT_INTERFACE_VERSION;
        ep.ContextSize = sizeof(RemoteWMContext);
        ep.GlobalInit = cbGlobalInit;
        ep.GlobalUninit = cbGlobalUninit;
        ep.ClientNew = cbClientNew;
        ep.ClientFree = cbClientFree;
        ep.ClientStart = cbClientStart;
        ep.ClientStop = cbClientStop;

        if (params.quietFreeRdpLog)
            (void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_ERROR);
        ctx = freerdp_client_context_new(&ep);
        if (!ctx) {
            err = RdpError{{ErrorCode::Internal, "freerdp_client_context_new failed"}, RdpErrorKind::Other, 0};
        } else {
            reinterpret_cast<RemoteWMContext*>(ctx)->impl = this;
            // freerdp_client_context_new() installs the built-in provider; ours wraps it. Process-wide
            // and idempotent (a worker runs one engine at a time).
            (void)freerdp_register_addin_provider(addinProvider, 0);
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
            instance->PresentGatewayMessage = cbGatewayMessage;

            if (!applyPlan()) {
                err = RdpError{{ErrorCode::Internal, "failed to apply RDP settings"}, RdpErrorKind::Other, 0};
            } else if (stopRequested.load()) {
                err = RdpError{{ErrorCode::Cancelled, "stopped"}, RdpErrorKind::Cancelled, 0};
            } else if (!freerdp_connect(instance)) {
                const UINT32 code = freerdp_get_last_error(ctx);
                if (overrideError)
                    err = overrideError;
                else if (stopRequested.load())
                    err = RdpError{{ErrorCode::Cancelled, "stopped"}, RdpErrorKind::Cancelled, code};
                else if (code == FREERDP_ERROR_SUCCESS)
                    err = RdpError{{ErrorCode::Unavailable, "connect failed"}, RdpErrorKind::Network, 0};
                else
                    err = mapDisconnect(code);
            } else {
                connected = true;
            }
        }

        if (connected) {
            connectedAt = std::chrono::steady_clock::now();
            if (plan.remoteApp)
                setRailState(RailState::Negotiating, "waiting for the RemoteApp handshake");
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
                const auto nowT = std::chrono::steady_clock::now();
                checkDisplayTimeout(nowT);
                checkClipboardTimeouts(nowT);
                checkRailTimeout(nowT);
                if (nowT - lastStats >= std::chrono::milliseconds(500)) {
                    lastStats = nowT;
                    updateByteStats();
                }
                if (stopRequested.load())
                    break;
                if (!freerdp_check_event_handles(ctx)) {
                    const UINT32 code = freerdp_get_last_error(ctx);
                    if (overrideError)
                        err = overrideError;
                    else if (code == FREERDP_ERROR_SUCCESS)
                        err = RdpError{{ErrorCode::Unavailable, "connection lost"}, RdpErrorKind::Network, 0};
                    else
                        err = mapDisconnect(code);
                    break;
                }
            }
            if (!err && !stopRequested.load()) {
                const UINT32 code = freerdp_get_last_error(ctx);
                err = code == FREERDP_ERROR_SUCCESS ? RdpError{{ErrorCode::Unavailable, "session ended by server"},
                                                               RdpErrorKind::ServerDisconnect,
                                                               0}
                                                    : mapDisconnect(code);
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
            if (connected)
                freerdp_disconnect(instance);
            if (gdiReady) {
                gdi_free(instance);
                gdiReady = false;
            }
            disp = nullptr;
            clip = nullptr;
            rail = nullptr;
            emitRail(railTracker.clear());
            railExecs.clear();
            railIconCache.clear();
            railBigIcon.clear();
            for (auto it = railPixels.begin(); it != railPixels.end();)
                railDropPixels((it++)->first);
            freerdp_client_context_free(ctx);
            ctx = nullptr;
            instance = nullptr;
        }
        try {
            if (audio)
                audio->audioClose();
        } catch (...) {
        }
        // Nobody is left waiting on a clipboard answer; the callbacks are delivered synchronously
        // because the queue is about to be discarded.
        if (cb.onRemoteClipboardData) {
            if (remoteInFlight)
                cb.onRemoteClipboardData(remoteInFlight->id, remoteInFlight->fmt,
                                         fail(ErrorCode::Unavailable, "disconnected"));
            for (const auto& rq : remoteQueue)
                cb.onRemoteClipboardData(rq.id, rq.fmt, fail(ErrorCode::Unavailable, "disconnected"));
        }
        remoteInFlight.reset();
        remoteQueue.clear();
        remoteFormats.clear();
        localPending.reset();
        pendingDisplay.reset();
        {
            std::lock_guard lk(mu);
            queue.clear();
            keys.drain();
            volatile std::uint8_t* v = localClipUtf16.data();
            for (std::size_t i = 0; i < localClipUtf16.size(); ++i)
                v[i] = 0;
            localClipUtf16.clear();
            localClipSet = false;
            localOffer = {};
            caps.audioPlayback = caps.clipboardText = caps.clipboardHtml = caps.clipboardImages = false;
            caps.driveRedirection = caps.dynamicResolution = caps.multiMonitor = false;
            caps.remoteApp = false;
            lastError = err;
        }
        setState(ConnectionState::Disconnected, err);
    }

    void updateByteStats() {
        if (!ctx || !ctx->rdp)
            return;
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
            ctx->input,
            static_cast<UINT16>((down ? KBD_FLAGS_DOWN : KBD_FLAGS_RELEASE) | (k.extended ? KBD_FLAGS_EXTENDED : 0)),
            k.scancode);
    }
};

RdpEngine::RdpEngine(IFrameSink& sink, RdpCallbacks callbacks, IAudioSink* audio)
    : impl_(std::make_unique<Impl>(sink, std::move(callbacks), audio)) {}

RdpEngine::~RdpEngine() {
    stop();
}

Status RdpEngine::start(const RdpConnectParams& params) {
    auto plan = buildSettingsPlan(params);
    if (!plan)
        return std::unexpected(plan.error());
    bool expected = false;
    if (!impl_->started.compare_exchange_strong(expected, true))
        return fail(ErrorCode::AlreadyExists, "engine already started; create a new engine to reconnect");
    impl_->params = params;
    impl_->plan = *plan;
    if (!impl_->audio)
        impl_->plan.audioPlayback = false;  // nowhere to play: do not negotiate rdpsnd
    impl_->wake = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->wake)
        return fail(ErrorCode::Internal, "cannot create wake event");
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
    if (!d.thread.joinable())
        return;
    d.stopRequested.store(true);
    if (d.wake)
        SetEvent(d.wake);
    {
        // ctx is created/freed on the engine thread; abortCtx is only non-null while it is alive.
        std::lock_guard lk(d.abortMu);
        if (d.abortCtx)
            (void)freerdp_abort_connect_context(d.abortCtx);
    }
    d.thread.join();
    if (d.wake) {
        CloseHandle(d.wake);
        d.wake = nullptr;
    }
}

ConnectionState RdpEngine::state() const {
    return impl_->state.load();
}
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
    if (scancode == 0)
        return fail(ErrorCode::InvalidArgument, "scancode 0");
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
    UINT16 flags = b == MouseButton::Left    ? PTR_FLAGS_BUTTON1
                   : b == MouseButton::Right ? PTR_FLAGS_BUTTON2
                                             : PTR_FLAGS_BUTTON3;
    if (down)
        flags = static_cast<UINT16>(flags | PTR_FLAGS_DOWN);
    return d->postIfConnected([d, flags, x, y] { (void)freerdp_input_send_mouse_event(d->ctx->input, flags, x, y); });
}

Status RdpEngine::sendWheel(std::int32_t delta, bool horizontal, std::uint16_t x, std::uint16_t y) {
    if (delta == 0)
        return {};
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
            if (step < 0)
                flags = static_cast<UINT16>(flags | PTR_FLAGS_WHEEL_NEGATIVE | ((0x100 + step) & 0xFF));
            else
                flags = static_cast<UINT16>(flags | (step & 0xFF));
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
    if (held.empty())
        return {};
    return d->postIfConnected([d, held] {
        for (const KeyId& k : held)
            d->doKey(k, false);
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
    width &= ~1u;
    if (!validDesktopSize(width, height) || scalePercent < 100 || scalePercent > 500)
        return fail(ErrorCode::InvalidArgument, "resize out of range");
    MonitorRequest m;
    m.rect = Rect{0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
    m.primary = true;
    m.scalePercent = scalePercent;
    return requestMonitorLayout({m}, force);
}

Status RdpEngine::requestMonitorLayout(const std::vector<MonitorRequest>& monitors, bool force) {
    Impl* d = impl_.get();
    if (monitors.empty())
        return fail(ErrorCode::InvalidArgument, "no monitors");
    if (d->state.load() != ConnectionState::Connected) {
        // Still validate the shape so callers get InvalidArgument for nonsense even when offline.
        if (auto plan = planMonitorLayout(monitors); !plan)
            return std::unexpected(plan.error());
        return fail(ErrorCode::Unavailable, "not connected");
    }
    const RdpCapabilities caps = capabilities();
    if (!caps.dynamicResolution) {
        if (auto plan = planMonitorLayout(monitors); !plan)
            return std::unexpected(plan.error());
        return fail(ErrorCode::Unsupported, "display control not negotiated");
    }
    if (monitors.size() > 1 && caps.dispMaxMonitors < monitors.size())
        return fail(ErrorCode::Unsupported, "server does not allow this many monitors");
    // MS-RDPEDISP: total area <= MaxNumMonitors * MaxMonitorAreaFactorA * MaxMonitorAreaFactorB.
    const std::uint64_t maxArea = caps.dispMaxMonitorArea * std::max<std::uint64_t>(caps.dispMaxMonitors, 1);
    auto plan = planMonitorLayout(monitors, caps.dispMaxMonitors, maxArea);
    if (!plan)
        return std::unexpected(plan.error());
    // Run the guard + send on the engine thread and wait for the verdict.
    struct Reply {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        Status st;
    };
    auto reply = std::make_shared<Reply>();
    auto posted = d->postIfConnected([d, mp = std::move(*plan), force, reply] {
        Status st = d->sendDisplayLayout(mp, force);
        std::lock_guard lk(reply->m);
        reply->st = st;
        reply->done = true;
        reply->cv.notify_all();
    });
    if (!posted)
        return posted;
    std::unique_lock lk(reply->m);
    if (!reply->cv.wait_for(lk, std::chrono::seconds(2), [&] { return reply->done; }))
        return fail(ErrorCode::Timeout, "engine did not process display request");
    return reply->st;
}

MonitorLayout RdpEngine::monitorLayout() const {
    std::lock_guard lk(impl_->mu);
    return impl_->layout;
}

Status RdpEngine::setOutputSuppressed(bool suppressed) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    if (!capabilities().suppressOutput)
        return fail(ErrorCode::Unsupported, "suppress output not negotiated");
    return d->postIfConnected([d, suppressed] {
        if (d->ctx->gdi)
            (void)gdi_send_suppress_output(d->ctx->gdi, suppressed ? TRUE : FALSE);
    });
}

Status RdpEngine::requestRefresh() {
    Impl* d = impl_.get();
    return d->postIfConnected([d] {
        rdpSettings* s = d->settings();
        RECTANGLE_16 r{};
        r.right = static_cast<UINT16>(std::min<UINT32>(freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth), 0xFFFF));
        r.bottom = static_cast<UINT16>(std::min<UINT32>(freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight), 0xFFFF));
        if (d->ctx->update && d->ctx->update->RefreshRect)
            (void)d->ctx->update->RefreshRect(d->ctx, 1, &r);
    });
}

Status RdpEngine::setClipboardOffer(const ClipFormatSet& formats) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    const RdpCapabilities caps = capabilities();
    if (!caps.clipboardText)
        return fail(ErrorCode::Unsupported, "clipboard channel not negotiated");
    if (formats.image && !caps.clipboardImages)
        return fail(ErrorCode::Unsupported, "clipboard images are not supported by this build");
    {
        std::lock_guard lk(d->mu);
        wipeBytes(d->localClipUtf16);
        d->localClipSet = false;
        d->localOffer = formats;
    }
    return d->postIfConnected([d] {
        d->dropLocalFiles();
        (void)d->clipSendFormatList();
    });
}

Status RdpEngine::provideClipboardData(std::uint64_t requestId, Result<std::vector<std::uint8_t>> data) {
    Impl* d = impl_.get();
    auto shared = std::make_shared<Result<std::vector<std::uint8_t>>>(std::move(data));
    return d->postIfConnected([d, requestId, shared] { d->answerLocalClip(requestId, std::move(*shared)); });
}

Result<std::uint64_t> RdpEngine::requestRemoteClipboard(ClipFormat format) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    if (!capabilities().clipboardText)
        return fail(ErrorCode::Unsupported, "clipboard channel not negotiated");
    const std::uint64_t id = ++d->nextClipId;
    auto st = d->postIfConnected([d, id, format] {
        auto it = d->remoteFormats.find(format);
        if (it == d->remoteFormats.end()) {
            d->deliverRemote(id, format, fail(ErrorCode::NotFound, "format not offered by the remote clipboard"));
            return;
        }
        if (d->remoteQueue.size() >= 16) {
            d->deliverRemote(id, format, fail(ErrorCode::ResourceExhausted, "too many pending clipboard requests"));
            return;
        }
        d->remoteQueue.push_back(Impl::RemoteClipReq{id, format, it->second.first, it->second.second});
        d->pumpRemoteClip();
    });
    if (!st)
        return std::unexpected(st.error());
    return id;
}

Status RdpEngine::setClipboardText(std::string_view utf8) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    if (!capabilities().clipboardText)
        return fail(ErrorCode::Unsupported, "clipboard channel not negotiated");
    auto data = utf8ToClipboardUtf16(utf8, d->params.clipboardCapBytes);
    if (!data)
        return std::unexpected(data.error());
    {
        std::lock_guard lk(d->mu);
        wipeBytes(d->localClipUtf16);
        d->localClipUtf16 = std::move(*data);
        d->localClipSet = true;
        d->localOffer = {};
    }
    return d->postIfConnected([d] {
        d->dropLocalFiles();
        (void)d->clipSendFormatList();
    });
}

Status RdpEngine::setClipboardFiles(std::uint64_t offerId, std::vector<ClipFileEntry> entries,
                                    std::shared_ptr<ClipFileSource> source) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    if (!capabilities().clipboardFiles)
        return fail(ErrorCode::Unsupported, "the server does not stream clipboard files");
    if (!source)
        return fail(ErrorCode::InvalidArgument, "no content source");
    if (auto list = encodeFileGroupDescriptor(entries); !list)
        return std::unexpected(list.error());
    auto shared = std::make_shared<std::vector<ClipFileEntry>>(std::move(entries));
    return d->postIfConnected([d, offerId, shared, source] { d->offerFiles(offerId, std::move(*shared), source); });
}

Status RdpEngine::clearClipboardFiles(std::uint64_t offerId) {
    Impl* d = impl_.get();
    return d->postIfConnected([d, offerId] {
        if (!d->localFiles || d->localFiles->offerId != offerId)
            return;
        d->localFiles.reset();
        (void)d->clipSendFormatList();  // an empty list: the files leave the remote clipboard
    });
}

Result<std::uint64_t> RdpEngine::requestRemoteFile(std::uint64_t listSerial, std::uint32_t index, std::uint64_t offset,
                                                   std::uint32_t length) {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    if (length == 0 || length > kMaxFileContentsChunk)
        return fail(ErrorCode::InvalidArgument, "bad length");
    const std::uint64_t id = ++d->nextFileReqId;
    auto st = d->postIfConnected(
        [d, id, listSerial, index, offset, length] { d->queueRemoteFile(id, listSerial, index, offset, length); });
    if (!st)
        return std::unexpected(st.error());
    return id;
}

Status RdpEngine::clearClipboard() {
    Impl* d = impl_.get();
    if (d->state.load() != ConnectionState::Connected)
        return fail(ErrorCode::Unavailable, "not connected");
    {
        std::lock_guard lk(d->mu);
        wipeBytes(d->localClipUtf16);
        d->localClipSet = false;
        d->localOffer = {};
    }
    return d->postIfConnected([d] {
        d->dropLocalFiles();
        (void)d->clipSendFormatList();
    });
}

Status RdpEngine::railExecute(std::uint64_t requestId, const RailExec& exec) {
    if (auto st = validateRailExec(exec); !st)
        return st;
    Impl* d = impl_.get();
    if (!d->params.remoteApp)
        return fail(ErrorCode::Unsupported, "not a RemoteApp session");
    return d->postIfConnected([d, requestId, exec] {
        if (d->railState != RailState::Active) {
            if (d->cb.onRailExecResult)
                d->cb.onRailExecResult(requestId, rail::kExecHookNotLoaded, 0);
            return;
        }
        if (auto st = d->doRailExec(requestId, exec); !st && d->cb.onRailExecResult)
            d->cb.onRailExecResult(requestId, rail::kExecFail, 0);
    });
}

Status RdpEngine::railActivate(std::uint32_t windowId) {
    Impl* d = impl_.get();
    if (!d->params.remoteApp)
        return fail(ErrorCode::Unsupported, "not a RemoteApp session");
    return d->postIfConnected([d, windowId] {
        if (!d->rail || !d->railTracker.find(windowId))
            return;
        RAIL_ACTIVATE_ORDER a{};
        a.windowId = windowId;
        a.enabled = TRUE;
        (void)d->rail->ClientActivate(d->rail, &a);
    });
}

Status RdpEngine::railSysCommand(std::uint32_t windowId, std::uint16_t command) {
    using namespace rail;
    if (command != SC_MINIMIZE_ && command != SC_MAXIMIZE_ && command != SC_RESTORE_ && command != SC_CLOSE_ &&
        command != SC_DEFAULT_ && command != SC_KEYMENU_ && command != SC_MOVE_ && command != SC_SIZE_)
        return fail(ErrorCode::InvalidArgument, "unknown system command");
    Impl* d = impl_.get();
    if (!d->params.remoteApp)
        return fail(ErrorCode::Unsupported, "not a RemoteApp session");
    return d->postIfConnected([d, windowId, command] {
        if (!d->rail || !d->railTracker.find(windowId))
            return;
        RAIL_SYSCOMMAND_ORDER sc{};
        sc.windowId = windowId;
        sc.command = command;
        (void)d->rail->ClientSystemCommand(d->rail, &sc);
    });
}

Status RdpEngine::railMoveWindow(std::uint32_t windowId, const Rect& visible) {
    if (visible.w <= 0 || visible.h <= 0 || visible.w > kRailCoordLimit || visible.h > kRailCoordLimit)
        return fail(ErrorCode::InvalidArgument, "window size out of range");
    Impl* d = impl_.get();
    if (!d->params.remoteApp)
        return fail(ErrorCode::Unsupported, "not a RemoteApp session");
    return d->postIfConnected([d, windowId, visible] {
        if (!d->rail)
            return;
        const auto r = d->railTracker.windowRectForVisible(windowId, visible);
        if (!r)
            return;
        RAIL_WINDOW_MOVE_ORDER m{};
        m.windowId = windowId;
        m.left = static_cast<INT16>(std::clamp(r->x, -32768, 32767));
        m.top = static_cast<INT16>(std::clamp(r->y, -32768, 32767));
        m.right = static_cast<INT16>(std::clamp(r->x + r->w, -32768, 32767));
        m.bottom = static_cast<INT16>(std::clamp(r->y + r->h, -32768, 32767));
        (void)d->rail->ClientWindowMove(d->rail, &m);
    });
}

std::string RdpEngine::freerdpVersion() {
    return cstr(freerdp_get_version_string());
}
std::string RdpEngine::freerdpBuildVersion() {
    return FREERDP_VERSION_FULL;
}

H264Support RdpEngine::h264Support() {
    static const H264Support probed = [] {
        H264Support r;
        // WITH_GFX_H264 gates the AVC caps in rdpgfx and the decode path in gdi/gfx.c; it is not in the installed
        // headers, only in the library's build configuration string.
        const std::string cfg = cstr(freerdp_get_build_config());
        r.built = cfg.find("WITH_GFX_H264=ON") != std::string::npos;
        if (!r.built) {
            r.detail = "FreeRDP " + cstr(freerdp_get_version_string()) + " built without H.264 (WITH_GFX_H264=OFF)";
            return r;
        }
        // Creating a decoder context runs the subsystem probe (for OpenH264 loaded at runtime: dlopen of
        // libopenh264); it is cheap and has no side effects beyond that.
        if (H264_CONTEXT* h = h264_context_new(FALSE)) {
            r.decoder = true;
            h264_context_free(h);
            r.detail = "FreeRDP " + cstr(freerdp_get_version_string()) + " with an H.264 decoder";
            if (cfg.find("WITH_OPENH264_LOADING=ON") != std::string::npos)
                r.detail += " (OpenH264, loaded at runtime)";
            else if (cfg.find("WITH_OPENH264=") != std::string::npos &&
                     cfg.find("WITH_OPENH264=OFF") == std::string::npos)
                r.detail += " (OpenH264)";
        } else {
            r.detail = "FreeRDP " + cstr(freerdp_get_version_string()) +
                       " built with H.264 but no decoder could be created (libopenh264 not found?)";
        }
        return r;
    }();
    return probed;
}

}  // namespace remotewm::rdp
