// remotewm-synthetic-rfb-server: serves an animated test pattern over RFB on 127.0.0.1.
// The VNC-auth / macOS account password comes from the REMOTEWM_SYNTHETIC_RFB_PASSWORD environment variable (never
// argv).
// --mac imitates macOS Screen Sharing: "RFB 003.889", security types 30, 33, 36, 35 (Apple DH and RSA are verified
// against --apple-user and the password; 35/36 are offered but never accepted), no Tight/ExtendedDesktopSize/
// extended clipboard.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "remotewm/rfb_testing/synthetic_server.h"

using namespace remotewm::rfb;
using namespace remotewm::rfb::testing;

namespace {
volatile std::sig_atomic_t g_stop = 0;
void onSignal(int) {
    g_stop = 1;
}
int usage() {
    std::fprintf(
        stderr,
        "usage: remotewm-synthetic-rfb-server [--port N] [--size WxH] [--version 3.3|3.7|3.8|3.889] [--vnc-auth]\n"
        "  [--mac] [--apple-user NAME] [--security 30,33,2,...] [--approval-delay MS] [--extension-messages]\n"
        "  [--encoding raw|rre|hextile|zrle|tight] [--format bgrx|rgb565|rgb565be|bgr233] [--ignore-set-pixel-format]\n"
        "  [--static] [--no-cursor] [--no-resize] [--no-ext-clipboard] [--jpeg] [--quiet]\n"
        "  [--misbehave "
        "resize|oversized-rect|truncate|huge-cuttext|zlib-bomb|huge-dims|huge-name|unknown-security|garbage-version|"
        "stall]\n");
    return 2;
}
}  // namespace

int main(int argc, char** argv) {
    SyntheticServerOptions opt;
    opt.port = 5999;
    opt.animate = true;
    opt.verbose = true;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--port")
            opt.port = static_cast<std::uint16_t>(std::atoi(next().c_str()));
        else if (a == "--size") {
            unsigned w = 0, h = 0;
            if (std::sscanf(next().c_str(), "%ux%u", &w, &h) != 2 || w < 16 || h < 16 || w > 8192 || h > 8192)
                return usage();
            opt.width = static_cast<std::uint16_t>(w);
            opt.height = static_cast<std::uint16_t>(h);
        } else if (a == "--version") {
            const std::string v = next();
            opt.version = v == "3.3"     ? "RFB 003.003\n"
                          : v == "3.7"   ? "RFB 003.007\n"
                          : v == "3.889" ? "RFB 003.889\n"
                                         : "RFB 003.008\n";
        } else if (a == "--mac") {
            opt.version = "RFB 003.889\n";
            opt.securityTypes = {30, 33, 36, 35};
            opt.enabledEncodings = {0, 5, 16};
            opt.extendedDesktopSize = false;
            opt.extendedClipboard = false;
            if (opt.appleUsername.empty())
                opt.appleUsername = "remotewm";
            const char* pw = std::getenv("REMOTEWM_SYNTHETIC_RFB_PASSWORD");
            if (!pw) {
                std::fprintf(stderr, "set REMOTEWM_SYNTHETIC_RFB_PASSWORD (the macOS account password to accept)\n");
                return 2;
            }
            opt.password = pw;
        } else if (a == "--apple-user") {
            opt.appleUsername = next();
        } else if (a == "--security") {
            opt.securityTypes.clear();
            const std::string list = next();
            for (std::size_t pos = 0; pos < list.size();) {
                const std::size_t comma = list.find(',', pos);
                const int t = std::atoi(list.substr(pos, comma - pos).c_str());
                if (t <= 0 || t > 255)
                    return usage();
                opt.securityTypes.push_back(static_cast<std::uint8_t>(t));
                pos = comma == std::string::npos ? list.size() : comma + 1;
            }
        } else if (a == "--approval-delay") {
            opt.serverInitDelayMs = static_cast<unsigned>(std::atoi(next().c_str()));
        } else if (a == "--extension-messages") {
            opt.sendExtensionMessages = true;
        } else if (a == "--vnc-auth") {
            opt.vncAuth = true;
            const char* pw = std::getenv("REMOTEWM_SYNTHETIC_RFB_PASSWORD");
            if (!pw) {
                std::fprintf(stderr, "set REMOTEWM_SYNTHETIC_RFB_PASSWORD\n");
                return 2;
            }
            opt.password = pw;
        } else if (a == "--encoding") {
            const std::string e = next();
            opt.forceEncoding = e == "raw"       ? 0
                                : e == "rre"     ? 2
                                : e == "hextile" ? 5
                                : e == "zrle"    ? 16
                                : e == "tight"   ? 7
                                                 : -1;
            if (opt.forceEncoding < 0)
                return usage();
        } else if (a == "--format") {
            const std::string f = next();
            if (f == "rgb565")
                opt.nativeFormat = PixelFormat::rgb565(false);
            else if (f == "rgb565be")
                opt.nativeFormat = PixelFormat::rgb565(true);
            else if (f == "bgr233")
                opt.nativeFormat = PixelFormat::bgr233();
            else if (f != "bgrx")
                return usage();
        } else if (a == "--ignore-set-pixel-format")
            opt.ignoreSetPixelFormat = true;
        else if (a == "--static")
            opt.animate = false;
        else if (a == "--no-cursor")
            opt.sendCursor = false;
        else if (a == "--no-resize")
            opt.allowResize = false;
        else if (a == "--no-ext-clipboard")
            opt.extendedClipboard = false;
        else if (a == "--jpeg") {
            if (!SyntheticServer::jpegSupported()) {
                std::fprintf(stderr, "built without libturbojpeg\n");
                return 2;
            }
            opt.tightJpeg = true;
        } else if (a == "--quiet")
            opt.verbose = false;
        else if (a == "--misbehave") {
            const std::string m = next();
            opt.misbehave = m == "resize"             ? Misbehaviour::ResizeMidStream
                            : m == "oversized-rect"   ? Misbehaviour::OversizedRect
                            : m == "truncate"         ? Misbehaviour::TruncatedStream
                            : m == "huge-cuttext"     ? Misbehaviour::HugeCutText
                            : m == "zlib-bomb"        ? Misbehaviour::ZlibBomb
                            : m == "huge-dims"        ? Misbehaviour::HugeDimensions
                            : m == "huge-name"        ? Misbehaviour::HugeName
                            : m == "unknown-security" ? Misbehaviour::UnknownSecurity
                            : m == "garbage-version"  ? Misbehaviour::GarbageVersion
                            : m == "stall"            ? Misbehaviour::StallHandshake
                                                      : Misbehaviour::None;
            if (opt.misbehave == Misbehaviour::None)
                return usage();
        } else
            return usage();
    }
    SyntheticServer server(opt);
    if (!server.start()) {
        std::fprintf(stderr, "cannot bind 127.0.0.1:%u\n", opt.port);
        return 1;
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::fprintf(stderr, "remotewm-synthetic-rfb-server listening on 127.0.0.1:%u (%ux%u)\n", server.port(), opt.width,
                 opt.height);
    while (!g_stop)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    server.stop();
    return 0;
}
