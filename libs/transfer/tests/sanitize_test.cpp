#include "remotewm/transfer/sanitize.h"

#include <gtest/gtest.h>

using namespace remotewm;
using namespace remotewm::transfer;

TEST(Sanitize, WindowsReservedNames) {
    for (const char* n : {"CON", "con", "Con.txt", "PRN", "AUX.tar.gz", "NUL", "COM1", "com9.log", "LPT1", "lpt9",
                          "COM\xC2\xB9", "CON .txt"})
        EXPECT_TRUE(isWindowsReservedName(n)) << n;
    for (const char* n : {"CONSOLE", "COM0", "COM10", "LPT", "nul_", "acon", "file.con"})
        EXPECT_FALSE(isWindowsReservedName(n)) << n;
    EXPECT_EQ(sanitizeName("CON", TargetOs::Windows), "_CON");
    EXPECT_EQ(sanitizeName("con.txt", TargetOs::Windows), "_con.txt");
    EXPECT_EQ(sanitizeName("CON", TargetOs::Linux), "CON");  // fine on POSIX
}

TEST(Sanitize, WindowsForbiddenCharactersAndTrailingDots) {
    EXPECT_EQ(sanitizeName("a<b>c:d\"e/f\\g|h?i*j", TargetOs::Windows), "a_b_c_d_e_f_g_h_i_j");
    EXPECT_EQ(sanitizeName("name. . ", TargetOs::Windows), "name");
    EXPECT_EQ(sanitizeName("...", TargetOs::Windows), "_");
    EXPECT_EQ(sanitizeName("a\\b", TargetOs::Linux), "a\\b");
    EXPECT_EQ(sanitizeName("a:b", TargetOs::MacOS), "a_b");
    EXPECT_EQ(sanitizeName("a/b", TargetOs::Linux), "a_b");
}

TEST(Sanitize, ControlAndBidiCharacters) {
    EXPECT_EQ(sanitizeName("a\nb\tc\x7f", TargetOs::Linux), "a_b_c_");
    EXPECT_EQ(sanitizeName(std::string("a\0b", 3), TargetOs::Linux), "a_b");
    // "invoice<RLO>fdp.exe" displays as "invoiceexe.pdf".
    EXPECT_EQ(sanitizeName("invoice\xE2\x80\xAE"
                           "fdp.exe",
                           TargetOs::Linux),
              "invoice_fdp.exe");
    EXPECT_EQ(sanitizeName("x\xC2\x85y", TargetOs::Windows), "x_y");  // C1 NEL
    EXPECT_EQ(sanitizeName("bad\xFFutf8", TargetOs::Linux), "bad_utf8");
}

TEST(Sanitize, DotNamesAndEmpty) {
    EXPECT_EQ(sanitizeName(".", TargetOs::Linux), "_");
    EXPECT_EQ(sanitizeName("..", TargetOs::Linux), "__");
    EXPECT_EQ(sanitizeName("", TargetOs::Linux), "_");
    EXPECT_EQ(sanitizeName(".hidden", TargetOs::Linux), ".hidden");
}

TEST(Sanitize, LengthLimits) {
    // Linux: 255 bytes. 200 two-byte characters = 400 bytes -> cut on a character boundary, extension kept.
    std::string name;
    for (int i = 0; i < 200; ++i)
        name += "\xC3\xA9";
    name += ".txt";
    const std::string lin = sanitizeName(name, TargetOs::Linux);
    EXPECT_LE(lin.size(), 255u);
    EXPECT_TRUE(lin.ends_with(".txt"));
    EXPECT_TRUE(utf16Units(lin).has_value());
    // Windows: 255 UTF-16 units; the same name has 204 units and fits.
    EXPECT_EQ(sanitizeName(name, TargetOs::Windows), name);
    std::string emoji;
    for (int i = 0; i < 200; ++i)
        emoji += "\xF0\x9F\x98\x80";  // 400 units
    const std::string win = sanitizeName(emoji, TargetOs::Windows);
    EXPECT_LE(*utf16Units(win), 255u);
    EXPECT_TRUE(utf16Units(win).has_value());
}

TEST(Sanitize, CollisionsAndChildrenFollowRenamedDirectories) {
    Manifest m;
    m.entries = {Entry{1, "Report.txt", EntryKind::File, 1, 0}, Entry{2, "report.txt", EntryKind::File, 1, 0},
                 Entry{3, "Dir", EntryKind::Directory, 0, 0},   Entry{4, "dir", EntryKind::Directory, 0, 0},
                 Entry{5, "dir/a", EntryKind::File, 1, 0},      Entry{6, "x:y", EntryKind::File, 1, 0},
                 Entry{7, "x_y", EntryKind::File, 1, 0},        Entry{8, "CON", EntryKind::File, 1, 0},
                 Entry{9, "_CON", EntryKind::File, 1, 0}};
    auto win = localPaths(m, TargetOs::Windows);
    ASSERT_TRUE(win);
    EXPECT_EQ(*win, (std::vector<std::string>{"Report.txt", "report (2).txt", "Dir", "dir (2)", "dir (2)/a", "x_y",
                                              "x_y (2)", "_CON", "_CON (2)"}));
    auto lin = localPaths(m, TargetOs::Linux);
    ASSERT_TRUE(lin);
    EXPECT_EQ((*lin)[1], "report.txt");  // case-sensitive
    EXPECT_EQ((*lin)[4], "dir/a");
    EXPECT_EQ((*lin)[6], "x_y");
    EXPECT_EQ((*lin)[5], "x:y");
}

TEST(Sanitize, HostileManifestNeverEscapes) {
    Manifest m;
    m.entries = {Entry{1, "..\xE2\x80\xAE", EntryKind::Directory, 0, 0},
                 Entry{2, "..\xE2\x80\xAE/\x01..", EntryKind::File, 1, 0},
                 Entry{3, "a\\..\\..\\b", EntryKind::File, 1, 0}};
    ASSERT_TRUE(validateManifest(m));
    for (TargetOs os : {TargetOs::Linux, TargetOs::Windows, TargetOs::MacOS}) {
        auto p = localPaths(m, os);
        ASSERT_TRUE(p);
        for (const auto& path : *p) {
            EXPECT_NE(path.front(), '/');
            std::size_t start = 0;
            for (;;) {
                const std::size_t slash = path.find('/', start);
                const std::string comp =
                    path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
                EXPECT_NE(comp, "..");
                EXPECT_NE(comp, ".");
                EXPECT_FALSE(comp.empty());
                if (os == TargetOs::Windows) {
                    EXPECT_EQ(comp.find('\\'), std::string::npos);
                }
                if (slash == std::string::npos)
                    break;
                start = slash + 1;
            }
        }
    }
}
