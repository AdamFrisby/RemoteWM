// RemoteApp (RAIL) window-order handling with fake orders (ADR 0011): roles, geometry, z-order, owner / modal,
// hostile input, command-line quoting, execute validation and icons.
#include "remotewm/rdp/rail.h"

#include <gtest/gtest.h>

using namespace remotewm;
using namespace remotewm::rdp;
namespace R = remotewm::rdp::rail;

namespace {
constexpr std::uint32_t kAllGeometry = R::kFieldWndOffset | R::kFieldWndSize | R::kFieldClientAreaOffset |
                                       R::kFieldClientAreaSize | R::kFieldVisOffset | R::kFieldVisibility;
constexpr std::uint32_t kOverlapped =
    R::WS_CAPTION_ | R::WS_SYSMENU_ | R::WS_THICKFRAME_ | R::WS_MINIMIZEBOX_ | R::WS_MAXIMIZEBOX_ | R::WS_VISIBLE_;

// A Windows 10/11 style top-level window: 7 px invisible borders left/right/bottom around the visible part.
RailWindowOrder appWindow(std::uint32_t id, int x, int y, int w, int h, std::string title = "Untitled - Notepad") {
    RailWindowOrder o;
    o.windowId = id;
    o.isNew = true;
    o.fieldFlags = R::kStateNew | R::kFieldOwner | R::kFieldStyle | R::kFieldShow | R::kFieldTitle | kAllGeometry;
    o.style = kOverlapped;
    o.extendedStyle = R::WS_EX_APPWINDOW_;
    o.showState = R::kShow;
    o.title = std::move(title);
    o.windowOffsetX = x - 7;
    o.windowOffsetY = y;
    o.windowWidth = static_cast<std::uint32_t>(w + 14);
    o.windowHeight = static_cast<std::uint32_t>(h + 7);
    o.clientOffsetX = x;
    o.clientOffsetY = y + 30;
    o.clientAreaWidth = static_cast<std::uint32_t>(w);
    o.clientAreaHeight = static_cast<std::uint32_t>(h - 30);
    o.visibleOffsetX = x;
    o.visibleOffsetY = y;
    o.visibilityRects = {Rect{0, 0, w, h}};
    return o;
}

RailWindowOrder menu(std::uint32_t id, std::uint32_t owner, int x, int y, int w, int h) {
    RailWindowOrder o;
    o.windowId = id;
    o.isNew = true;
    o.fieldFlags =
        R::kStateNew | R::kFieldOwner | R::kFieldStyle | R::kFieldShow | R::kFieldWndOffset | R::kFieldWndSize;
    o.ownerWindowId = owner;
    o.style = R::WS_POPUP_ | R::WS_VISIBLE_;
    o.extendedStyle = R::WS_EX_TOOLWINDOW_ | R::WS_EX_TOPMOST_;
    o.showState = R::kShow;
    o.windowOffsetX = x;
    o.windowOffsetY = y;
    o.windowWidth = static_cast<std::uint32_t>(w);
    o.windowHeight = static_cast<std::uint32_t>(h);
    return o;
}

const RailChange* find(const std::vector<RailChange>& cs, std::uint32_t id, RailChangeKind k) {
    for (const auto& c : cs)
        if (c.view.id == id && c.kind == k)
            return &c;
    return nullptr;
}
}  // namespace

TEST(RailMode, Parse) {
    EXPECT_EQ(parseRailMode(""), RailMode::Off);
    EXPECT_EQ(parseRailMode("off"), RailMode::Off);
    EXPECT_EQ(parseRailMode("rail"), RailMode::Rail);
    EXPECT_EQ(parseRailMode("auto"), RailMode::Auto);
    EXPECT_FALSE(parseRailMode("sometimes").has_value());
}

TEST(RailTracker, TopLevelWindowUsesVisibleBoundsNotInvisibleBorders) {
    RailWindowTracker t;
    const auto cs = t.apply(appWindow(0x10, 100, 50, 640, 480));
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].kind, RailChangeKind::Added);
    EXPECT_EQ(cs[0].view.role, RailRole::TopLevel);
    EXPECT_EQ(cs[0].view.rect, (Rect{100, 50, 640, 480}));
    EXPECT_EQ(cs[0].view.title, "Untitled - Notepad");
    EXPECT_TRUE(cs[0].view.resizable);
    EXPECT_FALSE(cs[0].view.minimized);
    // Moving the visible part to 300,200 means the window rectangle starts 7 px further left.
    const auto r = t.windowRectForVisible(0x10, Rect{300, 200, 800, 600});
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, (Rect{293, 200, 814, 607}));
}

TEST(RailTracker, UpdatesCarryOnlyChangedFields) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 400, 300));
    RailWindowOrder title;
    title.windowId = 1;
    title.fieldFlags = R::kFieldTitle;
    title.title = "notes.txt - Notepad";
    auto cs = t.apply(title);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].kind, RailChangeKind::Changed);
    EXPECT_EQ(cs[0].view.title, "notes.txt - Notepad");
    EXPECT_EQ(cs[0].view.rect, (Rect{0, 0, 400, 300}));
    // A move without new region information drags the visible region along.
    RailWindowOrder move;
    move.windowId = 1;
    move.fieldFlags = R::kFieldWndOffset;
    move.windowOffsetX = 93;
    move.windowOffsetY = 100;
    cs = t.apply(move);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.rect, (Rect{100, 100, 400, 300}));
    // Same content again: nothing to report.
    EXPECT_TRUE(t.apply(title).empty());
}

TEST(RailTracker, ShowStatesMinimiseMaximiseHide) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 400, 300));
    RailWindowOrder o;
    o.windowId = 1;
    o.fieldFlags = R::kFieldShow;
    o.showState = R::kShowMinimized;
    auto cs = t.apply(o);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_TRUE(cs[0].view.minimized);
    o.showState = R::kShowMaximized;
    cs = t.apply(o);
    EXPECT_TRUE(cs[0].view.maximized);
    EXPECT_FALSE(cs[0].view.minimized);
    o.showState = R::kShowHide;
    cs = t.apply(o);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].kind, RailChangeKind::Removed);
    o.showState = R::kShow;
    cs = t.apply(o);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].kind, RailChangeKind::Added);
}

TEST(RailTracker, MenuIsPopupOfItsOwnerAndDialogIsModalTransient) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 100, 100, 600, 400));
    auto cs = t.apply(menu(2, 1, 110, 160, 200, 300));
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.role, RailRole::Popup);
    EXPECT_EQ(cs[0].view.parent, 1u);
    EXPECT_TRUE(cs[0].view.topmost);
    // An unowned menu (#32768 often has no owner) is still a popup, parent unknown.
    cs = t.apply(menu(3, 0, 120, 170, 200, 300));
    EXPECT_EQ(cs[0].view.role, RailRole::Popup);
    EXPECT_EQ(cs[0].view.parent, 0u);

    // File > Open: an owned captioned window; the owner is disabled while it is up.
    RailWindowOrder dlg = appWindow(4, 150, 150, 500, 350, "Open");
    dlg.ownerWindowId = 1;
    dlg.style = R::WS_POPUP_ | R::WS_CAPTION_ | R::WS_SYSMENU_ | R::WS_VISIBLE_;
    dlg.extendedStyle = R::WS_EX_DLGMODALFRAME_;
    cs = t.apply(dlg);
    const RailChange* added = find(cs, 4, RailChangeKind::Added);
    ASSERT_NE(added, nullptr);
    EXPECT_EQ(added->view.role, RailRole::Dialog);
    EXPECT_EQ(added->view.transientFor, 1u);
    EXPECT_FALSE(added->view.modal);
    RailWindowOrder disable;
    disable.windowId = 1;
    disable.fieldFlags = R::kFieldStyle;
    disable.style = kOverlapped | R::WS_DISABLED_;
    disable.extendedStyle = R::WS_EX_APPWINDOW_;
    cs = t.apply(disable);
    const RailChange* modal = find(cs, 4, RailChangeKind::Changed);
    ASSERT_NE(modal, nullptr);
    EXPECT_TRUE(modal->view.modal);
}

TEST(RailTracker, ChildAndZeroSizedWindowsAreHidden) {
    RailWindowTracker t;
    RailWindowOrder child = appWindow(1, 0, 0, 100, 100);
    child.style |= R::WS_CHILD_;
    EXPECT_TRUE(t.apply(child).empty());
    RailWindowOrder zero = appWindow(2, 0, 0, 100, 100);
    zero.windowWidth = 0;
    zero.visibilityRects.clear();
    EXPECT_TRUE(t.apply(zero).empty());
    EXPECT_EQ(t.size(), 2u);
    EXPECT_FALSE(t.view(1).has_value());
}

TEST(RailTracker, DesktopOrderSetsFocusAndZ) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 100, 100));
    (void)t.apply(appWindow(2, 50, 50, 100, 100));
    const std::vector<std::uint32_t> z{2, 1, 99};
    auto cs = t.setDesktop(2u, &z);
    EXPECT_EQ(t.view(2)->z, 0u);
    EXPECT_EQ(t.view(1)->z, 1u);
    EXPECT_TRUE(t.view(2)->focused);
    EXPECT_FALSE(t.view(1)->focused);
    EXPECT_EQ(cs.size(), 2u);
    cs = t.setDesktop(1u, nullptr);
    EXPECT_TRUE(t.view(1)->focused);
    EXPECT_FALSE(t.view(2)->focused);
}

TEST(RailTracker, RemoveAndClear) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 100, 100));
    (void)t.apply(appWindow(2, 0, 0, 100, 100));
    auto cs = t.remove(1);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].kind, RailChangeKind::Removed);
    EXPECT_TRUE(t.remove(1).empty());
    cs = t.clear();
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.id, 2u);
    EXPECT_EQ(t.size(), 0u);
}

TEST(RailTracker, MinMaxInfoBecomesVisibleSizeLimits) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 400, 300));
    auto cs = t.setMinMax(1, 214, 107, 3854, 2167);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.minW, 200);
    EXPECT_EQ(cs[0].view.minH, 100);
    EXPECT_EQ(cs[0].view.maxW, 3840);
}

TEST(RailTracker, HostileOrdersAreDroppedWithoutStateChange) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 400, 300));
    RailWindowOrder bad;
    bad.windowId = 1;
    bad.fieldFlags = R::kFieldWndSize;
    bad.windowWidth = 0x7FFFFFFF;
    bad.windowHeight = 10;
    EXPECT_TRUE(t.apply(bad).empty());
    EXPECT_EQ(t.view(1)->rect, (Rect{0, 0, 400, 300}));
    RailWindowOrder rects = appWindow(1, 0, 0, 10, 10);
    rects.isNew = false;
    rects.fieldFlags = R::kFieldVisibility;
    rects.visibilityRects.assign(kMaxRailRects + 1, Rect{0, 0, 1, 1});
    EXPECT_TRUE(t.apply(rects).empty());
    EXPECT_GE(t.droppedOrders(), 2u);
    // Bounded number of windows.
    RailWindowTracker many;
    for (std::uint32_t i = 0; i < kMaxRailWindows + 10; ++i)
        (void)many.apply(appWindow(i + 1, 0, 0, 50, 50));
    EXPECT_EQ(many.size(), kMaxRailWindows);
    // Titles: control characters and invalid UTF-8 never pass, length is bounded.
    RailWindowTracker titles;
    auto cs = titles.apply(appWindow(1, 0, 0, 50, 50,
                                     std::string("a\x01"
                                                 "b\xff\xfe"
                                                 "c") +
                                         std::string(2000, 'x')));
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.title.substr(0, 4), "a bc");
    EXPECT_LE(cs[0].view.title.size(), kMaxRailTitleBytes);
}

TEST(RailExecValidation, AcceptsPathsAndAliasesRejectsInjection) {
    EXPECT_TRUE(validateRailExec({"C:\\Windows\\System32\\notepad.exe", "", ""}).has_value());
    EXPECT_TRUE(validateRailExec({"||calc", "", ""}).has_value());
    EXPECT_TRUE(validateRailExec({"notepad.exe", "C:\\Users\\rwsuser", "\"C:\\a b\\x.txt\""}).has_value());
    EXPECT_FALSE(validateRailExec({"", "", ""}).has_value());
    EXPECT_FALSE(validateRailExec({"||", "", ""}).has_value());
    EXPECT_FALSE(validateRailExec({"||calc&whoami", "", ""}).has_value());
    EXPECT_FALSE(validateRailExec({"notepad.exe\" & calc", "", ""}).has_value());
    EXPECT_FALSE(validateRailExec({"notepad.exe\r\ncalc", "", ""}).has_value());
    EXPECT_FALSE(validateRailExec({std::string(300, 'a'), "", ""}).has_value());
}

TEST(RailExecValidation, WindowsCommandLineQuotingRoundTripsLikeCommandLineToArgvW) {
    const std::vector<std::string> plain{"a", "b"};
    EXPECT_EQ(windowsCommandLine(plain), "a b");
    const std::vector<std::string> spaced{"C:\\Program Files\\x.txt", ""};
    EXPECT_EQ(windowsCommandLine(spaced), "\"C:\\Program Files\\x.txt\" \"\"");
    const std::vector<std::string> quotes{"say \"hi\"", "C:\\dir\\", "C:\\dir with space\\"};
    EXPECT_EQ(windowsCommandLine(quotes), "\"say \\\"hi\\\"\" C:\\dir\\ \"C:\\dir with space\\\\\"");
    const std::vector<std::string> backslashQuote{"a\\\"b"};
    EXPECT_EQ(windowsCommandLine(backslashQuote), "\"a\\\\\\\"b\"");
    // An attempt to close the quote and add a second program stays inside one argument.
    const std::vector<std::string> inject{"x\" & calc.exe & \""};
    EXPECT_EQ(windowsCommandLine(inject), "\"x\\\" & calc.exe & \\\"\"");
}

TEST(RailExecValidation, ResultTexts) {
    EXPECT_EQ(railExecResultText(R::kExecOk, 0), "started");
    EXPECT_NE(railExecResultText(R::kExecNotInAllowList, 0).find("fDisabledAllowList"), std::string::npos);
    EXPECT_NE(railExecResultText(42, 7).find("42"), std::string::npos);
}

TEST(RailIcon, ThirtyTwoBitWithAlphaAndBottomUpRows) {
    // 2x2: bottom row first in the data.
    const std::vector<std::uint8_t> color{1, 2, 3, 255, 4,  5,  6,  128,  // bottom row
                                          7, 8, 9, 0,   10, 11, 12, 64};  // top row
    RailIconBits ic;
    ic.bpp = 32;
    ic.width = ic.height = 2;
    ic.bitsColor = color;
    auto out = railIconToBgra(ic);
    ASSERT_TRUE(out.has_value());
    ASSERT_EQ(out->size(), 16u);
    EXPECT_EQ((*out)[0], 7);  // top-left first
    EXPECT_EQ((*out)[3], 0);
    EXPECT_EQ((*out)[8], 1);
    EXPECT_EQ((*out)[15], 128);
}

TEST(RailIcon, PaletteWithAndMaskAndBoundsChecks) {
    // 8x1, 1 bpp, palette black/white, mask makes the left half transparent.
    const std::vector<std::uint8_t> palette{0, 0, 0, 0, 255, 255, 255, 0};
    const std::vector<std::uint8_t> color{0x0F, 0, 0, 0};  // 4-byte padded row
    const std::vector<std::uint8_t> mask{0xF0, 0, 0, 0};
    RailIconBits ic;
    ic.bpp = 1;
    ic.width = 8;
    ic.height = 1;
    ic.colorTable = palette;
    ic.bitsColor = color;
    ic.bitsMask = mask;
    auto out = railIconToBgra(ic);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ((*out)[3], 0);            // x=0 transparent
    EXPECT_EQ((*out)[0], 0);            // black
    EXPECT_EQ((*out)[7 * 4], 255);      // x=7 white
    EXPECT_EQ((*out)[7 * 4 + 3], 255);  // opaque
    ic.width = 100;
    EXPECT_FALSE(railIconToBgra(ic).has_value());
    ic.width = 8;
    ic.height = 5;  // data too short for 5 rows (even unpadded)
    EXPECT_FALSE(railIconToBgra(ic).has_value());
    ic.height = 1;
    ic.colorTable = {};
    EXPECT_FALSE(railIconToBgra(ic).has_value());
}

TEST(RailTracker, AppIdAndKeys) {
    RailWindowTracker t;
    (void)t.apply(appWindow(1, 0, 0, 100, 100));
    auto cs = t.setAppId(1, "C:\\Windows\\System32\\notepad.exe");
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.appId, "C:\\Windows\\System32\\notepad.exe");
    EXPECT_EQ(railAppKey("C:\\Windows\\System32\\NOTEPAD.EXE"), "notepad");
    EXPECT_EQ(railAppKey("Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"), "microsoft.windowscalculator");
    EXPECT_EQ(railAppKey(""), "");
}

TEST(RailTracker, UnownedCaptionlessPopupWithoutToolStyleIsAnApplicationFrame) {
    // Windows 11 Calculator (ApplicationFrameWindow): WS_POPUP, no caption, no owner, not a tool window.
    RailWindowTracker t;
    RailWindowOrder calc = appWindow(9, 100, 100, 320, 530, "Calculator");
    calc.style = R::WS_POPUP_ | R::WS_VISIBLE_ | R::WS_THICKFRAME_;
    calc.extendedStyle = 0;
    auto cs = t.apply(calc);
    ASSERT_EQ(cs.size(), 1u);
    EXPECT_EQ(cs[0].view.role, RailRole::TopLevel);
    // Owned, it is a popup of its owner.
    RailWindowOrder owned = calc;
    owned.windowId = 10;
    owned.ownerWindowId = 9;
    cs = t.apply(owned);
    EXPECT_EQ(cs[0].view.role, RailRole::Popup);
    EXPECT_EQ(cs[0].view.parent, 9u);
}
