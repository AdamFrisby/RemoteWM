#include <gtest/gtest.h>

#include <QGuiApplication>
#include <QKeyEvent>

#include "demo_backend.h"
#include "fuzzy.h"
#include "leader_machine.h"
#include "rws/render/fit.h"
#include "shell_controller.h"

using rws::shell::LeaderMachine;
using rws::shell::LeaderResult;

namespace {
const int Ctrl = Qt::ControlModifier, Shift = Qt::ShiftModifier;

struct AppEnv : ::testing::Environment {
    void SetUp() override {
        qputenv("QT_QPA_PLATFORM", "offscreen");
        static int argc = 1;
        static char name[] = "rws_shell_tests";
        static char* argv[] = {name, nullptr};
        app = new QGuiApplication(argc, argv);
    }
    void TearDown() override { delete app; }
    QGuiApplication* app = nullptr;
};
const auto* env = ::testing::AddGlobalTestEnvironment(new AppEnv);

void chord(LeaderMachine& m, qint64 t = 0) {  // press Ctrl, Ctrl+Space, release both
    EXPECT_EQ(m.onKey(Qt::Key_Control, Ctrl, true, false, t).kind, LeaderResult::Forward);
    EXPECT_EQ(m.onKey(Qt::Key_Space, Ctrl, true, false, t).kind, LeaderResult::EnteredLeader);
    EXPECT_EQ(m.onKey(Qt::Key_Space, Ctrl, false, false, t).kind, LeaderResult::Consumed);
    EXPECT_EQ(m.onKey(Qt::Key_Control, 0, false, false, t).kind, LeaderResult::Consumed);  // remote already got key-up
}
}  // namespace

TEST(Leader, OrdinaryKeysAreForwarded) {
    LeaderMachine m;
    EXPECT_EQ(m.onKey(Qt::Key_A, 0, true, false, 0).kind, LeaderResult::Forward);
    EXPECT_EQ(m.onKey(Qt::Key_A, 0, false, false, 0).kind, LeaderResult::Forward);
    EXPECT_EQ(m.onKey(Qt::Key_Space, 0, true, false, 0).kind, LeaderResult::Forward);  // Space without Ctrl is not Leader
    EXPECT_FALSE(m.pending());
}

TEST(Leader, SlotAndDirectionCommands) {
    LeaderMachine m;
    chord(m);
    ASSERT_TRUE(m.pending());
    auto r = m.onKey(Qt::Key_2, 0, true, false, 10);
    EXPECT_EQ(r.kind, LeaderResult::Command);
    EXPECT_EQ(r.command, "focus.slot");
    EXPECT_EQ(r.args.value("slot").toInt(), 2);
    EXPECT_FALSE(m.pending());
    EXPECT_EQ(m.onKey(Qt::Key_2, 0, false, false, 11).kind, LeaderResult::Consumed);  // release never reaches the remote
    EXPECT_EQ(m.onKey(Qt::Key_2, 0, true, false, 12).kind, LeaderResult::Forward);    // next press is ordinary again

    chord(m, 20);
    r = m.onKey(Qt::Key_L, 0, true, false, 21);
    EXPECT_EQ(r.command, "focus.direction");
    EXPECT_EQ(r.args.value("direction").toString(), "right");
    m.onKey(Qt::Key_L, 0, false, false, 22);

    chord(m, 30);
    EXPECT_EQ(m.onKey(Qt::Key_Shift, Shift, true, false, 31).kind, LeaderResult::Consumed);
    r = m.onKey(Qt::Key_H, Shift, true, false, 32);
    EXPECT_EQ(r.command, "tile.swap");
    EXPECT_EQ(r.args.value("direction").toString(), "left");
}

TEST(Leader, HeldLeaderModifierDoesNotLeakIntoBinding) {
    LeaderMachine m;
    m.onKey(Qt::Key_Control, Ctrl, true, false, 0);
    EXPECT_EQ(m.onKey(Qt::Key_Space, Ctrl, true, false, 0).kind, LeaderResult::EnteredLeader);
    m.onKey(Qt::Key_Space, Ctrl, false, false, 1);
    // Ctrl still physically held from the chord: H must mean "focus left", not Ctrl+H "resize".
    auto r = m.onKey(Qt::Key_H, Ctrl, true, false, 2);
    EXPECT_EQ(r.command, "focus.direction");
    // After releasing and deliberately pressing Ctrl, Ctrl+H is the resize binding.
    m.onKey(Qt::Key_H, Ctrl, false, false, 3);
    m.onKey(Qt::Key_Control, 0, false, false, 4);
    chord(m, 10);
    m.onKey(Qt::Key_Control, Ctrl, true, false, 11);
    r = m.onKey(Qt::Key_H, Ctrl, true, false, 12);
    EXPECT_EQ(r.command, "tile.resize");
}

TEST(Leader, WorkspaceSlotsAcceptShiftedDigits) {
    LeaderMachine m;
    chord(m);
    m.onKey(Qt::Key_Shift, Shift, true, false, 1);
    auto r = m.onKey(Qt::Key_At, Shift, true, false, 2);  // Shift+2 on a US layout
    EXPECT_EQ(r.command, "workspace.activate");
    EXPECT_EQ(r.args.value("slot").toInt(), 2);
}

TEST(Leader, EscapeUnboundTimeoutAndDoubleLeader) {
    LeaderMachine m;
    chord(m);
    auto r = m.onKey(Qt::Key_Escape, 0, true, false, 5);
    EXPECT_EQ(r.kind, LeaderResult::Command);
    EXPECT_EQ(r.command, "input.escape");

    chord(m, 100);
    EXPECT_EQ(m.onKey(Qt::Key_F9, 0, true, false, 101).kind, LeaderResult::Cancelled);
    EXPECT_FALSE(m.pending());
    EXPECT_EQ(m.onKey(Qt::Key_F9, 0, false, false, 102).kind, LeaderResult::Consumed);

    chord(m, 200);
    EXPECT_FALSE(m.tick(200 + m.timeoutMs() - 1));
    EXPECT_TRUE(m.tick(200 + m.timeoutMs()));
    EXPECT_FALSE(m.pending());

    chord(m, 10000);
    m.onKey(Qt::Key_Control, Ctrl, true, false, 10001);
    EXPECT_EQ(m.onKey(Qt::Key_Space, Ctrl, true, false, 10002).kind, LeaderResult::SendLeaderToRemote);
    EXPECT_FALSE(m.pending());
}

TEST(Leader, ConfigurableChordAndAutoRepeat) {
    LeaderMachine m;
    m.setLeader(Qt::Key_F13, 0);
    EXPECT_EQ(m.onKey(Qt::Key_Space, Ctrl, true, false, 0).kind, LeaderResult::Forward);
    m.onKey(Qt::Key_Space, Ctrl, false, false, 0);
    EXPECT_EQ(m.onKey(Qt::Key_F13, 0, true, false, 1).kind, LeaderResult::EnteredLeader);
    EXPECT_EQ(m.onKey(Qt::Key_F13, 0, true, true, 2).kind, LeaderResult::Consumed);  // repeat must not double-trigger
    EXPECT_TRUE(m.pending());
    EXPECT_EQ(m.onKey(Qt::Key_Space, 0, true, false, 3).command, "view.overview.toggle");
}

TEST(Fuzzy, RanksSubsequences) {
    using rws::shell::fuzzyScore;
    EXPECT_LT(fuzzyScore("zzz", "Focus Main Linux"), 0);
    EXPECT_GE(fuzzyScore("", "anything"), 0);
    EXPECT_GT(fuzzyScore("ml", "Main Linux"), fuzzyScore("ml", "Terminal"));
    EXPECT_GT(fuzzyScore("win", "Windows Workstation"), fuzzyScore("win", "Swap window"));
}

TEST(Controller, RoutesKeysAndPointerToFocusedTileOnly) {
    DemoBackend backend;
    ShellController shell(&backend);
    ASSERT_EQ(shell.inputOwner(), "RemoteFocused");
    const QString first = backend.focusedTileId();
    QKeyEvent a(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, "a");
    EXPECT_TRUE(shell.handleKey(&a));
    EXPECT_EQ(backend.forwardedKeyEvents(), 1);
    EXPECT_EQ(backend.lastInputTarget(), first);

    // Leader chord is consumed and never forwarded; the old target is released (§12.5).
    const int releasesBefore = backend.releaseAllCount();
    QKeyEvent leader(QEvent::KeyPress, Qt::Key_Space, Qt::ControlModifier);
    EXPECT_TRUE(shell.handleKey(&leader));
    EXPECT_TRUE(shell.leaderPending());
    EXPECT_EQ(shell.inputOwner(), "LocalCommand");
    EXPECT_GT(backend.releaseAllCount(), releasesBefore);
    QKeyEvent two(QEvent::KeyPress, Qt::Key_2, Qt::ControlModifier);
    EXPECT_TRUE(shell.handleKey(&two));
    EXPECT_EQ(backend.forwardedKeyEvents(), 1);
    EXPECT_NE(backend.focusedTileId(), first);
    EXPECT_EQ(backend.focusedEndpoint().value("slot").toInt(), 2);
    EXPECT_EQ(shell.inputOwner(), "RemoteFocused");

    // Pointer: only the focused tile receives events; a click elsewhere focuses without forwarding.
    shell.tilePointer(backend.focusedTileId(), 0, 120, 80, 0, 0, 0, 0);
    EXPECT_EQ(backend.forwardedPointerEvents(), 1);
    EXPECT_EQ(backend.lastPointer(), QPointF(120, 80));
    shell.tilePointer(first, 0, 5, 5, 0, 0, 0, 0);
    EXPECT_EQ(backend.forwardedPointerEvents(), 1);
    shell.tilePointer(first, 1, 5, 5, Qt::LeftButton, Qt::LeftButton, 0, 0);
    EXPECT_EQ(backend.forwardedPointerEvents(), 1);
    EXPECT_EQ(backend.focusedTileId(), first);
    shell.tilePointer(first, 0, -1, -1, 0, 0, 0, 0);  // letterbox: nothing forwarded
    EXPECT_EQ(backend.forwardedPointerEvents(), 1);

    // Local UI and shield block forwarding entirely.
    shell.invoke("view.palette.open");
    QKeyEvent b(QEvent::KeyPress, Qt::Key_B, Qt::NoModifier, "b");
    shell.handleKey(&b);
    EXPECT_EQ(backend.forwardedKeyEvents(), 1);
    shell.closeTransient();
    backend.invokeCommand("security.shield.on");
    EXPECT_EQ(shell.inputOwner(), "Shielded");
    shell.handleKey(&b);
    shell.tilePointer(first, 0, 5, 5, 0, 0, 0, 0);
    EXPECT_EQ(backend.forwardedKeyEvents(), 1);
    EXPECT_EQ(backend.forwardedPointerEvents(), 1);
}

TEST(Controller, MaximiseDoesNotMutateSavedLayoutAndTemplatesApply) {
    DemoBackend backend;
    ShellController shell(&backend);
    const QVariantList before = backend.tiles()->toList();
    EXPECT_TRUE(shell.invoke("tile.maximise.toggle"));
    EXPECT_EQ(backend.maximisedTileId(), backend.focusedTileId());
    EXPECT_EQ(backend.tiles()->toList(), before);
    EXPECT_TRUE(shell.invoke("tile.maximise.toggle"));
    EXPECT_TRUE(backend.maximisedTileId().isEmpty());

    EXPECT_TRUE(shell.invoke("layout.template.apply", {{"name", "66 / 34"}, {"columns", QVariantList{66, 34}}}));
    EXPECT_NEAR(backend.tiles()->get(0).value("w").toDouble(), 0.66, 1e-9);
    EXPECT_NEAR(backend.tiles()->get(1).value("x").toDouble(), 0.66, 1e-9);
    EXPECT_FALSE(shell.invoke("tile.peek"));  // unsupported is reported, never faked
}

TEST(Controller, PaletteFindsEndpointsWorkspacesAndCommands) {
    DemoBackend backend;
    ShellController shell(&backend);
    const QVariantList hits = shell.paletteSearch("prod");
    ASSERT_FALSE(hits.isEmpty());
    EXPECT_TRUE(hits.first().toMap().value("title").toString().contains("prod", Qt::CaseInsensitive));
    bool sawWorkspace = false;
    for (const QVariant& h : hits) sawWorkspace = sawWorkspace || h.toMap().value("kind").toString() == "workspace";
    EXPECT_TRUE(sawWorkspace);
    EXPECT_FALSE(shell.paletteSearch("seamless").isEmpty());
}
