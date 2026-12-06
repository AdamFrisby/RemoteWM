// remotewm-rfb-dump: diagnostic RFB client. Connects, runs N seconds, writes a PPM and stats.
// The password is never accepted on argv; it is read from stdin (echo disabled on a TTY).
#include <termios.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/rfb/client.h"
#include "remotewm/rfb/des.h"
#include "remotewm/rfb/memory_sink.h"

using namespace remotewm;
using namespace remotewm::rfb;

namespace {

std::string readSecretFromStdin(const char* prompt) {
    termios old{};
    const bool tty = ::isatty(STDIN_FILENO) && ::tcgetattr(STDIN_FILENO, &old) == 0;
    if (tty) {
        std::fprintf(stderr, "%s", prompt);
        termios noecho = old;
        noecho.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &noecho);
    }
    std::string line;
    std::getline(std::cin, line);
    if (tty) {
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        std::fprintf(stderr, "\n");
    }
    return line;
}

struct Events : ISessionEvents {
    bool passwordStdin = false;
    std::string username, pin;
    bool trustAny = false;
    std::string seenFingerprint;
    bool requestCredentials(const CredentialRequest& req, Credentials& out) override {
        if (!passwordStdin)
            return false;
        const bool apple = req.scheme == SecurityScheme::AppleDh || req.scheme == SecurityScheme::AppleRsa;
        std::string pw = readSecretFromStdin(req.transportEncrypted ? "Password: "
                                             : apple                ? "macOS account password (session not encrypted): "
                                                                    : "Password (legacy VNC auth, not encrypted): ");
        out.password.assign(pw.data(), pw.size());
        secureZero(pw.data(), pw.size());
        out.username = username;
        return true;
    }
    void waitingForServerApproval(std::chrono::milliseconds timeout) override {
        std::fprintf(stderr, "waiting for the Mac to accept the login (up to %lld s; raise --seconds to wait longer)\n",
                     static_cast<long long>(timeout.count() / 1000));
    }
    bool verifyServerCertificate(const CertificateInfo& info) override {
        seenFingerprint = info.sha256Fingerprint;
        std::fprintf(stderr, "server certificate sha256=%s subject=%s\n", info.sha256Fingerprint.c_str(),
                     info.subject.c_str());
        if (trustAny)
            return true;
        return !pin.empty() && pin == info.sha256Fingerprint;
    }
};

int usage() {
    std::fprintf(
        stderr,
        "usage: remotewm-rfb-dump <host> <port> [--seconds N] [--out file.ppm] [--password-stdin] [--user NAME]\n"
        "       [--allow-none] [--trusted-tunnel] [--anon-tls] [--pin SHA256HEX | --insecure-accept-any-cert]\n"
        "       [--native-format] [--encodings 16,5,0] [--tier focused|visible|thumbnail|hidden]\n"
        "       [--apple-auth dh|rsa|off]   (macOS Screen Sharing: --user is the macOS account name)\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3)
        return usage();
    ClientConfig cfg;
    cfg.host = argv[1];
    cfg.port = static_cast<std::uint16_t>(std::atoi(argv[2]));
    int seconds = 3;
    std::string out;
    Events events;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--seconds")
            seconds = std::atoi(next().c_str());
        else if (a == "--out")
            out = next();
        else if (a == "--password-stdin")
            events.passwordStdin = true;
        else if (a == "--user")
            events.username = next();
        else if (a == "--allow-none") {
            cfg.session.policy.allowNone = true;
            cfg.session.policy.allowNoAuthOverTls = true;
        } else if (a == "--trusted-tunnel")
            cfg.session.policy.trustedTunnel = true;
        else if (a == "--anon-tls")
            cfg.session.policy.allowAnonymousTls = true;
        else if (a == "--apple-auth") {
            const std::string m = next();
            if (m != "dh" && m != "rsa" && m != "off")
                return usage();
            cfg.session.policy.allowAppleDh = m != "off";
            cfg.session.policy.allowAppleRsa = m == "rsa";
        } else if (a == "--pin")
            events.pin = next();
        else if (a == "--insecure-accept-any-cert")
            events.trustAny = true;
        else if (a == "--native-format")
            cfg.session.requestCanonicalFormat = false;
        else if (a == "--encodings") {
            std::string list = next();
            std::size_t pos = 0;
            while (pos < list.size()) {
                const std::size_t comma = list.find(',', pos);
                cfg.session.encodings.push_back(std::atoi(list.substr(pos, comma - pos).c_str()));
                if (comma == std::string::npos)
                    break;
                pos = comma + 1;
            }
            for (std::int32_t pseudo :
                 {encoding::Cursor, encoding::DesktopSize, encoding::LastRect, encoding::ExtendedDesktopSize})
                cfg.session.encodings.push_back(pseudo);
        } else if (a == "--tier") {
            const std::string t = next();
            cfg.session.initialTier = t == "visible"     ? VisibilityTier::Visible
                                      : t == "thumbnail" ? VisibilityTier::Thumbnail
                                      : t == "hidden"    ? VisibilityTier::Hidden
                                                         : VisibilityTier::Focused;
        } else
            return usage();
    }
    log::setProcessName("remotewm-rfb-dump");
    MemoryFrameSink sink;
    Client client(cfg, sink, events);
    if (auto st = client.start(); !st) {
        std::fprintf(stderr, "start failed: %s\n", st.error().message.c_str());
        return 1;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < deadline && client.running())
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto state = client.state();
    const auto failure = client.failure();
    const auto caps = client.capabilities();
    const auto stats = client.stats();
    client.stop();
    const auto snap = sink.snapshot();
    std::printf("state=%s\n", toString(state));
    if (failure.kind != FailureKind::None)
        std::printf("failure=%s code=%s message=%s\n", toString(failure.kind), remotewm::toString(failure.error.code),
                    failure.error.message.c_str());
    std::printf("desktop=\"%s\" size=%ux%u protocol=3.%d security=%s encrypted=%d identity_verified=%d\n",
                caps.desktopName.c_str(), caps.width, caps.height, caps.protocolMinor, toString(caps.security),
                caps.encrypted, caps.serverIdentityVerified);
    if (!caps.serverKeySha256.empty())
        std::printf("apple_rsa_host_key_sha256=%s\n", caps.serverKeySha256.c_str());
    std::printf("capabilities: resize=%d cursor=%d clipboard_text=%d audio=%d files=%d\n", caps.resize,
                caps.remoteCursor, caps.clipboardText, caps.audio, caps.files);
    std::printf(
        "stats: frames=%llu rects=%llu raw=%llu copy=%llu rre=%llu hextile=%llu zrle=%llu tight=%llu bytes_in=%llu "
        "bytes_out=%llu requests=%llu\n",
        static_cast<unsigned long long>(stats.frames), static_cast<unsigned long long>(stats.rects),
        static_cast<unsigned long long>(stats.rectsRaw), static_cast<unsigned long long>(stats.rectsCopy),
        static_cast<unsigned long long>(stats.rectsRre), static_cast<unsigned long long>(stats.rectsHextile),
        static_cast<unsigned long long>(stats.rectsZrle), static_cast<unsigned long long>(stats.rectsTight),
        static_cast<unsigned long long>(stats.bytesIn), static_cast<unsigned long long>(stats.bytesOut),
        static_cast<unsigned long long>(stats.updateRequests));
    if (!out.empty() && snap.width > 0) {
        std::ofstream f(out, std::ios::binary);
        f << "P6\n" << snap.width << " " << snap.height << "\n255\n";
        std::string rowbuf(static_cast<std::size_t>(snap.width) * 3, '\0');
        for (std::uint32_t y = 0; y < snap.height; ++y) {
            for (std::uint32_t x = 0; x < snap.width; ++x) {
                const Bgra c = snap.at(x, y);
                rowbuf[x * 3] = static_cast<char>(c >> 16);
                rowbuf[x * 3 + 1] = static_cast<char>(c >> 8);
                rowbuf[x * 3 + 2] = static_cast<char>(c);
            }
            f.write(rowbuf.data(), static_cast<std::streamsize>(rowbuf.size()));
        }
        std::printf("wrote %s\n", out.c_str());
    }
    return failure.kind == FailureKind::None && snap.frames > 0 ? 0 : 1;
}
