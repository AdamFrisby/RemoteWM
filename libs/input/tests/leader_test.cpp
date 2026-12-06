#include "remotewm/input/leader.h"

#include <gtest/gtest.h>

using namespace remotewm::input;

namespace {
constexpr std::uint64_t ms = 1'000'000;
KeyEvent dn(Usage u, std::uint32_t mods = 0, std::uint64_t t = 0) {
    KeyEvent e;
    e.usage = u;
    e.pressed = true;
    e.modifiers = mods;
    e.timeNs = t;
    return e;
}
KeyEvent up(Usage u, std::uint32_t mods = 0, std::uint64_t t = 0) {
    KeyEvent e;
    e.usage = u;
    e.pressed = false;
    e.modifiers = mods;
    e.timeNs = t;
    return e;
}
// Leader = F13 for simple sequences.
LeaderStateMachine f13() {
    return LeaderStateMachine(LeaderConfig::functionKey());
}

std::optional<Command> seq(LeaderStateMachine& m, Usage k, std::uint32_t mods = 0) {
    auto a = m.onKey(dn(key::F13), 0);
    EXPECT_TRUE(a.consumed && a.activated);
    EXPECT_TRUE(m.onKey(up(key::F13), 0).consumed);
    auto r = m.onKey(dn(k, mods), 0);
    EXPECT_TRUE(r.consumed);
    EXPECT_FALSE(m.pending());
    EXPECT_TRUE(m.onKey(up(k, mods), 0).consumed);  // release of a local key never leaks
    return r.command;
}
}  // namespace

TEST(Leader, NonLeaderKeysPassThrough) {
    auto m = f13();
    EXPECT_FALSE(m.onKey(dn(key::A), 0).consumed);
    EXPECT_FALSE(m.onKey(up(key::A), 0).consumed);
    EXPECT_FALSE(m.pending());
}

TEST(Leader, DefaultCommandMap) {
    auto m = f13();
    auto c = seq(m, key::Digit3);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->id, "tile.focus.slot");
    EXPECT_EQ(*c->arg("slot"), "3");
    c = seq(m, key::Digit9, ModShift);
    EXPECT_EQ(c->id, "workspace.activate");
    EXPECT_EQ(*c->arg("slot"), "9");
    c = seq(m, key::H);
    EXPECT_EQ(c->id, "tile.focus.direction");
    EXPECT_EQ(*c->arg("direction"), "left");
    c = seq(m, key::Up);
    EXPECT_EQ(*c->arg("direction"), "up");
    c = seq(m, key::J, ModShift);
    EXPECT_EQ(c->id, "tile.swap");
    EXPECT_EQ(*c->arg("direction"), "down");
    c = seq(m, key::L, ModCtrl);
    EXPECT_EQ(c->id, "tile.resize");
    EXPECT_EQ(*c->arg("direction"), "right");
    struct {
        Usage k;
        std::uint32_t mods;
        const char* id;
    } simple[] = {
        {key::Grave, 0, "tile.focus.previous"},
        {key::Tab, 0, "tile.focus.cycle_recent"},
        {key::Space, 0, "workspace.overview"},
        {key::P, 0, "palette.open"},
        {key::Digit0, 0, "input.focus.clear"},
        {key::Escape, 0, "security.input.release"},
        {key::Enter, 0, "tile.zoom.toggle"},
        {key::Z, 0, "tile.peek"},
        {key::M, 0, "tile.move"},
        {key::I, 0, "tile.pip.toggle"},
        {key::F, 0, "tile.fit.toggle"},
        {key::W, 0, "session.wake"},
        {key::R, 0, "session.reconnect"},
        {key::D, 0, "session.disconnect"},
        {key::E, 0, "session.inspect"},
        {key::Q, 0, "session.output.toggle"},
        {key::S, 0, "session.special_key.send"},
        {key::G, 0, "projection.inspect"},
        {key::A, 0, "audio.follow_focus"},
        {key::A, ModShift, "audio.pin.toggle"},
        {key::U, 0, "audio.mute_all"},
        {key::C, 0, "clipboard.history"},
        {key::V, 0, "clipboard.paste"},
        {key::L, ModCtrl | ModShift, "workspace.edit.toggle"},
    };
    for (const auto& s : simple) {
        c = seq(m, s.k, s.mods);
        ASSERT_TRUE(c) << s.id;
        EXPECT_EQ(c->id, s.id);
    }
}

TEST(Leader, UnboundKeyCancelsAndIsSwallowed) {
    auto m = f13();
    m.onKey(dn(key::F13), 0);
    auto r = m.onKey(dn(key::X), 0);
    EXPECT_TRUE(r.consumed);
    EXPECT_TRUE(r.cancelled);
    EXPECT_FALSE(r.command);
    EXPECT_TRUE(m.onKey(up(key::X), 0).consumed);
    EXPECT_FALSE(m.onKey(dn(key::X), 0).consumed);  // next press is ordinary again
}

TEST(Leader, TimeoutEndsPrefix) {
    auto m = f13();
    m.onKey(dn(key::F13, 0), 0);
    EXPECT_FALSE(m.hudVisible(100 * ms));
    EXPECT_TRUE(m.hudVisible(500 * ms));
    EXPECT_FALSE(m.tick(1000 * ms));
    EXPECT_TRUE(m.tick(1500 * ms));
    EXPECT_FALSE(m.pending());
    auto r = m.onKey(dn(key::Digit1), 1600 * ms);
    EXPECT_FALSE(r.consumed);
    // timeout detected lazily on the next key
    m.onKey(up(key::F13), 1600 * ms);
    m.onKey(dn(key::F13), 2000 * ms);
    r = m.onKey(dn(key::Digit1), 4000 * ms);
    EXPECT_FALSE(r.consumed);
    EXPECT_FALSE(r.command);
}

TEST(Leader, DoubleLeaderPassthrough) {
    auto m = f13();
    m.onKey(dn(key::F13), 0);
    m.onKey(up(key::F13), 0);
    auto r = m.onKey(dn(key::F13), 0);
    EXPECT_TRUE(r.consumed);
    EXPECT_TRUE(r.sendLeaderToRemote);
    EXPECT_FALSE(m.pending());
    EXPECT_TRUE(m.onKey(up(key::F13), 0).consumed);

    LeaderConfig c = LeaderConfig::functionKey();
    c.doubleLeaderSendsLeader = false;
    LeaderStateMachine n(c);
    n.onKey(dn(key::F13), 0);
    n.onKey(up(key::F13), 0);
    r = n.onKey(dn(key::F13), 0);
    EXPECT_FALSE(r.sendLeaderToRemote);
    EXPECT_TRUE(r.cancelled);
}

TEST(Leader, ChordLeaderIgnoresHeldChordModifiers) {
    LeaderStateMachine m;  // Ctrl+Alt+Space
    EXPECT_FALSE(m.onKey(dn(key::LeftCtrl, ModCtrl), 0).consumed);
    EXPECT_FALSE(m.onKey(dn(key::LeftAlt, ModCtrl | ModAlt), 0).consumed);
    EXPECT_FALSE(m.onKey(dn(key::Space, ModCtrl), 0).activated);  // wrong modifiers: not the leader
    m.onKey(up(key::Space, ModCtrl), 0);
    EXPECT_TRUE(m.onKey(dn(key::Space, ModCtrl | ModAlt), 0).activated);
    // Still holding Ctrl+Alt: "2" resolves as plain 2.
    auto r = m.onKey(dn(key::Digit2, ModCtrl | ModAlt), 0);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, "tile.focus.slot");
    EXPECT_EQ(*r.command->arg("slot"), "2");

    // Release chord modifiers, then a fresh Ctrl+H is a resize.
    m.onKey(up(key::Digit2), 0);
    m.onKey(up(key::Space), 0);
    m.onKey(dn(key::Space, ModCtrl | ModAlt), 0);
    m.onKey(up(key::LeftCtrl, ModAlt), 0);
    m.onKey(up(key::LeftAlt, 0), 0);
    EXPECT_TRUE(m.onKey(dn(key::LeftCtrl, ModCtrl), 0).consumed);
    r = m.onKey(dn(key::H, ModCtrl), 0);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, "tile.resize");
    EXPECT_TRUE(m.onKey(up(key::LeftCtrl), 0).consumed);
}

TEST(Leader, EscapeIsGuaranteedEvenIfUnbound) {
    LeaderConfig c = LeaderConfig::functionKey();
    Keymap km = Keymap::defaults();
    EXPECT_TRUE(km.unbind({key::Escape, 0}));
    LeaderStateMachine m(c, km);
    m.onKey(dn(key::F13), 0);
    auto r = m.onKey(dn(key::Escape, ModShift), 0);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, "security.input.release");
}

TEST(Leader, Rebinding) {
    auto m = f13();
    m.keymap().bind({key::X, ModShift}, Command{"session.disconnect", {}});
    EXPECT_TRUE(m.keymap().unbind({key::D, 0}));
    EXPECT_EQ(seq(m, key::X, ModShift)->id, "session.disconnect");
    EXPECT_FALSE(seq(m, key::D));
    EXPECT_EQ(m.keymap().chordsFor("session.disconnect").size(), 1u);
    m.keymap().bind({key::W, 0}, Command{"session.connect", {}});
    EXPECT_EQ(seq(m, key::W)->id, "session.connect");
}

TEST(Leader, RepeatAndTextWhilePendingAreConsumed) {
    auto m = f13();
    m.onKey(dn(key::F13), 0);
    KeyEvent rep = dn(key::F13);
    rep.repeat = true;
    EXPECT_TRUE(m.onKey(rep, 0).consumed);
    EXPECT_TRUE(m.pending());
    KeyEvent text;
    text.pressed = true;
    text.unicode = U'x';
    EXPECT_TRUE(m.onKey(text, 0).consumed);
    EXPECT_TRUE(m.pending());
}

// A binding on the Leader's own key must be reachable: <Leader> Space = overview with a Ctrl+Space Leader.
TEST(Leader, BindingOnLeaderKeyIsReachableWithModifierChord) {
    LeaderStateMachine m(LeaderConfig::tmuxPrefix(key::Space));  // Ctrl+Space
    // Ctrl held throughout: Ctrl+Space, then Space again -> the bare key, i.e. the binding.
    m.onKey(dn(key::LeftCtrl, ModCtrl), 0);
    EXPECT_TRUE(m.onKey(dn(key::Space, ModCtrl), 0).activated);
    EXPECT_TRUE(m.onKey(up(key::Space, ModCtrl), 0).consumed);
    auto r = m.onKey(dn(key::Space, ModCtrl), 0);
    EXPECT_TRUE(r.consumed);
    EXPECT_FALSE(r.sendLeaderToRemote);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, cmd::WorkspaceOverview);
    EXPECT_FALSE(m.pending());
    EXPECT_TRUE(m.onKey(up(key::Space, ModCtrl), 0).consumed);
    m.onKey(up(key::LeftCtrl), 0);

    // Ctrl released before the second key: still the binding.
    m.onKey(dn(key::LeftCtrl, ModCtrl), 0);
    m.onKey(dn(key::Space, ModCtrl), 0);
    m.onKey(up(key::Space, ModCtrl), 0);
    m.onKey(up(key::LeftCtrl), 0);
    r = m.onKey(dn(key::Space), 0);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, cmd::WorkspaceOverview);
    m.onKey(up(key::Space), 0);

    // The full chord pressed afresh is <Leader><Leader>: pass-through, not the binding.
    m.onKey(dn(key::LeftCtrl, ModCtrl), 0);
    m.onKey(dn(key::Space, ModCtrl), 0);
    m.onKey(up(key::Space, ModCtrl), 0);
    m.onKey(up(key::LeftCtrl), 0);
    EXPECT_TRUE(m.onKey(dn(key::LeftCtrl, ModCtrl), 0).consumed);
    r = m.onKey(dn(key::Space, ModCtrl), 0);
    EXPECT_TRUE(r.consumed);
    EXPECT_TRUE(r.sendLeaderToRemote);
    EXPECT_FALSE(r.command);
    EXPECT_FALSE(m.pending());
}

TEST(Leader, UnboundLeaderKeyKeepsDoubleTapPassthrough) {
    Keymap km = Keymap::defaults();
    EXPECT_TRUE(km.unbind({key::Space, 0}));
    LeaderStateMachine m(LeaderConfig::tmuxPrefix(key::Space), km);
    m.onKey(dn(key::LeftCtrl, ModCtrl), 0);
    m.onKey(dn(key::Space, ModCtrl), 0);
    m.onKey(up(key::Space, ModCtrl), 0);
    auto r = m.onKey(dn(key::Space, ModCtrl), 0);  // Ctrl still held: bare key, nothing bound -> pass-through
    EXPECT_TRUE(r.sendLeaderToRemote);
    EXPECT_FALSE(r.command);

    // A binding with other modifiers on the Leader key resolves normally.
    LeaderStateMachine n(LeaderConfig::tmuxPrefix(key::Space));
    n.keymap().bind({key::Space, ModShift}, Command{"palette.open", {}});
    n.onKey(dn(key::LeftCtrl, ModCtrl), 0);
    n.onKey(dn(key::Space, ModCtrl), 0);
    n.onKey(up(key::Space, ModCtrl), 0);
    n.onKey(up(key::LeftCtrl), 0);
    n.onKey(dn(key::LeftShift, ModShift), 0);
    r = n.onKey(dn(key::Space, ModShift), 0);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, "palette.open");
}

// Without modifiers the key is the whole chord: <Leader><Leader> wins while the pass-through is enabled, the
// binding is used when it is disabled.
TEST(Leader, ModifierlessLeaderKeyBinding) {
    LeaderStateMachine m(LeaderConfig::functionKey());
    m.keymap().bind({key::F13, 0}, Command{"workspace.overview", {}});
    m.onKey(dn(key::F13), 0);
    m.onKey(up(key::F13), 0);
    auto r = m.onKey(dn(key::F13), 0);
    EXPECT_TRUE(r.sendLeaderToRemote);
    EXPECT_FALSE(r.command);
    m.onKey(up(key::F13), 0);

    LeaderConfig c = LeaderConfig::functionKey();
    c.doubleLeaderSendsLeader = false;
    LeaderStateMachine n(c);
    n.keymap().bind({key::F13, 0}, Command{"workspace.overview", {}});
    n.onKey(dn(key::F13), 0);
    n.onKey(up(key::F13), 0);
    r = n.onKey(dn(key::F13), 0);
    EXPECT_FALSE(r.sendLeaderToRemote);
    ASSERT_TRUE(r.command);
    EXPECT_EQ(r.command->id, "workspace.overview");
}
