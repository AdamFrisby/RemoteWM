// ADR 0015: the KWin sender injects the controller's physical keys as evdev codes (set-1 scancode -> evdev).
#include "kwin_capture.h"

#include <gtest/gtest.h>
#include <linux/input-event-codes.h>

using remotewm::streamhost::evdevFromSet1;

TEST(KWinStreamInput, Set1ScancodesMapToEvdevCodes) {
    EXPECT_EQ(evdevFromSet1(0x01), static_cast<std::uint32_t>(KEY_ESC));
    EXPECT_EQ(evdevFromSet1(0x1e), static_cast<std::uint32_t>(KEY_A));
    EXPECT_EQ(evdevFromSet1(0x2a), static_cast<std::uint32_t>(KEY_LEFTSHIFT));
    EXPECT_EQ(evdevFromSet1(0x56), static_cast<std::uint32_t>(KEY_102ND));
    EXPECT_EQ(evdevFromSet1(0x58), static_cast<std::uint32_t>(KEY_F12));
    EXPECT_EQ(evdevFromSet1(0x100 | 0x38), static_cast<std::uint32_t>(KEY_RIGHTALT));
    EXPECT_EQ(evdevFromSet1(0x100 | 0x1d), static_cast<std::uint32_t>(KEY_RIGHTCTRL));
    EXPECT_EQ(evdevFromSet1(0x100 | 0x4b), static_cast<std::uint32_t>(KEY_LEFT));
    EXPECT_EQ(evdevFromSet1(0x100 | 0x53), static_cast<std::uint32_t>(KEY_DELETE));
    EXPECT_EQ(evdevFromSet1(0x100 | 0x5b), static_cast<std::uint32_t>(KEY_LEFTMETA));
    EXPECT_EQ(evdevFromSet1(0x200 | 0x1d), static_cast<std::uint32_t>(KEY_PAUSE));
    EXPECT_EQ(evdevFromSet1(0), 0u);
    EXPECT_EQ(evdevFromSet1(0x59), 0u);
    EXPECT_EQ(evdevFromSet1(0x100 | 0x02), 0u);
}
