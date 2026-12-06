// Shared fuzz entry for the RFB server-message parser (design §39.7): version/security
// negotiation, pixel formats, update headers, every decoder, clipboard, resize, cursor and
// partial messages (input is fed in variable-size chunks).
#pragma once
#include <cstddef>
#include <cstdint>

#include "remotewm/base/log.h"
#include "remotewm/rfb/memory_sink.h"
#include "remotewm/rfb/session.h"

namespace remotewm::rfb::fuzz {

struct FuzzEvents : ISessionEvents {
    bool requestCredentials(const CredentialRequest&, Credentials& out) override {
        out.username = "u";
        out.password.assign("password", 8);
        return true;
    }
    bool verifyServerCertificate(const CertificateInfo&) override { return true; }
};

inline int runOne(const std::uint8_t* data, std::size_t size) {
    static const bool quiet =
        (log::setSink([](log::Level, std::string_view, std::string_view, const std::string&) {}), true);
    (void)quiet;
    if (size < 2)
        return 0;
    const unsigned mode = data[0] & 7u;
    const std::size_t chunk = data[1] == 0 ? size : data[1];
    data += 2;
    size -= 2;

    SessionConfig cfg;
    cfg.policy.allowNone = true;
    cfg.policy.allowAnonymousTls = true;
    cfg.policy.allowNoAuthOverTls = true;
    cfg.limits.maxDimension = 512;
    cfg.limits.maxPixels = 512 * 512;
    cfg.limits.maxCompressedBlock = 1u << 20;
    cfg.limits.maxCutTextLength = 1u << 16;
    cfg.requestCanonicalFormat = (data - 2)[0] & 8u;
    MemoryFrameSink sink(/*keepSnapshots*/ false);
    FuzzEvents events;
    Session session(cfg, sink, events);
    const Session::Clock::time_point now{};
    switch (mode) {
        case 0:
        case 1:
            session.start(now, /*loopback*/ mode == 0);
            break;
        case 2:
            (void)session.debugForceRunning(64, 64, PixelFormat::canonical(), now);
            break;
        case 3:
            (void)session.debugForceRunning(70, 33, PixelFormat::rgb565(true), now);
            break;
        case 4:
            (void)session.debugForceRunning(64, 64, PixelFormat::bgr233(), now);
            break;
        case 5: {
            PixelFormat pf;
            pf.bitsPerPixel = 8;
            pf.depth = 8;
            pf.trueColour = false;
            (void)session.debugForceRunning(64, 64, pf, now);
            break;
        }
        case 6: {
            PixelFormat pf;
            pf.bigEndian = true;
            pf.redShift = 24;
            pf.greenShift = 16;
            pf.blueShift = 8;
            (void)session.debugForceRunning(200, 100, pf, now);
            break;
        }
        default:
            (void)session.debugForceRunning(1, 1, PixelFormat::rgb565(false), now);
            break;
    }
    std::size_t off = 0;
    while (off < size) {
        const std::size_t n = chunk < size - off ? chunk : size - off;
        if (!session.feed({data + off, n}, now))
            break;
        off += n;
        if (session.takeTlsRequest()) {
            CertificateInfo cert;
            cert.der = {1, 2, 3};
            cert.sha256Fingerprint = "00";
            if (!session.tlsEstablished(cert, now))
                break;
        }
        session.output().clear();
        (void)session.tick(now);
    }
    // Exercise client-side paths in whatever state we ended up in.
    (void)session.sendKey(0x61, true);
    (void)session.requestDesktopSize(100, 100);
    (void)session.releaseAll();
    return 0;
}

}  // namespace remotewm::rfb::fuzz
