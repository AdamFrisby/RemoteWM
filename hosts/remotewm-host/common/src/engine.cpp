#include "remotewm/host/engine.h"

#include <algorithm>
#include <chrono>
#include <charconv>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <utility>

#include "file_channel.h"
#include "remotewm/base/log.h"
#include "remotewm/host/capture_manager.h"
#include "remotewm/host/load.h"
#include "remotewm/host/net.h"
#include "remotewm/seamless/protocol.h"

using namespace remotewm::seamless;

namespace remotewm::host {

namespace {

constexpr const char* kLog = "host.agent";
std::uint64_t nowMs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// Printable ASCII, bounded: controller-chosen text that reaches logs and the local awareness display.
std::string sanitiseLabel(std::string_view in) {
    std::string out;
    for (char c : in.substr(0, 64)) out.push_back(c >= 0x20 && c < 0x7F ? c : '?');
    return out;
}

// One controller connection. Output is non-blocking and buffered: control messages are always queued, frames are
// only produced while the buffer is empty, so a slow link delays frames instead of piling them up.
struct Client {
    int id = 0;
    SocketHandle sock = kInvalidSocket;
    std::string label;
    bool dead = false;
    bool wantsInput = false;  // v2 observer waiting for input
    std::string outbuf;
    std::size_t outOff = 0;
    std::size_t maxOut = 96u << 20;
    StreamFramer framer{64 * 1024, transfer::maxMessageBytes(transfer::Limits{}) + 16};
    std::unique_ptr<FileChannel> files;
    std::uint8_t requested = 0, allowed = 0;
    std::uint32_t clipboardSequence = 0;
    std::string clipboardToken;
    std::uint8_t clipboardFormat = 0;
    RemoteWindowId playbackWindow = 0;
    std::uint32_t playbackPid = 0;
    bool playbackFailed = false;
    bool subscribed = false, permissionsDue = false;
    int badRequests = 0;
    bool v2 = false, frames = false, input = false;
    int version = 1;
    ClientIdentity ident;
    std::uint32_t statsIntervalMs = 0;
    std::uint64_t statsDue = 0;
    CpuTimes cpuPrev;
    std::uint64_t syncSent = 0, syncAcked = 0;

    bool drained() const { return outOff >= outbuf.size(); }
    bool mayStream() const { return frames && drained() && syncSent - syncAcked < kMaxUnackedSyncs; }
    bool flush() {
        while (outOff < outbuf.size()) {
            const auto io = net::sendSome(sock, outbuf.data() + outOff, outbuf.size() - outOff);
            if (io.status == net::IoStatus::WouldBlock) break;
            if (io.status != net::IoStatus::Ok) return false;
            outOff += io.bytes;
        }
        if (drained()) { outbuf.clear(); outOff = 0; }
        else if (outOff > (1u << 20)) { outbuf.erase(0, outOff); outOff = 0; }
        return true;
    }
    bool send(const std::string& s) {
        if (dead) return false;
        if (outbuf.size() - outOff + s.size() > maxOut) return false;  // controller stopped reading
        outbuf += s;
        return flush();
    }
};

// Serialises injection from several clients into the one desktop (protocol v3 "Input").
class InputArbiter {
public:
    explicit InputArbiter(HostBackend& b) : b_(b) {}

    std::string pointer(int client, const RemoteWindow& w, const PointerInput& in) {
        using A = PointerInput::Action;
        if (in.action == A::ButtonDown) {
            if (buttons_ && buttonClient_ != client) releaseButtons();  // a button-down takes the pointer over
            if (keysHeld_ && keyClient_ != client) releaseKeys();
            buttonClient_ = client;
            buttonWindow_ = w.id;
        } else if (in.action == A::ButtonUp) {
            if (!buttons_ || buttonClient_ != client) return {};  // released already when another client took over
        } else if (buttons_ && buttonClient_ != client) {
            return "pointer_busy";  // the drag in progress wins
        }
        std::string err = b_.pointer(w, in);
        if (err.empty() && in.button < 32) {
            if (in.action == A::ButtonDown) buttons_ |= 1u << in.button;
            else if (in.action == A::ButtonUp) buttons_ &= ~(1u << in.button);
        }
        if (!buttons_) buttonClient_ = 0;
        return err;
    }
    std::string key(int client, const RemoteWindow& w, const KeyInput& in) {
        if (in.down) {
            if (keysHeld_ && keyClient_ != client) releaseKeys();  // no modifier leaks into another client's typing
            if (buttons_ && buttonClient_ != client) releaseButtons();
            keyClient_ = client;
        } else if (keyClient_ != client) {
            return {};  // key-up of a client that is no longer injecting: its keys were released already
        }
        std::string err = b_.key(w, in);
        if (err.empty() && in.down) {
            keysHeld_ = true;
            keyTarget_ = w.id;
            keyTargetManaged_ = !w.state.overrideRedirect;
        }
        return err;
    }
    bool dragging(int client, RemoteWindowId id) const { return buttonClient_ == client && buttonWindow_ == id && (buttons_ & 2u); }
    void finishDrag() { releaseButtons(); }
    void clientGone(int client) {
        if (keyClient_ == client) { if (keysHeld_) releaseKeys(); keyClient_ = 0; }
        if (buttonClient_ == client) { if (buttons_) releaseButtons(); buttonClient_ = 0; }
    }
    // Keys held for a window that lost the focus are released (never leave a modifier stuck elsewhere).
    void focusCheck(RemoteWindowId focused) {
        if (keysHeld_ && keyTargetManaged_ && keyTarget_ != 0 && focused != keyTarget_) releaseKeys();
    }
    void releaseAll() {
        releaseKeys();
        releaseButtons();
        keyClient_ = buttonClient_ = 0;
    }

private:
    void releaseKeys() { b_.releaseKeys(); keysHeld_ = false; keyTarget_ = 0; }
    void releaseButtons() { b_.releaseButtons(); buttons_ = 0; buttonClient_ = 0; }
    RemoteWindowId buttonWindow_ = 0;
    HostBackend& b_;
    int keyClient_ = 0, buttonClient_ = 0;
    bool keysHeld_ = false, keyTargetManaged_ = false;
    RemoteWindowId keyTarget_ = 0;
    std::uint32_t buttons_ = 0;
};

}  // namespace

struct AgentEngine::Impl {
    Impl(AgentEngine& owner, HostBackend& backend, EngineOptions options)
        : self(owner), b(backend), opt(options), caps(backend.capabilities()), capture(backend), input(backend) {
        const auto path = b.fileDropDirectory();
        if (!path.empty()) {
            if (auto root = transfer::StagingRoot::open(path)) {
                fileRoot = *root;
                fileRoot->cleanup(std::chrono::hours(24));
            }
        }
    }

    AgentEngine& self;
    HostBackend& b;
    EngineOptions opt;
    BackendCapabilities caps;
    CaptureManager capture;
    InputArbiter input;
    std::shared_ptr<transfer::StagingRoot> fileRoot;

    std::mutex pendingMutex;
    std::vector<std::pair<SocketHandle, std::string>> pending;
    std::atomic<bool> stopping{false};

    std::vector<std::unique_ptr<Client>> clients;  // oldest first
    int nextClientId = 1;
    int inputOwner = 0;  // v2 exclusive owner

    std::map<RemoteWindowId, RemoteWindow> known;
    DesktopSnapshot current;
    std::int32_t desktopW = 1, desktopH = 1;
    std::uint64_t seq = 0;
    bool dirty = true;
    std::uint64_t dirtySince = 0;

    std::map<RemoteWindowId, std::string> focusClient;
    struct { RemoteWindowId window = 0; std::string client; std::uint64_t at = 0; } cause;
    RemoteWindowId focusedWindow = 0;
    std::string focusedBy;
    struct AgentMax { Size restore; Size target; Size applied; std::uint64_t at = 0; };
    std::map<RemoteWindowId, AgentMax> agentMax;
    std::uint64_t recheckAt = 0;

    std::uint32_t loggedPointer = 0, loggedKeys = 0, loggedRefused = 0;
    std::uint64_t logSince = 0;
    std::vector<std::string> lastAwareness;

    void markDirty() {
        if (!dirty) { dirty = true; dirtySince = nowMs(); }
    }

    // ---- broadcasting --------------------------------------------------------------------------------------
    void broadcastVersioned(const std::function<std::string(int)>& make, bool v3Only = false) {
        std::string v2line, v3line;
        for (auto& c : clients) {
            if (c->dead || (v3Only && c->version < 3)) continue;
            std::string& line = c->version >= 3 ? v3line : v2line;
            if (line.empty()) line = make(c->version >= 3 ? 3 : 2);
            if (!line.empty() && !c->send(line)) c->dead = true;
        }
    }
    void broadcastFocusOwner() {
        broadcastVersioned([&](int) { return encode(FocusOwner{focusedWindow, focusedBy}); }, true);
    }
    void sendPresence() {
        for (auto& to : clients) {
            if (to->dead || to->version < 3) continue;
            Presence p;
            for (auto& c : clients)
                if (!c->dead && c->version >= 3 && p.clients.size() < Limits{}.maxClients)
                    p.clients.push_back(ClientInfo{c->ident.id, c->ident.name, c->ident.color, c->input, c.get() == to.get()});
            if (!to->send(encode(p))) to->dead = true;
        }
    }
    void updateAwareness() {
        std::vector<std::string> names;
        for (auto& c : clients)
            if (!c->dead)
                names.push_back(!c->label.empty()         ? c->label
                                : !c->ident.name.empty() ? c->ident.name  // v3 client name (validated by the parser)
                                                         : "controller #" + std::to_string(c->id));
        self.controllerCount_ = names.size();
        if (names != lastAwareness) {
            lastAwareness = names;
            b.controllersChanged(names);
        }
    }

    // ---- model ---------------------------------------------------------------------------------------------
    void refreshModel() {
        DesktopSnapshot s = b.snapshot();
        if (s.windows.size() > Limits{}.maxWindows) s.windows.resize(Limits{}.maxWindows);
        desktopW = std::max(1, s.desktopWidth);
        desktopH = std::max(1, s.desktopHeight);
        const std::uint64_t now = nowMs();
        RemoteWindowId active = 0;
        std::uint32_t stack = 0;
        for (auto& w : s.windows) {
            w.stacking = stack++;
            w.focusClient.clear();
            if (w.state.focused) active = w.id;
        }
        computeOcclusion(s.windows);
        bool focusChanged = false;
        if (active != focusedWindow) {
            focusedBy = active != 0 && cause.window == active && now - cause.at <= opt.focusCauseMs ? cause.client : std::string();
            focusedWindow = active;
            if (active != 0) {
                if (focusedBy.empty()) focusClient.erase(active);
                else focusClient[active] = focusedBy;
            }
            focusChanged = true;
        }
        std::map<RemoteWindowId, RemoteWindow> next;
        for (auto& w : s.windows) {
            if (auto f = focusClient.find(w.id); f != focusClient.end()) w.focusClient = f->second;
            if (auto m = agentMax.find(w.id); m != agentMax.end()) {
                const Size size{w.rect.w, w.rect.h};
                AgentMax& am = m->second;
                if (am.applied.empty()) {  // settling until the asked size shows up (or a second passed)
                    if (size == am.target || now >= am.at + 1000) am.applied = size;
                    else recheckAt = am.at + 1000;
                }
                if (!am.applied.empty() && size != am.applied) agentMax.erase(m);  // resized by other means
                else w.state.maximised = true;
            }
            next[w.id] = w;
        }
        std::erase_if(focusClient, [&](const auto& e) { return !next.contains(e.first); });
        std::erase_if(agentMax, [&](const auto& e) { return !next.contains(e.first); });
        for (const auto& [id, w] : known)
            if (!next.contains(id)) {
                const std::string line = encode(WindowRemoved{++seq, id});
                broadcastVersioned([&](int) { return line; });
            }
        for (const auto& w : s.windows) {
            auto it = known.find(w.id);
            if (it == known.end()) {
                const std::uint64_t n = ++seq;
                broadcastVersioned([&](int version) { return encode(WindowAdded{n, w}, version); });
            } else if (!(it->second == w)) {
                const std::uint64_t n = ++seq;
                const bool v2Visible = encode(WindowChanged{0, it->second}, 2) != encode(WindowChanged{0, w}, 2);
                broadcastVersioned([&](int version) { return encode(WindowChanged{n, w}, version); }, !v2Visible);
            }
        }
        known = std::move(next);
        current = std::move(s);
        if (focusChanged) broadcastFocusOwner();
        capture.sync(known);  // after the JSON: a window is always announced before its first frame
        input.focusCheck(focusedWindow);
    }
    bool sendSnapshot(Client& c) {
        current.seq = ++seq;
        return c.send(encode(current, c.version >= 3 ? 3 : 2));
    }
    void noteFocusIntent(const Client& client, RemoteWindowId window) {
        const std::string& who = client.ident.id;
        cause.window = window;
        cause.client = who;
        cause.at = nowMs();
        if (focusedWindow != window || focusedBy == who) return;
        focusedBy = who;  // the window already has the focus: it changes hands
        if (who.empty()) focusClient.erase(window);
        else focusClient[window] = who;
        broadcastFocusOwner();
        markDirty();
    }

    Hello makeHello() const {
        Hello h;
        h.agent = b.agentName();
        h.maxVersion = (fileRoot || caps.desktopChannel) ? 4 : 3;
        h.desktopWidth = std::max(1, desktopW);
        h.desktopHeight = std::max(1, desktopH);
        h.mode = SeamlessMode::RegionCarved;
        h.caps = {"window_list", "popups"};
        if (caps.raise) h.caps.emplace_back("raise");
        if (caps.moveResize) h.caps.emplace_back("move_resize");
        if (caps.minimise) h.caps.emplace_back("minimise");
        if (caps.occlusion) h.caps.emplace_back("occlusion");
        if (caps.focus) h.caps.emplace_back("focus");
        if (caps.close) h.caps.emplace_back("close");
        if (caps.appAudio) h.caps.emplace_back("app_audio");
        if (caps.webLinks && fileRoot) h.caps.emplace_back("web_links");
        if (caps.microphoneSink && fileRoot) h.caps.emplace_back("microphone_sink");
        if (caps.desktopChannel) {
            h.caps.emplace_back("desktop_io");
            h.caps.emplace_back("desktop_independent");
            if (caps.processPlayback) h.caps.emplace_back("process_playback");
            if (caps.processPlaybackOnly) h.caps.emplace_back("process_playback_only");
        }
        if (fileRoot && caps.input && capture.available()) {
            for (const char* name : {"transfer", "transfer_inline", "drop_inject", "drag_out"})
                h.caps.emplace_back(name);
        }
        h.caps.emplace_back("multi_controller");
        if (capture.available()) {
            h.caps.emplace_back("per_window_pixels");
            if (caps.cursor) h.caps.emplace_back("cursor");
        }
        if (caps.input) h.caps.emplace_back("input");
        if (caps.input) h.caps.emplace_back("multi_input");
        h.caps.emplace_back("presence");
        h.caps.emplace_back("window_meta");
        if (caps.icons) h.caps.emplace_back("icons");
        if (caps.apps) h.caps.emplace_back("apps");
        if (caps.stats) h.caps.emplace_back("stats");
        return h;
    }
    bool greet(Client& c) {
        refreshModel();
        dirty = false;
        return c.send(encode(makeHello())) && sendSnapshot(c);
    }

    // ---- requests ------------------------------------------------------------------------------------------
    // v1 window requests. "" = delivered.
    std::string executeV1(const Request& r) {
        auto it = known.find(r.window);
        if (it == known.end()) return "not_found";
        const RemoteWindow& w = it->second;
        if (w.state.overrideRedirect) return "unmanaged_window";
        std::string err;
        switch (r.kind) {
            case Request::Kind::Focus: err = caps.focus ? b.focus(w) : "unsupported"; break;
            case Request::Kind::Raise: err = caps.raise ? b.raise(w) : "unsupported"; break;
            case Request::Kind::Close: err = caps.close ? b.close(w) : "unsupported"; break;
            case Request::Kind::Minimise: err = caps.minimise ? b.minimise(w) : "unsupported"; break;
            case Request::Kind::MoveResize:
                if (!caps.moveResize) return "unsupported";
                if (r.rect.w <= 0 || r.rect.h <= 0) return "bad_request";
                agentMax.erase(r.window);
                err = b.setClientRect(w, constrainSize(w.hints, Size{r.rect.w, r.rect.h}), Point{r.rect.x, r.rect.y});
                break;
            default: return "bad_request";
        }
        if (err.empty()) markDirty();
        return err;
    }

    std::string executeV2(Client& client, const Request& r) {
        if (r.kind == Request::Kind::Hello) {
            if (client.v2) return "already_negotiated";
            if (r.hello.version < 2) return "unsupported_version";
            client.v2 = true;
            client.version = std::min(r.hello.version, (fileRoot || caps.desktopChannel) ? 4 : 3);
            if (client.version >= 3) {
                client.ident = r.hello.client;  // validated by the parser
                updateAwareness();              // the local user sees the client's own name, not "controller #N"
            }
            HelloAck ack;
            ack.req = r.req;
            ack.version = client.version;
            if (r.hello.frames) {
                if (capture.available()) {
                    ack.encoding = r.hello.encodings.empty() ? PixelEncoding::Zlib : r.hello.encodings.front();
                    ack.frames = client.frames = true;
                    ack.cursor = caps.cursor;
                } else {
                    ack.reason = caps.captureUnavailable.empty() ? "per-window capture is unavailable" : caps.captureUnavailable;
                }
            }
            if (r.hello.input) {
                if (!caps.input) {
                    ack.reason += std::string(ack.reason.empty() ? "" : "; ") +
                                  (caps.inputUnavailable.empty() ? "input injection is unavailable" : caps.inputUnavailable);
                } else if (client.version >= 3) {
                    ack.input = client.input = true;
                } else if (inputOwner == 0 || inputOwner == client.id) {
                    inputOwner = client.id;
                    ack.input = client.input = true;
                } else {
                    client.wantsInput = true;
                    ack.reason += std::string(ack.reason.empty() ? "" : "; ") +
                                  "input is owned by another controller; this connection observes until that one disconnects";
                }
            }
            log::info(kLog, "controller.hello", {{"controller", client.id}, {"version", client.version},
                                                 {"frames", ack.frames}, {"encoding", toString(ack.encoding)},
                                                 {"input", ack.input ? "on" : client.wantsInput ? "observer" : "off"}});
            if (client.version >= 4 && !r.hello.transferOnly && ack.input && ack.frames) {
                if (fileRoot && r.hello.transfer) {
                    client.files = std::make_unique<FileChannel>(fileRoot);
                    ack.transfer = true;
                }
                if (client.files || caps.desktopChannel) client.framer.enableBinary();
            }
            if (!client.send(encode(ack))) return "io";
            if (ack.frames) {  // binary messages may follow from here on; every window starts with a keyframe
                capture.addConsumer(client.id, ack.encoding);
                capture.sync(known);
            }
            if (client.version >= 3) {
                sendPresence();
                refreshModel();
                if (!sendSnapshot(client) || !client.send(encode(FocusOwner{focusedWindow, focusedBy}))) return "io";
            }
            return "-";
        }
        if (!client.v2) return "hello_required";
        if (r.kind == Request::Kind::SyncAck) {
            if (r.req > client.syncAcked && r.req <= client.syncSent) client.syncAcked = r.req;
            return "-";
        }
        auto it = known.find(r.window);
        if (r.kind == Request::Kind::SetTier || r.kind == Request::Kind::Refresh) {
            if (!client.frames) return "unsupported";
            if (it == known.end()) return "not_found";
            const bool ok = r.kind == Request::Kind::SetTier ? capture.setTier(client.id, r.window, r.tier) : capture.refresh(client.id, r.window);
            return ok ? "" : "not_streamed";
        }
        if (!client.input) return client.wantsInput ? "not_input_owner" : "unsupported";
        if (it == known.end()) return "not_found";
        if (!it->second.state.mapped || it->second.state.minimised) return "not_viewable";
        const std::uint64_t now = nowMs();
        if (loggedPointer + loggedKeys + loggedRefused == 0) logSince = now;
        const std::string err = r.kind == Request::Kind::Pointer ? input.pointer(client.id, it->second, r.pointer)
                                                                 : input.key(client.id, it->second, r.key);
        if (err.empty() && !it->second.state.overrideRedirect &&
            (r.kind == Request::Kind::Key ? r.key.down : r.pointer.action == PointerInput::Action::ButtonDown))
            noteFocusIntent(client, r.window);
        if (!err.empty()) ++loggedRefused;
        else if (r.kind == Request::Kind::Pointer) ++loggedPointer;
        else ++loggedKeys;
        if (err.empty() && (r.kind == Request::Kind::Key ? r.key.down : r.pointer.action == PointerInput::Action::ButtonDown))
            markDirty();  // focus / stacking may have changed
        return err;
    }

    using Packet = DesktopPacket;

    bool desktopRequest(Client& c, const Packet& p) {
        if (p.kind == Packet::Subscribe) {
            c.requested = p.flags;
            c.subscribed = true;
            c.permissionsDue = true;  // acknowledge a subscription even if denied
            return true;
        }
        if (p.kind == Packet::OpenWebLink) {
            const bool opened = caps.webLinks && clients.size() == 1 && c.input &&
                (c.allowed & c.requested & b.sharingPermissions() & Packet::webLinks) &&
                b.openWebLink(p.data);
            return c.send(Packet{Packet::WebLinkResult, static_cast<std::uint8_t>(opened), {}, {}}.encode());
        }
        if (p.kind == Packet::Microphone) {
            if (caps.microphoneSink && clients.size() == 1 && c.input &&
                (c.allowed & c.requested & b.sharingPermissions() & Packet::microphone))
                b.receiveMicrophone(p.data);
            return true;  // discard in-flight samples after permission is withdrawn
        }
        if (p.kind == Packet::SelectPlayback) {
            if (!caps.processPlayback) return false;
            const auto end = p.data.data() + p.data.size();
            RemoteWindowId id{};
            const auto parsed = std::from_chars(p.data.data(), end, id);
            if (parsed.ec != std::errc{} || parsed.ptr != end) return false;
            const auto it = known.find(id);
            const bool ok = clients.size() == 1 && c.input && (c.allowed & Packet::sound) &&
                (b.sharingPermissions() & Packet::sound) && (!id || (it != known.end() &&
                    it->second.pid && !it->second.state.overrideRedirect));
            c.playbackWindow = id;
            c.playbackPid = ok && id ? it->second.pid : 0;
            c.playbackFailed = !ok;
            b.pollPlayback(false);  // discard samples from the old source before acknowledging the change
            return c.send(Packet{Packet::PlaybackSelected, static_cast<std::uint8_t>(ok), {}, p.data}.encode());
        }
        const bool permitted = clients.size() == 1 && c.input &&
            (c.requested & b.sharingPermissions() & Packet::clipboard);
        Packet response{Packet::Refused, p.flags, p.token, {}};
        if (permitted && p.kind == Packet::Read && c.clipboardToken == p.token &&
            c.clipboardFormat == p.flags && c.clipboardSequence == b.clipboardSequence()) {
            response.data = b.readClipboard(c.clipboardSequence, p.flags);
            if (!response.data.empty() && response.data.size() <= Packet::maxData)
                response.kind = Packet::Data;
            else
                response.data.clear();
        } else if (permitted && p.kind == Packet::Write && b.writeClipboard(p.flags, p.data)) {
            response.kind = Packet::Written;
            c.clipboardSequence = b.clipboardSequence();  // suppress echo
            c.clipboardToken.clear();
        }
        return c.send(response.encode());
    }

    void pumpDesktop() {
        Client* listener = nullptr;
        for (auto& ptr : clients) {
            auto& c = *ptr;
            if (!c.subscribed || c.dead) continue;
            const std::uint8_t allowed = clients.size() == 1 && c.input ? c.requested & b.sharingPermissions() : 0;
            if (allowed != c.allowed || c.permissionsDue) {
                c.permissionsDue = false;
                // A change of audio focus must not invalidate a clipboard item pending a lazy read.
                if ((allowed ^ c.allowed) & Packet::clipboard) {
                    c.clipboardSequence = b.clipboardSequence();  // never offer an existing clipboard on attach
                    c.clipboardToken.clear();
                }
                c.allowed = allowed;
                if (!c.send(Packet{Packet::Permissions, allowed, {}, {}}.encode())) c.dead = true;
            }
            if (allowed & Packet::sound) listener = &c;
            if (!(allowed & Packet::clipboard) || !c.drained()) continue;
            const auto revision = b.clipboardSequence();
            if (!revision || revision == c.clipboardSequence) continue;
            c.clipboardSequence = revision;
            c.clipboardToken.clear();
            c.clipboardFormat = b.clipboardFormat();
            if (!c.clipboardFormat) continue;
            c.clipboardToken = transfer::TransferId::random().str().substr(0, 16);
            if (!c.send(Packet{Packet::Offer, c.clipboardFormat, c.clipboardToken, {}}.encode())) c.dead = true;
        }
        // Discard late samples instead of letting audio delay input or video on a slow link.
        if (!caps.desktopChannel) return;
        std::string pcm;
        if (!listener || listener->playbackFailed) {
            b.pollPlayback(false);
        } else if (!listener->playbackWindow) {
            if (caps.processPlaybackOnly) b.pollPlayback(false);
            else pcm = b.pollPlayback(true);
        } else {
            auto& c = *listener;
            const auto it = known.find(c.playbackWindow);
            c.playbackFailed = it == known.end() || it->second.pid != c.playbackPid;
            if (!c.playbackFailed) pcm = b.pollProcessPlayback(it->second, c.playbackFailed);
            if (c.playbackFailed) {
                // Losing the isolated source must never silently switch back to all desktop sound.
                b.pollPlayback(false);
                if (!c.send(Packet{Packet::PlaybackSelected, 0, {}, std::to_string(c.playbackWindow)}.encode())) c.dead = true;
                return;
            }
        }
        if (listener && listener->drained() && !pcm.empty()) {
            Packet packet{Packet::Playback, 0, {}, std::move(pcm)};
            if (packet.valid(true) && !listener->send(packet.encode())) listener->dead = true;
        }
    }

    bool sendStats(Client& c) {
        HostStats st = b.hostStats();
        const CpuTimes cpu = b.cpuTimes();
        st.cpuPercent = cpuPercent(c.cpuPrev, cpu);
        c.cpuPrev = cpu;
        st.windows = static_cast<std::uint32_t>(std::count_if(known.begin(), known.end(), [](const auto& e) {
            return !e.second.state.overrideRedirect && (e.second.state.mapped || e.second.state.minimised);
        }));
        return c.send(encode(st));
    }

    // App catalogue as pages: at most maxAppsPerMessage entries and ~256 KiB per line, maxApps in total.
    std::vector<AppList> appPages() {
        const Limits lim;
        std::vector<AppEntry> apps = b.appCatalogue();
        std::erase_if(apps, [&](const AppEntry& a) { return !validDesktopId(a.id); });
        if (apps.size() > lim.maxApps) apps.resize(lim.maxApps);
        std::vector<AppList> pages;
        AppList page;
        std::size_t bytes = 0;
        for (auto& a : apps) {
            const std::size_t cost = 512 + a.icon.size() * 4 / 3;
            if (!page.apps.empty() && (page.apps.size() >= lim.maxAppsPerMessage || bytes + cost > 256 * 1024)) {
                page.more = true;
                pages.push_back(std::move(page));
                page = AppList{};
                bytes = 0;
            }
            bytes += cost;
            page.apps.push_back(std::move(a));
        }
        pages.push_back(std::move(page));
        return pages;
    }

    std::string executeV3(Client& client, const Request& r) {
        if (!client.v2) return "hello_required";
        if (client.version < 3) return "unsupported_version";
        switch (r.kind) {
            case Request::Kind::MuteApp:
            case Request::Kind::SetAppVolume:
            case Request::Kind::UnmuteApp: {
                if (!caps.appAudio) return "unsupported";
                auto it = known.find(r.window);
                if (it == known.end() || it->second.state.overrideRedirect) return "not_found";
                if (r.kind == Request::Kind::SetAppVolume)
                    return b.setAppVolume(it->second, r.volumePercent);
                return b.muteApp(it->second, r.kind == Request::Kind::MuteApp);
            }
            case Request::Kind::ListApps: {
                if (!caps.apps) return "unsupported";
                for (AppList page : appPages()) {
                    page.req = r.req;
                    if (!client.send(encode(page))) return "io";
                }
                return {};
            }
            case Request::Kind::Launch: {
                if (!caps.apps) return "unsupported";
                const std::string err = b.launch(r.app);
                log::info(kLog, "app.launch", {{"controller", client.id}, {"app", err == "unknown_app" ? "(unknown id)" : r.app},
                                               {"result", err.empty() ? "started" : err}});
                if (err.empty()) markDirty();
                return err;
            }
            case Request::Kind::SubscribeStats:
                if (!caps.stats) return "unsupported";
                client.statsIntervalMs = r.intervalMs;
                if (r.intervalMs == 0) return {};
                client.cpuPrev = b.cpuTimes();
                client.statsDue = nowMs() + r.intervalMs;
                return sendStats(client) ? "" : "io";
            default: break;
        }
        auto it = known.find(r.window);
        if (it == known.end()) return "not_found";
        const RemoteWindow& w = it->second;
        if (w.state.overrideRedirect) return "unmanaged_window";
        const Size size{w.rect.w, w.rect.h};
        const bool nativeMaximised = w.state.maximised && !agentMax.contains(r.window);
        std::string err;
        switch (r.kind) {
            case Request::Kind::GetIcon: {
                if (!caps.icons) return "unsupported";
                auto icon = b.windowIcon(w);
                const std::int32_t maxIcon = Limits{}.maxIconExtent;
                if (!icon || icon->width <= 0 || icon->height <= 0 || icon->width > maxIcon || icon->height > maxIcon ||
                    icon->argb.size() != static_cast<std::size_t>(icon->width) * static_cast<std::size_t>(icon->height) * 4)
                    return "no_icon";
                icon->req = r.req;
                icon->id = r.window;
                if (icon->serial == 0) icon->serial = w.iconSerial;
                return client.send(encode(*icon)) ? "" : "io";
            }
            case Request::Kind::Maximise: {
                const Rect area = b.workArea();
                const Size room{std::max(1, area.w - w.frame.left - w.frame.right), std::max(1, area.h - w.frame.top - w.frame.bottom)};
                const bool given = r.rect.w > 0 && r.rect.h > 0;
                if (caps.nativeMaximise && (!given || (room.w <= r.rect.w && room.h <= r.rect.h))) {
                    agentMax.erase(r.window);
                    err = b.maximise(w);
                } else {
                    if (!caps.moveResize) return "unsupported";
                    const Size target = constrainSize(w.hints, Size{given ? std::min(r.rect.w, room.w) : room.w, given ? std::min(r.rect.h, room.h) : room.h});
                    AgentMax am;
                    if (auto old = agentMax.find(r.window); old != agentMax.end()) am.restore = old->second.restore;
                    else if (!nativeMaximised) am.restore = size;
                    am.target = target;
                    am.applied = target == size && !nativeMaximised ? size : Size{};
                    am.at = nowMs();
                    agentMax[r.window] = am;
                    err = b.setClientRect(w, target, Point{area.x + w.frame.left, area.y + w.frame.top});
                    recheckAt = am.at + 1000;
                }
                break;
            }
            case Request::Kind::Restore:
                if (auto m = agentMax.find(r.window); m != agentMax.end()) {
                    const Size back = m->second.restore;
                    agentMax.erase(m);
                    if (!back.empty()) err = b.setClientRect(w, constrainSize(w.hints, back), std::nullopt);
                } else if (nativeMaximised) {
                    err = b.restore(w);
                }
                break;
            case Request::Kind::Fullscreen:
            case Request::Kind::Unfullscreen:
                if (!caps.fullscreen) return "unsupported";
                err = b.setFullscreen(w, r.kind == Request::Kind::Fullscreen);
                break;
            case Request::Kind::Resize: {
                if (!caps.moveResize) return "unsupported";
                if (r.rect.w <= 0 || r.rect.h <= 0) return "bad_request";
                const Size target = constrainSize(w.hints, Size{r.rect.w, r.rect.h});
                agentMax.erase(r.window);
                // Size only; a window that would hang off the desktop is pulled back in (pointer must reach it).
                const Rect frame{w.rect.x - w.frame.left, w.rect.y - w.frame.top, target.w + w.frame.left + w.frame.right,
                                 target.h + w.frame.top + w.frame.bottom};
                const std::int32_t fx = std::max(0, std::min(frame.x, desktopW - frame.w)), fy = std::max(0, std::min(frame.y, desktopH - frame.h));
                std::optional<Point> position;
                if (fx != frame.x || fy != frame.y || nativeMaximised) position = Point{fx + w.frame.left, fy + w.frame.top};
                err = b.setClientRect(w, target, position);
                break;
            }
            default: return "bad_request";
        }
        if (err.empty()) markDirty();
        return err;
    }

    void serve(Client& client) {
        char buf[8192];
        bool drop = false;
        for (int rounds = 0; rounds < 64 && !drop; ++rounds) {
            const auto io = net::recvSome(client.sock, buf, sizeof buf);
            if (io.status == net::IoStatus::WouldBlock) break;
            if (io.status != net::IoStatus::Ok) { drop = true; break; }
            if (!client.framer.feed(std::string_view(buf, io.bytes))) { drop = true; break; }
            while (!drop) {
                auto line = client.framer.next();
                if (!line) { drop = client.framer.failed(); break; }
                if (auto* bin = std::get_if<BinaryMessage>(&*line)) {
                    if (client.version >= 4 && client.frames && client.input && caps.desktopChannel &&
                        bin->type == static_cast<std::uint8_t>(BinaryType::Desktop)) {
                        auto packet = DesktopPacket::parse(bin->payload, false);
                        drop = !packet || !desktopRequest(client, *packet);
                        continue;
                    }
                    if (!client.files || bin->type != static_cast<std::uint8_t>(BinaryType::Transfer) ||
                        !client.files->receive(bin->payload))
                        drop = true;
                    continue;
                }
                auto req = parseRequest(std::get<std::string>(*line));
                if (!req) {
                    if (++client.badRequests > 16 || !client.send(encode(RequestResult{0, false, "bad_request"}))) drop = true;
                    continue;
                }
                std::string err;
                switch (req->kind) {
                    case Request::Kind::Snapshot:
                        refreshModel();
                        if (!sendSnapshot(client)) drop = true;
                        continue;
                    case Request::Kind::Hello:
                    case Request::Kind::SetTier:
                    case Request::Kind::Refresh:
                    case Request::Kind::Pointer:
                    case Request::Kind::Key:
                    case Request::Kind::SyncAck:
                        err = executeV2(client, *req);
                        break;
                    case Request::Kind::Maximise:
                    case Request::Kind::Restore:
                    case Request::Kind::Fullscreen:
                    case Request::Kind::Unfullscreen:
                    case Request::Kind::Resize:
                    case Request::Kind::GetIcon:
                    case Request::Kind::MuteApp:
                    case Request::Kind::SetAppVolume:
                    case Request::Kind::UnmuteApp:
                    case Request::Kind::ListApps:
                    case Request::Kind::Launch:
                    case Request::Kind::SubscribeStats:
                        err = executeV3(client, *req);
                        break;
                    case Request::Kind::Drop:
                    case Request::Kind::DragOut:
                    case Request::Kind::DragOutEnd: {
                        if (!client.files || !client.input) {
                            err = client.v2 ? "unsupported_version" : "hello_required";
                            break;
                        }
                        const bool drag = req->kind == Request::Kind::DragOut;
                        if (drag && !input.dragging(client.id, req->window)) {
                            err = "no_drag";
                            break;
                        }
                        auto it = known.find(req->window);
                        err = client.files->request(*req, b, it == known.end() ? nullptr : &it->second);
                        if (drag) input.finishDrag();
                        break;
                    }
                    default:
                        err = executeV1(*req);
                        if (err.empty() && req->kind == Request::Kind::Focus) noteFocusIntent(client, req->window);
                        break;
                }
                if (err == "io") { drop = true; continue; }
                if (err == "-") continue;
                const bool quiet = req->req == 0 && err.empty() &&
                                   (req->kind == Request::Kind::Pointer || req->kind == Request::Kind::Key || req->kind == Request::Kind::Refresh);
                if (!quiet && !client.send(encode(RequestResult{req->req, err.empty(), err}))) drop = true;
            }
        }
        if (drop) client.dead = true;
    }

    void acceptPending() {
        std::vector<std::pair<SocketHandle, std::string>> fresh;
        {
            std::lock_guard lock(pendingMutex);
            fresh.swap(pending);
        }
        for (auto& [sock, label] : fresh) {
            net::setNonBlocking(sock);
            auto c = std::make_unique<Client>();
            c->sock = sock;
            c->label = sanitiseLabel(label);
            c->maxOut = opt.maxOutputBytes;
            const std::size_t live = static_cast<std::size_t>(std::count_if(clients.begin(), clients.end(), [](const auto& x) { return !x->dead; }));
            if (live >= opt.maxControllers) {
                Hello h = makeHello();
                h.mode = SeamlessMode::Unsupported;
                h.caps.clear();
                h.error = "busy";
                h.reason = "too many controllers are connected to this agent (limit " + std::to_string(opt.maxControllers) + ")";
                c->send(encode(h));
                net::shutdownWrite(sock);
                net::closeSocket(sock);
                log::warn(kLog, "controller.refused", {{"reason", "busy"}, {"limit", opt.maxControllers}});
                continue;
            }
            c->id = nextClientId++;
            if (!greet(*c)) {
                net::closeSocket(sock);
                continue;
            }
            log::info(kLog, "controller.connected", {{"controller", c->id}, {"connected", clients.size() + 1}});
            clients.push_back(std::move(c));
        }
        if (!fresh.empty()) updateAwareness();
    }

    // Removes dead connections: streams end, held input is released, input passes on.
    void reap() {
        bool presenceChanged = false, focusGone = false, removed = false;
        for (bool again = true; again;) {
            again = false;
            for (auto it = clients.begin(); it != clients.end();) {
                Client& c = **it;
                if (!c.dead) { ++it; continue; }
                capture.removeConsumer(c.id);
                input.clientGone(c.id);
                if (inputOwner == c.id) inputOwner = 0;
                if (c.version >= 3) {
                    const bool stillHere = std::any_of(clients.begin(), clients.end(), [&](const auto& o) {
                        return o.get() != &c && !o->dead && o->version >= 3 && o->ident.id == c.ident.id;
                    });
                    if (!stillHere) {
                        std::erase_if(focusClient, [&](const auto& e) { return e.second == c.ident.id; });
                        if (cause.client == c.ident.id) cause = {};
                        if (focusedBy == c.ident.id) { focusedBy.clear(); focusGone = true; }
                        markDirty();
                    }
                    presenceChanged = true;
                }
                net::closeSocket(c.sock);
                log::info(kLog, "controller.disconnected", {{"controller", c.id}, {"left", clients.size() - 1}});
                it = clients.erase(it);
                removed = true;
            }
            if (presenceChanged) { presenceChanged = false; sendPresence(); again = true; }
            if (focusGone) { focusGone = false; broadcastFocusOwner(); again = true; }
            if (removed && std::none_of(clients.begin(), clients.end(), [](const auto& c) { return c->input; })) input.releaseAll();
            if (removed) { removed = false; updateAwareness(); }
            if (inputOwner == 0)
                for (auto& c : clients) {
                    if (c->dead || !c->wantsInput) continue;
                    c->wantsInput = false;
                    c->input = true;
                    inputOwner = c->id;
                    log::info(kLog, "controller.input_owner", {{"controller", c->id}});
                    if (!c->send(encode(InputOwner{true, {}}))) { c->dead = true; again = true; }
                    break;
                }
        }
    }

    void flushInputLog(std::uint64_t now) {
        if (loggedPointer + loggedKeys + loggedRefused == 0 || now < logSince + 1000) return;
        log::debug(kLog, "input.injected", {{"pointer_events", loggedPointer}, {"key_events", loggedKeys}, {"refused", loggedRefused}});
        loggedPointer = loggedKeys = loggedRefused = 0;
    }

    void iterate(int maxWaitMs) {
        acceptPending();
        for (auto& c : clients)
            if (!c->dead) serve(*c);
        reap();
        if (b.takeWindowsChanged()) markDirty();
        const std::uint64_t now0 = nowMs();
        if (recheckAt != 0 && now0 >= recheckAt) {
            recheckAt = 0;
            if (!dirty) { dirty = true; dirtySince = now0 - opt.coalesceMs; }
        }
        if (dirty && now0 >= dirtySince + opt.coalesceMs) {
            dirty = false;
            if (!clients.empty()) refreshModel();
        }
        pumpDesktop();
        for (auto& c : clients) {
            if (c->dead || c->statsIntervalMs == 0 || nowMs() < c->statsDue) continue;
            c->statsDue = nowMs() + c->statsIntervalMs;
            if (!sendStats(*c)) c->dead = true;
        }
        for (auto& c : clients) {
            if (!c->dead && c->files && c->drained() && c->files->active()) {
                const auto data = c->files->produce(b, known);
                if (!data.empty() && !c->send(data)) c->dead = true;
            }
            if (c->dead || !c->mayStream()) continue;
            std::string frames;
            capture.pump(c->id, nowMs(), frames, opt.frameBudgetBytes);
            if (!frames.empty()) frames += encode(Sync{++c->syncSent});
            if (!frames.empty() && !c->send(frames)) c->dead = true;
        }
        for (auto& c : clients)
            if (!c->dead && !c->flush()) c->dead = true;
        reap();
        flushInputLog(nowMs());

        // Wait.
        std::vector<WaitSocket> waits;
        int timeout = std::max(0, maxWaitMs);
        const std::uint64_t now = nowMs();
        for (auto& c : clients) {
            if (c->subscribed && c->requested) timeout = std::min(timeout, (c->allowed & Packet::sound) ? 10 : 100);
            if (c->files && c->files->active()) timeout = std::min(timeout, 15);
            waits.push_back(WaitSocket{c->sock, true, !c->drained()});
            if (c->mayStream())
                if (const int t = capture.timeoutMs(c->id, now); t >= 0) timeout = std::min(timeout, t);
            if (c->statsIntervalMs != 0)
                timeout = std::min(timeout, c->statsDue > now ? static_cast<int>(std::min<std::uint64_t>(c->statsDue - now, 1000)) : 0);
        }
        if (recheckAt != 0) timeout = std::min(timeout, recheckAt > now ? static_cast<int>(std::min<std::uint64_t>(recheckAt - now, 1000)) : 0);
        if (dirty) {
            const std::uint64_t due = dirtySince + opt.coalesceMs;
            timeout = std::min(timeout, now >= due ? 0 : static_cast<int>(due - now));
        }
        {
            std::lock_guard lock(pendingMutex);
            if (!pending.empty()) timeout = 0;
        }
        if (stopping) timeout = 0;
        b.wait(waits, timeout);
    }

    void shutdown() {
        capture.stop();
        input.releaseAll();
        for (auto& c : clients) {
            c->flush();
            net::closeSocket(c->sock);
        }
        clients.clear();
        std::lock_guard lock(pendingMutex);
        for (auto& [s, _] : pending) net::closeSocket(s);
        pending.clear();
        self.controllerCount_ = 0;
        b.controllersChanged({});
    }
};

AgentEngine::AgentEngine(HostBackend& backend, EngineOptions options)
    : impl_(std::make_unique<Impl>(*this, backend, options)) {
    impl_->dirtySince = nowMs();
}

AgentEngine::~AgentEngine() {
    if (impl_) impl_->shutdown();
}

void AgentEngine::addController(SocketHandle socket, std::string label) {
    {
        std::lock_guard lock(impl_->pendingMutex);
        impl_->pending.emplace_back(socket, std::move(label));
    }
    impl_->b.wake();
}

void AgentEngine::stop() {
    impl_->stopping = true;
    impl_->b.wake();
}

void AgentEngine::runOnce(int maxWaitMs) { impl_->iterate(maxWaitMs); }

void AgentEngine::run() {
    log::info(kLog, "engine.started", {{"agent", impl_->b.agentName()}, {"capture", impl_->caps.capture}, {"input", impl_->caps.input}});
    while (!impl_->stopping && !impl_->b.quitRequested()) impl_->iterate(1000);
    impl_->shutdown();
    log::info(kLog, "engine.stopped");
}

}  // namespace remotewm::host
