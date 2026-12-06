#include "remotewm/rfb/transport.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cerrno>
#include <cstring>

#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"

namespace remotewm::rfb {

// ------------------------------------------------------------------ TCP

namespace {
bool sockaddrIsLoopback(const sockaddr* sa) {
    if (sa->sa_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        return (ntohl(in->sin_addr.s_addr) >> 24) == 127;
    }
    if (sa->sa_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
        if (IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr))
            return true;
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr))
            return in6->sin6_addr.s6_addr[12] == 127;
    }
    return false;
}
}  // namespace

Result<std::unique_ptr<TcpTransport>> TcpTransport::connect(const std::string& host, std::uint16_t port,
                                                            std::chrono::milliseconds timeout) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    net::startup();
    const std::string service = std::to_string(port);
    if (const int rc = getaddrinfo(host.c_str(), service.c_str(), &hints, &res); rc != 0 || res == nullptr)
        return fail(ErrorCode::Unavailable, std::string("address resolution failed: ") + gai_strerror(rc));
    std::string lastError = "no addresses";
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        const int fd = posix::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol, posix::kNonblock);
        if (fd < 0)
            continue;
        int rc = ::connect(fd, ai->ai_addr, static_cast<net::SockLen>(ai->ai_addrlen));
        int cerr = rc < 0 ? net::lastError() : 0;
        if (rc < 0 && (cerr == EINPROGRESS || net::wouldBlock(cerr))) {
            net::PollFd pfd = net::pollFd(fd, POLLOUT);
            rc = net::poll(&pfd, 1, static_cast<int>(timeout.count()));
            if (rc == 0) {
                lastError = "connect timed out";
                net::closeSocket(fd);
                continue;
            }
            int err = 0;
            net::SockLen len = sizeof(err);
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
            rc = err == 0 && rc > 0 ? 0 : -1;
            if (rc < 0)
                cerr = net::fromNativeError(err);
        }
        if (rc < 0) {
            lastError = net::errorText(cerr);
            net::closeSocket(fd);
            continue;
        }
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef __linux__
        // A path that silently stops delivering ends the connection within ~30-35 s (keepalive when idle,
        // TCP_USER_TIMEOUT for unacknowledged data) so core reconnects instead of showing a frozen "Live" session
        // for as long as TCP retransmits (soak finding, docs/testing/soak.md). Not shorter: TCP's retransmission
        // backoff puts the next retry ~25 s after the start of an outage, and 20 s killed connections that a 15 s
        // blip would otherwise have survived.
        const int idle = 15, interval = 5, count = 4;
        const unsigned userTimeoutMs = 30000;
        ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        ::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &userTimeoutMs, sizeof(userTimeoutMs));
#endif
        const bool loopback = sockaddrIsLoopback(ai->ai_addr);
        freeaddrinfo(res);
        return std::unique_ptr<TcpTransport>(new TcpTransport(fd, loopback));
    }
    freeaddrinfo(res);
    return fail(ErrorCode::Unavailable, "connect failed: " + lastError);
}

std::unique_ptr<TcpTransport> TcpTransport::adopt(int fd, bool loopback) {
    net::setNonBlocking(fd, true);
    return std::unique_ptr<TcpTransport>(new TcpTransport(fd, loopback));
}

TcpTransport::~TcpTransport() {
    if (fd_ >= 0)
        net::closeSocket(fd_);
}

Result<std::size_t> TcpTransport::read(std::span<std::uint8_t> buffer) {
    for (;;) {
        const long n = net::recvSome(fd_, buffer.data(), buffer.size());
        if (n > 0)
            return static_cast<std::size_t>(n);
        if (n == 0)
            return fail(ErrorCode::Unavailable, "connection closed by server");
        const int err = net::lastError();
        if (err == EINTR)
            continue;
        if (net::wouldBlock(err))
            return std::size_t{0};
        return fail(ErrorCode::IoError, std::string("recv: ") + net::errorText(err));
    }
}

Result<std::size_t> TcpTransport::write(std::span<const std::uint8_t> data) {
    for (;;) {
        const long n = net::sendSome(fd_, data.data(), data.size());
        if (n >= 0)
            return static_cast<std::size_t>(n);
        const int err = net::lastError();
        if (err == EINTR)
            continue;
        if (net::wouldBlock(err))
            return std::size_t{0};
        return fail(ErrorCode::IoError, std::string("send: ") + net::errorText(err));
    }
}

// ------------------------------------------------------------------ TLS

struct TlsTransport::Impl {
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    BIO* rbio = nullptr;  // owned by ssl
    BIO* wbio = nullptr;  // owned by ssl
    ~Impl() {
        if (ssl)
            SSL_free(ssl);
        if (ctx)
            SSL_CTX_free(ctx);
    }
};

namespace {
std::string sslError(const char* what) {
    char buf[256] = "unknown";
    const unsigned long e = ERR_get_error();
    if (e != 0)
        ERR_error_string_n(e, buf, sizeof(buf));
    ERR_clear_error();
    return std::string(what) + ": " + buf;
}
}  // namespace

TlsTransport::TlsTransport() : impl_(std::make_unique<Impl>()) {}
TlsTransport::~TlsTransport() = default;

Result<std::unique_ptr<TlsTransport>> TlsTransport::wrap(std::unique_ptr<ITransport> inner, TlsMode mode,
                                                         const std::string& serverName) {
    std::unique_ptr<TlsTransport> t(new TlsTransport());
    t->inner_ = std::move(inner);
    t->mode_ = mode;
    auto& im = *t->impl_;
    im.ctx = SSL_CTX_new(TLS_client_method());
    if (!im.ctx)
        return fail(ErrorCode::Internal, sslError("SSL_CTX_new"));
    SSL_CTX_set_min_proto_version(im.ctx, TLS1_2_VERSION);
    // Identity is decided by certificate pinning in the session layer, not the web PKI.
    SSL_CTX_set_verify(im.ctx, SSL_VERIFY_NONE, nullptr);
    if (mode == TlsMode::Anonymous) {
        // VeNCrypt "TLS*" subtypes use anonymous (EC)DH: encryption without server identity.
        SSL_CTX_set_max_proto_version(im.ctx, TLS1_2_VERSION);
        if (SSL_CTX_set_cipher_list(im.ctx, "aNULL:@SECLEVEL=0") != 1)
            return fail(ErrorCode::Unsupported, sslError("anonymous TLS cipher suites unavailable"));
    } else {
        SSL_CTX_set_default_verify_paths(im.ctx);
    }
    im.ssl = SSL_new(im.ctx);
    if (!im.ssl)
        return fail(ErrorCode::Internal, sslError("SSL_new"));
    im.rbio = BIO_new(BIO_s_mem());
    im.wbio = BIO_new(BIO_s_mem());
    SSL_set_bio(im.ssl, im.rbio, im.wbio);
    SSL_set_connect_state(im.ssl);
    if (!serverName.empty() && mode == TlsMode::X509)
        SSL_set_tlsext_host_name(im.ssl, serverName.c_str());
    if (auto st = t->driveHandshake(); !st)
        return std::unexpected(st.error());
    return t;
}

Status TlsTransport::flush() {
    auto& im = *impl_;
    for (;;) {
        if (pendingOut_.empty()) {
            const std::size_t pending = BIO_ctrl_pending(im.wbio);
            if (pending == 0)
                break;
            pendingOut_.resize(pending);
            const int n = BIO_read(im.wbio, pendingOut_.data(), static_cast<int>(pending));
            if (n <= 0) {
                pendingOut_.clear();
                break;
            }
            pendingOut_.resize(static_cast<std::size_t>(n));
        }
        auto w = inner_->write(pendingOut_);
        if (!w)
            return std::unexpected(w.error());
        if (*w == 0)
            break;
        pendingOut_.erase(pendingOut_.begin(), pendingOut_.begin() + static_cast<std::ptrdiff_t>(*w));
        if (!pendingOut_.empty())
            break;
    }
    return inner_->flush();
}

Status TlsTransport::pumpIn() {
    std::uint8_t buf[16384];
    auto n = inner_->read(buf);
    if (!n)
        return std::unexpected(n.error());
    if (*n > 0)
        BIO_write(impl_->rbio, buf, static_cast<int>(*n));
    return {};
}

Status TlsTransport::driveHandshake() {
    if (handshakeDone_)
        return {};
    const int rc = SSL_do_handshake(impl_->ssl);
    if (rc == 1)
        handshakeDone_ = true;
    else {
        const int err = SSL_get_error(impl_->ssl, rc);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            (void)flush();
            return fail(ErrorCode::ProtocolError, sslError("TLS handshake failed"));
        }
    }
    return flush();
}

Result<std::size_t> TlsTransport::read(std::span<std::uint8_t> buffer) {
    Status pumped = pumpIn();
    if (!handshakeDone_) {
        if (auto st = driveHandshake(); !st)
            return std::unexpected(st.error());
        if (!handshakeDone_) {
            if (!pumped)
                return std::unexpected(pumped.error());
            return std::size_t{0};
        }
    }
    const int n = SSL_read(impl_->ssl, buffer.data(), static_cast<int>(std::min<std::size_t>(buffer.size(), 1 << 30)));
    if (auto st = flush(); !st)
        return std::unexpected(st.error());
    if (n > 0)
        return static_cast<std::size_t>(n);
    const int err = SSL_get_error(impl_->ssl, n);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        ERR_clear_error();
        if (!pumped)
            return std::unexpected(pumped.error());
        return std::size_t{0};
    }
    if (err == SSL_ERROR_ZERO_RETURN)
        return fail(ErrorCode::Unavailable, "TLS connection closed by server");
    if (!pumped)
        return std::unexpected(pumped.error());
    return fail(ErrorCode::ProtocolError, sslError("TLS read failed"));
}

Result<std::size_t> TlsTransport::write(std::span<const std::uint8_t> data) {
    if (!handshakeDone_ || data.empty())
        return std::size_t{0};
    if (pendingOut_.size() > (1u << 20)) {  // back-pressure
        if (auto st = flush(); !st)
            return std::unexpected(st.error());
        if (pendingOut_.size() > (1u << 20))
            return std::size_t{0};
    }
    const int n = SSL_write(impl_->ssl, data.data(), static_cast<int>(std::min<std::size_t>(data.size(), 1 << 20)));
    if (n <= 0) {
        const int err = SSL_get_error(impl_->ssl, n);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            ERR_clear_error();
            return std::size_t{0};
        }
        return fail(ErrorCode::IoError, sslError("TLS write failed"));
    }
    if (auto st = flush(); !st)
        return std::unexpected(st.error());
    return static_cast<std::size_t>(n);
}

std::string TlsTransport::cipherName() const {
    const char* c = handshakeDone_ ? SSL_get_cipher_name(impl_->ssl) : nullptr;
    return c ? c : "";
}

CertificateInfo TlsTransport::peerInfo() const {
    CertificateInfo info;
    if (!handshakeDone_)
        return info;
    X509* cert = SSL_get1_peer_certificate(impl_->ssl);
    if (!cert) {
        info.anonymous = true;
        return info;
    }
    unsigned char* der = nullptr;
    const int len = i2d_X509(cert, &der);
    if (len > 0 && der) {
        info.der.assign(der, der + len);
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int mdLen = 0;
        if (EVP_Digest(der, static_cast<std::size_t>(len), md, &mdLen, EVP_sha256(), nullptr) == 1) {
            static const char* hex = "0123456789abcdef";
            for (unsigned i = 0; i < mdLen; ++i) {
                info.sha256Fingerprint.push_back(hex[md[i] >> 4]);
                info.sha256Fingerprint.push_back(hex[md[i] & 15]);
            }
        }
        OPENSSL_free(der);
    }
    char name[512];
    if (X509_NAME_oneline(X509_get_subject_name(cert), name, sizeof(name)))
        info.subject = name;
    if (X509_NAME_oneline(X509_get_issuer_name(cert), name, sizeof(name)))
        info.issuer = name;
    info.chainTrustedBySystem = SSL_get_verify_result(impl_->ssl) == X509_V_OK;
    X509_free(cert);
    return info;
}

}  // namespace remotewm::rfb
