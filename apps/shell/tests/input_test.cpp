// InputRouter wiring: every key/pointer event reaches the backend only as router actions (design §12, §28, §38.2).
#include <gtest/gtest.h>

#include "fake_backend.h"
#include "remotewm/input/keymap.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "workspace_controller.h"

namespace in = remotewm::input;
namespace L = remotewm::layout;

namespace {
struct Rig {
    FakeBackend backend;
    ShellSettings settings;
    WorkspaceController workspace{&backend, &settings};
    std::unique_ptr<ShellController> shell;
    std::uint32_t mods = 0;

    explicit Rig(std::initializer_list<const char*> endpoints = {"a", "b"}) {
        int slot = 0;
        for (const char* e : endpoints)
            backend.add(e, ++slot);
        workspace.setInitialTopology(*L::standardTopology("ultrawide-only"));
        shell = std::make_unique<ShellController>(&backend, &workspace, &settings);
        backend.log.clear();
    }
    QString tile(const char* alias) {
        for (const QVariantMap& t : workspace.tiles()->rows())
            if (t.value("endpointId").toString() == FakeBackend::endpointId(alias))
                return t.value("id").toString();
        return {};
    }
    // Physical key event the way a platform delivers it: modifier state is tracked like a real keyboard.
    void key(in::Usage usage, bool pressed, bool repeat = false) {
        if (const std::uint32_t bit = in::modifierBitFor(usage))
            mods = pressed ? (mods | bit) : (mods & ~bit);
        in::KeyEvent ev;
        ev.usage = usage;
        ev.pressed = pressed;
        ev.repeat = repeat;
        ev.modifiers = mods;
        const bool shift = mods & in::ModShift;
        if (!(mods & (in::ModCtrl | in::ModAlt | in::ModSuper)))
            ev.unicode = in::usLayoutChar(usage, shift);
        const int qtKey = remotewm::shell::usageToQtKey(usage);
        shell->processKey(ev, qtKey, static_cast<int>(remotewm::shell::toQtMods(mods).toInt()),
                          ev.unicode ? QString::fromUcs4(&ev.unicode, 1) : QString());
    }
    void tap(in::Usage usage) {
        key(usage, true);
        key(usage, false);
    }
    void leader() {
        key(in::key::LeftCtrl, true);
        key(in::key::Space, true);
        key(in::key::Space, false);
        key(in::key::LeftCtrl, false);
    }
    QStringList keys(const char* alias) { return backend.only(QStringLiteral("key:") + alias); }
};
}  // namespace

TEST(Input, FullscreenLeavesF11ForTheTargetAndEscapeReleasesCapture) {
    Rig r;
    ASSERT_TRUE(r.shell->invoke("input.capture.toggle"));
    r.key(in::key::LeftGui, true);
    r.key(in::key::F11, true);
    r.key(in::key::F11, true, true);
    r.key(in::key::LeftGui, false);
    r.key(in::key::F11, false);
    EXPECT_TRUE(r.shell->fullscreen());
    EXPECT_TRUE(r.keys("a").isEmpty());
    r.tap(in::key::F11);
    EXPECT_EQ(r.keys("a"), (QStringList{"key:a:down:F11", "key:a:up:F11"}));
    r.tap(in::key::LeftGui);
    EXPECT_EQ(r.keys("a").size(), 4);
    Spy escaped(r.shell.get(), &ShellController::returnToHost);
    r.key(in::key::LeftCtrl, true);
    r.key(in::key::LeftAlt, true);
    r.tap(in::key::Home);
    EXPECT_EQ(escaped.count(), 1);
    EXPECT_FALSE(r.shell->pointerCaptured());
    EXPECT_FALSE(r.keys("a").join(" ").contains("Home"));
    EXPECT_FALSE(r.shell->setLeaderSequence("Ctrl+Alt+Home"));
    EXPECT_FALSE(r.shell->setLeaderSequence("Meta+F11"));
}

TEST(Input, KeysReachOnlyTheFocusedSessionAsRouterActions) {
    Rig r;
    ASSERT_EQ(r.shell->inputOwner(), "RemoteFocused");  // initial focus: first tile, session eligible
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(), "a");
    r.tap(in::key::H);
    r.key(in::key::LeftShift, true);
    r.tap(in::key::I);
    r.key(in::key::LeftShift, false);
    EXPECT_EQ(r.keys("a"), (QStringList{"key:a:down:H", "key:a:up:H", "key:a:down:LeftShift:mods=1",
                                        "key:a:down:I:mods=1", "key:a:up:I", "key:a:up:LeftShift"}));
    EXPECT_TRUE(r.keys("b").isEmpty());
    // Auto-repeat is forwarded only for keys the target saw go down; a key-up without key-down is dropped.
    r.key(in::key::J, true);
    r.key(in::key::J, true, true);
    r.key(in::key::J, false);
    r.key(in::key::K, false);
    EXPECT_EQ(r.keys("a").mid(6), (QStringList{"key:a:down:J", "key:a:down:J", "key:a:up:J"}));
}

TEST(Input, LeaderIsLocalAndNeverReachesTheRemote) {
    Rig r;
    r.leader();
    EXPECT_TRUE(r.shell->leaderPending());
    EXPECT_EQ(r.shell->inputOwner(), "LocalCommand");
    // The remote saw Ctrl go down (it is an ordinary key until Space completes the chord) and then up again
    // before prefix mode: it never sees Space, and the chord's Ctrl is not left held.
    EXPECT_EQ(r.keys("a"), (QStringList{"key:a:down:LeftCtrl:mods=2", "key:a:up:LeftCtrl"}));
    EXPECT_EQ(r.backend.only("release_all:"), (QStringList{"release_all:a"}));
    r.backend.log.clear();
    r.tap(in::key::Digit2);  // <Leader> 2: focus endpoint slot 2, through the same command path as the palette
    EXPECT_FALSE(r.shell->leaderPending());
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(), "b");
    EXPECT_EQ(r.backend.only("focus:").last(), "focus:b");
    for (const QString& l : r.backend.log) {
        EXPECT_FALSE(l.contains("Space")) << l.toStdString();
        EXPECT_FALSE(l.startsWith("key:")) << l.toStdString();  // neither the digit nor its release was forwarded
    }
    r.tap(in::key::X);
    EXPECT_EQ(r.keys("b"), (QStringList{"key:b:down:X", "key:b:up:X"}));
}

TEST(Input, HeldModifierFocusSwitchReleasesOldTargetAndNeverLeaksToNewOne) {
    Rig r;
    const QString b = r.tile("b");
    // Hold Ctrl on A, then click B's tile (click-to-focus through the router).
    r.key(in::key::LeftCtrl, true);
    r.key(in::key::C, true);  // Ctrl+C held on A
    r.shell->tilePointer(b, 1, 100, 100, Qt::LeftButton, Qt::LeftButton, 0, 0);
    r.shell->tilePointer(b, 2, 100, 100, 0, Qt::LeftButton, 0, 0);
    // §12.5 order: key-ups for everything held on A (modifier last), release-all backstop, THEN the new target.
    const qsizetype upC = r.backend.log.indexOf("key:a:up:C"), upCtrl = r.backend.log.indexOf("key:a:up:LeftCtrl"),
                    relAll = r.backend.log.indexOf("release_all:a"), focusB = r.backend.log.indexOf("focus:b");
    ASSERT_GE(upC, 0);
    ASSERT_GT(upCtrl, upC);
    ASSERT_GT(relAll, upCtrl);
    ASSERT_GT(focusB, relAll);
    EXPECT_EQ(r.workspace.focusedTileId(), b);
    // The focusing click itself is not delivered; the release that follows has no matching press on B.
    EXPECT_TRUE(r.backend.only("ptr:").isEmpty());
    // Ctrl is still physically held. B must not inherit it: no Ctrl key-down, and 'v' arrives as a plain key.
    r.key(in::key::C, false);  // physical release of a key B never saw: dropped
    r.tap(in::key::V);
    EXPECT_EQ(r.keys("b"), (QStringList{"key:b:down:V", "key:b:up:V"}));
    r.key(in::key::LeftCtrl, false);  // release of the stale modifier: nothing to send anywhere
    EXPECT_EQ(r.keys("b").size(), 2);
    EXPECT_EQ(r.keys("a").size(), 4);  // down Ctrl, down C, up C, up Ctrl
    // A fresh press of Ctrl after the switch is a real modifier for B.
    r.key(in::key::LeftCtrl, true);
    r.tap(in::key::V);
    r.key(in::key::LeftCtrl, false);
    EXPECT_EQ(r.keys("b").mid(2),
              (QStringList{"key:b:down:LeftCtrl:mods=2", "key:b:down:V:mods=2", "key:b:up:V", "key:b:up:LeftCtrl"}));
}

TEST(Input, PointerGoesOnlyToTheFocusedTileInsideItsContent) {
    Rig r;
    const QString a = r.tile("a"), b = r.tile("b");
    r.shell->tilePointer(a, 0, 10, 20, 0, 0, 0, 0);
    r.shell->tilePointer(b, 0, 30, 40, 0, 0, 0, 0);  // hover over another tile: nothing (hover focus is off)
    r.shell->tilePointer(a, 0, -1, -1, 0, 0, 0, 0);  // letterbox: not on the remote
    r.shell->tilePointer(a, 1, 50, 60, Qt::LeftButton, Qt::LeftButton, 0, 0);
    r.shell->tilePointer(a, 0, -1, -1, Qt::LeftButton, 0, 0, 0);  // dragging outside keeps the drag alive
    r.shell->tilePointer(a, 2, 70, 80, 0, Qt::LeftButton, 0, 0);
    r.shell->tilePointer(a, 3, 70, 80, 0, 0, 0, 120);
    EXPECT_EQ(r.backend.only("ptr:"),
              (QStringList{"ptr:a:move:10,20:buttons=0", "ptr:a:press:50,60:buttons=1", "ptr:a:move:0,0:buttons=1",
                           "ptr:a:release:70,80:buttons=0", "ptr:a:wheel:70,80:buttons=0"}));
    EXPECT_EQ(r.shell->hoverCandidateTileId(), "");
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(), "a");
}

TEST(Input, LocalUiShieldAndIneligibleSessionsReceiveNothing) {
    Rig r;
    Spy local(r.shell.get(), &ShellController::localKey);
    r.key(in::key::LeftShift, true);  // held when the palette opens
    ASSERT_TRUE(r.shell->invoke("palette.open"));
    EXPECT_EQ(r.shell->inputOwner(), "LocalCommand");
    EXPECT_EQ(r.keys("a"),
              (QStringList{"key:a:down:LeftShift:mods=1", "key:a:up:LeftShift"}));  // released on entering local UI
    r.key(in::key::LeftShift, false);
    r.tap(in::key::P);
    EXPECT_EQ(local.count(), 1);  // presses go to the palette, not the remote
    EXPECT_EQ(r.keys("a").size(), 2);
    r.shell->closeTransient();
    EXPECT_EQ(r.shell->inputOwner(), "RemoteFocused");
    // Shield: nothing is forwarded and Leader is dead.
    r.backend.setShield(true);
    EXPECT_EQ(r.shell->inputOwner(), "Shielded");
    r.leader();
    r.tap(in::key::A);
    EXPECT_FALSE(r.shell->leaderPending());
    EXPECT_EQ(r.keys("a").size(), 2);
    r.backend.setShield(false);
    // A session that stops accepting input (disconnect, identity block) gets its keys released and then nothing.
    r.key(in::key::A, true);
    r.backend.ep("a")->live = false;
    r.backend.publish();
    EXPECT_EQ(r.shell->inputOwner(), "NoTarget");
    EXPECT_EQ(r.keys("a").mid(2), (QStringList{"key:a:down:A", "key:a:up:A"}));
    r.key(in::key::A, false);
    r.tap(in::key::B);
    EXPECT_EQ(r.keys("a").size(), 4);
    EXPECT_TRUE(r.keys("b").isEmpty());  // never "the other tile" (§12.4)
}

TEST(Input, LeaderEscReleasesCaptureAndSpecialKeysUseTheLibrarySequences) {
    Rig r({"a", "win"});
    r.backend.ep("win")->os = "windows";
    r.backend.ep("win")->protocol = "RDP";
    r.backend.ep("win")->relativePointer = true;
    r.backend.publish();
    ASSERT_TRUE(r.shell->invoke("tile.focus.slot", {{"slot", 2}}));
    // Exclusive capture has a persistent state and <Leader> Esc always ends it (INP-003, INP-014).
    ASSERT_TRUE(r.shell->invoke("input.capture.toggle"));
    EXPECT_EQ(r.shell->inputOwner(), "RemoteExclusive");
    EXPECT_TRUE(r.shell->pointerCaptured());
    EXPECT_TRUE(r.backend.lastFocus.inputCaptured);
    r.leader();
    r.tap(in::key::Escape);
    EXPECT_EQ(r.shell->inputOwner(), "RemoteFocused");
    EXPECT_FALSE(r.shell->pointerCaptured());
    EXPECT_FALSE(r.backend.lastFocus.inputCaptured);
    // Send Special Key: the palette lists remotewm::input's sequences; unsupported ones are disabled with the reason.
    ASSERT_TRUE(r.shell->invoke("session.special_key.send"));
    EXPECT_EQ(r.shell->paletteMode(), "specialKeys");
    QVariantMap cad, vt;
    for (const QVariant& v : r.shell->paletteSearch("", 40)) {
        if (v.toMap().value("args").toMap().value("key") == "ctrl_alt_del")
            cad = v.toMap();
        if (v.toMap().value("args").toMap().value("key") == "ctrl_alt_f1")
            vt = v.toMap();
    }
    EXPECT_TRUE(cad.value("enabled").toBool());
    EXPECT_FALSE(vt.value("enabled").toBool());
    EXPECT_TRUE(vt.value("reason").toString().contains("Linux-only"));
    r.shell->closeTransient();
    r.backend.log.clear();
    ASSERT_TRUE(r.shell->invoke("session.special_key.send", {{"key", "ctrl_alt_del"}}));
    EXPECT_EQ(r.keys("win"),
              (QStringList{"key:win:down:LeftCtrl:mods=2", "key:win:down:LeftAlt:mods=6", "key:win:down:Delete:mods=6",
                           "key:win:up:Delete", "key:win:up:LeftAlt", "key:win:up:LeftCtrl"}));
    EXPECT_FALSE(r.shell->invoke("session.special_key.send", {{"key", "ctrl_alt_f1"}}));
    // <Leader> followed by the full Leader chord again sends the chord itself to the remote, balanced.
    r.backend.log.clear();
    r.leader();
    r.leader();
    EXPECT_FALSE(r.shell->leaderPending());
    EXPECT_EQ(r.keys("win").mid(2), (QStringList{"key:win:down:LeftCtrl:mods=2", "key:win:down:Space:mods=2",
                                                 "key:win:up:Space", "key:win:up:LeftCtrl"}));
    // …while <Leader> Space (the bare key) still runs its binding even though Space is the Leader key.
    r.leader();
    r.tap(in::key::Space);
    EXPECT_EQ(r.shell->view(), "overview");
    r.shell->closeTransient();
    // Holding the chord's modifier and tapping Space twice is also the binding, not a pass-through.
    r.backend.log.clear();
    r.key(in::key::LeftCtrl, true);
    r.tap(in::key::Space);
    r.tap(in::key::Space);
    r.key(in::key::LeftCtrl, false);
    EXPECT_EQ(r.shell->view(), "overview");
    EXPECT_TRUE(r.backend.only("key:").filter("Space").isEmpty());
    r.shell->closeTransient();
}

TEST(Input, CommandCtrlSwapIsTheDefaultForMacEndpoints) {
    Rig r({"a", "mac"});
    r.backend.ep("mac")->os = "macos";
    r.backend.publish();
    EXPECT_TRUE(r.settings.swapCommandCtrl());
    ASSERT_TRUE(r.shell->invoke("tile.focus.slot", {{"slot", 2}}));
    r.backend.log.clear();
    r.tap(in::key::RightCtrl);  // Ctrl on the PC keyboard is Command on the Mac
    EXPECT_EQ(r.keys("mac"), (QStringList{"key:mac:down:RightSuper:mods=8", "key:mac:up:RightSuper"}));
    // Non-Mac endpoints are untouched.
    ASSERT_TRUE(r.shell->invoke("tile.focus.slot", {{"slot", 1}}));
    r.backend.log.clear();
    r.tap(in::key::RightCtrl);
    EXPECT_EQ(r.keys("a").filter("Super"), QStringList{});
    EXPECT_FALSE(r.keys("a").isEmpty());
    // Turning the setting off restores physical positions.
    ASSERT_TRUE(r.shell->invoke("input.swap_command_ctrl.toggle"));
    EXPECT_FALSE(r.settings.swapCommandCtrl());
    ASSERT_TRUE(r.shell->invoke("tile.focus.slot", {{"slot", 2}}));
    r.backend.log.clear();
    r.tap(in::key::RightCtrl);
    EXPECT_EQ(r.keys("mac").filter("Super"), QStringList{});
    EXPECT_FALSE(r.keys("mac").isEmpty());
}

TEST(Input, ModifierProfilePerEndpointAndHoverFocusPolicy) {
    Rig r({"a", "mac"});
    r.backend.ep("mac")->os = "macos";
    r.backend.publish();
    r.settings.setModifierPreset(FakeBackend::endpointId("mac"), "mac-from-pc");
    ASSERT_TRUE(r.shell->invoke("tile.focus.slot", {{"slot", 2}}));
    r.backend.log.clear();
    r.tap(in::key::LeftAlt);  // PC Alt (next to space) is Command on the Mac
    EXPECT_EQ(r.keys("mac"), (QStringList{"key:mac:down:LeftSuper:mods=8", "key:mac:up:LeftSuper"}));
    // Hover focus is off by default; when enabled it needs a dwell and never fires during a drag.
    const QString a = r.tile("a"), mac = r.tile("mac");
    r.shell->tilePointer(a, 0, 5, 5, 0, 0, 0, 0);
    spin(250);
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(), "mac");
    r.settings.setHoverFocus(true);
    r.shell->tilePointer(a, 0, 6, 6, 0, 0, 0, 0);
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(),
              "mac");  // not on a boundary crossing
    spin(120);
    EXPECT_EQ(r.shell->hoverCandidateTileId(), a);  // indicator first…
    spin(250);
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(), "a");  // …then routing
    EXPECT_EQ(r.workspace.focusedTileId(), a);
}

TEST(Input, SeamlessWindowOwnsInputWithItsWindowIdAndOwnSurfaceCoordinates) {
    Rig r;
    r.backend.addWindow("w1", "b", 42, QRect(100, 200, 640, 480));
    r.backend.addWindow("w2", "b", 43, QRect(300, 300, 320, 240), true);  // has its own surface
    ASSERT_TRUE(r.shell->invoke("view.seamless.toggle"));
    r.backend.log.clear();
    r.key(in::key::LeftShift, true);  // held on A when the window is activated
    r.shell->windowActivated("w1");
    EXPECT_EQ(r.shell->targetWindowId(), "w1");
    const qsizetype up = r.backend.log.indexOf("key:a:up:LeftShift"), focus = r.backend.log.indexOf("focus:b:win=42");
    ASSERT_GE(up, 0);
    ASSERT_GT(focus, up);
    EXPECT_TRUE(r.backend.log.contains("window:w1:focus"));
    r.key(in::key::LeftShift, false);
    r.tap(in::key::Q);
    EXPECT_EQ(r.keys("b"), (QStringList{"key:b:down:Q:win=42", "key:b:up:Q:win=42"}));
    r.shell->windowPointer("w1", 1, 150, 260, Qt::LeftButton, Qt::LeftButton, 0,
                           0);  // already mapped to desktop pixels
    r.shell->windowPointer("w1", 2, 150, 260, 0, Qt::LeftButton, 0, 0);
    EXPECT_EQ(r.backend.only("ptr:"),
              (QStringList{"ptr:b:press:150,260:buttons=1:win=42", "ptr:b:release:150,260:buttons=0:win=42"}));
    // A window with its own surface addresses that surface, in surface-local pixels.
    r.shell->windowPointer("w2", 1, 10, 10, Qt::LeftButton, Qt::LeftButton, 0, 0);  // activating click: not forwarded
    EXPECT_EQ(r.shell->targetWindowId(), "w2");
    r.shell->windowPointer("w2", 0, 12, 14, 0, 0, 0, 0);
    EXPECT_EQ(r.backend.only("ptr:").last(), "ptr:b:move:12,14:buttons=0:win=43:surface:own-w2");
    r.shell->windowDeactivated("w2");
    EXPECT_EQ(r.shell->targetWindowId(), "");
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(),
              "a");  // back to the focused tile
}

TEST(Input, CommandsFromPaletteLeaderAndCoreShareOnePath) {
    Rig r;
    // Every Leader binding resolves to a command the shell lists (INP-001: discoverable in the palette).
    QSet<QString> listed;
    for (const QVariant& v : r.shell->commandList())
        listed.insert(v.toMap().value("id").toString());
    for (const in::KeyBinding& b : r.shell->router().leader().keymap().bindings())
        EXPECT_TRUE(listed.contains(QString::fromStdString(b.command.id))) << b.command.id;
    r.leader();
    r.tap(in::key::Enter);  // tile.zoom.toggle
    EXPECT_FALSE(r.workspace.maximisedTileId().isEmpty());
    emit r.backend.uiCommandRequested("tile.zoom.toggle", {});  // forwarded by remotewm-core (CLI)
    EXPECT_TRUE(r.workspace.maximisedTileId().isEmpty());
    ASSERT_TRUE(r.shell->invoke("tile.maximise.toggle"));  // legacy alias
    EXPECT_FALSE(r.workspace.maximisedTileId().isEmpty());
    r.leader();
    r.tap(in::key::Space);
    EXPECT_EQ(r.shell->view(), "overview");
    Spy cancelled(r.shell.get(), &ShellController::leaderCancelled);
    r.leader();
    r.tap(in::key::Y);  // unbound key: prefix mode ends, nothing is forwarded
    EXPECT_EQ(cancelled.count(), 1);
    EXPECT_FALSE(r.shell->leaderPending());
    // Backend-owned commands are addressed to the shell's focused endpoint explicitly.
    r.shell->closeTransient();
    r.shell->closeTransient();
    r.backend.log.clear();
    r.leader();
    r.tap(in::key::D);
    EXPECT_EQ(r.backend.only("cmd:"), (QStringList{"cmd:session.disconnect"}));
    EXPECT_TRUE(r.backend.only("key:").filter("down:D").isEmpty());
    // Focus requested by core (e.g. `remotewm focus`) is followed, with the safe transition.
    emit r.backend.focusChangedExternally(FakeBackend::sessionIdFor("b"), {}, 0);
    EXPECT_EQ(r.backend.endpoint(r.shell->targetEndpointId()).value("alias").toString(), "b");
}

// Linux VM finding 7: the --script `text` verb typed '!' as '1' and '>' as '.': the chord must carry Shift and the
// key that types the character on a US layout, and the text the synthetic event carries must be the character.
TEST(Input, ScriptTextChordsCarryShiftForShiftedPunctuation) {
    using remotewm::shell::usChordForChar;
    struct Case {
        char32_t c;
        Qt::Key key;
        bool shift;
    };
    for (const Case& k :
         {Case{U'!', Qt::Key_1, true}, Case{U'>', Qt::Key_Period, true}, Case{U'~', Qt::Key_QuoteLeft, true},
          Case{U'"', Qt::Key_Apostrophe, true}, Case{U'_', Qt::Key_Minus, true}, Case{U'A', Qt::Key_A, true},
          Case{U'a', Qt::Key_A, false}, Case{U'1', Qt::Key_1, false}, Case{U'.', Qt::Key_Period, false},
          Case{U' ', Qt::Key_Space, false}, Case{U'/', Qt::Key_Slash, false}, Case{U'?', Qt::Key_Slash, true}}) {
        const QKeyCombination kc = usChordForChar(k.c);
        EXPECT_EQ(kc.key(), k.key) << static_cast<unsigned>(k.c);
        EXPECT_EQ((kc.keyboardModifiers() & Qt::ShiftModifier) != 0, k.shift) << static_cast<unsigned>(k.c);
        const auto usage = remotewm::shell::qtKeyToUsage(kc.key());
        EXPECT_EQ(remotewm::input::usLayoutChar(usage, k.shift), k.c) << static_cast<unsigned>(k.c);
    }
    EXPECT_EQ(usChordForChar(U'é').key(), Qt::Key_unknown);
}
