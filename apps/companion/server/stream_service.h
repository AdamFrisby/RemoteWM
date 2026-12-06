// RemoteWM native stream (ADR 0013) on the endpoint side of the companion protocol: `start_stream` (scope `stream`).
// Shared by remotewm-companion (Linux: one remotewm-stream-host process per session) and remotewm-host (in-process capture).
//
// Keying: the session secret is the TLS exporter of the pinned mTLS connection that carried the request
// (label "EXPORTER-remotewm-stream-v1", context = the controller's 16-byte session id). It is derived here, handed to
// the sender through an inherited pipe (process) or memory (in-process), and wiped; it never touches argv, the
// environment, a file or a log. The sender accepts one client that proves it (bespoke AEAD UDP transport).
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "remotewm/base/result.h"
#include "tls.h"

namespace remotewm::companion {

namespace v1 {
class StartStreamRequest;
class Response;
}  // namespace v1

struct StreamConfig {
    bool enabled = false;
    std::string display;          // Linux: X display (default $DISPLAY of the companion)
    std::string hostPath;         // Linux: remotewm-stream-host (default: next to the running executable)
    std::uint16_t udpPort = 0;    // 0 = ephemeral
    std::string codec = "tiles-zstd";
    int maxSessions = 2;
    std::uint32_t maxFps = 60;
    Status validate() const;
};

struct StreamSessionArgs {
    std::string owner;                       // controller fingerprint (revocation)
    std::array<std::uint8_t, 16> sessionId{};
    std::string codec;                       // validated name, "" = default
    std::uint32_t maxFps = 0;
    tls::Bytes32 secret{};                   // SECRET: wiped by start()
};

struct StreamSessionInfo {
    std::uint16_t udpPort = 0;
    std::uint32_t width = 0, height = 0;
    std::string codec, capture;
};

// One stream sender per session. Implementations are thread-safe (called from connection threads).
class IStreamService {
public:
    virtual ~IStreamService() = default;
    // false + reason when this endpoint cannot stream right now (no display, capture unavailable, disabled).
    virtual bool available(std::string* why) const = 0;
    // Starts a sender listening for exactly one client that proves `args.secret`; returns once it listens.
    // Errors: Unavailable (capture failed / no display), ResourceExhausted (session limit). Wipes args.secret.
    virtual Result<StreamSessionInfo> start(StreamSessionArgs& args) = 0;
    // The controller lost the scope / was revoked: its sessions end now.
    virtual void revokeOwner(const std::string& owner) = 0;
    virtual void stopAll() = 0;
    virtual int activeSessions() const = 0;
};

// Validates the request, derives the session secret from `conn` and starts the sender; fills `resp` (status,
// message, start_stream). `auditDetail` receives metadata only (codec, port), never the secret.
void serveStartStream(const v1::StartStreamRequest& req, tls::Connection& conn, const std::string& owner,
                      IStreamService* service, v1::Response& resp, std::string& auditDetail);

bool validStreamCodecName(const std::string& name) noexcept;

#ifndef _WIN32
// Linux: spawns `remotewm-stream-host --display D --listen 0.0.0.0:PORT --session --psk-fd 3 --ready-fd 4 ...` per
// session (secret through fd 3, "READY <port> <w> <h> <codec> <capture>" back on fd 4), reaps it, and kills the
// sessions of a controller for which `authorised(owner)` turns false (checked every ~2 s).
std::unique_ptr<IStreamService> makeProcessStreamService(StreamConfig config,
                                                         std::function<bool(const std::string& owner)> authorised);
#endif

}  // namespace remotewm::companion
