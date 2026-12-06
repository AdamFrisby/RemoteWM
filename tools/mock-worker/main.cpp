// remotewm-mock-worker: simulated protocol worker implementing docs/protocol/worker-launch.md.
// Behaviour is scripted through Connect.protocol_options (all optional):
//   mock.width / mock.height     surface size (default 320x200)
//   mock.fingerprint             peer fingerprint to report (enables the identity step)
//   mock.fingerprint_file        read the fingerprint from this file at every connect (tests: change it)
//   mock.expect_password         request a credential and require it to equal this value
//   mock.expect_password_sha256  same, but compares the SHA-256 (hex) so no secret sits in settings
//   mock.auth_fail=1             always fail authentication
//   mock.crash_after_ms          abort() this long after connecting
//   mock.drop_after_ms           drop the simulated transport (DISCONNECTED, retryable) after this long
//   mock.unreachable_file        while this file exists every connect fails UNAVAILABLE/retryable (rebooting host)
//   mock.refuse_file             while this file exists every connect fails UNSUPPORTED, NOT retryable (a server that
//                                refuses this client's capabilities, e.g. RDP without H.264 against KRdp)
//   mock.refuse_after_ms         connect, then fail UNSUPPORTED / not retryable this long after connecting
//   mock.audio=1                 report audio playback capability
//   mock.caps_protocol=vnc|rdp   protocol reported in the capability snapshot (default fake)
//   mock.remote_lock_after_ms    report RemoteSessionLocked{true} this long after connecting
//   mock.metrics_ms              metrics period (default 1000)
//   mock.record_file             append one line per received directive (tests read it):
//                                  audio mode=<n> playback=<0|1> volume=<f>
//                                  visibility tier=<n> fps=<effective fps>
//                                  clipboard_received <hex of text>
//   mock.control_file            polled every 50 ms for appended command lines:
//                                  clip <hex text>   remote clipboard changed (announces an offer)
//                                  clipl <hex text|-> [<hex html>]   lazy offer (sizes 0; text and/or HTML, fetched on
//                                  request) remote_lock 0|1   drop   crash
//                                  console user|locked|logon|secure_desktop|withheld   (ADR 0014 console state)
//   mock.gateway_fingerprint     behave like a session behind an RDP Gateway: report this identity with gateway=true
//                                first (honouring Connect.gateway_pinned_fingerprint_sha256), then ask for
//   mock.expect_gateway_password_sha256   a CREDENTIAL_KIND_GATEWAY_PASSWORD credential, then continue with the target
//   mock.files=1                 file drag and drop (ADR 0012): report clipboard.files and simulate the RDP cliprdr
//   file
//                                clipboard. FileClipboardOffer is recorded as `file_offer entries=<n> fds=<n>
//                                paste=<0|1> window=<id> at=<x>,<y> names=<hex of the '|'-joined paths>`; once every
//                                descriptor arrived the mock answers ANNOUNCED (+ `file_paste at=<x>,<y>` and PASTED
//                                when paste=1), then reads every descriptor like a pasting application (`file_read
//                                index=<i> bytes=<n> sha=<hex>`, SERVING progress) unless mock.files_read=0.
//                                `file_cancel` is recorded on cancel. Control lines: `files <path>:<size>[:d] ...`
//                                announces a server file list (content of entry i at offset o = (i * 31 + o) & 0xff),
//                                `files_clear`; reads are recorded as `remote_read index=<i> offset=<o> length=<n>`;
//                                mock.files_read_delay_ms slows them down.
//   mock.dynamic_resolution=1    report video.dynamic_resolution + multi_monitor; RequestResolution is answered with
//                                DisplayRequestResult + RemoteMonitorLayoutChanged (mock.resize_refuse=1: refused)
// Further record_file lines: `connect ...` (gateway / drive / clipboard policy / monitors of every Connect),
// `resolution ...`, `clipboard_requested format=<n>`, `clipboard_received_html <hex>`, `credential via=... kind=<n>`.
// RemoteApp (ADR 0011): Connect.protocol_options seamless=rail behaves like an RDP RemoteApp session: RailStatus
// negotiating -> active (mock.rail=refuse: refused), capability seamless_windows. LaunchRemoteApp is recorded as
// `rail_launch program=<p> dir=<d> args=<hex of the command line>` and answered OK with a new window (one WindowAdded
// per launch, title = the program) unless the program contains "missing" (NOT_FOUND). WindowCommand is recorded as
// `window_command action=<n> id=<id> rect=<x>,<y> <w>x<h>`; CLOSE removes the window, MINIMIZE / MAXIMIZE /
// RESTORE / RESIZE / MOVE_RESIZE update it.
// With mock.audio=1 every SetAudioPolicy is answered with AudioFormatChanged (playing / muted, volume).
// Transport (docs/protocol/worker-launch.md): by default the ring is a sealed memfd attached to
// FrameSurfaceCreated and credentials arrive through the one-shot descriptor (hello declares
// accepts_fd_credentials / publishes_fd_rings). Command-line flags, also read from the
// environment variable REMOTEWM_MOCK_WORKER_FLAGS (space separated; core launches workers with a
// fixed argv), select the legacy behaviour so tests cover both:
//   --legacy-rings         named POSIX shm ring announced by shm_name
//   --legacy-credentials   inline_secret accepted (and accepts_fd_credentials not declared)
// Metrics: frames_published = frames; bytes_sent = input events received; bytes_received =
// ReleaseAllInput count; input_latency_us_avg = now - event.monotonic_time_ns averaged since the
// last report. SetVisibility.target_fps is honoured (0 = tier default). Input contents are never logged.
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QTimer>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/log.h"
#include "remotewm/base/platform.h"
#include "remotewm/frame/frame_ring.h"  // must precede Qt headers (member named `slots`)
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/client.h"
#include "remotewm/vault/credential_delivery.h"
#include "worker_control.pb.h"

using namespace remotewm;

namespace {

const char* kGlyphs[16] = {"111101101101111", "010110010010111", "111001111100111", "111001111001111",
                           "101101111001001", "111100111001111", "111100111101111", "111001001001001",
                           "111101111101111", "111101111001111", "111101111101101", "110101110101110",
                           "111100100100111", "110101101101110", "111100111100111", "111100111100100"};

class MockWorker : public QObject {
    std::map<std::uint64_t, v1::RemoteWindow> railWindows_;  // RemoteApp (seamless=rail) windows
public:
    MockWorker(SessionId session, QString path, std::string token, bool legacyRings, bool legacyCredentials)
        : session_(session),
          client_(std::move(path)),
          token_(std::move(token)),
          legacyRings_(legacyRings),
          legacyCredentials_(legacyCredentials) {
        client_.setAutoReconnect(false);
        frameTimer_.setTimerType(Qt::PreciseTimer);
        connect(&frameTimer_, &QTimer::timeout, this, [this] { paint(); });
        connect(&metricsTimer_, &QTimer::timeout, this, [this] { sendMetrics(); });
        scriptTimer_.setSingleShot(true);
        lockTimer_.setSingleShot(true);
        connect(&lockTimer_, &QTimer::timeout, this, [this] { remoteLock(true); });
        connect(&controlTimer_, &QTimer::timeout, this, [this] { pollControl(); });
    }

    int start() {
        if (auto s = client_.connectBlocking(5000); !s) {
            log::error("mock-worker", "ipc.connect_failed", {{"reason", s.error().message}});
            return 2;
        }
        auto* conn = client_.connection();
        conn->onMessageWithFds<v1::CoreToWorker>(
            this, [this](const v1::CoreToWorker& m, ipc::ReceivedFds& fds) { onMessage(m, fds); });
        connect(&client_, &ipc::Client::disconnected, this, [this] {
            // Contract: a worker exits when its IPC connection closes (no orphan sessions).
            teardown(false);
            QCoreApplication::exit(0);
        });
        v1::WorkerToCore m;
        auto* h = m.mutable_hello();
        h->set_schema_version(ipc::kSchemaVersion);
        h->set_min_schema_version(ipc::kMinSchemaVersion);
        h->set_session_id(session_.value.toBytes());
        h->set_token(token_);
        h->set_protocol(v1::PROTOCOL_FAKE);
        h->set_worker_version("mock-0.1");
        h->set_pid(static_cast<std::uint32_t>(QCoreApplication::applicationPid()));
        h->set_accepts_fd_credentials(!legacyCredentials_);
        h->set_publishes_fd_rings(!legacyRings_);
        send(m);
        token_.assign(token_.size(), '\0');
        return 0;
    }

private:
    void send(v1::WorkerToCore& m, std::span<const int> fds = {}) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++seq_);
        m.set_monotonic_time_ns(frame::monotonicNowNs());
        (void)(fds.empty() ? client_.send(m) : client_.sendWithFds(m, fds));
    }

    void state(v1::WorkerConnectionState st, v1::ErrorCode code = v1::ERROR_CODE_OK, const char* text = "",
               bool retryable = false) {
        v1::WorkerToCore m;
        auto* c = m.mutable_connection_state_changed();
        c->set_state(st);
        if (code != v1::ERROR_CODE_OK) {
            c->mutable_error()->set_code(code);
            c->mutable_error()->set_message(text);
        }
        c->set_retryable(retryable);
        c->set_detail(text);
        send(m);
    }

    std::string opt(const char* key) const {
        auto it = connect_.protocol_options().find(key);
        return it == connect_.protocol_options().end() ? std::string() : it->second;
    }

    void onMessage(const v1::CoreToWorker& m, ipc::ReceivedFds& fds) {
        using C = v1::CoreToWorker;
        if (!helloOk_) {
            if (m.command_case() != C::kHelloReply || !m.hello_reply().accepted()) {
                QCoreApplication::exit(3);
                return;
            }
            helloOk_ = true;
            v1::WorkerToCore r;
            r.mutable_worker_ready()->set_protocol(v1::PROTOCOL_FAKE);
            r.mutable_worker_ready()->set_worker_version("mock-0.1");
            r.mutable_worker_ready()->set_engine_version("pattern");
            send(r);
            return;
        }
        switch (m.command_case()) {
            case C::kConnect:
                teardown(true);
                connect_ = m.connect();
                tier_ = connect_.initial_visibility();
                gatewayDone_ = false;
                recordConnect();
                beginConnect();
                break;
            case C::kCertificateDecision:
                if (phase_ == Phase::AwaitGatewayIdentity && m.certificate_decision().request_id() == identityReq_) {
                    if (!m.certificate_decision().accept()) {
                        phase_ = Phase::Idle;
                        state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_IDENTITY_MISMATCH,
                              "gateway identity rejected");
                    } else {
                        beginGatewayAuth();
                    }
                    break;
                }
                if (phase_ != Phase::AwaitIdentity || m.certificate_decision().request_id() != identityReq_)
                    break;
                if (!m.certificate_decision().accept()) {
                    phase_ = Phase::Idle;
                    state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_IDENTITY_MISMATCH, "identity rejected");
                } else {
                    beginAuth();
                }
                break;
            case C::kProvideCredential: {
                const bool forGateway = phase_ == Phase::AwaitGatewayCredential;
                if ((phase_ != Phase::AwaitCredential && !forGateway) ||
                    m.provide_credential().request_id() != authReq_)
                    break;
                v1::ProvideCredential pc = m.provide_credential();
                const std::string expected = forGateway ? std::string() : opt("mock.expect_password");
                const std::string expectedHash =
                    opt(forGateway ? "mock.expect_gateway_password_sha256" : "mock.expect_password_sha256");
                bool match = false;
                // fd mode refuses inline secrets exactly like a production worker.
                const auto policy = legacyCredentials_ ? vault::InlineSecretPolicy::AllowForTestsOnly
                                                       : vault::InlineSecretPolicy::Forbid;
                if (auto secret = vault::receiveCredential(pc, fds, policy)) {
                    record(std::string("credential via=") +
                           (m.provide_credential().secret_case() == v1::ProvideCredential::kCredentialFdPassed
                                ? "fd"
                                : "inline") +
                           " kind=" + std::to_string(static_cast<int>(pc.kind())) + " user=" + pc.username());
                    const QByteArrayView view(reinterpret_cast<const char*>(secret->data()),
                                              static_cast<qsizetype>(secret->size()));
                    if (!expectedHash.empty()) {
                        const QByteArray h = QCryptographicHash::hash(view, QCryptographicHash::Sha256).toHex();
                        match = ipc::constantTimeEqual(h.toStdString(), expectedHash);
                    } else {
                        match = secret->constantTimeEquals(std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(expected.data()), expected.size()));
                    }
                } else if (secret.error().code != ErrorCode::Cancelled) {
                    log::warn("mock-worker", "credential.rejected", {{"reason", secret.error().message}});
                }
                const bool ok = match && opt("mock.auth_fail") != "1";
                if (ok && forGateway) {
                    gatewayDone_ = true;
                    beginConnect();  // the gateway let us through: now the target host
                } else if (ok) {
                    becomeConnected();
                } else {
                    phase_ = Phase::Idle;
                    state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_UNAUTHENTICATED, "authentication failed");
                }
                break;
            }
            case C::kDisconnect:
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_DISCONNECTED, v1::ERROR_CODE_OK, "disconnected by request", false);
                break;
            case C::kSetVisibility:
                tier_ = m.set_visibility().tier();
                targetFps_ = m.set_visibility().target_fps();
                applyTier();
                break;
            case C::kInput: {
                if (phase_ != Phase::Connected)
                    break;
                ++inputEvents_;
                if (m.input().has_keyboard())
                    m.input().keyboard().pressed() ? ++keysDown_ : (keysDown_ > 0 ? --keysDown_ : 0);
                const std::uint64_t t = m.input().has_keyboard()  ? m.input().keyboard().monotonic_time_ns()
                                        : m.input().has_pointer() ? m.input().pointer().monotonic_time_ns()
                                                                  : 0;
                const std::uint64_t now = frame::monotonicNowNs();
                if (t != 0 && now >= t) {
                    latencySumUs_ += (now - t) / 1000;
                    ++latencySamples_;
                }
                break;
            }
            case C::kSetAudioPolicy: {
                const auto& p = m.set_audio_policy().policy();
                record("audio mode=" + std::to_string(static_cast<int>(p.mode())) +
                       " playback=" + (p.playback_enabled() ? "1" : "0") + " volume=" + std::to_string(p.volume()));
                if (opt("mock.audio") == "1" &&
                    phase_ == Phase::Connected) {  // like remotewm-rdp-worker: muted until told otherwise
                    v1::WorkerToCore r;
                    auto* a = r.mutable_audio_format_changed();
                    a->set_sample_rate(48000);
                    a->set_channels(2);
                    a->set_bits_per_sample(16);
                    a->set_codec("pcm_s16le");
                    a->set_playback_active(p.playback_enabled());
                    a->set_output_state(p.playback_enabled() ? v1::AUDIO_OUTPUT_STATE_PLAYING
                                                             : v1::AUDIO_OUTPUT_STATE_MUTED);
                    a->set_muted(!p.playback_enabled());
                    a->set_volume(p.volume() > 0 ? p.volume() : 1.0f);
                    send(r);
                }
                break;
            }
            case C::kRequestResolution: {
                if (phase_ != Phase::Connected)
                    break;
                const auto& d = m.request_resolution().display();
                std::string scales;
                for (auto sc : d.monitor_scale_percent())
                    scales += (scales.empty() ? "" : ";") + std::to_string(sc);
                record("resolution w=" + std::to_string(d.width()) + " h=" + std::to_string(d.height()) +
                       " automatic=" + (m.request_resolution().automatic() ? "1" : "0") +
                       " monitors=" + std::to_string(d.monitors_size()) +
                       " primary=" + std::to_string(d.primary_monitor_index()) + " scales=" + scales);
                v1::WorkerToCore res;
                auto* dr = res.mutable_display_request_result();
                if (opt("mock.resize_refuse") == "1") {
                    dr->mutable_error()->set_code(v1::ERROR_CODE_UNSUPPORTED);
                    dr->mutable_error()->set_message("server refused the layout (simulated)");
                    send(res);
                    break;
                }
                std::uint32_t w = d.width(), h = d.height();
                v1::WorkerToCore lay;
                auto* l = lay.mutable_remote_monitor_layout_changed();
                l->set_surface_id(surface_.value.toBytes());
                if (d.monitors_size() > 0) {
                    w = h = 0;
                    for (int i = 0; i < d.monitors_size(); ++i) {
                        auto* mon = l->add_monitors();
                        *mon->mutable_rect() = d.monitors(i);
                        mon->set_primary(static_cast<std::uint32_t>(i) == d.primary_monitor_index());
                        mon->set_scale_percent(i < d.monitor_scale_percent_size() ? d.monitor_scale_percent(i) : 100);
                        w = std::max<std::uint32_t>(
                            w, static_cast<std::uint32_t>(d.monitors(i).x()) + d.monitors(i).width());
                        h = std::max<std::uint32_t>(
                            h, static_cast<std::uint32_t>(d.monitors(i).y()) + d.monitors(i).height());
                    }
                } else {
                    auto* mon = l->add_monitors();
                    mon->mutable_rect()->set_width(w);
                    mon->mutable_rect()->set_height(h);
                    mon->set_primary(true);
                    mon->set_scale_percent(d.scale_percent() ? d.scale_percent() : 100);
                }
                l->set_desktop_width(w);
                l->set_desktop_height(h);
                l->set_matches_request(true);
                l->set_max_monitors(16);
                dr->set_applied(true);
                dr->set_width(w);
                dr->set_height(h);
                send(res);
                send(lay);
                break;
            }
            case C::kClipboardRequest: {  // core fetches the text of an offer we announced
                v1::WorkerToCore r;
                auto* d = r.mutable_clipboard_data();
                d->set_offer_id(m.clipboard_request().offer_id());
                const auto fmt = m.clipboard_request().format() == v1::CLIPBOARD_FORMAT_UNSPECIFIED
                                     ? v1::CLIPBOARD_FORMAT_TEXT_UTF8
                                     : m.clipboard_request().format();
                d->set_format(fmt);
                record("clipboard_requested format=" + std::to_string(static_cast<int>(fmt)));
                const auto& table = fmt == v1::CLIPBOARD_FORMAT_HTML ? htmlOffers_ : offers_;
                auto it = fmt == v1::CLIPBOARD_FORMAT_TEXT_UTF8 || fmt == v1::CLIPBOARD_FORMAT_HTML
                              ? table.find(m.clipboard_request().offer_id())
                              : table.end();
                if (it == table.end())
                    d->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
                else
                    d->set_data(it->second);
                send(r);
                break;
            }
            case C::kOfferClipboard: {  // explicit paste from the broker: fetch every offered format like a remote
                                        // would
                std::vector<v1::ClipboardFormat> formats;
                for (const auto& f : m.offer_clipboard().formats())
                    formats.push_back(f.format());
                if (formats.empty())
                    formats.push_back(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
                for (auto fmt : formats) {
                    v1::WorkerToCore r;
                    r.mutable_clipboard_request()->set_offer_id(m.offer_clipboard().offer_id());
                    r.mutable_clipboard_request()->set_format(fmt);
                    r.mutable_clipboard_request()->set_max_bytes(1u << 20);
                    send(r);
                }
                break;
            }
            case C::kClipboardData:
                if (m.clipboard_data().error().code() == v1::ERROR_CODE_OK)
                    record(std::string(m.clipboard_data().format() == v1::CLIPBOARD_FORMAT_HTML
                                           ? "clipboard_received_html "
                                           : "clipboard_received ") +
                           QByteArray::fromStdString(m.clipboard_data().data()).toHex().toStdString());
                else
                    record("clipboard_refused format=" + std::to_string(static_cast<int>(m.clipboard_data().format())) +
                           " code=" + std::to_string(static_cast<int>(m.clipboard_data().error().code())));
                break;
            case C::kReleaseAllInput:
                ++releases_;
                keysDown_ = 0;
                break;
            case C::kRequestFullRefresh:
                paint();
                break;
            case C::kShutdown: {
                teardown(true);
                v1::WorkerToCore e;
                e.mutable_worker_exiting()->set_exit_code(0);
                e.mutable_worker_exiting()->set_reason("shutdown");
                send(e);
                if (client_.connection())
                    client_.connection()->flush(500);
                QCoreApplication::exit(0);
                break;
            }
            case C::kLaunchRemoteApp: {
                const auto& l = m.launch_remote_app();
                record("rail_launch program=" + l.program() + " dir=" + l.working_dir() +
                       " args=" + QByteArray::fromStdString(l.arguments()).toHex().toStdString());
                v1::WorkerToCore r;
                auto* res = r.mutable_remote_app_launch_result();
                res->set_request_id(l.request_id());
                if (l.program().find("missing") != std::string::npos) {
                    res->set_rail_result(5);
                    res->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
                    res->mutable_error()->set_message("program not found on the host");
                    send(r);
                    break;
                }
                send(r);
                v1::RemoteWindow w;
                w.set_window_id(0x10000 + railWindows_.size() * 16);
                w.set_title(l.program());
                w.set_app_id(l.program());
                w.mutable_rect()->set_x(40 + 30 * static_cast<int>(railWindows_.size()));
                w.mutable_rect()->set_y(40);
                w.mutable_rect()->set_width(200);
                w.mutable_rect()->set_height(120);
                w.set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE | v1::WINDOW_STATE_FLAG_DECORATED |
                                  v1::WINDOW_STATE_FLAG_RESIZABLE);
                railWindows_[w.window_id()] = w;
                v1::WorkerToCore a;
                *a.mutable_window_added()->mutable_window() = w;
                send(a);
                break;
            }
            case C::kWindowCommand: {
                const auto& wc = m.window_command();
                record("window_command action=" + std::to_string(static_cast<int>(wc.action())) +
                       " id=" + std::to_string(wc.window_id()) + " rect=" + std::to_string(wc.rect().x()) + "," +
                       std::to_string(wc.rect().y()) + " " + std::to_string(wc.rect().width()) + "x" +
                       std::to_string(wc.rect().height()));
                auto it = railWindows_.find(wc.window_id());
                if (it == railWindows_.end())
                    break;
                v1::RemoteWindow& w = it->second;
                v1::WorkerToCore e;
                switch (wc.action()) {
                    case v1::WINDOW_ACTION_CLOSE:
                        e.mutable_window_removed()->set_window_id(w.window_id());
                        railWindows_.erase(it);
                        send(e);
                        break;
                    case v1::WINDOW_ACTION_MINIMIZE:
                        w.set_state_flags(v1::WINDOW_STATE_FLAG_MINIMIZED | v1::WINDOW_STATE_FLAG_DECORATED);
                        break;
                    case v1::WINDOW_ACTION_MAXIMIZE:
                        w.set_maximised(true);
                        break;
                    case v1::WINDOW_ACTION_RESTORE:
                        w.set_maximised(false);
                        w.set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE | v1::WINDOW_STATE_FLAG_DECORATED);
                        break;
                    case v1::WINDOW_ACTION_RESIZE:
                    case v1::WINDOW_ACTION_MOVE_RESIZE:
                        if (wc.action() == v1::WINDOW_ACTION_MOVE_RESIZE) {
                            w.mutable_rect()->set_x(wc.rect().x());
                            w.mutable_rect()->set_y(wc.rect().y());
                        }
                        w.mutable_rect()->set_width(wc.rect().width());
                        w.mutable_rect()->set_height(wc.rect().height());
                        break;
                    default:
                        break;
                }
                if (wc.action() != v1::WINDOW_ACTION_CLOSE && railWindows_.count(wc.window_id())) {
                    *e.mutable_window_changed()->mutable_window() = w;
                    send(e);
                }
                break;
            }
            case C::kFileClipboardOffer:
                onFileOffer(m.file_clipboard_offer());
                break;
            case C::kFileClipboardFds:
                onFileFds(m.file_clipboard_fds(), fds);
                break;
            case C::kFileClipboardCancel:
                record("file_cancel");
                fileOffer_.reset();
                break;
            case C::kRemoteFileRead:
                onRemoteRead(m.remote_file_read());
                break;
            case C::kRemoteFileCancel:
                record("remote_file_cancel");
                break;
            default:
                break;  // clipboard/audio commands: the mock has nothing to do
        }
    }

    void recordConnect() {
        const auto& c = connect_;
        record("connect gateway=" + c.gateway_host() + ":" + std::to_string(c.gateway_port()) +
               " gw_user=" + c.gateway_username() + " gw_pin=" + c.gateway_pinned_fingerprint_sha256() +
               " drive=" + (c.drive_redirection().enabled() ? c.drive_redirection().directory() : "-") + " drive_ro=" +
               (c.drive_redirection().read_only() ? "1" : "0") + " drive_name=" + c.drive_redirection().name() +
               " html=" + (c.clipboard_policy().allow_html() ? "1" : "0") +
               " images=" + (c.clipboard_policy().allow_images() ? "1" : "0") +
               " monitors=" + std::to_string(c.display().monitors_size()) +
               " primary=" + std::to_string(c.display().primary_monitor_index()));
    }

    // RDP Gateway stage: the gateway's certificate first (gateway=true), then its own credential.
    void beginGateway() {
        const std::string fp = opt("mock.gateway_fingerprint");
        const std::string pinned = connect_.gateway_pinned_fingerprint_sha256();
        state(v1::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY);
        v1::WorkerToCore m;
        auto* o = m.mutable_peer_identity_observed();
        o->mutable_identity()->set_fingerprint_sha256(fp);
        o->mutable_identity()->set_subject("CN=mock-gateway");
        o->mutable_identity()->set_encrypted_transport(true);
        o->set_gateway(true);
        o->set_matches_pinned(!pinned.empty() && pinned == fp);
        o->set_changed_from_pinned(!pinned.empty() && pinned != fp);
        if (o->changed_from_pinned()) {
            o->set_request_id(0);
            send(m);
            phase_ = Phase::Idle;
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_IDENTITY_MISMATCH,
                  "gateway pinned fingerprint mismatch");
            return;
        }
        identityReq_ = ++reqCounter_;
        o->set_request_id(identityReq_);
        phase_ = Phase::AwaitGatewayIdentity;
        send(m);
    }
    void beginGatewayAuth() {
        if (opt("mock.expect_gateway_password_sha256").empty()) {
            gatewayDone_ = true;
            beginConnect();
            return;
        }
        state(v1::WORKER_CONNECTION_STATE_AUTHENTICATING);
        v1::WorkerToCore m;
        auto* a = m.mutable_authentication_requested();
        authReq_ = ++reqCounter_;
        a->set_request_id(authReq_);
        a->set_kind(v1::CREDENTIAL_KIND_GATEWAY_PASSWORD);
        a->set_username_hint(connect_.gateway_username());
        a->set_prompt("mock gateway password");
        phase_ = Phase::AwaitGatewayCredential;
        send(m);
    }

    void beginConnect() {
        state(v1::WORKER_CONNECTION_STATE_CONNECTING);
        if (!gatewayDone_ && !opt("mock.gateway_fingerprint").empty() && !connect_.gateway_host().empty()) {
            beginGateway();
            return;
        }
        std::string fp = opt("mock.fingerprint");
        if (const std::string file = opt("mock.fingerprint_file"); !file.empty()) {
            QFile f(QString::fromStdString(file));
            if (f.open(QIODevice::ReadOnly))
                fp = f.readAll().trimmed().toStdString();
        }
        if (const std::string gate = opt("mock.unreachable_file");
            !gate.empty() && QFile::exists(QString::fromStdString(gate))) {
            phase_ = Phase::Idle;
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_UNAVAILABLE, "host unreachable (simulated)", true);
            return;
        }
        if (const std::string gate = opt("mock.refuse_file");
            !gate.empty() && QFile::exists(QString::fromStdString(gate))) {
            phase_ = Phase::Idle;
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_UNSUPPORTED, kRefusal, false);
            return;
        }
        if (fp.empty()) {
            beginAuth();
            return;
        }
        const std::string pinned = connect_.security().pinned_fingerprint_sha256();
        state(v1::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY);
        v1::WorkerToCore m;
        auto* o = m.mutable_peer_identity_observed();
        o->mutable_identity()->set_fingerprint_sha256(fp);
        o->mutable_identity()->set_subject("CN=mock");
        o->mutable_identity()->set_encrypted_transport(true);
        o->set_matches_pinned(!pinned.empty() && pinned == fp);
        o->set_changed_from_pinned(!pinned.empty() && pinned != fp);
        if (o->changed_from_pinned()) {  // fail closed (UC-017): report and disconnect
            o->set_request_id(0);
            send(m);
            phase_ = Phase::Idle;
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_IDENTITY_MISMATCH, "pinned fingerprint mismatch");
            return;
        }
        identityReq_ = ++reqCounter_;
        o->set_request_id(identityReq_);
        phase_ = Phase::AwaitIdentity;
        send(m);
    }

    void beginAuth() {
        if (opt("mock.expect_password").empty() && opt("mock.expect_password_sha256").empty() &&
            opt("mock.auth_fail") != "1") {
            becomeConnected();
            return;
        }
        state(v1::WORKER_CONNECTION_STATE_AUTHENTICATING);
        v1::WorkerToCore m;
        auto* a = m.mutable_authentication_requested();
        authReq_ = ++reqCounter_;
        a->set_request_id(authReq_);
        a->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
        a->set_username_hint(connect_.username());
        a->set_prompt("mock password");
        phase_ = Phase::AwaitCredential;
        send(m);
    }

    void becomeConnected() {
        const auto num = [&](const char* k, std::uint32_t def) {
            const std::string v = opt(k);
            const long n = v.empty() ? 0 : std::strtol(v.c_str(), nullptr, 10);
            return n > 0 && n <= 4096 ? static_cast<std::uint32_t>(n) : def;
        };
        ++generation_;
        auto ring = legacyRings_
                        ? frame::FrameRingWriter::create(frame::makeRingName(session_, generation_),
                                                         num("mock.width", 320), num("mock.height", 200), 3)
                        : frame::FrameRingWriter::createMemfd(num("mock.width", 320), num("mock.height", 200), 3);
        if (!ring) {
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_INTERNAL, "cannot create frame ring");
            return;
        }
        ring_.emplace(std::move(*ring));
        surface_ = SurfaceId::generate();
        v1::WorkerToCore caps;
        auto* c = caps.mutable_capabilities_changed()->mutable_capabilities();
        const std::string capsProto = opt("mock.caps_protocol");
        c->set_protocol(capsProto == "vnc"   ? v1::PROTOCOL_VNC
                        : capsProto == "rdp" ? v1::PROTOCOL_RDP
                                             : v1::PROTOCOL_FAKE);
        c->set_mode(connect_.session_mode());
        c->mutable_audio()->set_playback(opt("mock.audio") == "1");
        c->mutable_clipboard()->set_text(true);
        c->mutable_clipboard()->set_files(opt("mock.files") == "1");
        c->mutable_input()->set_unicode_text(true);
        c->mutable_input()->set_keysyms(true);
        c->mutable_session()->set_suppress_output(true);
        c->mutable_video()->set_dynamic_resolution(opt("mock.dynamic_resolution") == "1");
        c->mutable_video()->set_multi_monitor(opt("mock.dynamic_resolution") == "1");
        c->set_drive_redirection(connect_.drive_redirection().enabled());
        c->set_drive_redirection_read_only(connect_.drive_redirection().enabled() &&
                                           connect_.drive_redirection().read_only());
        c->mutable_clipboard()->set_html(connect_.clipboard_policy().allow_html());
        c->mutable_clipboard()->set_images(connect_.clipboard_policy().allow_images());
        c->mutable_identity()->set_encrypted_transport(!opt("mock.fingerprint").empty());
        send(caps);
        v1::WorkerToCore sc;
        auto* f = sc.mutable_frame_surface_created();
        f->set_surface_id(surface_.value.toBytes());
        if (ring_->isMemfd())
            f->set_ring_fd_attached(true);
        else
            f->set_shm_name(ring_->name());
        f->set_width(ring_->width());
        f->set_height(ring_->height());
        f->set_stride(ring_->stride());
        f->set_pixel_format(v1::PIXEL_FORMAT_BGRX8888);
        f->set_buffer_count(ring_->geometry().bufferCount);
        f->set_shm_size_bytes(ring_->geometry().totalSize);
        f->set_generation(generation_);
        const int ringFd = ring_->fd();
        if (ring_->isMemfd())
            send(sc, std::span<const int>(&ringFd, 1));
        else
            send(sc);
        phase_ = Phase::Connected;
        state(v1::WORKER_CONNECTION_STATE_CONNECTED);
        if (opt("seamless") == "rail") {
            railWindows_.clear();
            v1::WorkerToCore st;
            st.mutable_rail_status()->set_state("negotiating");
            send(st);
            const bool refuse = opt("mock.rail") == "refuse";
            v1::WorkerToCore done;
            done.mutable_rail_status()->set_state(refuse ? "refused" : "active");
            done.mutable_rail_status()->set_detail(refuse ? "mock: RemoteApp refused"
                                                          : "mock: RemoteApp handshake done");
            done.mutable_rail_status()->set_server_build(22631);
            send(done);
            if (!refuse) {
                v1::WorkerToCore k = caps;
                k.mutable_capabilities_changed()->mutable_capabilities()->set_seamless_windows(true);
                send(k);
            }
        }
        paint();
        applyTier();
        metricsTimer_.start(static_cast<int>(num("mock.metrics_ms", 1000)));
        if (!opt("mock.control_file").empty())
            controlTimer_.start(50);
        if (const std::string v = opt("mock.remote_lock_after_ms"); !v.empty())
            lockTimer_.start(std::atoi(v.c_str()));
        scriptTimer_.disconnect();
        if (const std::string v = opt("mock.crash_after_ms"); !v.empty()) {
            connect(&scriptTimer_, &QTimer::timeout, this, [] { std::abort(); });
            scriptTimer_.start(std::atoi(v.c_str()));
        } else if (const std::string d = opt("mock.drop_after_ms"); !d.empty()) {
            connect(&scriptTimer_, &QTimer::timeout, this, [this] {
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_DISCONNECTED, v1::ERROR_CODE_UNAVAILABLE, "simulated transport drop",
                      true);
            });
            scriptTimer_.start(std::atoi(d.c_str()));
        } else if (const std::string r = opt("mock.refuse_after_ms"); !r.empty()) {
            connect(&scriptTimer_, &QTimer::timeout, this, [this] {
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_UNSUPPORTED, kRefusal, false);
            });
            scriptTimer_.start(std::atoi(r.c_str()));
        }
    }
    static constexpr const char* kRefusal =
        "the server requires H.264 (AVC420) graphics, which this build cannot decode (simulated)";

    void applyTier() {
        if (phase_ != Phase::Connected)
            return;
        int fps = 0;
        switch (tier_) {
            case v1::VISIBILITY_TIER_FOCUSED:
                fps = 30;
                break;
            case v1::VISIBILITY_TIER_VISIBLE:
            case v1::VISIBILITY_TIER_UNSPECIFIED:
                fps = 10;
                break;
            case v1::VISIBILITY_TIER_THUMBNAIL:
                fps = 2;
                break;
            default:
                fps = 0;
                break;  // hidden / shielded / disconnected: no output at all
        }
        if (fps != 0 && targetFps_ != 0)
            fps = static_cast<int>(std::min<std::uint32_t>(targetFps_, 60));
        if (fps == 0)
            frameTimer_.stop();
        else
            frameTimer_.start(1000 / fps);
        record("visibility tier=" + std::to_string(static_cast<int>(tier_)) + " fps=" + std::to_string(fps));
    }

    void record(const std::string& line) {
        const std::string path = opt("mock.record_file");
        if (path.empty())
            return;
        QFile f(QString::fromStdString(path));
        if (f.open(QIODevice::WriteOnly | QIODevice::Append))
            f.write(QByteArray::fromStdString(line) + "\n");
    }

    void remoteLock(bool locked) {
        if (phase_ != Phase::Connected)
            return;
        v1::WorkerToCore m;
        m.mutable_remote_session_locked()->set_locked(locked);
        send(m);
    }

    void pollControl() {
        QFile f(QString::fromStdString(opt("mock.control_file")));
        if (!f.open(QIODevice::ReadOnly) || !f.seek(controlOffset_))
            return;
        while (!f.atEnd()) {
            const QByteArray line = f.readLine();
            if (!line.endsWith('\n'))
                break;  // partial line: wait for the writer
            controlOffset_ = f.pos();
            const QList<QByteArray> parts = line.trimmed().split(' ');
            if (parts.isEmpty() || phase_ != Phase::Connected)
                continue;
            if (parts[0] == "clip" && parts.size() == 2) {
                const std::string text = QByteArray::fromHex(parts[1]).toStdString();
                auto id = ipc::generateToken(16);
                if (!id)
                    continue;
                offers_[*id] = text;
                while (offers_.size() > 8)
                    offers_.erase(offers_.begin());
                v1::WorkerToCore m;
                auto* o = m.mutable_clipboard_offer();
                o->set_offer_id(*id);
                auto* fmt = o->add_formats();
                fmt->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
                fmt->set_size_bytes(text.size());
                o->set_total_size_bytes(text.size());
                send(m);
            } else if (parts[0] == "clipl" && parts.size() >= 2) {  // lazy: sizes unknown until requested
                auto id = ipc::generateToken(16);
                if (!id)
                    continue;
                v1::WorkerToCore m;
                auto* o = m.mutable_clipboard_offer();
                o->set_offer_id(*id);
                if (parts[1] != "-") {
                    offers_[*id] = QByteArray::fromHex(parts[1]).toStdString();
                    o->add_formats()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
                }
                if (parts.size() >= 3) {
                    htmlOffers_[*id] = QByteArray::fromHex(parts[2]).toStdString();
                    o->add_formats()->set_format(v1::CLIPBOARD_FORMAT_HTML);
                }
                while (offers_.size() > 8)
                    offers_.erase(offers_.begin());
                while (htmlOffers_.size() > 8)
                    htmlOffers_.erase(htmlOffers_.begin());
                send(m);
            } else if (parts[0] == "files" || parts[0] == "files_clear") {
                v1::WorkerToCore m;
                auto* l = m.mutable_remote_file_list();
                auto id = ipc::generateToken(16);
                if (!id)
                    continue;
                remoteList_ = *id;
                remoteSizes_.clear();
                l->set_list_id(*id);
                l->set_cleared(parts[0] == "files_clear");
                for (int i = 1; i < parts.size(); ++i) {
                    const QList<QByteArray> fields = parts[i].split(':');
                    if (fields.size() < 2)
                        continue;
                    auto* e = l->add_entries();
                    e->set_index(static_cast<std::uint32_t>(i - 1));
                    e->set_path(fields[0].toStdString());
                    e->set_directory(fields.size() >= 3 && fields[2] == "d");
                    e->set_size(e->directory() ? 0 : fields[1].toULongLong());
                    remoteSizes_.push_back(e->size());
                }
                send(m);
            } else if (parts[0] == "remote_lock" && parts.size() == 2) {
                remoteLock(parts[1] == "1");
            } else if (parts[0] == "console" && parts.size() == 2) {
                v1::WorkerToCore m;  // what remotewm-stream-worker reports from the sender's Status flags
                auto* l = m.mutable_remote_session_locked();
                l->set_locked(parts[1] == "locked" || parts[1] == "logon");
                l->set_console_state(parts[1].toStdString());
                send(m);
            } else if (parts[0] == "drop") {
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_DISCONNECTED, v1::ERROR_CODE_UNAVAILABLE, "simulated transport drop",
                      true);
                return;
            } else if (parts[0] == "crash") {
                std::abort();
            }
        }
    }

    void paint() {
        if (phase_ != Phase::Connected || !ring_)
            return;
        auto px = ring_->beginFrame(frame::BeginMode::Discard);
        if (px.empty())
            return;
        const std::uint32_t w = ring_->width(), h = ring_->height(), stride = ring_->stride();
        const auto& id = session_.value.bytes;
        ++tick_;
        for (std::uint32_t y = 0; y < h; ++y) {
            auto* row = reinterpret_cast<std::uint8_t*>(px.data()) + std::size_t{y} * stride;
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint32_t band = (x * 8 / w);
                const bool bar = ((x + tick_ * 4) % w) < 12;
                row[x * 4 + 0] = bar ? 255 : static_cast<std::uint8_t>(id[band] ^ (y & 0x1f));
                row[x * 4 + 1] = bar ? 255 : id[(band + 5) % 16];
                row[x * 4 + 2] = bar ? 255 : id[(band + 11) % 16];
                row[x * 4 + 3] = 255;
            }
        }
        // Label: first 8 hex digits of the session id, 3x5 font scaled x4.
        const int scale = 4;
        for (int d = 0; d < 8; ++d) {
            const int nib = (id[static_cast<std::size_t>(d / 2)] >> (d % 2 ? 0 : 4)) & 15;
            for (int gy = 0; gy < 5; ++gy)
                for (int gx = 0; gx < 3; ++gx) {
                    const bool on = kGlyphs[nib][gy * 3 + gx] == '1';
                    for (int sy = 0; sy < scale; ++sy)
                        for (int sx = 0; sx < scale; ++sx) {
                            const std::uint32_t x = static_cast<std::uint32_t>(8 + d * 4 * scale + gx * scale + sx);
                            const std::uint32_t y = static_cast<std::uint32_t>(8 + gy * scale + sy);
                            if (x >= w || y >= h)
                                continue;
                            auto* p = reinterpret_cast<std::uint8_t*>(px.data()) + std::size_t{y} * stride + x * 4;
                            p[0] = p[1] = p[2] = on ? 255 : 0;
                        }
                }
        }
        if (!ring_->publish({}, true))
            return;
        ++frames_;
        v1::WorkerToCore m;
        auto* f = m.mutable_frame_ready();
        f->set_surface_id(surface_.value.toBytes());
        f->set_frame_sequence(ring_->publishedFrame());
        f->set_full(true);
        f->set_generation(generation_);
        f->set_capture_time_ns(frame::monotonicNowNs());
        send(m);
    }

    void sendMetrics() {
        v1::WorkerToCore m;
        auto* x = m.mutable_metrics_updated();
        x->set_frames_decoded(frames_);
        x->set_frames_published(frames_);
        x->set_bytes_sent(inputEvents_);
        x->set_bytes_received(releases_);
        x->set_input_latency_us_avg(latencySamples_ ? static_cast<std::uint32_t>(latencySumUs_ / latencySamples_) : 0);
        latencySumUs_ = latencySamples_ = 0;
        x->set_current_fps_x10(
            frameTimer_.isActive() ? static_cast<std::uint32_t>(10000 / std::max(1, frameTimer_.interval())) : 0);
        send(m);
    }

    void teardown(bool announce) {
        frameTimer_.stop();
        metricsTimer_.stop();
        scriptTimer_.stop();
        lockTimer_.stop();
        keysDown_ = 0;  // release everything on disconnect
        if (ring_) {
            if (announce) {
                v1::WorkerToCore m;
                m.mutable_frame_surface_destroyed()->set_surface_id(surface_.value.toBytes());
                m.mutable_frame_surface_destroyed()->set_generation(generation_);
                send(m);
            }
            ring_.reset();
        }
        phase_ = Phase::Idle;
    }

    enum class Phase { Idle, AwaitGatewayIdentity, AwaitGatewayCredential, AwaitIdentity, AwaitCredential, Connected };
    bool gatewayDone_ = false;
    std::map<std::string, std::string> htmlOffers_;  // announced offer id -> HTML fragment
    // ---- file drag and drop (mock.files=1)
    struct FileOffer {
        std::string transfer;
        std::vector<v1::FileEntryInfo> entries;
        std::uint32_t fdCount = 0;
        std::map<std::uint32_t, int> fds;  // entry index -> descriptor (owned)
        bool paste = false;
        std::int32_t x = 0, y = 0;
        ~FileOffer() {
            for (auto& [i, fd] : fds)
                remotewm::platform::closeDescriptor(fd);
        }
    };
    std::unique_ptr<FileOffer> fileOffer_;
    std::string remoteList_;
    std::vector<std::uint64_t> remoteSizes_;

    void fileStatus(v1::FileClipboardState st, std::uint64_t served = 0, std::uint64_t reads = 0,
                    std::uint32_t touched = 0) {
        if (!fileOffer_)
            return;
        v1::WorkerToCore m;
        auto* s = m.mutable_file_clipboard_status();
        s->set_transfer_id(fileOffer_->transfer);
        s->set_state(st);
        s->set_bytes_served(served);
        s->set_reads(reads);
        s->set_files_touched(touched);
        send(m);
    }
    void onFileOffer(const v1::FileClipboardOffer& o) {
        if (fileOffer_)
            fileStatus(v1::FILE_CLIPBOARD_STATE_REPLACED);
        fileOffer_ = std::make_unique<FileOffer>();
        fileOffer_->transfer = o.transfer_id();
        fileOffer_->entries.assign(o.entries().begin(), o.entries().end());
        fileOffer_->fdCount = o.fd_count();
        fileOffer_->paste = o.paste();
        fileOffer_->x = o.x();
        fileOffer_->y = o.y();
        std::string names;
        for (const auto& e : o.entries())
            names += (names.empty() ? "" : "|") + e.path() + (e.directory() ? "/" : "");
        record("file_offer entries=" + std::to_string(o.entries_size()) + " fds=" + std::to_string(o.fd_count()) +
               " paste=" + (o.paste() ? "1" : "0") + " window=" + std::to_string(o.window_id()) +
               " at=" + std::to_string(o.x()) + "," + std::to_string(o.y()) +
               " names=" + QByteArray::fromStdString(names).toHex().toStdString());
        if (o.fd_count() == 0)
            filesAnnounced();
    }
    void onFileFds(const v1::FileClipboardFds& f, ipc::ReceivedFds& fds) {
        if (!fileOffer_ || f.transfer_id() != fileOffer_->transfer)
            return;
        for (int i = 0; i < f.entry_index_size() && static_cast<std::size_t>(i) < fds.size(); ++i) {
            const int fd = fds.take(static_cast<std::size_t>(i));
            if (fd >= 0)
                fileOffer_->fds[f.entry_index(i)] = fd;
        }
        if (fileOffer_->fds.size() == fileOffer_->fdCount)
            filesAnnounced();
    }
    void filesAnnounced() {
        fileStatus(v1::FILE_CLIPBOARD_STATE_ANNOUNCED);
        if (fileOffer_->paste) {
            record("file_paste at=" + std::to_string(fileOffer_->x) + "," + std::to_string(fileOffer_->y));
            fileStatus(v1::FILE_CLIPBOARD_STATE_PASTED);
        }
        if (opt("mock.files_read") == "0")
            return;
        // A pasting application reads every file (one per event-loop turn, like a slow reader).
        QTimer::singleShot(20, qApp, [this, t = fileOffer_->transfer] { readNextFile(t, 0, 0, 0, 0); });
    }
    void readNextFile(const std::string& transfer, std::size_t at, std::uint64_t served, std::uint64_t reads,
                      std::uint32_t touched) {
        if (!fileOffer_ || fileOffer_->transfer != transfer)
            return;
        while (at < fileOffer_->entries.size() && fileOffer_->entries[at].directory()) {
            ++at;
            ++touched;
        }
        if (at >= fileOffer_->entries.size())
            return;
        const auto& e = fileOffer_->entries[at];
        QCryptographicHash sha(QCryptographicHash::Sha256);
        std::uint64_t got = 0;
        auto it = fileOffer_->fds.find(e.index());
        std::vector<char> buf(256 * 1024);
        while (it != fileOffer_->fds.end() && got < e.size()) {
            const long n = remotewm::platform::readAt(
                it->second, buf.data(), static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), e.size() - got)),
                got);
            if (n <= 0)
                break;
            sha.addData(QByteArrayView(buf.data(), n));
            got += static_cast<std::uint64_t>(n);
            ++reads;
        }
        served += got;
        record("file_read index=" + std::to_string(e.index()) + " bytes=" + std::to_string(got) +
               " sha=" + sha.result().toHex().toStdString());
        fileStatus(v1::FILE_CLIPBOARD_STATE_SERVING, served, reads, touched + 1);
        QTimer::singleShot(5, qApp, [this, transfer, at, served, reads, touched] {
            readNextFile(transfer, at + 1, served, reads, touched + 1);
        });
    }
    void onRemoteRead(const v1::RemoteFileRead& r) {
        record("remote_read index=" + std::to_string(r.index()) + " offset=" + std::to_string(r.offset()) +
               " length=" + std::to_string(r.length()));
        auto answer = [this, r] {
            v1::WorkerToCore m;
            auto* d = m.mutable_remote_file_data();
            d->set_list_id(r.list_id());
            d->set_request_id(r.request_id());
            if (r.list_id() != remoteList_ || r.index() >= remoteSizes_.size() ||
                r.offset() > remoteSizes_[r.index()]) {
                d->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
            } else {
                const std::uint64_t n = std::min<std::uint64_t>(r.length(), remoteSizes_[r.index()] - r.offset());
                std::string bytes(n, '\0');
                for (std::uint64_t k = 0; k < n; ++k)
                    bytes[k] = static_cast<char>((r.index() * 31 + r.offset() + k) & 0xff);
                d->set_data(bytes);
            }
            send(m);
        };
        const int delay = std::atoi(opt("mock.files_read_delay_ms").c_str());
        if (delay > 0)
            QTimer::singleShot(delay, qApp, answer);
        else
            answer();
    }
    SessionId session_;
    ipc::Client client_;
    std::string token_;
    bool legacyRings_ = false, legacyCredentials_ = false;
    bool helloOk_ = false;
    std::uint64_t seq_ = 0;
    v1::Connect connect_;
    Phase phase_ = Phase::Idle;
    std::uint64_t reqCounter_ = 0, identityReq_ = 0, authReq_ = 0;
    std::optional<frame::FrameRingWriter> ring_;
    SurfaceId surface_;
    std::uint64_t generation_ = 0;
    v1::VisibilityTier tier_ = v1::VISIBILITY_TIER_VISIBLE;
    std::uint32_t targetFps_ = 0;
    QTimer frameTimer_, metricsTimer_, scriptTimer_, lockTimer_, controlTimer_;
    qint64 controlOffset_ = 0;
    std::map<std::string, std::string> offers_;  // announced offer id -> text
    std::uint64_t latencySumUs_ = 0, latencySamples_ = 0;
    std::uint32_t tick_ = 0;
    std::uint64_t frames_ = 0, inputEvents_ = 0, releases_ = 0;
    int keysDown_ = 0;
};

std::string unhex(const std::string& hex) {
    std::string out;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const int a = v(hex[i]), b = v(hex[i + 1]);
        if (a < 0 || b < 0)
            return {};
        out.push_back(static_cast<char>((a << 4) | b));
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    log::setProcessName("remotewm-mock-worker");
    QString ipcPath;
    std::optional<SessionId> session;
    bool tokenStdin = false;
    bool legacyRings = false, legacyCredentials = false;
    QStringList args = app.arguments();
    args += QString::fromLocal8Bit(qgetenv("REMOTEWM_MOCK_WORKER_FLAGS")).split(' ', Qt::SkipEmptyParts);
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == "--legacy-rings")
            legacyRings = true;
        if (args[i] == "--legacy-credentials")
            legacyCredentials = true;
        if (args[i] == "--session-id" && i + 1 < args.size())
            session = SessionId::parse(args[++i].toStdString());
        else if (args[i] == "--ipc" && i + 1 < args.size())
            ipcPath = args[++i];
        else if (args[i] == "--token-stdin")
            tokenStdin = true;
    }
    if (!session || ipcPath.isEmpty() || !tokenStdin) {
        std::fprintf(stderr,
                     "usage: remotewm-mock-worker --session-id <uuid> --ipc <socket> --token-stdin "
                     "[--legacy-rings] [--legacy-credentials]\n");
        return 64;
    }
    std::string hex;
    std::getline(std::cin, hex);
    std::string token = unhex(hex);
    hex.assign(hex.size(), '\0');
    if (token.empty())
        return 65;
    MockWorker worker(*session, ipcPath, std::move(token), legacyRings, legacyCredentials);
    if (int rc = worker.start(); rc != 0)
        return rc;
    return app.exec();
}
