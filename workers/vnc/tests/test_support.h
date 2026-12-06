#pragma once
#include <zlib.h>

#include <cstdint>
#include <string>
#include <vector>

#include "remotewm/rfb/memory_sink.h"
#include "remotewm/rfb/session.h"

namespace remotewm::rfb::test {

struct Bytes : std::vector<std::uint8_t> {
    Bytes& u8(unsigned v) {
        push_back(static_cast<std::uint8_t>(v));
        return *this;
    }
    Bytes& u16(unsigned v) { return u8(v >> 8).u8(v); }
    Bytes& u32(std::uint32_t v) { return u16(v >> 16).u16(v & 0xFFFF); }
    Bytes& raw(const std::vector<std::uint8_t>& b) {
        insert(end(), b.begin(), b.end());
        return *this;
    }
    Bytes& str(const std::string& s) {
        insert(end(), s.begin(), s.end());
        return *this;
    }
    // canonical wire pixel (BGRX little-endian) from 0xRRGGBB
    Bytes& px(std::uint32_t rgb) { return u8(rgb).u8(rgb >> 8).u8(rgb >> 16).u8(0); }
    Bytes& cpx(std::uint32_t rgb) { return u8(rgb).u8(rgb >> 8).u8(rgb >> 16); }  // ZRLE CPIXEL
    Bytes& tpx(std::uint32_t rgb) { return u8(rgb >> 16).u8(rgb >> 8).u8(rgb); }  // Tight TPIXEL
    Bytes& update(unsigned nrects) { return u8(0).u8(0).u16(nrects); }
    Bytes& rect(unsigned x, unsigned y, unsigned w, unsigned h, std::int32_t enc) {
        return u16(x).u16(y).u16(w).u16(h).u32(static_cast<std::uint32_t>(enc));
    }
};

struct ZStream {
    z_stream z{};
    ZStream() { deflateInit(&z, 6); }
    ~ZStream() { deflateEnd(&z); }
    std::vector<std::uint8_t> deflateSync(const std::vector<std::uint8_t>& in) {
        std::vector<std::uint8_t> out(deflateBound(&z, static_cast<uLong>(in.size())) + 64);
        z.next_in = const_cast<Bytef*>(in.data());
        z.avail_in = static_cast<uInt>(in.size());
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        deflate(&z, Z_SYNC_FLUSH);
        out.resize(out.size() - z.avail_out);
        return out;
    }
};

struct RecordingEvents : ISessionEvents {
    std::vector<SessionState> states;
    Failure lastFailure;
    Capabilities caps;
    std::string password;
    std::string username;
    bool provideCredentials = true;
    bool acceptCertificate = true;
    int credentialRequests = 0, certChecks = 0;
    std::string fingerprint;
    std::vector<std::pair<bool, std::uint16_t>> resizeResults;
    void stateChanged(SessionState s, const Failure* f) override {
        states.push_back(s);
        if (f)
            lastFailure = *f;
    }
    void capabilitiesChanged(const Capabilities& c) override { caps = c; }
    bool requestCredentials(const CredentialRequest&, Credentials& out) override {
        ++credentialRequests;
        if (!provideCredentials)
            return false;
        out.username = username;
        out.password.assign(password.data(), password.size());
        return true;
    }
    bool verifyServerCertificate(const CertificateInfo& info) override {
        ++certChecks;
        fingerprint = info.sha256Fingerprint;
        return acceptCertificate;
    }
    void desktopResizeResult(bool ok, std::uint16_t status) override { resizeResults.emplace_back(ok, status); }
    std::vector<DesktopSizeOutcome> outcomes;
    void desktopSizeRequestSettled(const DesktopSizeOutcome& o) override { outcomes.push_back(o); }
};

// A Session already in Running state with a w x h framebuffer.
struct Harness {
    MemoryFrameSink sink;
    RecordingEvents events;
    Session session;
    Session::Clock::time_point now{};
    explicit Harness(unsigned w = 8, unsigned h = 8, PixelFormat pf = PixelFormat::canonical(), SessionConfig cfg = {})
        : session(cfg, sink, events) {
        (void)session.debugForceRunning(static_cast<std::uint16_t>(w), static_cast<std::uint16_t>(h), pf, now);
        session.output().clear();
    }
    Status feed(const std::vector<std::uint8_t>& b) { return session.feed(b, now); }
    Status feedByteWise(const std::vector<std::uint8_t>& b) {
        for (std::uint8_t c : b)
            if (auto st = session.feed({&c, 1}, now); !st)
                return st;
        return {};
    }
    Bgra at(unsigned x, unsigned y) {
        const auto s = sink.snapshot();
        return s.at(x, y);
    }
};

inline constexpr Bgra A = 0xFF000000u;

}  // namespace remotewm::rfb::test
