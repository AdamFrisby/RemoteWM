// Integration (Xvfb + openbox + remotewm-seamless-agent, label: integration):
//  - a window that produces no damage is delivered in full when its stream tier is raised from Paused and
//    when a new controller subscribes;
//  - keys with modifiers arrive as typed (all shift levels, explicit modifier keys, symbols the keymap lacks,
//    AltGr levels), Ctrl+C is delivered, and no key stays logically down afterwards (XQueryKeymap);
//  - several controllers are served at once with independent stream state, one owns input, and a connection
//    beyond the limit is refused explicitly instead of hanging.
#include <sys/socket.h>
#include <sys/un.h>
#include <xcb/xcb.h>

#include <array>
#include <cstring>
#include <set>
#include <span>

#include "per_window_fixture.h"

using namespace remotewm::seamless;
using namespace remotewm::seamless::testing_support;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::uint32_t kShiftL = 0xffe1, kControlL = 0xffe3, kReturn = 0xff0d, kLevel3Shift = 0xfe03;

// The test's own view of the X server: which keys are logically down, and the keyboard mapping.
struct XProbe {
    xcb_connection_t* c = nullptr;
    explicit XProbe(const std::string& display) { c = xcb_connect(display.c_str(), nullptr); }
    ~XProbe() {
        if (c)
            xcb_disconnect(c);
    }
    bool ok() const { return c && !xcb_connection_has_error(c); }
    // Number of keys the server considers down (XQueryKeymap); -1 on error.
    int keysDown() const {
        xcb_query_keymap_reply_t* r = xcb_query_keymap_reply(c, xcb_query_keymap(c), nullptr);
        if (!r)
            return -1;
        int n = 0;
        for (std::uint8_t b : r->keys)
            n += __builtin_popcount(b);
        std::free(r);
        return n;
    }
    std::vector<xcb_keysym_t> mapping() const {
        const xcb_setup_t* setup = xcb_get_setup(c);
        xcb_get_keyboard_mapping_reply_t* r = xcb_get_keyboard_mapping_reply(
            c,
            xcb_get_keyboard_mapping(c, setup->min_keycode,
                                     static_cast<std::uint8_t>(setup->max_keycode - setup->min_keycode + 1)),
            nullptr);
        if (!r)
            return {};
        const xcb_keysym_t* k = xcb_get_keyboard_mapping_keysyms(r);
        std::vector<xcb_keysym_t> out(k, k + xcb_get_keyboard_mapping_keysyms_length(r));
        std::free(r);
        return out;
    }
};

// A controller speaking the wire protocol directly (no AgentClient), to pin down what the AGENT does on its
// own: here, that raising a tier produces a keyframe without any `refresh` request.
struct RawController {
    int fd = -1;
    StreamFramer framer;
    std::map<RemoteWindowId, int> keyframes, frames;
    std::map<std::uint64_t, RequestResult> results;
    std::optional<Hello> hello;
    std::optional<HelloAck> ack;
    std::vector<RemoteWindow> windows;
    std::string error;

    ~RawController() {
        if (fd >= 0)
            ::close(fd);
    }
    bool open(const std::string& path) {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, path.c_str(), std::min(path.size(), sizeof sa.sun_path - 1));
        return ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
    }
    void send(const Request& r) {
        const std::string line = encode(r);
        EXPECT_EQ(::write(fd, line.data(), line.size()), static_cast<ssize_t>(line.size()));
    }
    void handle(const StreamFramer::Item& item) {
        if (const auto* bin = std::get_if<BinaryMessage>(&item)) {
            if (bin->type != static_cast<std::uint8_t>(BinaryType::WindowFrame))
                return;
            auto f = parseWindowFrame(std::as_bytes(std::span(bin->payload.data(), bin->payload.size())));
            if (!f) {
                error = f.error().message;
                return;
            }
            if (f->end()) {
                ++frames[f->window];
                if (f->keyframe())
                    ++keyframes[f->window];
            }
            return;
        }
        auto msg = parseAgentMessage(std::get<std::string>(item));
        if (!msg) {
            error = msg.error().message;
            return;
        }
        if (auto* h = std::get_if<Hello>(&*msg))
            hello = *h;
        else if (auto* s = std::get_if<DesktopSnapshot>(&*msg))
            windows = s->windows;
        else if (auto* a = std::get_if<HelloAck>(&*msg)) {
            ack = *a;
            if (a->frames)
                framer.enableBinary();
        } else if (auto* r = std::get_if<RequestResult>(&*msg))
            results[r->req] = *r;
        else if (auto* sy = std::get_if<Sync>(&*msg)) {
            Request syncAck;
            syncAck.kind = Request::Kind::SyncAck;
            syncAck.req = sy->seq;
            send(syncAck);
        }
    }
    bool until(const std::function<bool()>& pred, int timeoutMs) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            while (auto item = framer.next())
                handle(*item);
            if (!error.empty() || framer.failed())
                return false;
            if (pred())
                return true;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0)
                return false;
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(left)) <= 0)
                return false;
            char buf[65536];
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0)
                return false;
            if (!framer.feed(std::string_view(buf, static_cast<std::size_t>(n))))
                return false;
        }
    }
    void settle(int ms) {
        until([] { return false; }, ms);
    }
};

class ControllersKeysFixture : public PerWindowFixture {
protected:
    // An xterm in 8-bit (Latin-1) mode whose shell command gets the keyboard.
    void terminal(const std::string& title, const std::string& geometry, const std::string& script) {
        clients_.push_back(spawn({"env", "LC_ALL=C", "xterm", "-T", title, "-geometry", geometry, "+u8", "+lc", "+sb",
                                  "-e", "sh", "-c", script},
                                 display_));
    }
    void key(RemoteWindowId id, std::uint32_t keysym, bool down, std::uint32_t mods = 0, std::uint32_t code = 0) {
        expectOk(client_->sendKey(id, KeyInput{keysym, down, mods, code}), down ? "key down" : "key up");
    }
    void tap(RemoteWindowId id, std::uint32_t keysym, std::uint32_t mods = 0) {
        key(id, keysym, true, mods);
        key(id, keysym, false, mods);
    }
    static std::string printable(const std::string& bytes) {
        std::string out;
        char buf[8];
        for (unsigned char c : bytes) {
            if (c >= 0x20 && c < 0x7f)
                out.push_back(static_cast<char>(c));
            else {
                std::snprintf(buf, sizeof buf, "\\x%02x", c);
                out += buf;
            }
        }
        return out;
    }
    // Waits until the file holds exactly `want`; reports the difference byte for byte otherwise.
    void expectFile(const std::string& file, const std::string& want, const char* what) {
        const bool ok = until([&] { return slurp(file) == want; }, 8000);
        EXPECT_TRUE(ok) << what << "\n  typed:   " << printable(want) << "\n  arrived: " << printable(slurp(file));
    }
};

// ---------------------------------------------------------------------------------------------------------
// Defect 1: static windows after HIDDEN -> VISIBLE.

TEST_F(ControllersKeysFixture, StaticWindowsAreDeliveredInFullWhenTheirTierIsRaisedWithoutAnyDamage) {
    if (!haveProgram("xeyes"))
        GTEST_SKIP() << "xeyes not installed";
    clients_.push_back(
        spawn({"xeyes", "-geometry", "200x130+60+60"}, display_));  // repaints only when the pointer moves
    // No output and no text cursor at all (DECTCEM off): xterm repaints its cursor cell when focus changes, which
    // is damage this test must not see.
    xtermRun("idle", "40x10+300+60", "#00ff00", "printf '\\033[?25l'; sleep 600");
    usleep(800 * 1000);
    connect();
    ASSERT_TRUE(until([&] {
        return find("xeyes") && find("idle") && sink_.get(find("xeyes")->window.id).fullFrames >= 1 &&
               sink_.get(find("idle")->window.id).fullFrames >= 1;
    })) << dump();
    const RemoteWindowId eyes = find("xeyes")->window.id, idle = find("idle")->window.id;
    std::this_thread::sleep_for(std::chrono::milliseconds(700));  // initial paints / focus changes settle

    for (const RemoteWindowId id : {eyes, idle}) {
        SCOPED_TRACE(id == eyes ? "xeyes" : "idle xterm");
        expectOk(client_->setStreamTier(id, StreamTier::Paused), "hide");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto hidden = sink_.get(id);
        sink_.wipe(id);  // the controller dropped its copy while the window was hidden
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        ASSERT_EQ(sink_.frames(id), hidden.frames) << "a paused stream must be silent";

        const auto raisedAt = Clock::now();
        expectOk(client_->setStreamTier(id, StreamTier::Visible), "show");
        ASSERT_TRUE(until([&] { return sink_.get(id).fullFrames > hidden.fullFrames; }, 1000))
            << "no full frame within 1 s of raising the tier of a window without damage\n"
            << dump();
        const auto shown = sink_.get(id);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(shown.lastFullFrame - raisedAt).count();
        RecordProperty(id == eyes ? "xeyes_keyframe_ms" : "idle_xterm_keyframe_ms", static_cast<int>(ms));
        EXPECT_LT(ms, 1000);
        EXPECT_EQ(shown.generation, hidden.generation) << "same backing storage: this was not a resize";
        EXPECT_EQ(share(shown).opaque, 1.0) << "every pixel was repainted (the wiped buffer had alpha 0)";
        if (id == idle) {
            EXPECT_GT(share(shown).green, 0.9);
        }
        // The window really is static: nothing but full frames arrive. Usually that is the one keyframe; when the
        // agent sends it before the refresh that AgentClient queues behind set_tier arrives, that refresh brings a
        // second one (seen in CI: frames 3, all full). A partial frame would mean damage.
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        const auto settled = sink_.get(id);
        EXPECT_EQ(settled.frames - settled.fullFrames, hidden.frames - hidden.fullFrames)
            << "the test window produced damage; the check above proved nothing\n"
            << dump();
        EXPECT_LE(settled.fullFrames, hidden.fullFrames + 2) << dump();
    }

    // The agent does this on its own (no `refresh` request involved), per controller, and a controller that
    // subscribes later gets every window in full too. `raw` is a second, independent controller.
    RawController raw;
    ASSERT_TRUE(raw.open(sock_));
    ASSERT_TRUE(raw.until([&] { return raw.hello && !raw.windows.empty(); }, 5000)) << raw.error;
    Request hello;
    hello.kind = Request::Kind::Hello;
    hello.req = 1;
    hello.hello.frames = true;
    hello.hello.encodings = {PixelEncoding::Zlib};
    raw.send(hello);
    ASSERT_TRUE(raw.until([&] { return raw.keyframes[eyes] >= 1 && raw.keyframes[idle] >= 1; }, 3000))
        << "a new subscriber must get a keyframe of static windows: " << raw.error;
    Request tier;
    tier.kind = Request::Kind::SetTier;
    tier.window = idle;
    tier.req = 2;
    tier.tier = StreamTier::Paused;
    raw.send(tier);
    ASSERT_TRUE(raw.until([&] { return raw.results.contains(2); }, 3000));
    EXPECT_TRUE(raw.results[2].ok);
    raw.settle(500);
    const int before = raw.keyframes[idle], framesBefore = raw.frames[idle];
    const std::uint64_t othersBefore = sink_.frames(idle);
    tier.req = 3;
    tier.tier = StreamTier::Interactive;
    raw.send(tier);
    ASSERT_TRUE(raw.until([&] { return raw.keyframes[idle] > before; }, 1000))
        << "the agent itself must send a keyframe when a tier is raised from paused: " << raw.error;
    raw.settle(400);
    EXPECT_EQ(raw.frames[idle], framesBefore + 1);
    EXPECT_EQ(sink_.frames(idle), othersBefore)
        << "one controller's tier change must not touch another controller's stream";
    // Changing between streaming tiers is not a reason to resend the window.
    tier.req = 4;
    tier.tier = StreamTier::Visible;
    raw.send(tier);
    ASSERT_TRUE(raw.until([&] { return raw.results.contains(4); }, 3000));
    raw.settle(400);
    EXPECT_EQ(raw.frames[idle], framesBefore + 1);
}

// ---------------------------------------------------------------------------------------------------------
// Defect 2: keys with modifiers.

TEST_F(ControllersKeysFixture, PrintableAsciiLatin1ExplicitModifiersAndCtrlCArriveAsTyped) {
    const std::string file = tempFile("typed.bin"), intFile = tempFile("int.txt");
    terminal("typed", "100x12+50+50", "trap 'printf INT > " + intFile + "' INT; cat > " + file + "; sleep 600");
    usleep(800 * 1000);
    XProbe probe(display_);
    ASSERT_TRUE(probe.ok());
    const auto mappingBefore = probe.mapping();
    ASSERT_FALSE(mappingBefore.empty());
    connect();
    ASSERT_TRUE(until([&] { return find("typed") && client_->capabilities().inputInjection; })) << dump();
    const RemoteWindowId id = find("typed")->window.id;
    ASSERT_EQ(probe.keysDown(), 0);
    std::string want;

    // 1. Every printable ASCII character, as bare keysyms (the agent finds the level and holds Shift itself).
    for (std::uint32_t c = 0x20; c <= 0x7e; ++c) {
        tap(id, c);
        want.push_back(static_cast<char>(c));
    }
    tap(id, kReturn);
    want.push_back('\n');
    expectFile(file, want, "printable ASCII");
    EXPECT_EQ(probe.keysDown(), 0) << "a synthesized modifier stayed down";

    // 2. Latin-1 characters the (US) keymap of the test server does not have: spare keycodes, more distinct
    //    symbols than there are spare slots, and a repeated symbol.
    std::vector<std::uint32_t> latin = {0xe9, 0xe9, 0xfc, 0xdf, 0xa3, 0xf1, 0xbf, 0xb5, 0xe9};
    for (std::uint32_t c = 0xc0; c <= 0xd7; ++c)
        latin.push_back(c);
    for (std::uint32_t c : latin) {
        tap(id, c);
        want.push_back(static_cast<char>(c));
    }
    tap(id, kReturn);
    want.push_back('\n');
    expectFile(file, want, "Latin-1 characters absent from the keymap");
    EXPECT_NE(probe.mapping(), mappingBefore) << "test setup: these symbols were expected to need a temporary mapping";

    // 3. Modifier keys sent explicitly by the controller (the user holds Shift), including a release order
    //    where the key-up carries another keysym than the key-down, and no physical key identity.
    key(id, kShiftL, true);
    tap(id, 'H');
    tap(id, 'I');
    for (int i = 0; i < 2; ++i) {  // twice: a key stuck down by a mismatched release would swallow the second
        key(id, kShiftL, true);
        key(id, '>', true);
        key(id, kShiftL, false);  // Shift released first...
        key(id, '.', false);      // ...so the release names the unshifted symbol
    }
    key(id, kShiftL, true);
    tap(id, '|');
    tap(id, '"');
    tap(id, '_');
    tap(id, '2');  // Shift is held but the character is '2' (other local layout): no '@'
    key(id, kShiftL, false);
    tap(id, '.');  // and the key of '>' is free again
    //    With a physical key identity the pairing is exact.
    key(id, kShiftL, true, 0, 50);
    key(id, '<', true, kModShift, 59);
    key(id, kShiftL, false, 0, 50);
    key(id, ',', false, 0, 59);
    key(id, ',', true, 0, 59);
    key(id, ',', false, 0, 59);
    //    Modifier state reported only through the mask: for characters the keysym decides.
    tap(id, 'a', kModShift);
    tap(id, 'A', 0);
    tap(id, kReturn);
    want += "HI>>|\"_2.<,aA\n";
    expectFile(file, want, "explicit modifier keys");
    EXPECT_EQ(probe.keysDown(), 0) << "a key or modifier stayed down after all releases were sent";

    // 4. Held Ctrl + C: the foreground job gets SIGINT (and nothing is typed).
    EXPECT_EQ(slurp(intFile), "");
    key(id, kControlL, true);
    EXPECT_TRUE(until([&] { return probe.keysDown() == 1; }, 1000)) << "an explicitly held modifier is really down";
    tap(id, 'c');
    key(id, kControlL, false);
    expectFile(intFile, "INT", "Ctrl+C");
    EXPECT_EQ(slurp(file), want) << "Ctrl+C must not type anything";
    ASSERT_TRUE(until([&] { return probe.keysDown() == 0; }, 2000)) << probe.keysDown() << " keys still down";

    // 5. The temporary key mappings are removed again once they are idle.
    EXPECT_TRUE(until([&] { return probe.mapping() == mappingBefore; }, 6000)) << "spare keycodes were not restored";
}

TEST_F(ControllersKeysFixture, AltGrLevelsAndLayoutDifferencesOnAGermanKeymap) {
    if (!haveProgram("setxkbmap"))
        GTEST_SKIP() << "setxkbmap not installed";
    if (std::system(("DISPLAY=" + display_ + " setxkbmap de >/dev/null 2>&1").c_str()) != 0)
        GTEST_SKIP() << "cannot load the de keymap";
    const std::string file = tempFile("de.bin");
    terminal("typed", "100x12+50+50", "cat > " + file + "; sleep 600");
    usleep(800 * 1000);
    XProbe probe(display_);
    ASSERT_TRUE(probe.ok());
    connect();
    ASSERT_TRUE(until([&] { return find("typed") && client_->capabilities().inputInjection; })) << dump();
    const RemoteWindowId id = find("typed")->window.id;
    std::string want;
    auto typeAll = [&](const std::vector<std::uint32_t>& keysyms) {
        for (std::uint32_t c : keysyms) {
            tap(id, c);
            want.push_back(static_cast<char>(c));
        }
    };
    // Level 3 (AltGr) symbols of the de layout, its own letters, and characters that sit on other levels than
    // on a US keyboard (y/z, #, ', +, *, ?, =, ;, :, _, -).
    typeAll({'@', '{', '[', ']', '}', '\\', '|', '~', 0xb5 /* mu = AltGr+m */});
    typeAll({0xfc, 0xf6, 0xe4, 0xdf, 0xdc, 0xd6, 0xc4, 'z', 'y', 'Z', 'Y', '#', '\'',
             '+',  '*',  '?',  '=',  ';',  ':',  '_',  '-', '<', '>', '/', '&', '"'});
    // The user's own AltGr key held around a level-3 character: no second AltGr, nothing stuck.
    key(id, kLevel3Shift, true);
    tap(id, '@');
    tap(id, '1');  // AltGr held, but the character is a plain '1': AltGr is lifted around the key
    key(id, kLevel3Shift, false);
    want += "@1";
    // Shift held explicitly for a character that needs no Shift here but does on the controller's layout.
    key(id, kShiftL, true);
    tap(id, '#');
    tap(id, 'Q');
    key(id, kShiftL, false);
    want += "#Q";
    tap(id, kReturn);
    want.push_back('\n');
    expectFile(file, want, "de layout");
    EXPECT_EQ(probe.keysDown(), 0);
}

TEST_F(ControllersKeysFixture, HeldKeysAreReleasedOnFocusChangeAndOnDisconnect) {
    const std::string fileA = tempFile("a.bin"), fileB = tempFile("b.bin");
    terminal("first", "60x8+50+50", "cat > " + fileA + "; sleep 600");
    usleep(500 * 1000);
    terminal("second", "60x8+50+300", "cat > " + fileB + "; sleep 600");
    usleep(800 * 1000);
    XProbe probe(display_);
    ASSERT_TRUE(probe.ok());
    connect();
    ASSERT_TRUE(until([&] { return find("first") && find("second") && client_->capabilities().inputInjection; }))
        << dump();
    const RemoteWindowId first = find("first")->window.id, second = find("second")->window.id;

    // Ctrl is held in the first window; typing then moves to the second one. Ctrl must not come along.
    key(first, kControlL, true);
    ASSERT_EQ(probe.keysDown(), 1);
    key(second, 'x', true);
    key(second, 'x', false);
    tap(second, kReturn);
    expectFile(fileB, "x\n", "typing into another window while a modifier was held for the first one");
    EXPECT_EQ(probe.keysDown(), 0) << "the modifier held for the first window is still down";
    key(first, kControlL, false);  // the late release is harmless
    EXPECT_EQ(probe.keysDown(), 0);

    // Focus taken away behind the agent's back (the user clicked elsewhere in the desktop session).
    key(first, kShiftL, true);
    ASSERT_TRUE(until([&] { return find("first")->window.state.focused; })) << dump();
    ASSERT_EQ(probe.keysDown(), 1);
    ASSERT_TRUE(client_->focus(second));
    ASSERT_TRUE(until([&] { return probe.keysDown() == 0; }, 3000))
        << "Shift stayed down after the window lost the focus";

    // Controller disconnects with a modifier and a key down.
    key(second, kShiftL, true);
    key(second, 'A', true);
    ASSERT_EQ(probe.keysDown(), 2);
    client_.reset();
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    while (probe.keysDown() != 0 && Clock::now() < deadline)
        usleep(20000);
    EXPECT_EQ(probe.keysDown(), 0) << "keys stayed down after the controller disconnected";
}

// ---------------------------------------------------------------------------------------------------------
// Defect 3: several controllers.

TEST_F(ControllersKeysFixture, FourControllersStreamIndependentlyOneOwnsInputAndAFifthIsRefusedExplicitly) {
    const std::string file = tempFile("multi.bin");
    xtermRun("green", "40x10+50+50", "#00ff00", "sleep 600");
    terminal("typed", "60x8+50+300", "cat > " + file + "; sleep 600");
    xtermRun("busy", "60x10+500+50", "#000000",
             "i=0; while :; do i=$((i+1)); echo \"line $i .....................\"; sleep 0.02; done", "#ffffff");
    usleep(900 * 1000);
    XProbe probe(display_);
    ASSERT_TRUE(probe.ok());
    connect();  // controller A
    ASSERT_TRUE(until([&] {
        return find("green") && find("typed") && find("busy") && client_->capabilities().inputInjection;
    })) << dump();
    const RemoteWindowId green = find("green")->window.id, typed = find("typed")->window.id,
                         busy = find("busy")->window.id;
    ASSERT_TRUE(until([&] { return share(sink_.get(green)).green > 0.9; })) << dump();

    // B, C and D connect while A is live: no hang, each gets its own complete streams - also of the static
    // window, which will never produce damage for them.
    RecordingSink sinks[3];
    std::unique_ptr<AgentClient> others[3];
    for (int i = 0; i < 3; ++i)
        others[i] = controller(&sinks[i]);
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE("controller " + std::string(1, static_cast<char>('B' + i)));
        ASSERT_TRUE(until([&] {
            return others[i]->capabilities().mode == SeamlessMode::PerWindowCapture &&
                   share(sinks[i].get(green)).green > 0.9 && sinks[i].frames(busy) > 0;
        })) << dump();
        EXPECT_EQ(others[i]->windows().size(), client_->windows().size());
        // Input stays with A; the observers say so honestly.
        const auto caps = others[i]->capabilities();
        EXPECT_FALSE(caps.inputInjection);
        bool explained = false;
        for (const auto& l : caps.limits)
            explained = explained || l.find("owned by another controller") != std::string::npos;
        EXPECT_TRUE(explained);
        EXPECT_EQ(others[i]->sendKey(typed, KeyInput{'x', true, 0}).error().code, remotewm::ErrorCode::Unsupported);
    }
    EXPECT_TRUE(client_->capabilities().inputInjection);

    // A fifth connection is refused with a reason, promptly - not left waiting for a hello.
    {
        auto fifth = controller(nullptr, false, /*reconnect=*/false);
        const auto asked = Clock::now();
        std::string reason;
        std::vector<AgentClientEvent> seen;
        const auto deadline = asked + std::chrono::seconds(3);
        while (reason.empty() && Clock::now() < deadline) {
            fifth->waitForEvents(50);
            for (auto& e : fifth->drainEvents())
                if (auto* s = std::get_if<ConnectionChanged>(&e)) {
                    EXPECT_NE(s->state, AgentConnectionState::Connected);
                    if (s->error.code == remotewm::ErrorCode::Unavailable)
                        reason = s->error.message;
                }
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - asked).count();
        EXPECT_NE(reason.find("refused"), std::string::npos) << "'" << reason << "'";
        EXPECT_NE(reason.find("busy"), std::string::npos) << "'" << reason << "'";
        EXPECT_NE(reason.find("too many controllers"), std::string::npos) << "'" << reason << "'";
        EXPECT_LT(ms, 2000) << "the refusal must be immediate";
        RecordProperty("fifth_controller_refused_ms", static_cast<int>(ms));
    }

    // Independent stream state: B pauses the busy window; A, C and D keep receiving it.
    auto framesIn = [&](int ms) {
        const std::uint64_t a = sink_.frames(busy), b = sinks[0].frames(busy), c = sinks[1].frames(busy),
                            d = sinks[2].frames(busy);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return std::array<int, 4>{static_cast<int>(sink_.frames(busy) - a), static_cast<int>(sinks[0].frames(busy) - b),
                                  static_cast<int>(sinks[1].frames(busy) - c),
                                  static_cast<int>(sinks[2].frames(busy) - d)};
    };
    {
        auto req = others[0]->setStreamTier(busy, StreamTier::Paused);
        ASSERT_TRUE(req);
        auto bg = others[1]->setStreamTier(busy, StreamTier::Background);  // C: 2 fps
        ASSERT_TRUE(bg);
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        const auto n = framesIn(2000);
        RecordProperty("busy_frames_2s_A_auto", n[0]);
        RecordProperty("busy_frames_2s_B_paused", n[1]);
        RecordProperty("busy_frames_2s_C_background", n[2]);
        RecordProperty("busy_frames_2s_D_auto", n[3]);
        EXPECT_GE(n[0], 5);
        EXPECT_EQ(n[1], 0) << "B paused its own stream";
        EXPECT_GE(n[2], 2);
        EXPECT_LE(n[2], 6) << "C asked for the background rate";
        EXPECT_GE(n[3], 5);
        ASSERT_TRUE(others[0]->setStreamTier(busy, StreamTier::Visible));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        EXPECT_GT(framesIn(1000)[1], 3) << "B resumed";
    }

    // Input: A types; the observers cannot. A then disconnects with Shift held: the key is released and exactly
    // one observer - the one whose connection the agent accepted first - is promoted and told so.
    for (std::uint32_t c : std::initializer_list<std::uint32_t>{'o', 'n', 'e'}) {
        expectOk(client_->sendKey(typed, KeyInput{c, true, 0}), "key down");
        expectOk(client_->sendKey(typed, KeyInput{c, false, 0}), "key up");
    }
    expectOk(client_->sendKey(typed, KeyInput{kShiftL, true, 0}), "shift down");
    ASSERT_EQ(probe.keysDown(), 1);
    client_.reset();
    auto owners = [&] {
        int n = 0;
        for (auto& o : others)
            n += o->capabilities().inputInjection ? 1 : 0;
        return n;
    };
    {
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (Clock::now() < deadline && !(owners() == 1 && probe.keysDown() == 0))
            usleep(20000);
    }
    EXPECT_EQ(probe.keysDown(), 0) << "the departed owner's Shift is still down";
    ASSERT_EQ(owners(), 1) << "input was not handed to exactly one of the remaining controllers";
    AgentClient* heir = nullptr;
    for (auto& o : others)
        if (o->capabilities().inputInjection)
            heir = o.get();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(owners(), 1) << "ownership must not be handed to several controllers";
    auto typeB = [&](std::uint32_t keysym) {
        for (bool down : {true, false}) {
            auto req = heir->sendKey(typed, KeyInput{keysym, down, 0});
            ASSERT_TRUE(req) << req.error().message;
            bool done = false, ok = false;
            std::string error, trace;
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!done && Clock::now() < deadline) {
                heir->waitForEvents(20);
                for (auto& e : heir->drainEvents()) {
                    if (auto* r = std::get_if<RequestCompleted>(&e)) {
                        trace += " result#" + std::to_string(r->result.req);
                        if (r->result.req == *req) {
                            done = true;
                            ok = r->result.ok;
                            error = r->result.error;
                        }
                    } else if (auto* cc = std::get_if<ConnectionChanged>(&e)) {
                        trace += std::string(" state=") + toString(cc->state) + "(" + cc->error.message + ")";
                    }
                }
            }
            ASSERT_TRUE(done && ok) << "new owner's key " << keysym << (down ? " down" : " up") << " req " << *req
                                    << ": done=" << done << " error='" << error << "' events:" << trace;
        }
    };
    for (std::uint32_t c : std::initializer_list<std::uint32_t>{'T', 'w', 'o', kReturn})
        typeB(c);
    {
        const auto deadline = Clock::now() + std::chrono::seconds(8);
        while (Clock::now() < deadline && slurp(file) != "oneTwo\n")
            usleep(20000);
    }
    EXPECT_EQ(slurp(file), "oneTwo\n")
        << "lower case from A (whose held Shift was released), then the new owner's keys";
    EXPECT_EQ(probe.keysDown(), 0);

    // A slot is free again: a new controller is accepted.
    RecordingSink lateSink;
    auto late = controller(&lateSink);
    {
        const auto deadline = Clock::now() + std::chrono::seconds(8);
        while (Clock::now() < deadline &&
               !(late->state() == AgentConnectionState::Connected && share(lateSink.get(green)).green > 0.9))
            usleep(20000);
    }
    EXPECT_EQ(late->state(), AgentConnectionState::Connected);
    EXPECT_GT(share(lateSink.get(green)).green, 0.9);
    late.reset();
    for (auto& o : others)
        o.reset();
}

}  // namespace
