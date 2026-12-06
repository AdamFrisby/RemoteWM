// Byte-stream transports for the RFB engine: non-blocking TCP and a TLS wrapper (OpenSSL,
// memory BIOs) that can be layered over any ITransport mid-stream (VeNCrypt).
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/rfb/types.h"

namespace remotewm::rfb {

class ITransport {
public:
    virtual ~ITransport() = default;
    // Non-blocking. Returns bytes read; 0 = nothing available now. EOF/errors are failures
    // (ErrorCode::Unavailable for orderly close).
    virtual Result<std::size_t> read(std::span<std::uint8_t> buffer) = 0;
    // Non-blocking, may accept fewer bytes than offered (0 = try again later).
    virtual Result<std::size_t> write(std::span<const std::uint8_t> data) = 0;
    virtual Status flush() { return {}; }              // push internally buffered bytes
    virtual bool wantsWrite() const { return false; }  // has internally buffered output
    virtual int pollFd() const = 0;                    // -1 if not pollable
    virtual bool isLoopbackPeer() const = 0;
    virtual bool isEncrypted() const { return false; }
};

class TcpTransport final : public ITransport {
public:
    static Result<std::unique_ptr<TcpTransport>> connect(const std::string& host, std::uint16_t port,
                                                         std::chrono::milliseconds timeout);
    static std::unique_ptr<TcpTransport> adopt(int fd, bool loopback);
    ~TcpTransport() override;
    Result<std::size_t> read(std::span<std::uint8_t> buffer) override;
    Result<std::size_t> write(std::span<const std::uint8_t> data) override;
    int pollFd() const override { return fd_; }
    bool isLoopbackPeer() const override { return loopback_; }

private:
    TcpTransport(int fd, bool loopback) : fd_(fd), loopback_(loopback) {}
    int fd_ = -1;
    bool loopback_ = false;
};

class TlsTransport final : public ITransport {
public:
    // serverName is used for SNI only; identity is decided by the pin callback (design §15.7).
    static Result<std::unique_ptr<TlsTransport>> wrap(std::unique_ptr<ITransport> inner, TlsMode mode,
                                                      const std::string& serverName = {});
    ~TlsTransport() override;
    Result<std::size_t> read(std::span<std::uint8_t> buffer) override;
    Result<std::size_t> write(std::span<const std::uint8_t> data) override;
    Status flush() override;
    bool wantsWrite() const override { return !pendingOut_.empty() || inner_->wantsWrite(); }
    int pollFd() const override { return inner_->pollFd(); }
    bool isLoopbackPeer() const override { return inner_->isLoopbackPeer(); }
    bool isEncrypted() const override { return handshakeDone_; }

    bool handshakeComplete() const noexcept { return handshakeDone_; }
    CertificateInfo peerInfo() const;  // valid after handshakeComplete()
    std::string cipherName() const;

private:
    struct Impl;
    TlsTransport();
    Status pumpIn();
    Status driveHandshake();
    std::unique_ptr<ITransport> inner_;
    std::unique_ptr<Impl> impl_;
    std::vector<std::uint8_t> pendingOut_;
    bool handshakeDone_ = false;
    TlsMode mode_ = TlsMode::X509;
};

}  // namespace remotewm::rfb
