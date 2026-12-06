#include "remotewm/input/router.h"

#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <random>
#include <set>

using namespace remotewm;
using namespace remotewm::input;

namespace {
constexpr std::uint64_t ms = 1'000'000;

KeyEvent kev(Usage u, bool pressed, std::uint32_t mods = 0, std::uint64_t t = 0) {
    KeyEvent e;
    e.usage = u;
    e.pressed = pressed;
    e.modifiers = mods;
    e.timeNs = t;
    return e;
}
PointerEvent pev(PointerEvent::Kind k, std::optional<SessionId> over, std::uint64_t t = 0) {
    PointerEvent e;
    e.kind = k;
    e.over = over;
    e.timeNs = t;
    return e;
}
PointerEvent btn(PointerButton b, bool pressed, std::optional<SessionId> over, std::uint64_t t = 0) {
    auto e = pev(PointerEvent::Kind::Button, over, t);
    e.button = b;
    e.pressed = pressed;
    return e;
}

template <typename T>
std::vector<T> only(const Actions& a) {
    std::vector<T> out;
    for (const auto& x : a)
        if (auto* p = std::get_if<T>(&x))
            out.push_back(*p);
    return out;
}

struct Fixture {
    SessionId a = SessionId::generate(), b = SessionId::generate();
    InputRouter r;
    explicit Fixture(RouterConfig cfg = {}) : r(std::move(cfg)) {
        r.setSessionEligible(a, true);
        r.setSessionEligible(b, true);
        r.requestTarget(a);
    }
};
}  // namespace

TEST(Router, InitialStateAndBasicForwarding) {
    InputRouter r;
    EXPECT_EQ(r.ownership().state, Ownership::NoTarget);
    EXPECT_TRUE(r.onKey(kev(key::A, true)).empty());  // NoTarget: no endpoint receives keys
    Fixture f;
    EXPECT_EQ(f.r.ownership(), (OwnershipState{Ownership::RemoteFocused, f.a}));
    auto acts = f.r.onKey(kev(key::A, true));
    ASSERT_EQ(only<SendKey>(acts).size(), 1u);
    EXPECT_EQ(only<SendKey>(acts)[0].target, f.a);
    EXPECT_TRUE(only<SendKey>(acts)[0].event.pressed);
    acts = f.r.onKey(kev(key::A, false));
    ASSERT_EQ(only<SendKey>(acts).size(), 1u);
    EXPECT_FALSE(only<SendKey>(acts)[0].event.pressed);
    EXPECT_TRUE(f.r.tracker().empty());
}

// Design §38.2 / Appendix B.2: held Ctrl during focus switch.
TEST(Router, FocusSwitchWithHeldModifier) {
    Fixture f;
    f.r.onKey(kev(key::LeftCtrl, true, ModCtrl));
    auto acts = f.r.requestTarget(f.b, 5);
    // Order: Ctrl-up to A, ReleaseAll(A), then TargetChanged.
    ASSERT_GE(acts.size(), 3u);
    auto* up = std::get_if<SendKey>(&acts[0]);
    ASSERT_TRUE(up);
    EXPECT_EQ(up->target, f.a);
    EXPECT_EQ(up->event.usage, key::LeftCtrl);
    EXPECT_FALSE(up->event.pressed);
    EXPECT_TRUE(up->synthesized);
    ASSERT_TRUE(std::get_if<ReleaseAll>(&acts[1]));
    EXPECT_EQ(std::get<ReleaseAll>(acts[1]).target, f.a);
    auto* tc = std::get_if<TargetChanged>(&acts[2]);
    ASSERT_TRUE(tc);
    EXPECT_EQ(tc->previous, f.a);
    EXPECT_EQ(tc->current, f.b);
    // Auto-repeat of the still-held Ctrl and its physical release: nothing reaches B.
    auto rep = kev(key::LeftCtrl, true, ModCtrl);
    rep.repeat = true;
    EXPECT_TRUE(only<SendKey>(f.r.onKey(rep)).empty());
    EXPECT_TRUE(only<SendKey>(f.r.onKey(kev(key::LeftCtrl, false))).empty());
    // New keys go to B only.
    auto s = only<SendKey>(f.r.onKey(kev(key::X, true)));
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].target, f.b);
}

TEST(Router, LeaderSlotFlowSuppressesChordKeys) {
    Fixture f;  // leader = Ctrl+Alt+Space
    std::vector<SendKey> toA;
    auto feed = [&](KeyEvent e) {
        auto acts = f.r.onKey(e);
        for (auto& s : only<SendKey>(acts))
            toA.push_back(s);
        return acts;
    };
    feed(kev(key::LeftCtrl, true, ModCtrl));
    feed(kev(key::LeftAlt, true, ModCtrl | ModAlt));
    EXPECT_EQ(toA.size(), 2u);  // modifiers reach A before the chord completes
    auto acts = feed(kev(key::Space, true, ModCtrl | ModAlt));
    EXPECT_EQ(f.r.ownership().state, Ownership::LocalCommand);
    // The chord's modifiers are taken off the remote; Space itself never appears.
    ASSERT_EQ(toA.size(), 4u);
    EXPECT_FALSE(toA[2].event.pressed);
    EXPECT_FALSE(toA[3].event.pressed);
    for (auto& s : toA)
        EXPECT_NE(s.event.usage, key::Space);
    acts = feed(kev(key::Digit2, true, ModCtrl | ModAlt));
    auto cmds = only<InvokeCommand>(acts);
    ASSERT_EQ(cmds.size(), 1u);
    EXPECT_EQ(cmds[0].command.id, "tile.focus.slot");
    EXPECT_EQ(*cmds[0].command.arg("slot"), "2");
    EXPECT_EQ(f.r.ownership().state, Ownership::RemoteFocused);
    f.r.requestTarget(f.b);
    // Physical releases of everything: nothing is sent anywhere.
    for (Usage u : {key::Digit2, key::Space, key::LeftAlt, key::LeftCtrl})
        EXPECT_TRUE(only<SendKey>(f.r.onKey(kev(u, false))).empty());
    EXPECT_EQ(toA.size(), 4u);
    EXPECT_TRUE(f.r.tracker().empty());
}

TEST(Router, LeaderTimeoutReturnsOwnership) {
    RouterConfig c;
    c.leader = LeaderConfig::functionKey();
    Fixture f(c);
    f.r.onKey(kev(key::F13, true, 0, 0));
    EXPECT_EQ(f.r.ownership().state, Ownership::LocalCommand);
    EXPECT_FALSE(f.r.leaderHudVisible(100 * ms));
    EXPECT_TRUE(f.r.leaderHudVisible(600 * ms));
    auto acts = f.r.tick(2000 * ms);
    ASSERT_EQ(only<OwnershipChanged>(acts).size(), 1u);
    EXPECT_EQ(f.r.ownership().state, Ownership::RemoteFocused);
}

TEST(Router, DoubleLeaderSendsBalancedLeaderTap) {
    Fixture f;
    f.r.onKey(kev(key::LeftCtrl, true, ModCtrl));
    f.r.onKey(kev(key::LeftAlt, true, ModCtrl | ModAlt));
    f.r.onKey(kev(key::Space, true, ModCtrl | ModAlt));
    f.r.onKey(kev(key::Space, false, ModCtrl | ModAlt));
    // <Leader><Leader> with a modifier chord is the chord pressed afresh (the bare key is <Leader> Space).
    f.r.onKey(kev(key::LeftAlt, false, ModCtrl));
    f.r.onKey(kev(key::LeftCtrl, false, 0));
    f.r.onKey(kev(key::LeftCtrl, true, ModCtrl));
    f.r.onKey(kev(key::LeftAlt, true, ModCtrl | ModAlt));
    const KeyOutcome o = f.r.routeKey(kev(key::Space, true, ModCtrl | ModAlt));
    EXPECT_TRUE(o.consumedLocally());
    EXPECT_TRUE(o.leaderSentToRemote);
    auto s = only<SendKey>(o.actions);
    ASSERT_EQ(s.size(), 6u);
    EXPECT_EQ(s[0].event.usage, key::LeftCtrl);
    EXPECT_EQ(s[2].event.usage, key::Space);
    EXPECT_TRUE(s[2].event.pressed);
    EXPECT_EQ(s[2].event.modifiers, ModCtrl | ModAlt);
    EXPECT_FALSE(s[3].event.pressed);
    EXPECT_FALSE(s[5].event.pressed);
    std::map<Usage, int> bal;
    for (auto& k : s)
        bal[k.event.usage] += k.event.pressed ? 1 : -1;
    for (auto& [u, n] : bal)
        EXPECT_EQ(n, 0);
}

TEST(Router, IneligibleTargetBlocksInputWithoutReplay) {
    Fixture f;
    SessionId c = SessionId::generate();
    f.r.requestTarget(c);
    EXPECT_EQ(f.r.ownership().state, Ownership::NoTarget);
    EXPECT_TRUE(f.r.onKey(kev(key::A, true)).empty());  // dropped, not queued (INP-005)
    auto acts = f.r.setSessionEligible(c, true);
    EXPECT_TRUE(only<SendKey>(acts).empty());
    EXPECT_EQ(f.r.ownership(), (OwnershipState{Ownership::RemoteFocused, c}));
    EXPECT_TRUE(only<SendKey>(f.r.onKey(kev(key::A, false))).empty());  // up without down
    EXPECT_EQ(only<SendKey>(f.r.onKey(kev(key::B, true))).size(), 1u);
    // Becoming ineligible releases what is held.
    acts = f.r.setSessionEligible(c, false);
    auto s = only<SendKey>(acts);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_FALSE(s[0].event.pressed);
    EXPECT_EQ(f.r.ownership().state, Ownership::NoTarget);
}

TEST(Router, ShieldAndLocalUiReleaseAndBlock) {
    Fixture f;
    f.r.onKey(kev(key::LeftShift, true, ModShift));
    f.r.onKey(kev(key::A, true, ModShift));
    f.r.onPointer(btn(PointerButton::Left, true, f.a));
    auto acts = f.r.setShielded(true);
    auto ks = only<SendKey>(acts);
    ASSERT_EQ(ks.size(), 2u);
    EXPECT_EQ(ks[0].event.usage, key::A);          // non-modifiers first
    EXPECT_EQ(ks[1].event.usage, key::LeftShift);  // modifiers last
    auto ps = only<SendPointer>(acts);
    ASSERT_EQ(ps.size(), 1u);
    EXPECT_FALSE(ps[0].event.pressed);
    EXPECT_EQ(only<ReleaseAll>(acts).size(), 1u);
    EXPECT_EQ(f.r.ownership().state, Ownership::Shielded);
    EXPECT_TRUE(f.r.onKey(kev(key::B, true)).empty());
    EXPECT_TRUE(f.r.onKey(kev(key::F13, true)).empty());
    EXPECT_TRUE(f.r.onPointer(btn(PointerButton::Left, true, f.a)).empty());
    f.r.setShielded(false);
    EXPECT_EQ(f.r.ownership().state, Ownership::RemoteFocused);

    f.r.onKey(kev(key::C, true));
    acts = f.r.setLocalUiActive(true);
    EXPECT_EQ(only<SendKey>(acts).size(), 1u);
    EXPECT_EQ(f.r.ownership().state, Ownership::LocalCommand);
    EXPECT_TRUE(only<SendKey>(f.r.onKey(kev(key::D, true))).empty());
    f.r.setLocalUiActive(false);
    EXPECT_TRUE(only<SendKey>(f.r.onKey(kev(key::D, false))).empty());
}

TEST(Router, SessionLostClearsWithoutSending) {
    Fixture f;
    f.r.onKey(kev(key::A, true));
    const auto gen = f.r.tracker().generation(f.a);
    auto acts = f.r.sessionLost(f.a);
    EXPECT_TRUE(only<SendKey>(acts).empty());
    EXPECT_EQ(only<TargetChanged>(acts).size(), 1u);
    EXPECT_GT(f.r.tracker().generation(f.a), gen);
    EXPECT_EQ(f.r.ownership().state, Ownership::NoTarget);

    Fixture g;
    g.r.onKey(kev(key::A, true));
    acts = g.r.sessionDisconnecting(g.a);
    EXPECT_EQ(only<SendKey>(acts).size(), 1u);
    EXPECT_FALSE(g.r.requestedTarget().has_value());
}

// §39.5 "remote application capturing relative input" + INP-003.
TEST(Router, ExclusiveCaptureAndLeaderEscape) {
    RouterConfig c;
    c.leader = LeaderConfig::functionKey();
    Fixture f(c);
    auto bad = f.r.enterExclusive(true, false);
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, ErrorCode::Unsupported);
    auto ok = f.r.enterExclusive(true, true);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(f.r.ownership(), (OwnershipState{Ownership::RemoteExclusive, f.a}));
    EXPECT_EQ(f.r.pointerMode().mode(), PointerMode::Relative);
    // While captured every pointer event goes to the exclusive tile, wherever the pointer is.
    auto mv = pev(PointerEvent::Kind::Move, f.b);
    mv.dx = 3;
    auto ps = only<SendPointer>(f.r.onPointer(mv));
    ASSERT_EQ(ps.size(), 1u);
    EXPECT_EQ(ps[0].target, f.a);
    EXPECT_EQ(only<SendPointer>(f.r.onPointer(btn(PointerButton::Left, true, f.b))).size(), 1u);
    f.r.onKey(kev(key::W, true));
    // <Leader> Esc
    auto acts = f.r.onKey(kev(key::F13, true));
    EXPECT_EQ(only<SendKey>(acts).size(), 1u);      // W released
    EXPECT_EQ(only<SendPointer>(acts).size(), 1u);  // button released
    acts = f.r.onKey(kev(key::Escape, true));
    ASSERT_EQ(only<InvokeCommand>(acts).size(), 1u);
    EXPECT_EQ(only<InvokeCommand>(acts)[0].command.id, "security.input.release");
    auto pc = only<PointerCaptureChanged>(acts);
    ASSERT_EQ(pc.size(), 1u);
    EXPECT_FALSE(pc[0].captured);
    EXPECT_EQ(f.r.ownership(), (OwnershipState{Ownership::RemoteFocused, f.a}));
    for (auto& a : acts)
        EXPECT_FALSE(std::holds_alternative<SendKey>(a));  // Esc never reaches the remote
}

TEST(Router, ClickToFocusAndChrome) {
    Fixture f;
    // Moves over a non-focused tile and clicks on chrome are not forwarded.
    EXPECT_TRUE(only<SendPointer>(f.r.onPointer(pev(PointerEvent::Kind::Move, f.b))).empty());
    EXPECT_TRUE(f.r.onPointer(btn(PointerButton::Left, true, std::nullopt)).empty());
    auto outside = btn(PointerButton::Left, true, f.a);
    outside.insideContent = false;
    EXPECT_TRUE(f.r.onPointer(outside).empty());
    EXPECT_TRUE(f.r.onPointer(btn(PointerButton::Left, false, f.a)).empty());  // release without press
    // Drag on A continues over B and does not refocus.
    f.r.onPointer(btn(PointerButton::Left, true, f.a));
    auto ps = only<SendPointer>(f.r.onPointer(pev(PointerEvent::Kind::Move, f.b)));
    ASSERT_EQ(ps.size(), 1u);
    EXPECT_EQ(ps[0].target, f.a);
    EXPECT_TRUE(f.r.onPointer(btn(PointerButton::Right, true, f.b)).empty());
    f.r.onPointer(btn(PointerButton::Left, false, f.b));
    // Click on B: held key on A is released first, then focus, then the click goes to B.
    f.r.onKey(kev(key::LeftCtrl, true, ModCtrl));
    auto acts = f.r.onPointer(btn(PointerButton::Left, true, f.b));
    ASSERT_TRUE(std::holds_alternative<SendKey>(acts.front()));
    EXPECT_EQ(std::get<SendKey>(acts.front()).target, f.a);
    ps = only<SendPointer>(acts);
    ASSERT_EQ(ps.size(), 1u);
    EXPECT_EQ(ps[0].target, f.b);
    EXPECT_EQ(f.r.activeTarget(), f.b);
}

TEST(Router, HoverFocusDwellAndDragRefusal) {
    RouterConfig c;
    c.hover = {true, 150 * ms};
    Fixture f(c);
    // One-pixel crossing and moving back: cancelled.
    f.r.onPointer(pev(PointerEvent::Kind::Move, f.b, 0));
    EXPECT_EQ(f.r.hoverCandidate(), f.b);  // indicator before routing changes
    f.r.onPointer(pev(PointerEvent::Kind::Move, f.a, 50 * ms));
    EXPECT_FALSE(f.r.hoverCandidate().has_value());
    EXPECT_TRUE(only<TargetChanged>(f.r.tick(400 * ms)).empty());
    // Dwell.
    f.r.onPointer(pev(PointerEvent::Kind::Move, f.b, 500 * ms));
    EXPECT_TRUE(only<TargetChanged>(f.r.tick(600 * ms)).empty());
    EXPECT_EQ(f.r.activeTarget(), f.a);
    EXPECT_EQ(only<TargetChanged>(f.r.tick(650 * ms)).size(), 1u);
    EXPECT_EQ(f.r.activeTarget(), f.b);
    // During a drag from B, crossing into A never changes focus.
    f.r.onPointer(btn(PointerButton::Left, true, f.b, 700 * ms));
    f.r.onPointer(pev(PointerEvent::Kind::Move, f.a, 710 * ms));
    EXPECT_TRUE(only<TargetChanged>(f.r.tick(2000 * ms)).empty());
    EXPECT_EQ(f.r.activeTarget(), f.b);
    f.r.onPointer(btn(PointerButton::Left, false, f.a, 2100 * ms));
    f.r.onPointer(pev(PointerEvent::Kind::Move, f.a, 2110 * ms));
    f.r.tick(2300 * ms);
    EXPECT_EQ(f.r.activeTarget(), f.a);
}

TEST(Router, ModifierProfileAppliedAndReleaseMatchesPress) {
    Fixture f;
    f.r.setModifierProfile(f.a, makeModifierProfile(ModifierPreset::MacFromPc, TargetOs::MacOs));
    auto s = only<SendKey>(f.r.onKey(kev(key::LeftAlt, true, ModAlt)));
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].event.usage, key::LeftGui);
    EXPECT_EQ(s[0].event.modifiers, ModSuper);
    // Profile changes while held: the release still mirrors the press.
    f.r.setModifierProfile(f.a, ModifierProfile{});
    s = only<SendKey>(f.r.onKey(kev(key::LeftAlt, false)));
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].event.usage, key::LeftGui);
    EXPECT_FALSE(s[0].event.pressed);
}

TEST(Router, SpecialKeySequenceDelivery) {
    Fixture f;
    auto seq = specialKeySequence(SpecialKey::CtrlAltDelete, TargetOs::Windows, Protocol::Rdp);
    ASSERT_TRUE(seq.has_value());
    auto s = only<SendKey>(f.r.sendKeyStrokes(seq->strokes));
    ASSERT_EQ(s.size(), 6u);
    EXPECT_EQ(s[2].event.usage, key::Delete);
    EXPECT_EQ(s[2].event.modifiers, ModCtrl | ModAlt);
    EXPECT_TRUE(f.r.sendKeyStrokes({{key::A, true}}).empty());  // unbalanced: refused
    EXPECT_TRUE(f.r.tracker().empty());
}

// Automated stuck-key test: random keys, focus switches, overlays, crashes. Every press delivered to a target
// has a matching release delivered to the same target; no release without press; nothing after a switch.
TEST(Router, RandomStuckKeyInvariant) {
    for (unsigned seed = 1; seed <= 40; ++seed) {
        std::mt19937 rng(seed);
        RouterConfig cfg;
        cfg.hover = {seed % 2 == 0, 20 * ms};
        InputRouter r(cfg);
        std::vector<SessionId> sessions{SessionId::generate(), SessionId::generate(), SessionId::generate()};
        r.setModifierProfile(sessions[1], makeModifierProfile(ModifierPreset::MacFromPc, TargetOs::MacOs));
        r.setModifierProfile(sessions[2],
                             makeModifierProfile(ModifierPreset::PcFromMacCommandAsCtrl, TargetOs::Windows));
        const std::vector<Usage> pool{
            key::LeftCtrl, key::LeftAlt, key::LeftShift, key::LeftGui, key::RightAlt, key::Space, key::A,  key::H,
            key::Digit1,   key::Digit2,  key::Digit3,    key::Escape,  key::Enter,    key::X,     key::F5, key::Tab};
        std::set<Usage> physical;
        std::set<PointerButton> physButtons;
        std::map<SessionId, std::set<Usage>> down;  // model of each remote's key state
        std::map<SessionId, std::set<PointerButton>> bdown;
        std::set<SessionId> alive(sessions.begin(), sessions.end());
        std::optional<SessionId> current;
        std::uint64_t now = 0;
        bool shielded = false;

        auto mods = [&] {
            std::uint32_t m = 0;
            for (Usage u : physical)
                m |= modifierBitFor(u);
            return m;
        };
        std::function<void(const Actions&)> apply = [&](const Actions& acts) {
            for (const auto& act : acts) {
                if (auto* k = std::get_if<SendKey>(&act)) {
                    ASSERT_FALSE(shielded) << "seed " << seed;
                    ASSERT_TRUE(current && *current == k->target) << "key sent to non-current target, seed " << seed;
                    ASSERT_TRUE(alive.contains(k->target));
                    if (k->event.usage == kNoUsage)
                        continue;
                    auto& d = down[k->target];
                    if (k->event.pressed && k->event.repeat)
                        ASSERT_TRUE(d.contains(k->event.usage)) << seed;
                    else if (k->event.pressed)
                        ASSERT_TRUE(d.insert(k->event.usage).second) << "double press, seed " << seed;
                    else
                        ASSERT_EQ(d.erase(k->event.usage), 1u) << "release without press, seed " << seed;
                } else if (auto* p = std::get_if<SendPointer>(&act)) {
                    ASSERT_TRUE(current && *current == p->target) << seed;
                    if (p->event.kind != PointerEvent::Kind::Button)
                        continue;
                    auto& d = bdown[p->target];
                    if (p->event.pressed)
                        ASSERT_TRUE(d.insert(p->event.button).second) << seed;
                    else
                        ASSERT_EQ(d.erase(p->event.button), 1u) << seed;
                } else if (auto* t = std::get_if<TargetChanged>(&act)) {
                    ASSERT_EQ(t->previous, current);
                    if (current) {
                        ASSERT_TRUE(down[*current].empty()) << "stuck key across switch, seed " << seed;
                        ASSERT_TRUE(bdown[*current].empty()) << seed;
                    }
                    current = t->current;
                } else if (auto* o = std::get_if<OwnershipChanged>(&act)) {
                    if (o->state.state != Ownership::RemoteFocused && o->state.state != Ownership::RemoteExclusive) {
                        for (auto& [s, d] : down) {
                            ASSERT_TRUE(d.empty()) << "keys held while not remote, seed " << seed;
                        }
                    }
                }
            }
            ASSERT_EQ(r.requestedTarget(), current);
        };
        auto invoke = [&](const Actions& acts) {
            apply(acts);
            for (const auto& c : only<InvokeCommand>(acts)) {
                if (c.command.id == cmd::TileFocusSlot) {
                    const auto slot = static_cast<std::size_t>(std::stoi(*c.command.arg("slot")) - 1);
                    if (slot < sessions.size() && alive.contains(sessions[slot]))
                        apply(r.requestTarget(sessions[slot], now));
                } else if (c.command.id == cmd::InputFocusClear) {
                    apply(r.requestTarget(std::nullopt, now));
                }
            }
        };

        for (auto& s : sessions)
            apply(r.setSessionEligible(s, true));
        apply(r.requestTarget(sessions[0]));

        for (int step = 0; step < 3000; ++step) {
            now += (rng() % 50 == 0 ? 2000 : 1 + rng() % 30) * ms;
            const unsigned op = static_cast<unsigned>(rng() % 100);
            const SessionId& s = sessions[rng() % sessions.size()];
            if (op < 55) {
                const Usage u = pool[rng() % pool.size()];
                const unsigned kind = static_cast<unsigned>(rng() % 20);
                KeyEvent e;
                e.usage = u;
                e.timeNs = now;
                if (kind == 0) {  // spurious event, inconsistent with physical state
                    e.pressed = rng() % 2;
                    e.repeat = e.pressed && rng() % 2;
                    if (e.pressed)
                        physical.insert(u);
                    else
                        physical.erase(u);
                } else if (physical.contains(u)) {
                    if (kind < 4) {
                        e.pressed = true;
                        e.repeat = true;
                    } else {
                        e.pressed = false;
                        physical.erase(u);
                    }
                } else {
                    e.pressed = true;
                    physical.insert(u);
                }
                e.modifiers = mods();
                invoke(r.onKey(e));
            } else if (op < 62) {
                KeyEvent text;
                text.pressed = true;
                text.unicode = U'é';
                text.timeNs = now;
                invoke(r.onKey(text));
            } else if (op < 72) {
                if (alive.contains(s))
                    apply(r.requestTarget(s, now));
            } else if (op < 75) {
                apply(r.requestTarget(std::nullopt, now));
            } else if (op < 85) {
                const auto b = static_cast<PointerButton>(1 + rng() % 3);
                const bool press = !physButtons.contains(b);
                if (press)
                    physButtons.insert(b);
                else
                    physButtons.erase(b);
                auto e = btn(b, press, rng() % 5 ? std::optional(s) : std::nullopt, now);
                apply(r.onPointer(e));
            } else if (op < 90) {
                apply(r.onPointer(pev(PointerEvent::Kind::Move, s, now)));
                apply(r.tick(now + 25 * ms));
            } else if (op < 92) {
                if (!shielded) {
                    apply(r.setShielded(true, now));
                    shielded = true;
                } else {
                    shielded = false;
                    apply(r.setShielded(false, now));
                }
            } else if (op < 94) {
                apply(r.setLocalUiActive(rng() % 2, now));
            } else if (op < 95) {
                apply(r.appDeactivated(now));
                for (auto& [sid, d] : down)
                    ASSERT_TRUE(d.empty());
            } else if (op < 96) {
                apply(r.setSessionEligible(s, rng() % 2, now));
            } else if (op < 97) {
                if (auto res = r.enterExclusive(false, false))
                    apply(*res);
            } else if (op < 98) {
                apply(r.exitExclusive(now));
            } else if (op < 99) {
                // worker crash: remote state is gone with the session, then it comes back fresh
                down[s].clear();
                bdown[s].clear();
                apply(r.sessionLost(s));
                apply(r.setSessionEligible(s, true, now));
            } else {
                apply(r.tick(now));
            }
            if (::testing::Test::HasFatalFailure())
                return;
            // Model and tracker agree at every step.
            for (auto& sid : sessions)
                ASSERT_EQ(r.tracker().keysDown(sid), down[sid].size()) << "seed " << seed;
        }
        // Physically release everything, then drop focus: nothing may remain down anywhere.
        for (Usage u : std::set<Usage>(physical))
            invoke(r.onKey(kev(u, false, 0, now)));
        for (auto b : std::set<PointerButton>(physButtons))
            apply(r.onPointer(btn(b, false, current, now)));
        if (shielded) {
            shielded = false;
            apply(r.setShielded(false, now));
        }
        apply(r.requestTarget(std::nullopt, now));
        for (auto& [sid, d] : down)
            EXPECT_TRUE(d.empty()) << "seed " << seed;
        for (auto& [sid, d] : bdown)
            EXPECT_TRUE(d.empty()) << "seed " << seed;
        EXPECT_TRUE(r.tracker().empty());
    }
}

TEST(Router, RouteKeyReportsDisposition) {
    RouterConfig c;
    c.leader = LeaderConfig::functionKey();
    {
        InputRouter r(c);  // NoTarget
        const KeyOutcome o = r.routeKey(kev(key::A, true));
        EXPECT_EQ(o.disposition, KeyDisposition::NotRouted);
        EXPECT_FALSE(o.consumedLocally());
        EXPECT_TRUE(o.actions.empty());
        // Leader works without a target and is consumed.
        EXPECT_TRUE(r.routeKey(kev(key::F13, true)).consumedLocally());
    }
    Fixture f(c);
    KeyOutcome o = f.r.routeKey(kev(key::A, true));
    EXPECT_EQ(o.disposition, KeyDisposition::Forwarded);
    EXPECT_EQ(only<SendKey>(o.actions).size(), 1u);
    o = f.r.routeKey(kev(key::A, false));
    EXPECT_EQ(o.disposition, KeyDisposition::Forwarded);
    // A release the target never saw pressed is still the target's event, with nothing to send.
    o = f.r.routeKey(kev(key::B, false));
    EXPECT_EQ(o.disposition, KeyDisposition::Forwarded);
    EXPECT_TRUE(only<SendKey>(o.actions).empty());

    // Leader press, its repeat and release, the bound key and its release: all consumed locally.
    o = f.r.routeKey(kev(key::F13, true));
    EXPECT_TRUE(o.consumedLocally());
    EXPECT_TRUE(o.leaderActivated);
    KeyEvent rep = kev(key::F13, true);
    rep.repeat = true;
    EXPECT_TRUE(f.r.routeKey(rep).consumedLocally());
    EXPECT_TRUE(f.r.routeKey(kev(key::F13, false)).consumedLocally());
    o = f.r.routeKey(kev(key::P, true));
    EXPECT_TRUE(o.consumedLocally());
    ASSERT_EQ(only<InvokeCommand>(o.actions).size(), 1u);
    EXPECT_TRUE(only<SendKey>(o.actions).empty());
    EXPECT_TRUE(f.r.routeKey(kev(key::P, false)).consumedLocally());
    // Unbound key after Leader: consumed, reported as cancelled.
    f.r.routeKey(kev(key::F13, true));
    f.r.routeKey(kev(key::F13, false));
    o = f.r.routeKey(kev(key::F9, true));
    EXPECT_TRUE(o.consumedLocally());
    EXPECT_TRUE(o.leaderCancelled);
    EXPECT_TRUE(f.r.routeKey(kev(key::F9, false)).consumedLocally());

    // Local UI and shield: not routed, not consumed by the router.
    f.r.setLocalUiActive(true);
    EXPECT_EQ(f.r.routeKey(kev(key::C, true)).disposition, KeyDisposition::NotRouted);
    f.r.routeKey(kev(key::C, false));
    f.r.setLocalUiActive(false);
    f.r.setShielded(true);
    o = f.r.routeKey(kev(key::F13, true));
    EXPECT_EQ(o.disposition, KeyDisposition::NotRouted);
    EXPECT_FALSE(o.leaderActivated);
    EXPECT_TRUE(o.actions.empty());
}

// <Leader> Space with a Ctrl+Space Leader reaches its binding through the router; nothing leaks to the remote.
TEST(Router, BindingOnLeaderKeyInvokesCommand) {
    RouterConfig c;
    c.leader = LeaderConfig::tmuxPrefix(key::Space);
    Fixture f(c);
    f.r.onKey(kev(key::LeftCtrl, true, ModCtrl));
    f.r.onKey(kev(key::Space, true, ModCtrl));
    f.r.onKey(kev(key::Space, false, ModCtrl));
    const KeyOutcome o = f.r.routeKey(kev(key::Space, true, ModCtrl));
    EXPECT_TRUE(o.consumedLocally());
    EXPECT_FALSE(o.leaderSentToRemote);
    ASSERT_EQ(only<InvokeCommand>(o.actions).size(), 1u);
    EXPECT_EQ(only<InvokeCommand>(o.actions)[0].command.id, cmd::WorkspaceOverview);
    EXPECT_TRUE(only<SendKey>(o.actions).empty());
    EXPECT_EQ(f.r.ownership().state, Ownership::RemoteFocused);
}
