// Linux unit tests of the portable part of the macOS remotewm-host backend (hosts/remotewm-host/macos/portable): key
// mapping and planning against fake keyboard layouts, window classification / matching / coordinate mapping,
// ScreenCaptureKit damage arithmetic, pointer event types and click counting, the app catalogue model, statistics
// arithmetic, permissions and the command line. The macOS-only code (*.mm) is verified on a Mac (../VERIFY.md).
#include <gtest/gtest.h>

#include <map>
#include <utility>

#include "catalogue_model.h"
#include "host_model.h"
#include "input_model.h"
#include "keymap.h"
#include "remotewm/seamless/protocol.h"
#include "window_model.h"

using namespace remotewm::host::mac;
using remotewm::seamless::KeyInput;
using remotewm::seamless::PointerInput;
using remotewm::seamless::Rect;
using remotewm::seamless::WindowType;

namespace {

// ---- a fake U.S. layout with two dead keys (Option-E acute, Option-U diaeresis) as macOS's "U.S." has ----------
struct FakeUs {
    std::map<std::uint16_t, std::pair<char16_t, char16_t>> keys = {
        {vk::ANSI_A, {u'a', u'A'}}, {vk::ANSI_S, {u's', u'S'}}, {vk::ANSI_D, {u'd', u'D'}}, {vk::ANSI_F, {u'f', u'F'}},
        {vk::ANSI_H, {u'h', u'H'}}, {vk::ANSI_G, {u'g', u'G'}}, {vk::ANSI_Z, {u'z', u'Z'}}, {vk::ANSI_X, {u'x', u'X'}},
        {vk::ANSI_C, {u'c', u'C'}}, {vk::ANSI_V, {u'v', u'V'}}, {vk::ANSI_B, {u'b', u'B'}}, {vk::ANSI_Q, {u'q', u'Q'}},
        {vk::ANSI_W, {u'w', u'W'}}, {vk::ANSI_E, {u'e', u'E'}}, {vk::ANSI_R, {u'r', u'R'}}, {vk::ANSI_Y, {u'y', u'Y'}},
        {vk::ANSI_T, {u't', u'T'}}, {vk::ANSI_1, {u'1', u'!'}}, {vk::ANSI_2, {u'2', u'@'}}, {vk::ANSI_3, {u'3', u'#'}},
        {vk::ANSI_4, {u'4', u'$'}}, {vk::ANSI_6, {u'6', u'^'}}, {vk::ANSI_5, {u'5', u'%'}}, {vk::ANSI_Equal, {u'=', u'+'}},
        {vk::ANSI_9, {u'9', u'('}}, {vk::ANSI_7, {u'7', u'&'}}, {vk::ANSI_Minus, {u'-', u'_'}}, {vk::ANSI_8, {u'8', u'*'}},
        {vk::ANSI_0, {u'0', u')'}}, {vk::ANSI_O, {u'o', u'O'}}, {vk::ANSI_U, {u'u', u'U'}}, {vk::ANSI_I, {u'i', u'I'}},
        {vk::ANSI_P, {u'p', u'P'}}, {vk::ANSI_L, {u'l', u'L'}}, {vk::ANSI_J, {u'j', u'J'}}, {vk::ANSI_K, {u'k', u'K'}},
        {vk::ANSI_N, {u'n', u'N'}}, {vk::ANSI_M, {u'm', u'M'}}, {vk::ANSI_Slash, {u'/', u'?'}}, {vk::ANSI_Period, {u'.', u'>'}},
        {vk::ANSI_Comma, {u',', u'<'}}, {vk::ANSI_Grave, {u'`', u'~'}}, {vk::Space, {u' ', u' '}},
        {vk::ANSI_Keypad0, {u'0', u'0'}}, {vk::ANSI_Keypad1, {u'1', u'1'}}, {vk::ANSI_KeypadPlus, {u'+', u'+'}},
    };
    Translation operator()(std::uint16_t key, LayoutMods m, std::uint32_t dead) const {
        const bool shift = m == LayoutMods::Shift || m == LayoutMods::ShiftOption;
        const bool option = m == LayoutMods::Option || m == LayoutMods::ShiftOption;
        auto it = keys.find(key);
        if (it == keys.end()) return {};
        const char16_t base = shift ? it->second.second : it->second.first;
        if (dead == 1) {  // acute
            if (option) return {};
            if (base == u'e') return {u"é", 0};
            if (base == u'E') return {u"É", 0};
            if (base == u' ') return {u"´", 0};
            return {std::u16string(u"´") + base, 0};
        }
        if (dead == 2) {  // diaeresis
            if (option) return {};
            if (base == u'u') return {u"ü", 0};
            if (base == u'o') return {u"ö", 0};
            return {std::u16string(u"¨") + base, 0};
        }
        if (option) {
            if (key == vk::ANSI_E && !shift) return {u"", 1};
            if (key == vk::ANSI_U && !shift) return {u"", 2};
            if (key == vk::ANSI_A) return {shift ? u"Å" : u"å", 0};
            if (key == vk::ANSI_2 && !shift) return {u"™", 0};  // ™
            return {};
        }
        return {std::u16string(1, base), 0};
    }
};

LayoutMap usLayout() { return LayoutMap::build(FakeUs{}); }

KeyEvent key(std::uint16_t v, bool down, std::uint64_t flags) { return KeyEvent{KeyEvent::Kind::Key, v, down, flags, {}}; }

constexpr std::uint64_t kShiftL = flag::Shift | flag::DevLShift;
constexpr std::uint64_t kCtrlL = flag::Control | flag::DevLControl;
constexpr std::uint64_t kCmdL = flag::Command | flag::DevLCommand;
constexpr std::uint64_t kOptL = flag::Option | flag::DevLOption;

}  // namespace

// ---- keymap -----------------------------------------------------------------------------------------------------

TEST(MacKeymap, SpecialKeysAreLayoutIndependent) {
    auto left = specialKey(0xff51);
    ASSERT_TRUE(left);
    EXPECT_EQ(left->vk, vk::LeftArrow);
    EXPECT_EQ(left->extraFlags, flag::NumericPad | flag::SecondaryFn);
    EXPECT_EQ(specialKey(0xffbe)->vk, vk::F1);
    EXPECT_EQ(specialKey(0xffc9)->vk, vk::F12);
    EXPECT_EQ(specialKey(0xffd1)->vk, vk::F20);
    EXPECT_EQ(specialKey(0xffb7)->vk, vk::ANSI_Keypad7);
    EXPECT_EQ(specialKey(0xff08)->vk, vk::Delete);
    EXPECT_EQ(specialKey(0xffff)->vk, vk::ForwardDelete);
    EXPECT_EQ(specialKey(0xffeb)->vk, vk::Command);  // Super_L = Command
    EXPECT_EQ(specialKey(0xffeb)->modifierFlags, kCmdL);
    EXPECT_EQ(specialKey(0xffe9)->vk, vk::Option);   // Alt_L = Option
    EXPECT_EQ(specialKey(0xfe03)->vk, vk::RightOption);
    EXPECT_TRUE(specialKey(0xffe5)->lock);
    EXPECT_FALSE(specialKey(0x61));  // 'a' is a layout key
    EXPECT_FALSE(specialKey(0xffd2));  // F21 does not exist on a Mac
}

TEST(MacKeymap, KeysymCodepointsAndUtf16) {
    EXPECT_EQ(keysymToCodepoint(0x41), 0x41u);
    EXPECT_EQ(keysymToCodepoint(0xe9), 0xe9u);
    EXPECT_EQ(keysymToCodepoint(0x10020ac), 0x20acu);
    EXPECT_EQ(keysymToCodepoint(0x101f600), 0x1f600u);
    EXPECT_EQ(keysymToCodepoint(0x100d800), 0u);  // surrogate
    EXPECT_EQ(keysymToCodepoint(0x1000007), 0u);  // control character
    EXPECT_EQ(keysymToCodepoint(0xff0d), 0u);
    EXPECT_EQ(utf16(0x20ac), std::u16string(u"€"));
    EXPECT_EQ(utf16(0x1f600), std::u16string(u"\U0001F600"));
    EXPECT_EQ(utf16(0x1f600).size(), 2u);
    EXPECT_TRUE(utf16(0xdc00).empty());
    EXPECT_EQ(layoutModsCarbon(LayoutMods::ShiftOption), flag::UcShift | flag::UcOption);
}

TEST(MacKeymap, LayoutMapFindsDirectAndDeadKeyStrokes) {
    const LayoutMap m = usLayout();
    EXPECT_EQ(m.find('a'), (std::vector<Stroke>{{vk::ANSI_A, LayoutMods::None}}));
    EXPECT_EQ(m.find('A'), (std::vector<Stroke>{{vk::ANSI_A, LayoutMods::Shift}}));
    EXPECT_EQ(m.find('!'), (std::vector<Stroke>{{vk::ANSI_1, LayoutMods::Shift}}));
    EXPECT_EQ(m.find(0xe5), (std::vector<Stroke>{{vk::ANSI_A, LayoutMods::Option}}));
    EXPECT_EQ(m.find(0xc5), (std::vector<Stroke>{{vk::ANSI_A, LayoutMods::ShiftOption}}));
    EXPECT_EQ(m.find('1'), (std::vector<Stroke>{{vk::ANSI_1, LayoutMods::None}}));  // main block beats the keypad
    EXPECT_EQ(m.find('+'), (std::vector<Stroke>{{vk::ANSI_Equal, LayoutMods::Shift}}));
    EXPECT_EQ(m.find(0xe9), (std::vector<Stroke>{{vk::ANSI_E, LayoutMods::Option}, {vk::ANSI_E, LayoutMods::None}}));
    EXPECT_EQ(m.find(0xc9), (std::vector<Stroke>{{vk::ANSI_E, LayoutMods::Option}, {vk::ANSI_E, LayoutMods::Shift}}));
    EXPECT_EQ(m.find(0xfc), (std::vector<Stroke>{{vk::ANSI_U, LayoutMods::Option}, {vk::ANSI_U, LayoutMods::None}}));
    EXPECT_EQ(m.find(0xb4), (std::vector<Stroke>{{vk::ANSI_E, LayoutMods::Option}, {vk::Space, LayoutMods::None}}));
    EXPECT_TRUE(m.find(0x20ac).empty());  // € is not on this layout
}

TEST(MacKeymap, LayoutMapPrefersFewerModifiersAcrossKeys) {
    // AZERTY-like: digits need Shift on the main row, the keypad types them plainly. Main block still wins.
    auto azerty = [](std::uint16_t key, LayoutMods m, std::uint32_t) -> Translation {
        if (key == vk::ANSI_1) return {m == LayoutMods::Shift ? u"1" : m == LayoutMods::None ? u"&" : u"", 0};
        if (key == vk::ANSI_Keypad1) return {u"1", 0};
        return {};
    };
    const LayoutMap m = LayoutMap::build(azerty);
    EXPECT_EQ(m.find('1'), (std::vector<Stroke>{{vk::ANSI_1, LayoutMods::Shift}}));
    EXPECT_EQ(m.find('&'), (std::vector<Stroke>{{vk::ANSI_1, LayoutMods::None}}));
}

TEST(MacKeyPlanner, PlainCharacterIsHeldUntilReleased) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    auto down = p.press(KeyInput(0x61, true), m);
    ASSERT_TRUE(down.error.empty());
    EXPECT_EQ(down.events, (std::vector<KeyEvent>{key(vk::ANSI_A, true, 0)}));
    EXPECT_EQ(p.heldCount(), 1u);
    auto up = p.release(KeyInput(0x61, false));
    EXPECT_EQ(up.events, (std::vector<KeyEvent>{key(vk::ANSI_A, false, 0)}));
    EXPECT_EQ(p.heldCount(), 0u);
    EXPECT_TRUE(p.release(KeyInput(0x61, false)).events.empty());  // nothing held: nothing sent
}

TEST(MacKeyPlanner, ShiftedCharacterGetsShiftAroundATap) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    auto r = p.press(KeyInput('A', true, remotewm::seamless::kModShift), m);
    EXPECT_EQ(r.events, (std::vector<KeyEvent>{key(vk::Shift, true, kShiftL), key(vk::ANSI_A, true, kShiftL),
                                                key(vk::ANSI_A, false, kShiftL), key(vk::Shift, false, 0)}));
    EXPECT_EQ(p.heldCount(), 0u);
}

TEST(MacKeyPlanner, HeldShiftIsUsedOrMaskedAsTheCharacterNeeds) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    EXPECT_EQ(p.press(KeyInput(0xffe1, true, 0, 50), m).events, (std::vector<KeyEvent>{key(vk::Shift, true, kShiftL)}));
    // 'A' with Shift held: a plain press carrying Shift.
    EXPECT_EQ(p.press(KeyInput('A', true, remotewm::seamless::kModShift, 38), m).events, (std::vector<KeyEvent>{key(vk::ANSI_A, true, kShiftL)}));
    EXPECT_EQ(p.release(KeyInput('A', false, 0, 38)).events, (std::vector<KeyEvent>{key(vk::ANSI_A, false, kShiftL)}));
    // '1' (no Shift on this layout) while Shift is held: tapped with Shift masked out of the event.
    EXPECT_EQ(p.press(KeyInput('1', true, remotewm::seamless::kModShift), m).events,
              (std::vector<KeyEvent>{key(vk::ANSI_1, true, 0), key(vk::ANSI_1, false, 0)}));
    // Modifier auto-repeat sends nothing.
    EXPECT_TRUE(p.press(KeyInput(0xffe1, true, 0, 50), m).events.empty());
    EXPECT_EQ(p.release(KeyInput(0xffe1, false, 0, 50)).events, (std::vector<KeyEvent>{key(vk::Shift, false, 0)}));
}

TEST(MacKeyPlanner, ShortcutsGetControlOrCommandAroundTheKey) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    auto r = p.press(KeyInput('c', true, remotewm::seamless::kModControl), m);
    EXPECT_EQ(r.events, (std::vector<KeyEvent>{key(vk::Control, true, kCtrlL), key(vk::ANSI_C, true, kCtrlL),
                                                key(vk::ANSI_C, false, kCtrlL), key(vk::Control, false, 0)}));
    // Command held (Super_L down), then 'c': a plain press carrying Command.
    p.press(KeyInput(0xffeb, true), m);
    EXPECT_EQ(p.press(KeyInput('c', true, remotewm::seamless::kModSuper, 8), m).events, (std::vector<KeyEvent>{key(vk::ANSI_C, true, kCmdL)}));
    // releaseAll: ordinary keys first (still with Command), then the modifier.
    EXPECT_EQ(p.releaseAll(), (std::vector<KeyEvent>{key(vk::ANSI_C, false, kCmdL), key(vk::Command, false, 0)}));
}

TEST(MacKeyPlanner, OptionCharactersAndDeadKeys) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    EXPECT_EQ(p.press(KeyInput(0xe5, true), m).events, (std::vector<KeyEvent>{key(vk::Option, true, kOptL), key(vk::ANSI_A, true, kOptL),
                                                                              key(vk::ANSI_A, false, kOptL), key(vk::Option, false, 0)}));
    // é = Option-E (dead acute), then E.
    EXPECT_EQ(p.press(KeyInput(0xe9, true), m).events,
              (std::vector<KeyEvent>{key(vk::ANSI_E, true, kOptL), key(vk::ANSI_E, false, kOptL), key(vk::ANSI_E, true, 0), key(vk::ANSI_E, false, 0)}));
    // A dead-key character as a shortcut is refused.
    EXPECT_EQ(p.press(KeyInput(0xe9, true, remotewm::seamless::kModControl), m).error, "unsupported_key");
    EXPECT_EQ(p.heldCount(), 0u);
}

TEST(MacKeyPlanner, UntypeableCharactersBecomeUnicodeText) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    auto r = p.press(KeyInput(0x10020ac, true), m);  // €
    ASSERT_EQ(r.events.size(), 1u);
    EXPECT_EQ(r.events[0].kind, KeyEvent::Kind::Text);
    EXPECT_EQ(r.events[0].text, std::u16string(u"€"));
    EXPECT_EQ(p.press(KeyInput(0x10020ac, true, remotewm::seamless::kModSuper), m).error, "unsupported_key");
    EXPECT_EQ(p.press(KeyInput(0xfe50, true), m).error, "unsupported_key");  // dead_grave keysym: no mapping
}

TEST(MacKeyPlanner, NonCharacterKeysHonourShiftAndReleaseByCode) {
    const LayoutMap m = usLayout();
    KeyPlanner p;
    const std::uint64_t arrow = flag::NumericPad | flag::SecondaryFn;
    EXPECT_EQ(p.press(KeyInput(0xff51, true, remotewm::seamless::kModShift), m).events,
              (std::vector<KeyEvent>{key(vk::Shift, true, kShiftL), key(vk::LeftArrow, true, kShiftL | arrow),
                                     key(vk::LeftArrow, false, kShiftL | arrow), key(vk::Shift, false, 0)}));
    // A held Return released by its physical code even though the keysym differs by then.
    EXPECT_EQ(p.press(KeyInput(0xff0d, true, 0, 36), m).events, (std::vector<KeyEvent>{key(vk::Return, true, 0)}));
    EXPECT_EQ(p.release(KeyInput(0xff8d, false, 0, 36)).events, (std::vector<KeyEvent>{key(vk::Return, false, 0)}));
    // Caps Lock is tapped, never held.
    EXPECT_EQ(p.press(KeyInput(0xffe5, true), m).events, (std::vector<KeyEvent>{key(vk::CapsLock, true, 0), key(vk::CapsLock, false, 0)}));
    EXPECT_EQ(p.heldCount(), 0u);
}

// ---- window model ----------------------------------------------------------------------------------------------

TEST(MacWindowModel, DesktopMapperSpansDisplaysAndScales) {
    // Main display 1440x900 at the origin, a 1920x1080 display to its left.
    DesktopMapper m({{0, 0, 1440, 900}, {-1920, 0, 1920, 1080}}, 2.0);
    EXPECT_EQ(m.scale(), 2.0);
    EXPECT_EQ(m.desktopSize(), (remotewm::seamless::Size{3360 * 2, 1080 * 2}));
    const Rect r = m.toDesktop({100, 50, 800, 600.5});
    EXPECT_EQ(r, (Rect{(1920 + 100) * 2, 100, 1600, 1201}));
    const PointD g = m.toGlobal(remotewm::seamless::Point{r.x, r.y});
    EXPECT_DOUBLE_EQ(g.x, 100);
    EXPECT_DOUBLE_EQ(g.y, 50);
    EXPECT_EQ(DesktopMapper({{0, 0, 100, 100}}, 1.3).scale(), 1.25);  // quarter steps
    EXPECT_EQ(DesktopMapper({{0, 0, 100, 100}}, 0.5).scale(), 1.0);
    EXPECT_EQ(DesktopMapper({}, 2).desktopSize(), (remotewm::seamless::Size{0, 0}));
}

TEST(MacWindowModel, Classification) {
    CgWindow w;
    w.pid = 42;
    w.bounds = {10, 10, 400, 300};
    w.owner = "TextEdit";
    EXPECT_EQ(classify(w, 7, true).cls, WindowClass::Managed);
    EXPECT_EQ(classify(w, 42, true).cls, WindowClass::Skip);  // remotewm-host's own windows
    CgWindow dock = w;
    dock.owner = "Dock";
    EXPECT_EQ(classify(dock, 7, true).cls, WindowClass::Skip);
    CgWindow clear = w;
    clear.alpha = 0;
    EXPECT_EQ(classify(clear, 7, true).cls, WindowClass::Skip);
    CgWindow menu = w;
    menu.layer = kLevelPopUpMenu;
    EXPECT_EQ(classify(menu, 7, true).cls, WindowClass::Popup);
    EXPECT_EQ(classify(menu, 7, true).type, WindowType::PopupMenu);
    EXPECT_EQ(classify(menu, 7, false).cls, WindowClass::Skip);
    CgWindow floating = w;
    floating.layer = kLevelFloating;
    EXPECT_EQ(classify(floating, 7, true, true).type, WindowType::Utility);
    EXPECT_EQ(classify(floating, 7, true, true).cls, WindowClass::Managed);
    EXPECT_EQ(classify(floating, 7, true, false).cls, WindowClass::Popup);  // a tooltip-like window without AX element
    CgWindow panel = w;
    panel.layer = kLevelModalPanel;
    EXPECT_EQ(classify(panel, 7, true).type, WindowType::Dialog);
    CgWindow status = w;
    status.layer = kLevelStatus;
    EXPECT_EQ(classify(status, 7, true).cls, WindowClass::Skip);
    CgWindow tiny = w;
    tiny.bounds = {0, 0, 1, 1};
    EXPECT_EQ(classify(tiny, 7, true).cls, WindowClass::Skip);
}

struct MacAuxiliaryTest : testing::Test {
    std::vector<CgWindow> cg{2};
    std::vector<AxWindowInfo> ax;

    void SetUp() override {
        cg[0].pid = cg[1].pid = 42;
        cg[0].onscreen = cg[1].onscreen = true;
        cg[0].bounds = {5, 10, 66, 20};
        cg[1].bounds = {0, 0, 700, 500};
        ax.push_back({cg[1].bounds, "Document", false, true});
    }

    auto hidden(bool complete = true) const { return auxiliaryWindows(cg, ax, matchAxToCg(ax, cg), complete); }
};

TEST_F(MacAuxiliaryTest, RequiresCompleteEnumerationAndExactPointSize) {
    EXPECT_EQ(hidden(), std::vector<std::size_t>{0});
    EXPECT_TRUE(hidden(false).empty());
    cg[0].bounds.w = 65;
    EXPECT_TRUE(hidden().empty());
    cg[0].bounds = {5, 10, 66, 21};
    EXPECT_TRUE(hidden().empty());
    cg[0].bounds = {5, 10, 66, 20};
    cg[0].layer = kLevelModalPanel;
    EXPECT_TRUE(hidden().empty());
    cg[0].layer = kLevelFloating;
    EXPECT_TRUE(hidden().empty());
}

TEST_F(MacAuxiliaryTest, PreservesSmallPanelsAndAmbiguousMatches) {
    ax.push_back({cg[0].bounds, "Panel", false, false});
    cg.push_back(cg[0]);  // only one can match, but either could be the genuine panel
    EXPECT_TRUE(hidden().empty());
    cg.pop_back();
    ax.back().frame.x += 10;
    cg[0].name = "Panel";
    EXPECT_TRUE(hidden().empty());  // even a title-only match protects the panel
}

TEST_F(MacAuxiliaryTest, RequiresVisibleStandardPeerWithMatchingFrameAndOwner) {
    cg[1].pid++;
    EXPECT_TRUE(hidden().empty());
    cg[1].pid--;
    cg[1].onscreen = false;
    EXPECT_TRUE(hidden().empty());
    cg[1].onscreen = true;
    cg[1].alpha = 0;
    EXPECT_TRUE(hidden().empty());
    cg[1].alpha = 1;
    ax[0].minimised = true;
    EXPECT_TRUE(hidden().empty());
    ax[0].minimised = false;
    ax[0].standard = false;
    EXPECT_TRUE(hidden().empty());
    ax[0].standard = true;
    cg[1].name = ax[0].title;
    ax[0].frame.x += 10;
    EXPECT_TRUE(hidden().empty());
    ax.clear();
    EXPECT_TRUE(hidden().empty());
}

TEST(MacWindowModel, MatchesAxWindowsByFrameAndTitle) {
    std::vector<CgWindow> cg(3);
    cg[0].bounds = {0, 0, 500, 400};
    cg[0].name = "Doc 1";
    cg[1].bounds = {0, 0, 500, 400};
    cg[1].name = "Doc 2";
    cg[2].bounds = {600, 0, 300, 200};
    cg[2].name = "";
    std::vector<AxWindowInfo> ax = {
        {{0.4, 0, 500, 400}, "Doc 2", false},  // same frame as both: the title decides
        {{600, 0, 300, 200}, "Inspector", false},  // CG has no name (no Screen Recording): frame decides
        {{0, 0, 500, 400}, "Doc 1", false},
        {{1000, 1000, 10, 10}, "Ghost", false},
    };
    auto m = matchAxToCg(ax, cg);
    ASSERT_EQ(m.size(), 4u);
    EXPECT_EQ(m[0], 1u);
    EXPECT_EQ(m[1], 2u);
    EXPECT_EQ(m[2], 0u);
    EXPECT_FALSE(m[3]);
}

struct MacClickTest : testing::Test {
    RectD bounds{50, 50, 400, 400};
    CgWindow target{3, 11, 0, bounds, 1.0, true, "TextEdit", "Doc"};
    CgWindow dock{1, 7, kLevelDock, {0, 0, 2000, 2000}, 1.0, true, "Dock", ""};
    CgWindow notification{2, 8, 23, dock.bounds, 1.0, true, "Notification Center", ""};

    bool allowed(std::vector<CgWindow> stack, AxHit hit = AxHit::Exact, PointD point = {120, 120}) const {
        return clickTargetsWindow(stack, point, target.number, target.pid, bounds, hit,
                                  [&](const CgWindow& w) { return w.number == dock.number || w.number == notification.number; });
    }
};

TEST_F(MacClickTest, RequiresExactWindowBelowEveryOverlay) {
    EXPECT_TRUE(allowed({notification, dock, target}));
    EXPECT_FALSE(allowed({notification, dock, target}, AxHit::Unverified));
    EXPECT_FALSE(allowed({dock, target}, AxHit::DirectPopup));
    EXPECT_FALSE(allowed({notification, dock}));
    EXPECT_FALSE(allowed({target}, AxHit::Unverified));
    EXPECT_FALSE(allowed({target}, AxHit::Exact, {450, 120}));
    EXPECT_TRUE(allowed({target}, AxHit::DirectPopup));
    auto moved = target;
    moved.bounds.x++;
    EXPECT_FALSE(allowed({dock, moved}));
    auto reused = target;
    reused.pid++;
    EXPECT_FALSE(allowed({reused}));
}

TEST_F(MacClickTest, RejectsDialogsSiblingsAndOtherAppsEvenWithAnExactAxHit) {
    auto covering = target;
    covering.number = 4;
    EXPECT_FALSE(allowed({notification, covering, target}));
    covering.layer = kLevelModalPanel;
    EXPECT_FALSE(allowed({dock, covering, target}));
    covering.pid++;
    EXPECT_FALSE(allowed({covering, notification, target}));
    covering.alpha = 0.005;
    EXPECT_FALSE(allowed({covering, target}));
    covering.alpha = 0;
    EXPECT_TRUE(allowed({covering, target}));
    covering.alpha = 1;
    covering.onscreen = false;
    EXPECT_TRUE(allowed({covering, target}));
    EXPECT_TRUE(allowed({target, notification}));
}

TEST(MacWindowModel, WorkAreaTolerance) {
    EXPECT_TRUE(fillsWorkArea({0, 50, 2880, 1750}, {0, 48, 2880, 1752}, 4));
    EXPECT_FALSE(fillsWorkArea({0, 50, 2000, 1750}, {0, 48, 2880, 1752}, 4));
}

TEST(MacWindowModel, DirtyRectsMapIntoTheContentRect) {
    const Rect content = contentPixels({0, 0, 800.4, 600}, 800, 600);
    EXPECT_EQ(content, (Rect{0, 0, 800, 600}));
    EXPECT_EQ(contentPixels({10, 20, 0, 5}, 800, 600), Rect{});
    const Rect letterboxed = contentPixels({0, 100, 800, 400}, 800, 600);
    auto d = mapDirtyRects({{10.5, 110.2, 20, 20}, {790, 490, 50, 50}, {0, 0, 5, 5}, {1, 1, -3, 4}}, letterboxed);
    ASSERT_EQ(d.size(), 2u);
    EXPECT_EQ(d[0], (Rect{10, 10, 21, 21}));    // rounded outward, moved into the content rect
    EXPECT_EQ(d[1], (Rect{790, 390, 10, 10}));  // clipped; the third rect lies outside entirely
    std::vector<RectD> many;
    for (int i = 0; i < 100; ++i) many.push_back({static_cast<double>(i * 4), 0, 2, 2});
    auto capped = mapDirtyRects(many, content, 64);
    ASSERT_EQ(capped.size(), 1u);
    EXPECT_EQ(capped[0], (Rect{0, 0, 398, 2}));
    std::vector<Rect> acc = {{0, 0, 1, 1}};
    accumulateDamage(acc, {{5, 5, 1, 1}}, 1);
    EXPECT_EQ(acc, (std::vector<Rect>{{0, 0, 6, 6}}));
}

TEST(MacWindowModel, FrameInfoUnitsArePickedByFit) {
    // Surface 1600x1200 px, content reported in points (800x600 at 2x): multiply.
    EXPECT_EQ(frameInfoMultiplier({0, 0, 800, 600}, 2.0, 1600, 1200), 2.0);
    // Content reported in pixels already: keep.
    EXPECT_EQ(frameInfoMultiplier({0, 0, 1600, 1200}, 2.0, 1600, 1200), 1.0);
    // Letterboxed (window narrower than the configured surface), in points: spans the height at 2x.
    EXPECT_EQ(frameInfoMultiplier({100, 0, 600, 600}, 2.0, 1600, 1200), 2.0);
    // Letterboxed, in pixels: spans the height at 1x; at 2x it would overflow.
    EXPECT_EQ(frameInfoMultiplier({200, 0, 1200, 1200}, 2.0, 1600, 1200), 1.0);
    EXPECT_EQ(frameInfoMultiplier({0, 0, 800, 600}, 1.0, 800, 600), 1.0);
    EXPECT_EQ(scaled({1, 2, 3, 4}, 2), (RectD{2, 4, 6, 8}));
}

TEST(MacWindowModel, CopyBgraHonoursStrideAndBounds) {
    const std::int32_t w = 4, h = 3;
    const std::size_t stride = 32;  // padded rows (CVPixelBuffer bytesPerRow)
    std::vector<std::uint8_t> surface(stride * h, 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) surface[static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 4] = static_cast<std::uint8_t>(y * 10 + x);
    std::vector<std::uint8_t> out;
    ASSERT_TRUE(copyBgra(surface.data(), stride, w, h, {1, 1, 2, 2}, out));
    ASSERT_EQ(out.size(), 16u);
    EXPECT_EQ(out[0], 11);
    EXPECT_EQ(out[4], 12);
    EXPECT_EQ(out[8], 21);
    EXPECT_FALSE(copyBgra(surface.data(), stride, w, h, {3, 0, 2, 1}, out));
    EXPECT_FALSE(copyBgra(surface.data(), 8, w, h, {0, 0, 1, 1}, out));
    EXPECT_NE(fnv1a("a"), fnv1a("b"));
    EXPECT_NE(fnv1a(""), 0u);
}

// ---- pointer ----------------------------------------------------------------------------------------------------

TEST(MacInputModel, EventTypesForDragsAndButtons) {
    using A = PointerInput::Action;
    EXPECT_EQ(mouseEvent(A::Move, 0, 0)->type, MouseType::Moved);
    EXPECT_EQ(mouseEvent(A::Move, 0, 1u << 1)->type, MouseType::LeftDragged);
    EXPECT_EQ(mouseEvent(A::Move, 0, 1u << 3)->type, MouseType::RightDragged);
    auto middleDrag = mouseEvent(A::Move, 0, 1u << 2);
    EXPECT_EQ(middleDrag->type, MouseType::OtherDragged);
    EXPECT_EQ(middleDrag->cgButton, kCgCenter);
    EXPECT_EQ(mouseEvent(A::ButtonDown, 1, 0)->type, MouseType::LeftDown);
    EXPECT_EQ(mouseEvent(A::ButtonUp, 3, 0)->type, MouseType::RightUp);
    auto back = mouseEvent(A::ButtonDown, 8, 0);
    EXPECT_EQ(back->type, MouseType::OtherDown);
    EXPECT_EQ(back->cgButton, 3u);
    EXPECT_EQ(mouseEvent(A::ButtonDown, 9, 0)->cgButton, 4u);
    EXPECT_FALSE(mouseEvent(A::ButtonDown, 4, 0));
    EXPECT_FALSE(mouseEvent(A::Wheel, 0, 0));
}

TEST(MacInputModel, ClickCounting) {
    ClickTracker t;
    EXPECT_EQ(t.down(kCgLeft, {10, 10}, 1000, 500), 1);
    EXPECT_EQ(t.up(kCgLeft), 1);
    EXPECT_EQ(t.down(kCgLeft, {11, 12}, 1200, 500), 2);
    EXPECT_EQ(t.up(kCgLeft), 2);
    EXPECT_EQ(t.down(kCgLeft, {11, 12}, 1400, 500), 3);
    EXPECT_EQ(t.down(kCgLeft, {11, 12}, 2000, 500), 1);   // too slow
    EXPECT_EQ(t.down(kCgLeft, {30, 12}, 2100, 500), 1);   // too far
    EXPECT_EQ(t.down(kCgRight, {30, 12}, 2200, 500), 1);  // other button
    EXPECT_EQ(t.down(kCgLeft, {30, 12}, 2300, 500), 1);
    EXPECT_EQ(t.down(kCgLeft, {30, 12}, 2400, 500), 2);
    t.moved({60, 12});                                     // double-click-drag
    EXPECT_EQ(t.up(kCgLeft), 2);
    EXPECT_EQ(t.down(kCgLeft, {30, 12}, 2500, 500), 1);   // the drag ended the sequence
    EXPECT_EQ(scrollLines(0, 3).wheel1, -3);
    EXPECT_EQ(scrollLines(-2, 0).wheel2, 2);
    EXPECT_EQ(scrollLines(0, -1000).wheel1, 64);
}

// ---- catalogue --------------------------------------------------------------------------------------------------

TEST(MacCatalogue, IdsCategoriesAndDeduplication) {
    BundleInfo safariSys{"/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app", AppScope::System, "com.apple.Safari",
                         "Safari", "Safari", "public.app-category.productivity", "", false, false};
    BundleInfo safariLocal = safariSys;
    safariLocal.path = "/Applications/Safari.app";
    safariLocal.scope = AppScope::Local;
    BundleInfo terminal{"/System/Applications/Utilities/Terminal.app", AppScope::System, "com.apple.Terminal", "", "Terminal", "", "", false, true};
    BundleInfo helper{"/Applications/Helper.app", AppScope::Local, "com.example.helper", "Helper", "", "", "", true, false};
    BundleInfo self{"/Users/u/Applications/RemoteWM Host.app", AppScope::User, "org.remotewm.host", "RemoteWM Host", "", "", "", false, false};
    BundleInfo noId{"/Applications/Weird.app", AppScope::Local, "", "Weird", "", "", "", false, false};
    BundleInfo unicode{"/Users/u/Applications/Été Café!.app", AppScope::User, "com.example.ete", "", "", "public.app-category.games", "", false, false};
    auto items = buildCatalogue({safariSys, terminal, helper, self, noId, safariLocal, unicode}, "org.remotewm.host");
    ASSERT_EQ(items.size(), 3u);
    // Sorted by name, case-insensitively (byte order beyond ASCII).
    EXPECT_EQ(items[0].entry.name, "Safari");
    EXPECT_EQ(items[0].bundle.scope, AppScope::Local);  // /Applications wins over the system copy
    EXPECT_EQ(items[1].entry.name, "Terminal");
    EXPECT_EQ(items[2].entry.name, "Été Café!");
    EXPECT_EQ(items[1].entry.categories, (std::vector<std::string>{"Utility"}));
    EXPECT_EQ(items[0].entry.categories, (std::vector<std::string>{"Office"}));
    EXPECT_EQ(items[2].entry.categories, (std::vector<std::string>{"Game"}));
    for (const auto& it : items) EXPECT_TRUE(remotewm::seamless::validDesktopId(it.entry.id)) << it.entry.id;
    EXPECT_TRUE(items[0].entry.id.starts_with("Safari-"));
    EXPECT_TRUE(items[2].entry.id.starts_with("t-Caf-")) << items[2].entry.id;
    EXPECT_EQ(catalogueId(safariSys), catalogueId(safariLocal));  // depends on the bundle id, not the path
    auto idx = indexCatalogue(items);
    EXPECT_EQ(idx.byBundleId.at("com.apple.Terminal"), items[1].entry.id);
    EXPECT_EQ(idx.byId.at(items[1].entry.id), 1u);
    EXPECT_EQ(categoriesFor("public.app-category.developer-tools", false), (std::vector<std::string>{"Development"}));
    EXPECT_TRUE(categoriesFor("com.example.nonsense", false).empty());
    BundleInfo bare{"/Applications/Thing.app/", AppScope::Local, "x.y", "", "", "", "", false, false};
    EXPECT_EQ(appName(bare), "Thing");
}

// ---- host model -------------------------------------------------------------------------------------------------

TEST(MacHostModel, SetupDistinguishesPendingFromRestart) {
    EXPECT_EQ(grantState(false, false, false), GrantState::Missing);
    EXPECT_EQ(grantState(false, false, true), GrantState::Pending);
    EXPECT_EQ(grantState(true, false, true), GrantState::Restart);
    EXPECT_EQ(grantState(true, true, false), GrantState::Granted);
    EXPECT_EQ(grantState(false, true, false), GrantState::Missing);
    EXPECT_FALSE(ready({true, true}, {true, false}));
    EXPECT_TRUE(ready({true, true}, {true, true}));
}

TEST(MacHostModel, RevocationAndCaptureDenialStopWorkImmediately) {
    const Permissions both{true, true};
    EXPECT_EQ(usablePermissions(both, {}, false), Permissions{});
    EXPECT_EQ(usablePermissions(both, both, false), both);
    EXPECT_EQ(usablePermissions({false, true}, both, false), (Permissions{false, true}));
    EXPECT_EQ(usablePermissions({true, false}, both, false), (Permissions{true, false}));
    EXPECT_EQ(usablePermissions(both, both, true), (Permissions{false, true}));
    EXPECT_FALSE(ready({false, true}, both));
}

TEST(MacHostModel, StatisticsArithmetic) {
    VmPages vm;
    vm.internal = 1000;
    vm.purgeable = 100;
    vm.wired = 200;
    vm.compressor = 50;
    EXPECT_EQ(memAvailable(vm, 16384, 4096ull * 16384), (4096ull - 1150) * 16384);
    vm.internal = 100000;
    EXPECT_EQ(memAvailable(vm, 16384, 4096ull * 16384), 0u);
    EXPECT_EQ(memAvailable(vm, 0, 1), 0u);
    const CpuTicks t = cpuTicks(10, 5, 80, 5);
    EXPECT_EQ(t.busy, 20u);
    EXPECT_EQ(t.total, 100u);
}

TEST(MacHostModel, PermissionReasons) {
    Permissions none;
    EXPECT_TRUE(captureUnavailableReason(none).starts_with("screen_recording_permission_required"));
    EXPECT_TRUE(inputUnavailableReason(none).starts_with("accessibility_permission_required"));
    Permissions all{true, true};
    EXPECT_TRUE(captureUnavailableReason(all).empty());
    EXPECT_TRUE(inputUnavailableReason(all).empty());
    EXPECT_EQ(describe(Permissions{true, false}), "screen recording: granted, accessibility: NOT granted");
}

TEST(MacHostModel, CommandLine) {
    auto run = parseCommandLine({});
    EXPECT_TRUE(run.command.empty());
    EXPECT_TRUE(run.error.empty());
    EXPECT_TRUE(parseCommandLine({"-psn_0_1234"}).error.empty());
    auto install = parseCommandLine({"--install", "--port", "7443", "--no-start"});
    EXPECT_EQ(install.command, "--install");
    EXPECT_EQ(install.port, 7443);
    EXPECT_FALSE(install.start);
    auto enrol = parseCommandLine({"--enrol", "--scopes", "health", "--ttl", "120", "--out", "/tmp/x"});
    EXPECT_EQ(enrol.scopes, "health");
    EXPECT_EQ(enrol.ttl, 120);
    EXPECT_EQ(enrol.outFile, "/tmp/x");
    EXPECT_EQ(parseCommandLine({"--revoke", "abcd"}).positional, "abcd");
    EXPECT_FALSE(parseCommandLine({"--revoke"}).error.empty());
    EXPECT_FALSE(parseCommandLine({"--port", "70000"}).error.empty());
    EXPECT_FALSE(parseCommandLine({"--ttl"}).error.empty());
    EXPECT_FALSE(parseCommandLine({"--bogus"}).error.empty());
    EXPECT_FALSE(parseCommandLine({"--status", "extra"}).error.empty());
    EXPECT_EQ(parseCommandLine({"--uninstall", "--purge"}).purge, true);
    EXPECT_EQ(parseCommandLine({"-h"}).command, "--help");
    EXPECT_TRUE(parseCommandLine({"--run"}).command.empty());
}
