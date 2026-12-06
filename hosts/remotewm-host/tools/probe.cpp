// remotewm-host-probe: a scriptable controller for verifying a real remotewm-host (or remotewm-companion + agent) end to end
// from Linux: it enrols with the one-time code (read from stdin, never argv), opens the authenticated seamless
// tunnel and speaks protocol v3 through seamless::AgentClient, saving window frames as PNG evidence.
//
//   remotewm-host-probe --store DIR enrol HOST:PORT [--name NAME]          (code on stdin)
//   remotewm-host-probe --store DIR [--host NAME|ID|HOST:PORT] [--id ID --name NAME --color #rrggbb] run SCRIPT|-
//
// Script, one command per line ('#' comments). TARGET = decimal/0x id, title:<substring> or app:<wm class>.
//   wait MS                       process events for MS milliseconds
//   expect TARGET [MS]            wait until a matching window exists (fails the script otherwise)
//   windows                       print the window list
//   presence                      print the attached clients and the focus owner
//   save DIR                      write DIR/<id>.png for every streamed window (latest frame)
//   saveone TARGET FILE           write one window's latest frame
//   focus|raise|minimise|close|restore TARGET
//   maximise TARGET [W H]         W H = this client's work area
//   resize TARGET W H
//   click TARGET X Y [BUTTON]     window-local client pixels
//   type TARGET TEXT...           one key press per character (keysyms)
//   keys TARGET COMBO             e.g. ctrl+s, Return, ctrl+shift+Escape, alt+F4
//   icon TARGET FILE              write the window icon as PNG
//   apps                          list the catalogue (id, name)
//   launch ID
//   stats                         subscribe and print one stats line
//   frames TARGET MIN [MS]        wait until at least MIN frames of TARGET were received
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "remotewm/companion_client/client.h"
#include "remotewm/host/image.h"
#include "remotewm/seamless/agent_client.h"

using namespace remotewm;
using namespace remotewm::seamless;
namespace cc = remotewm::companion_client;
using namespace std::chrono_literals;

namespace {

class PngSink : public IWindowFrameSink {
public:
    WindowBuffer resize(RemoteWindowId window, std::uint32_t w, std::uint32_t h, std::uint32_t generation, const WindowFrameFormat& f) override {
        std::lock_guard lock(m_);
        auto& b = bufs_[window];
        b.w = w;
        b.h = h;
        b.generation = generation;
        b.premultiplied = f.premultipliedAlpha;
        b.px.assign(static_cast<std::size_t>(w) * h * 4, std::byte{0});
        return {b.px.data(), static_cast<std::size_t>(w) * 4, b.px.size()};
    }
    void damage(RemoteWindowId window, const Rect&) override {
        std::lock_guard lock(m_);
        ++bufs_[window].rects;
    }
    void frameComplete(RemoteWindowId window) override {
        std::lock_guard lock(m_);
        auto& b = bufs_[window];
        ++b.frames;
        b.done = b.px;
    }
    void windowClosed(RemoteWindowId window) override {
        std::lock_guard lock(m_);
        bufs_.erase(window);
    }
    void cursorChanged(const CursorImage& c) override {
        std::lock_guard lock(m_);
        cursor_ = c;
    }
    bool save(RemoteWindowId id, const std::filesystem::path& file) {
        host::Image img;
        {
            std::lock_guard lock(m_);
            auto it = bufs_.find(id);
            if (it == bufs_.end() || it->second.frames == 0) return false;
            img.width = static_cast<std::int32_t>(it->second.w);
            img.height = static_cast<std::int32_t>(it->second.h);
            img.bgra.resize(it->second.done.size());
            std::memcpy(img.bgra.data(), it->second.done.data(), img.bgra.size());
        }
        const auto png = host::encodePng(img, false);
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        return static_cast<bool>(out);
    }
    std::uint64_t frames(RemoteWindowId id) {
        std::lock_guard lock(m_);
        auto it = bufs_.find(id);
        return it == bufs_.end() ? 0 : it->second.frames;
    }
    std::vector<std::pair<RemoteWindowId, std::string>> summary() {
        std::lock_guard lock(m_);
        std::vector<std::pair<RemoteWindowId, std::string>> out;
        for (auto& [id, b] : bufs_)
            out.emplace_back(id, std::to_string(b.w) + "x" + std::to_string(b.h) + " gen " + std::to_string(b.generation) + " frames " +
                                     std::to_string(b.frames) + " rects " + std::to_string(b.rects));
        return out;
    }
    std::uint32_t cursorSerial() {
        std::lock_guard lock(m_);
        return cursor_.serial;
    }

private:
    struct Buf {
        std::uint32_t w = 0, h = 0, generation = 0;
        bool premultiplied = false;
        std::uint64_t frames = 0, rects = 0;
        std::vector<std::byte> px, done;
    };
    std::mutex m_;
    std::map<RemoteWindowId, Buf> bufs_;
    CursorImage cursor_;
};

int usage() {
    std::fputs("usage: remotewm-host-probe --store DIR enrol HOST:PORT [--name NAME]   (enrolment code on stdin)\n"
               "       remotewm-host-probe --store DIR [--host NAME|ID|HOST:PORT] [--id ID] [--name NAME] [--color #rrggbb] run SCRIPT|-\n",
               stderr);
    return 2;
}

std::string stateFlags(const WindowState& s) {
    std::string f;
    auto add = [&](bool on, const char* n) { if (on) f += std::string(f.empty() ? "" : ",") + n; };
    add(s.mapped, "mapped");
    add(s.minimised, "minimised");
    add(s.maximised, "maximised");
    add(s.fullscreen, "fullscreen");
    add(s.focused, "focused");
    add(s.modal, "modal");
    add(s.overrideRedirect, "popup");
    add(s.occluded, "occluded");
    return f;
}

struct Probe {
    AgentClient& c;
    PngSink& sink;
    std::vector<AppEntry> apps;
    std::optional<WindowIcon> icon;
    bool failed = false;

    void pump(std::chrono::milliseconds d) {
        const auto until = std::chrono::steady_clock::now() + d;
        while (std::chrono::steady_clock::now() < until) {
            c.waitForEvents(20);
            handle(c.drainEvents(), 0, nullptr);
        }
    }
    void handle(const std::vector<AgentClientEvent>& evs, std::uint64_t want, std::string* result) {
        for (const auto& ev : evs) {
            if (auto* rc = std::get_if<RequestCompleted>(&ev)) {
                if (want && rc->result.req == want && result) *result = rc->result.ok ? "ok" : rc->result.error;
                else if (!rc->result.ok) std::printf("  (async error req=%llu: %s)\n", static_cast<unsigned long long>(rc->result.req), rc->result.error.c_str());
            } else if (auto* al = std::get_if<AppsListed>(&ev)) {
                apps = al->apps;
            } else if (auto* ic = std::get_if<WindowIconReceived>(&ev)) {
                icon = ic->icon;
            } else if (auto* cc = std::get_if<ConnectionChanged>(&ev)) {
                std::printf("  [connection %s%s%s]\n", toString(cc->state), cc->error.message.empty() ? "" : ": ", cc->error.message.c_str());
            }
        }
    }
    std::string await(Result<std::uint64_t> r, std::chrono::milliseconds timeout = 10s) {
        if (!r) return "client: " + r.error().message;
        if (*r == 0) return "ok";
        std::string result;
        const auto until = std::chrono::steady_clock::now() + timeout;
        while (result.empty() && std::chrono::steady_clock::now() < until) {
            c.waitForEvents(20);
            handle(c.drainEvents(), *r, &result);
        }
        return result.empty() ? "timeout" : result;
    }
    std::optional<RemoteWindow> find(const std::string& target) {
        auto ws = c.windows();
        for (const auto& t : ws) {
            const auto& w = t.window;
            if (target.starts_with("title:") ? w.title.find(target.substr(6)) != std::string::npos
                : target.starts_with("app:") ? (w.wmClass == target.substr(4) || w.appId == target.substr(4))
                                              : std::to_string(w.id) == target ||
                                                    (target.starts_with("0x") && std::strtoull(target.c_str(), nullptr, 16) == w.id))
                if (!w.state.overrideRedirect || target.starts_with("0x") || std::isdigit(static_cast<unsigned char>(target[0]))) return w;
        }
        return std::nullopt;
    }
    void printWindows() {
        for (const auto& t : c.windows()) {
            const auto& w = t.window;
            std::printf("  0x%llx  %-28.28s app=%s class=%s inst=%s pid=%u rect=%d,%d %dx%d frame=%d,%d,%d,%d [%s] type=%s parent=0x%llx icon=%u desktop_file=%s focus_client=%s\n",
                        static_cast<unsigned long long>(w.id), w.title.c_str(), w.appId.c_str(), w.wmClass.c_str(), w.wmInstance.c_str(), w.pid,
                        w.rect.x, w.rect.y, w.rect.w, w.rect.h, w.frame.left, w.frame.right, w.frame.top, w.frame.bottom,
                        stateFlags(w.state).c_str(), toString(w.type), static_cast<unsigned long long>(w.transientFor ? w.transientFor : w.parent),
                        w.iconSerial, w.desktopFile.c_str(), w.focusClient.c_str());
        }
        for (auto& [id, s] : sink.summary()) std::printf("  stream 0x%llx: %s\n", static_cast<unsigned long long>(id), s.c_str());
    }
    // keysym of a key name or single character.
    static std::uint32_t keysymOf(const std::string& name) {
        static const std::map<std::string, std::uint32_t> named = {
            {"Return", 0xff0d}, {"Enter", 0xff0d}, {"Tab", 0xff09}, {"Escape", 0xff1b}, {"BackSpace", 0xff08}, {"Delete", 0xffff},
            {"Home", 0xff50}, {"End", 0xff57}, {"Left", 0xff51}, {"Up", 0xff52}, {"Right", 0xff53}, {"Down", 0xff54},
            {"PageUp", 0xff55}, {"PageDown", 0xff56}, {"F1", 0xffbe}, {"F2", 0xffbf}, {"F4", 0xffc1}, {"F5", 0xffc2},
            {"space", 0x20}, {"ctrl", 0xffe3}, {"shift", 0xffe1}, {"alt", 0xffe9}, {"super", 0xffeb}};
        if (auto it = named.find(name); it != named.end()) return it->second;
        if (name.size() == 1) return static_cast<unsigned char>(name[0]);
        return 0;
    }
    static std::vector<std::uint32_t> utf8ToKeysyms(const std::string& s) {
        std::vector<std::uint32_t> out;
        for (std::size_t i = 0; i < s.size();) {
            const auto c = static_cast<unsigned char>(s[i]);
            std::uint32_t cp = c;
            std::size_t n = 1;
            if (c >= 0xf0) { cp = c & 0x07; n = 4; }
            else if (c >= 0xe0) { cp = c & 0x0f; n = 3; }
            else if (c >= 0xc0) { cp = c & 0x1f; n = 2; }
            for (std::size_t k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3f);
            i += n;
            if (cp == '\n') out.push_back(0xff0d);
            else if (cp < 0x100) out.push_back(cp);
            else out.push_back(0x01000000 | cp);
        }
        return out;
    }

    bool run(std::istream& in) {
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ls(line);
            std::string cmd, target;
            ls >> cmd;
            std::printf("> %s\n", line.c_str());
            std::fflush(stdout);
            auto needWindow = [&]() -> std::optional<RemoteWindow> {
                ls >> target;
                auto w = find(target);
                if (!w) { std::printf("  no window matches %s\n", target.c_str()); failed = true; }
                return w;
            };
            if (cmd == "wait") {
                int ms = 0;
                ls >> ms;
                pump(std::chrono::milliseconds(ms));
            } else if (cmd == "expect") {
                ls >> target;
                int ms = 10000;
                ls >> ms;
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
                while (!find(target) && std::chrono::steady_clock::now() < until) pump(50ms);
                if (auto w = find(target)) std::printf("  found 0x%llx %s\n", static_cast<unsigned long long>(w->id), w->title.c_str());
                else { std::printf("  NOT FOUND: %s\n", target.c_str()); failed = true; return false; }
            } else if (cmd == "windows") {
                printWindows();
            } else if (cmd == "presence") {
                for (const auto& p : c.presence())
                    std::printf("  client id=%s name=%s color=%s input=%d self=%d\n", p.id.c_str(), p.name.c_str(), p.color.c_str(), p.input, p.self);
                const auto fo = c.focusOwner();
                std::printf("  focus_owner window=0x%llx client=%s\n", static_cast<unsigned long long>(fo.id), fo.client.c_str());
            } else if (cmd == "save") {
                std::string dir;
                ls >> dir;
                std::filesystem::create_directories(dir);
                for (const auto& t : c.windows())
                    if (sink.frames(t.window.id) > 0) {
                        char name[64];
                        std::snprintf(name, sizeof name, "0x%llx.png", static_cast<unsigned long long>(t.window.id));
                        sink.save(t.window.id, std::filesystem::path(dir) / name);
                        std::printf("  saved %s/%s (%s)\n", dir.c_str(), name, t.window.title.c_str());
                    }
            } else if (cmd == "saveone") {
                auto w = needWindow();
                std::string file;
                ls >> file;
                if (w) std::printf("  %s\n", sink.save(w->id, file) ? ("saved " + file).c_str() : "no frame yet");
            } else if (cmd == "frames") {
                auto w = needWindow();
                std::uint64_t min = 1;
                int ms = 10000;
                ls >> min >> ms;
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
                while (w && sink.frames(w->id) < min && std::chrono::steady_clock::now() < until) pump(50ms);
                if (w) std::printf("  frames=%llu\n", static_cast<unsigned long long>(sink.frames(w->id)));
                if (w && sink.frames(w->id) < min) failed = true;
            } else if (cmd == "focus" || cmd == "raise" || cmd == "minimise" || cmd == "close" || cmd == "restore") {
                auto w = needWindow();
                if (!w) continue;
                auto r = cmd == "focus" ? c.focus(w->id) : cmd == "raise" ? c.raise(w->id) : cmd == "minimise" ? c.minimise(w->id)
                         : cmd == "close" ? c.close(w->id) : c.restore(w->id);
                std::printf("  %s\n", await(r).c_str());
            } else if (cmd == "maximise") {
                auto w = needWindow();
                int ww = 0, hh = 0;
                ls >> ww >> hh;
                if (w) std::printf("  %s\n", await(c.maximise(w->id, Size{ww, hh})).c_str());
            } else if (cmd == "resize") {
                auto w = needWindow();
                int ww = 0, hh = 0;
                ls >> ww >> hh;
                if (w) std::printf("  %s\n", await(c.resize(w->id, Size{ww, hh})).c_str());
            } else if (cmd == "click") {
                auto w = needWindow();
                int x = 0, y = 0, button = 1;
                ls >> x >> y >> button;
                if (!w) continue;
                (void)c.sendPointer(w->id, PointerInput{PointerInput::Action::Move, x, y});
                std::printf("  down %s\n", await(c.sendPointer(w->id, PointerInput{PointerInput::Action::ButtonDown, x, y, static_cast<std::uint8_t>(button)})).c_str());
                std::printf("  up %s\n", await(c.sendPointer(w->id, PointerInput{PointerInput::Action::ButtonUp, x, y, static_cast<std::uint8_t>(button)})).c_str());
            } else if (cmd == "type") {
                auto w = needWindow();
                std::string text;
                std::getline(ls, text);
                if (!text.empty() && text[0] == ' ') text.erase(0, 1);
                if (!w) continue;
                std::string worst = "ok";
                std::uint32_t code = 1000;
                for (std::uint32_t ks : utf8ToKeysyms(text)) {
                    ++code;
                    auto d = await(c.sendKey(w->id, KeyInput{ks, true, 0, code}));
                    auto u = await(c.sendKey(w->id, KeyInput{ks, false, 0, code}));
                    if (d != "ok") worst = d;
                    else if (u != "ok") worst = u;
                }
                std::printf("  %s\n", worst.c_str());
            } else if (cmd == "keys") {
                auto w = needWindow();
                std::string combo;
                ls >> combo;
                if (!w) continue;
                std::vector<std::string> parts;
                for (std::size_t p = 0; p <= combo.size();) {
                    auto plus = combo.find('+', p);
                    if (plus == p) plus = combo.find('+', p + 1);  // a literal '+'
                    parts.push_back(combo.substr(p, plus == std::string::npos ? std::string::npos : plus - p));
                    if (plus == std::string::npos) break;
                    p = plus + 1;
                }
                std::uint32_t mods = 0;
                std::vector<std::uint32_t> held;
                std::string res = "ok";
                std::uint32_t code = 2000;
                for (std::size_t i = 0; i < parts.size(); ++i) {
                    const std::uint32_t ks = keysymOf(parts[i]);
                    if (!ks) { res = "unknown key " + parts[i]; break; }
                    const bool last = i + 1 == parts.size();
                    if (!last) {
                        if (ks == 0xffe3) mods |= kModControl;
                        else if (ks == 0xffe1) mods |= kModShift;
                        else if (ks == 0xffe9) mods |= kModAlt;
                        else if (ks == 0xffeb) mods |= kModSuper;
                        auto d = await(c.sendKey(w->id, KeyInput{ks, true, mods, ++code}));
                        if (d != "ok") res = d;
                        held.push_back(ks);
                    } else {
                        auto d = await(c.sendKey(w->id, KeyInput{ks, true, mods, ++code}));
                        auto u = await(c.sendKey(w->id, KeyInput{ks, false, mods, code}));
                        if (d != "ok") res = d;
                        else if (u != "ok") res = u;
                    }
                }
                std::uint32_t releaseCode = 2001;
                for (auto ks : held) (void)await(c.sendKey(w->id, KeyInput{ks, false, 0, releaseCode++}));
                std::printf("  %s\n", res.c_str());
            } else if (cmd == "icon") {
                auto w = needWindow();
                std::string file;
                ls >> file;
                if (!w) continue;
                icon.reset();
                const auto r = await(c.requestIcon(w->id));
                std::printf("  %s\n", r.c_str());
                if (icon) {
                    host::Image img{icon->width, icon->height, icon->argb};
                    const auto png = host::encodePng(img, true);
                    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
                    std::printf("  icon %dx%d serial %u -> %s\n", icon->width, icon->height, icon->serial, file.c_str());
                }
            } else if (cmd == "apps") {
                apps.clear();
                std::printf("  %s\n", await(c.listApps(), 30s).c_str());
                std::printf("  %zu entries\n", apps.size());
                for (const auto& a : apps)
                    std::printf("  %-48s %-40s icon=%s %dx%d %zuB\n", a.id.c_str(), a.name.c_str(),
                                a.iconFormat == IconFormat::Png ? "png" : a.iconFormat == IconFormat::Argb32 ? "argb32" : "none", a.iconWidth,
                                a.iconHeight, a.icon.size());
            } else if (cmd == "appicon") {
                std::string id, file;
                ls >> id >> file;
                for (const auto& a : apps)
                    if (a.id == id && a.iconFormat == IconFormat::Png) {
                        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(a.icon.data()), static_cast<std::streamsize>(a.icon.size()));
                        std::printf("  saved %s\n", file.c_str());
                    }
            } else if (cmd == "launch") {
                std::string id;
                ls >> id;
                std::printf("  %s\n", await(c.launchApp(id), 20s).c_str());
            } else if (cmd == "stats") {
                (void)c.subscribeStats(1000);
                const auto until = std::chrono::steady_clock::now() + 5s;
                while (!c.hostStats() && std::chrono::steady_clock::now() < until) pump(50ms);
                pump(1200ms);
                if (auto s = c.hostStats())
                    std::printf("  host=%s cpus=%u cpu=%.1f%% load=%.2f/%.2f/%.2f mem=%llu/%llu MiB swap=%llu/%llu MiB uptime=%llus windows=%u\n",
                                s->hostname.c_str(), s->cpus, s->cpuPercent, s->load1, s->load5, s->load15,
                                static_cast<unsigned long long>(s->memAvailable >> 20), static_cast<unsigned long long>(s->memTotal >> 20),
                                static_cast<unsigned long long>(s->swapFree >> 20), static_cast<unsigned long long>(s->swapTotal >> 20),
                                static_cast<unsigned long long>(s->uptimeSeconds), s->windows);
                else { std::printf("  no stats\n"); failed = true; }
            } else if (cmd == "caps") {
                const auto k = c.capabilities();
                std::printf("  mode=%s input=%d multi_input=%d presence=%d icons=%d apps=%d stats=%d cursor_serial=%u version=%d\n",
                            toString(k.mode), k.inputInjection, k.multiInput, k.presence, k.icons, k.apps, k.stats, sink.cursorSerial(), c.protocolVersion());
            } else {
                std::printf("  unknown command\n");
                failed = true;
            }
            std::fflush(stdout);
        }
        return !failed;
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::string store, host, id = "probe-1", name = "remotewm-host-probe", color = "#2a7ab8", cmd, arg;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--store") store = next();
        else if (a == "--host") host = next();
        else if (a == "--id") id = next();
        else if (a == "--name") name = next();
        else if (a == "--color") color = next();
        else if (cmd.empty()) cmd = a;
        else if (arg.empty()) arg = a;
        else return usage();
    }
    if (store.empty() || cmd.empty() || arg.empty()) return usage();
    cc::CompanionStore cs(store);
    if (auto s = cs.open(name); !s) { std::fprintf(stderr, "store: %s\n", s.error().message.c_str()); return 1; }
    if (cmd == "enrol") {
        std::string code;
        std::getline(std::cin, code);
        const auto colon = arg.rfind(':');
        cc::CompanionAddress addr{arg.substr(0, colon), static_cast<std::uint16_t>(colon == std::string::npos ? 47810 : std::stoi(arg.substr(colon + 1)))};
        addr.timeout = 10s;
        auto rec = cs.enrolAndStore(code, addr);
        if (!rec) { std::fprintf(stderr, "enrol: %s\n", rec.error().message.c_str()); return 1; }
        std::printf("enrolled %s (%s) fingerprint %s scopes:", rec->name.c_str(), rec->companionId.c_str(), rec->fingerprint.c_str());
        for (auto s : rec->grantedScopes) std::printf(" %d", static_cast<int>(s));
        std::printf("\n");
        return 0;
    }
    if (cmd != "run") return usage();
    if (host.empty()) {
        auto all = cs.companions();
        if (!all || all->empty()) { std::fputs("no enrolled companion\n", stderr); return 1; }
        host = all->front().companionId;
    }
    auto client = cs.clientFor(host);
    if (!client) { std::fprintf(stderr, "companion: %s\n", client.error().message.c_str()); return 1; }
    if (auto h = client->health()) std::printf("health: ok\n");
    else std::printf("health: %s\n", h.error().message.c_str());
    cc::TunnelOptions to;
    to.acceptTimeout = 15s;
    auto tunnel = client->openTunnel(cc::TunnelTarget::seamlessAgent(), std::move(to));
    if (!tunnel) { std::fprintf(stderr, "tunnel: %s\n", tunnel.error().message.c_str()); return 1; }
    AgentClientOptions o;
    o.reconnect = false;
    o.client = ClientIdentity{id, name, color};
    AgentClient ac(AgentEndpoint::tcp((*tunnel)->localPort()), SessionId::generate(), EndpointId::generate(), o);
    PngSink sink;
    ac.setFrameSink(&sink);
    if (auto s = ac.start(); !s) { std::fprintf(stderr, "agent: %s\n", s.error().message.c_str()); return 1; }
    const auto until = std::chrono::steady_clock::now() + 15s;
    while (ac.state() != AgentConnectionState::Connected && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(20ms);
    if (ac.state() != AgentConnectionState::Connected) { std::fputs("agent: not connected\n", stderr); return 1; }
    std::this_thread::sleep_for(300ms);
    std::printf("connected: protocol v%d, agent caps mode=%s\n", ac.protocolVersion(), toString(ac.capabilities().mode));
    Probe p{ac, sink, {}, std::nullopt, false};
    bool ok;
    if (arg == "-") ok = p.run(std::cin);
    else {
        std::ifstream f(arg);
        if (!f) { std::fprintf(stderr, "cannot read %s\n", arg.c_str()); return 1; }
        ok = p.run(f);
    }
    ac.stop();
    return ok ? 0 : 3;
}
