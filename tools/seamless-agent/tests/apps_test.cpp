// Direct tests of the agent's Exec parser, desktop-entry escapes and icon image helpers (no X server needed;
// compiled into the integration test binary because they test agent sources, not the library).
#include "apps.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <zlib.h>

#include "image.h"

using namespace remotewm::agent;
using V = std::vector<std::string>;

TEST(AgentExec, SplitsArgumentsAndHandlesFieldCodes) {
    EXPECT_EQ(parseExec("xterm", "N", "/p"), (V{"xterm"}));
    EXPECT_EQ(parseExec("  firefox   --new-window  %u ", "N", "/p"), (V{"firefox", "--new-window"}));
    EXPECT_EQ(parseExec("app %f %F %u %U %d %D %n %N %v %m %i end", "N", "/p"), (V{"app", "end"}));
    EXPECT_EQ(parseExec("app --name=%c --file %k 100%%", "My App", "/x/y.desktop"),
              (V{"app", "--name=My App", "--file", "/x/y.desktop", "100%"}));
    EXPECT_EQ(parseExec("app --url=%u", "N", "/p"), (V{"app", "--url="}))
        << "a code inside a larger argument only removes itself";
    EXPECT_EQ(parseExec("app trailing%", "N", "/p"), (V{"app", "trailing%"}));
}

TEST(AgentExec, QuotingFollowsTheDesktopEntrySpecAndNothingIsEverInterpreted) {
    EXPECT_EQ(parseExec(R"(sh -c "echo \"hi\" \$HOME \`id\` \\ done")", "N", "/p"),
              (V{"sh", "-c", R"(echo "hi" $HOME `id` \ done)"}));
    EXPECT_EQ(parseExec(R"(app "two words" "" last)", "N", "/p"), (V{"app", "two words", "", "last"}));
    EXPECT_EQ(parseExec(R"(app "%f stays" "%%")", "N", "/p"), (V{"app", "%f stays", "%%"}))
        << "no field codes inside quotes";
    // Shell metacharacters are plain characters: there is no shell.
    EXPECT_EQ(parseExec("app a;b $(reboot) `x` >out |pipe &", "N", "/p"),
              (V{"app", "a;b", "$(reboot)", "`x`", ">out", "|pipe", "&"}));
    EXPECT_TRUE(parseExec(R"(app "unterminated)", "N", "/p").empty());
    EXPECT_TRUE(parseExec("", "N", "/p").empty());
    EXPECT_TRUE(parseExec("   ", "N", "/p").empty());
    EXPECT_TRUE(parseExec("%f", "N", "/p").empty()) << "no program left";
    EXPECT_TRUE(parseExec(R"("" arg)", "N", "/p").empty()) << "an empty program name";
    std::string many = "app";
    for (int i = 0; i < 300; ++i)
        many += " a";
    EXPECT_TRUE(parseExec(many, "N", "/p").empty()) << "bounded argument count";
}

TEST(AgentExec, AppearanceAppliesOnlyToTheRequestedLaunch) {
    using remotewm::seamless::LaunchAppearance;
    char temp[] = "/tmp/remotewm-theme-XXXXXX";
    ASSERT_NE(::mkdtemp(temp), nullptr);
    const std::filesystem::path root(temp);
    const auto apps = root / "applications";
    std::filesystem::create_directory(apps);
    const auto probe = root / "probe";
    std::ofstream(probe) << "#!/bin/sh\nprintf '%s' \"$GTK_THEME\" > \"$1\"\n";
    ASSERT_EQ(::chmod(probe.c_str(), 0700), 0);
    std::ofstream(apps / "probe.desktop") << "[Desktop Entry]\nType=Application\nName=Appearance probe\nExec="
                                         << probe.string() << " " << (root / "out").string() << "\n";
    struct Environment {
        const char* name;
        bool present = std::getenv(name) != nullptr;
        std::string previous = present ? std::getenv(name) : "";
        ~Environment() {
            if (present)
                ::setenv(name, previous.c_str(), 1);
            else
                ::unsetenv(name);
        }
    } data{"XDG_DATA_HOME"}, dirs{"XDG_DATA_DIRS"}, gtk{"GTK_THEME"};
    ::setenv(data.name, temp, 1);
    ::setenv(dirs.name, temp, 1);
    ::setenv(gtk.name, "Existing", 1);
    AppCatalogue catalogue;
    catalogue.refresh();
    const auto launch = [&](LaunchAppearance mode, const std::string& expected) {
        std::filesystem::remove(root / "out");
        int fd = -1;
        ASSERT_EQ(catalogue.launch("probe.desktop", &fd, mode), "");
        ::close(fd);
        std::string value;
        for (int i = 0; i < 200 && value.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::ifstream(root / "out") >> value;
        }
        EXPECT_EQ(value, expected);
        EXPECT_STREQ(std::getenv(gtk.name), "Existing");
    };
    launch(LaunchAppearance::Dark, "Adwaita:dark");
    launch(LaunchAppearance::Light, "Adwaita:light");
    launch(LaunchAppearance::Default, "Existing");
    std::filesystem::remove_all(root);
}

TEST(AgentExec, DesktopValueEscapes) {
    EXPECT_EQ(unescapeDesktopValue(R"(a\sb\nc\td\re\\f)"), "a b\nc\td\re\\f");
    EXPECT_EQ(unescapeDesktopValue(R"(keep \x and a trailing \)"), R"(keep \x and a trailing \)");
}

namespace {
void be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8)
        out.push_back(static_cast<std::uint8_t>(v >> s));
}
void chunk(std::vector<std::uint8_t>& out, const char* type, const std::vector<std::uint8_t>& data) {
    be32(out, static_cast<std::uint32_t>(data.size()));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    be32(out, 0);  // CRC (not verified by the reader)
}
// An RGBA PNG whose rows use the given filter type on already-filtered data (filter 0 = raw bytes).
std::vector<std::uint8_t> png(std::uint32_t w, std::uint32_t h, std::uint8_t colourType,
                              const std::vector<std::uint8_t>& rows, const std::vector<std::uint8_t>& palette = {}) {
    std::vector<std::uint8_t> out = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::vector<std::uint8_t> ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, colourType, 0, 0, 0});
    chunk(out, "IHDR", ihdr);
    if (!palette.empty())
        chunk(out, "PLTE", palette);
    std::vector<std::uint8_t> z(compressBound(static_cast<uLong>(rows.size())));
    uLongf n = static_cast<uLongf>(z.size());
    EXPECT_EQ(compress(z.data(), &n, rows.data(), static_cast<uLong>(rows.size())), Z_OK);
    z.resize(n);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return out;
}
}  // namespace

TEST(AgentImage, DecodesPngVariantsIntoBgraAndRejectsMalformedFiles) {
    // 2x2 RGBA, filter 0 then filter 1 (Sub): second row is two identical pixels encoded as pixel + zero delta.
    const std::vector<std::uint8_t> rgba = {0, 255, 0,  0,  255, 0, 255, 0, 128,  //
                                            1, 10,  20, 30, 40,  0, 0,   0, 0};
    auto img = decodePng(png(2, 2, 6, rgba));
    ASSERT_TRUE(img);
    EXPECT_EQ(img->width, 2);
    EXPECT_EQ(img->bgra, (std::vector<std::uint8_t>{0, 0, 255, 255, 0, 255, 0, 128, 30, 20, 10, 40, 30, 20, 10, 40}));
    // RGB (opaque), Up filter on the second row.
    auto rgb = decodePng(png(1, 2, 2, {0, 1, 2, 3, 2, 1, 1, 1}));
    ASSERT_TRUE(rgb);
    EXPECT_EQ(rgb->bgra, (std::vector<std::uint8_t>{3, 2, 1, 255, 4, 3, 2, 255}));
    // Palette.
    auto pal = decodePng(png(2, 1, 3, {0, 1, 0}, {9, 8, 7, 1, 2, 3}));
    ASSERT_TRUE(pal);
    EXPECT_EQ(pal->bgra, (std::vector<std::uint8_t>{3, 2, 1, 255, 7, 8, 9, 255}));
    EXPECT_FALSE(decodePng(png(2, 1, 3, {0, 1, 5}, {9, 8, 7, 1, 2, 3}))) << "palette index out of range";

    const auto good = png(2, 2, 6, rgba);
    EXPECT_FALSE(decodePng(std::vector<std::uint8_t>(good.begin(), good.begin() + 20)));
    EXPECT_FALSE(decodePng(png(2, 3, 6, rgba))) << "less pixel data than the header promises";
    EXPECT_FALSE(decodePng(png(2, 2, 6, {7, 255, 0, 0, 255, 0, 255, 0, 128, 1, 10, 20, 30, 40, 0, 0, 0, 0})))
        << "unknown filter";
    EXPECT_FALSE(decodePng(png(5000, 5000, 6, rgba))) << "larger than the reader accepts";
    EXPECT_FALSE(decodePng(png(0, 2, 6, rgba)));
    auto interlaced = good;
    interlaced[8 + 8 + 12] = 1;
    EXPECT_FALSE(decodePng(interlaced));
    auto junk = good;
    for (std::size_t i = 40; i < junk.size() - 12; ++i)
        junk[i] = static_cast<std::uint8_t>(i * 31);
    EXPECT_FALSE(decodePng(junk));
    // Truncations and bit flips never crash (ASan/UBSan runs make this meaningful).
    for (std::size_t cut = 0; cut < good.size(); ++cut)
        (void)decodePng(std::vector<std::uint8_t>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(cut)));
    for (std::size_t i = 0; i < good.size(); ++i) {
        auto flipped = good;
        flipped[i] ^= 0x41;
        (void)decodePng(flipped);
    }
}

TEST(AgentImage, FitWithinScalesDownKeepsAspectAndDoesNotBleedTransparentColour) {
    Image src;
    src.width = 200;
    src.height = 100;
    src.bgra.resize(200 * 100 * 4);
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 200; ++x) {
            std::uint8_t* p = src.bgra.data() + (y * 200 + x) * 4;
            const bool leftHalf = x < 100;
            p[0] = leftHalf ? 0 : 255;
            p[1] = 0;
            p[2] = leftHalf ? 255 : 0;  // red | (transparent) blue
            p[3] = leftHalf ? 255 : 0;
        }
    const Image out = fitWithin(src, 64);
    EXPECT_EQ(out.width, 64);
    EXPECT_EQ(out.height, 32);
    ASSERT_EQ(out.bgra.size(), 64u * 32u * 4u);
    const std::uint8_t* left = out.bgra.data() + (10 * 64 + 5) * 4;
    EXPECT_EQ((std::vector<std::uint8_t>(left, left + 4)), (std::vector<std::uint8_t>{0, 0, 255, 255}));
    const std::uint8_t* right = out.bgra.data() + (10 * 64 + 60) * 4;
    EXPECT_EQ(right[3], 0);
    for (int x = 0; x < 64; ++x) {  // wherever a pixel is visible at all, it is pure red: no blue fringe
        const std::uint8_t* p = out.bgra.data() + (10 * 64 + x) * 4;
        if (p[3] != 0) {
            EXPECT_EQ(p[0], 0) << x;
            EXPECT_EQ(p[2], 255) << x;
        }
    }
    EXPECT_EQ(fitWithin(out, 64).bgra, out.bgra) << "never scales up or touches an image that fits";
    Image tall;
    tall.width = 1;
    tall.height = 1000;
    tall.bgra.assign(4000, 255);
    EXPECT_EQ(fitWithin(tall, 64).width, 1);
    EXPECT_EQ(fitWithin(tall, 64).height, 64);
    Image broken;
    broken.width = 100;
    broken.height = 100;  // no pixels
    EXPECT_TRUE(fitWithin(broken, 64).bgra.empty());
}
