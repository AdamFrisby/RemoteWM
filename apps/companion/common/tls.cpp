#include "tls.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>

#ifdef _WIN32
// Winsock: SOCKET handles are carried as int (as OpenSSL's SSL_set_fd does); see net_compat below.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "remotewm/base/posix.h"
#endif

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace remotewm::companion::tls {
namespace {

struct BioDeleter {
    void operator()(BIO* b) const { BIO_free_all(b); }
};
struct X509Deleter {
    void operator()(X509* x) const { X509_free(x); }
};
struct PkeyDeleter {
    void operator()(EVP_PKEY* k) const { EVP_PKEY_free(k); }
};
using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;

std::string bioToString(BIO* b) {
    char* data = nullptr;
    long n = BIO_get_mem_data(b, &data);
    return n > 0 ? std::string(data, static_cast<std::size_t>(n)) : std::string();
}

X509Ptr certFromPem(std::string_view pem) {
    BioPtr b(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    return X509Ptr(b ? PEM_read_bio_X509(b.get(), nullptr, nullptr, nullptr) : nullptr);
}

Result<std::string> fingerprintOf(X509* x) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (X509_digest(x, EVP_sha256(), md, &len) != 1 || len != 32)
        return fail(ErrorCode::Internal, "certificate digest failed");
    return toHex({md, len});
}

int acceptAnyChain(int, X509_STORE_CTX*) {
    return 1;
}  // identity is enforced by fingerprint pinning

// ---- socket portability (POSIX / Winsock) ----
#ifdef _WIN32
using SockLen = int;
using SSizeT = int;
inline SOCKET sk(int fd) {
    return static_cast<SOCKET>(static_cast<unsigned int>(fd));
}
inline int lastSockError() {
    return WSAGetLastError();
}
inline bool sockWouldBlock(int e) {
    return e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAEINPROGRESS;
}
inline void closeFd(int fd) {
    ::closesocket(sk(fd));
}
inline bool setBlocking(int fd, bool blocking) {
    u_long nb = blocking ? 0 : 1;
    return ::ioctlsocket(sk(fd), FIONBIO, &nb) == 0;
}
inline int pollFds(pollfd* fds, unsigned n, int timeoutMs) {
    return ::WSAPoll(fds, n, timeoutMs);
}
inline SSizeT sendNoSignal(int fd, const void* p, std::size_t n) {
    return ::send(sk(fd), static_cast<const char*>(p), static_cast<int>(std::min<std::size_t>(n, 1u << 30)), 0);
}
inline SSizeT recvSome(int fd, void* p, std::size_t n) {
    return ::recv(sk(fd), static_cast<char*>(p), static_cast<int>(std::min<std::size_t>(n, 1u << 30)), 0);
}
constexpr int kErrTimedOut = WSAETIMEDOUT, kErrHostUnreach = WSAEHOSTUNREACH;
std::string errText(int e) {
    return "socket error " + std::to_string(e);
}
#else
using SockLen = socklen_t;
using SSizeT = ssize_t;
inline int lastSockError() {
    return errno;
}
inline bool sockWouldBlock(int e) {
    return e == EAGAIN || e == EWOULDBLOCK || e == EINTR;
}
inline void closeFd(int fd) {
    ::close(fd);
}
inline bool setBlocking(int fd, bool blocking) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)) == 0;
}
inline int pollFds(pollfd* fds, unsigned n, int timeoutMs) {
    return ::poll(fds, n, timeoutMs);
}
inline SSizeT sendNoSignal(int fd, const void* p, std::size_t n) {
    return ::send(fd, p, n, remotewm::posix::kSendNoSignal);
}
inline SSizeT recvSome(int fd, void* p, std::size_t n) {
    return ::recv(fd, p, n, 0);
}
constexpr int kErrTimedOut = ETIMEDOUT, kErrHostUnreach = EHOSTUNREACH;
std::string errText(int e) {
    return std::strerror(e);
}
#endif

void platformInitOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
#ifdef _WIN32
        WSADATA data{};
        (void)WSAStartup(MAKEWORD(2, 2), &data);
#else
        ::signal(SIGPIPE, SIG_IGN);
#endif
    });
}

using Clock = std::chrono::steady_clock;

bool waitForTls(int fd, int error, Clock::time_point deadline) {
    const short events = error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
#ifdef _WIN32
    pollfd p{sk(fd), events, 0};
#else
    pollfd p{fd, events, 0};
#endif
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0)
            return false;
        const int ready =
            pollFds(&p, 1, static_cast<int>(std::min<std::int64_t>(remaining, std::numeric_limits<int>::max())));
        if (ready >= 0)
            return ready > 0 && Clock::now() < deadline;
        if (!sockWouldBlock(lastSockError()))
            return false;
    }
}

bool wantsIo(int error) {
    return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
}

Result<int> tcpConnect(const std::string& host, std::uint16_t port, std::chrono::milliseconds timeout) {
    platformInitOnce();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* list = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list) != 0 || !list)
        return fail(ErrorCode::Unavailable, "cannot resolve companion host");
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int lastErr = kErrHostUnreach;
    int result = -1;
    for (auto* ai = list; ai && result < 0; ai = ai->ai_next) {
#ifdef _WIN32
        const SOCKET raw = ::socket(ai->ai_family, SOCK_STREAM, ai->ai_protocol);
        if (raw == INVALID_SOCKET) {
            lastErr = lastSockError();
            continue;
        }
        const int fd = static_cast<int>(raw);
#else
        const int fd = remotewm::posix::socket(ai->ai_family, SOCK_STREAM, ai->ai_protocol);
        if (fd < 0) {
            lastErr = errno;
            continue;
        }
#endif
        setBlocking(fd, false);
        int err = 0;
#ifdef _WIN32
        if (::connect(sk(fd), ai->ai_addr, static_cast<int>(ai->ai_addrlen)) != 0) {
#else
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
#endif
            const int e = lastSockError();
            if (!sockWouldBlock(e) && e != EINPROGRESS)
                err = e;
            else {
                for (;;) {
                    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                                      std::chrono::steady_clock::now())
                                    .count();
                    if (left <= 0) {
                        err = kErrTimedOut;
                        break;
                    }
#ifdef _WIN32
                    // select() rather than WSAPoll: older WSAPoll never reports a failed connect.
                    fd_set wr, ex;
                    FD_ZERO(&wr);
                    FD_ZERO(&ex);
                    FD_SET(sk(fd), &wr);
                    FD_SET(sk(fd), &ex);
                    timeval tv{static_cast<long>(left / 1000), static_cast<long>((left % 1000) * 1000)};
                    const int n = ::select(0, nullptr, &wr, &ex, &tv);
                    if (n <= 0) {
                        err = n == 0 ? kErrTimedOut : lastSockError();
                        break;
                    }
                    int soErr = 0;
                    int len = sizeof soErr;
                    ::getsockopt(sk(fd), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
                    err = FD_ISSET(sk(fd), &ex) && soErr == 0 ? WSAECONNREFUSED : soErr;
                    break;
#else
                    pollfd p{fd, POLLOUT, 0};
                    int n = ::poll(&p, 1, static_cast<int>(left));
                    if (n < 0 && errno == EINTR)
                        continue;
                    if (n <= 0) {
                        err = n == 0 ? ETIMEDOUT : errno;
                        break;
                    }
                    socklen_t len = sizeof err;
                    ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
                    break;
#endif
                }
            }
        }
        if (err != 0) {
            lastErr = err;
            closeFd(fd);
            continue;
        }
        setBlocking(fd, true);
        result = fd;
    }
    ::freeaddrinfo(list);
    if (result < 0)
        return fail(lastErr == kErrTimedOut ? ErrorCode::Timeout : ErrorCode::Unavailable,
                    std::string("cannot connect to companion: ") + errText(lastErr));
    return result;
}

}  // namespace

std::string toHex(std::span<const std::uint8_t> data) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (auto b : data) {
        out.push_back(d[b >> 4]);
        out.push_back(d[b & 0xF]);
    }
    return out;
}

Result<std::vector<std::uint8_t>> fromHex(std::string_view hex) {
    if (hex.size() % 2)
        return fail(ErrorCode::InvalidArgument, "odd hex length");
    auto v = [](char c) {
        return c >= '0' && c <= '9'   ? c - '0'
               : c >= 'a' && c <= 'f' ? c - 'a' + 10
               : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                      : -1;
    };
    std::vector<std::uint8_t> out(hex.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        int hi = v(hex[2 * i]), lo = v(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return fail(ErrorCode::InvalidArgument, "invalid hex");
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

Bytes32 sha256(std::string_view data) {
    Bytes32 out{};
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), out.data());
    return out;
}

Bytes32 hmacSha256(std::span<const std::uint8_t> key, std::string_view data) {
    Bytes32 out{};
    unsigned int len = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char*>(data.data()),
         data.size(), out.data(), &len);
    return out;
}

bool constantTimeEqual(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

Status randomBytes(std::span<std::uint8_t> out) {
    if (RAND_bytes(out.data(), static_cast<int>(out.size())) != 1)
        return fail(ErrorCode::Internal, "CSPRNG failure");
    return {};
}

std::string normaliseEnrolCode(std::string_view code) {
    std::string out;
    for (char c : code) {
        if (c == '-' || c == ' ' || c == '\n' || c == '\r' || c == '\t')
            continue;  // also CRLF from Windows tools
        out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return out;
}

Bytes32 enrolKeyFromCode(std::string_view code) {
    return sha256("remotewm-companion-enrol-v1" + normaliseEnrolCode(code));
}

Bytes32 enrolProof(const Bytes32& key, std::string_view role, const Bytes32& exporter) {
    std::string msg(role);
    msg.append(reinterpret_cast<const char*>(exporter.data()), exporter.size());
    return hmacSha256(key, msg);
}

Result<Identity> generateIdentity(std::string_view commonName) {
    if (commonName.empty() || commonName.size() > 64)
        return fail(ErrorCode::InvalidArgument, "identity name must be 1..64 chars");
    PkeyPtr key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
    X509Ptr cert(X509_new());
    if (!key || !cert)
        return fail(ErrorCode::Internal, "key generation failed");
    std::uint8_t serial[16];
    if (auto s = randomBytes(serial); !s)
        return std::unexpected(s.error());
    serial[0] &= 0x7F;
    BIGNUM* bn = BN_bin2bn(serial, sizeof serial, nullptr);
    BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(cert.get()));
    BN_free(bn);
    X509_set_version(cert.get(), 2);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()),
                    60L * 60 * 24 * 365 * 20);  // trust is the pin, not the validity period
    X509_set_pubkey(cert.get(), key.get());
    // OpenSSL 4 exposes the certificate's existing subject as read-only.
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
    const std::string cn(commonName);
    if (!name ||
        !X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char*>(cn.c_str()),
                                    -1, -1, 0) ||
        !X509_set_subject_name(cert.get(), name.get()) || !X509_set_issuer_name(cert.get(), name.get()))
        return fail(ErrorCode::Internal, "certificate name setup failed");
    if (X509_sign(cert.get(), key.get(), nullptr) <= 0)
        return fail(ErrorCode::Internal, "certificate signing failed");
    BioPtr cb(BIO_new(BIO_s_mem())), kb(BIO_new(BIO_s_mem()));
    if (!cb || !kb || PEM_write_bio_X509(cb.get(), cert.get()) != 1 ||
        PEM_write_bio_PrivateKey(kb.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
        return fail(ErrorCode::Internal, "PEM encoding failed");
    return Identity{bioToString(cb.get()), bioToString(kb.get())};
}

Result<std::string> fingerprintOfPem(std::string_view pem) {
    auto x = certFromPem(pem);
    if (!x)
        return fail(ErrorCode::InvalidArgument, "not a PEM certificate");
    return fingerprintOf(x.get());
}

Result<std::shared_ptr<Context>> Context::create(const Identity& identity, bool server) {
    platformInitOnce();
    auto ctx = std::shared_ptr<Context>(new Context());
    ctx->ctx_ = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!ctx->ctx_)
        return fail(ErrorCode::Internal, "SSL_CTX_new failed");
    SSL_CTX_set_min_proto_version(ctx->ctx_, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(ctx->ctx_, TLS1_3_VERSION);
    SSL_CTX_set_session_cache_mode(ctx->ctx_, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_num_tickets(ctx->ctx_, 0);
    SSL_CTX_set_verify(ctx->ctx_, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, acceptAnyChain);
    auto cert = certFromPem(identity.certificatePem);
    BioPtr kb(BIO_new_mem_buf(identity.privateKeyPem.data(), static_cast<int>(identity.privateKeyPem.size())));
    PkeyPtr key(kb ? PEM_read_bio_PrivateKey(kb.get(), nullptr, nullptr, nullptr) : nullptr);
    if (!cert || !key)
        return fail(ErrorCode::InvalidArgument, "identity is not a valid PEM certificate/key pair");
    if (SSL_CTX_use_certificate(ctx->ctx_, cert.get()) != 1 || SSL_CTX_use_PrivateKey(ctx->ctx_, key.get()) != 1 ||
        SSL_CTX_check_private_key(ctx->ctx_) != 1)
        return fail(ErrorCode::InvalidArgument, "identity certificate and key do not match");
    return ctx;
}

Context::~Context() {
    if (ctx_)
        SSL_CTX_free(ctx_);
}

Connection::~Connection() {
    if (ssl_) {
        SSL_shutdown(ssl_);
        SSL_free(ssl_);
    }
    if (fd_ >= 0)
        closeFd(fd_);
}

Status Connection::handshake(Context& ctx, bool server, std::chrono::milliseconds timeout) {
    setIoTimeout(timeout);
    if (!setBlocking(fd_, false))
        return fail(ErrorCode::IoError, "cannot make TLS socket non-blocking");
    const int one = 1;
#ifdef _WIN32
    ::setsockopt(sk(fd_), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
#else
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#endif
    ssl_ = SSL_new(ctx.native());
    if (!ssl_ || SSL_set_fd(ssl_, fd_) != 1)
        return fail(ErrorCode::Internal, "SSL setup failed");
    const auto deadline = Clock::now() + ioTimeout_;
    for (;;) {
        ERR_clear_error();
        const int rc = server ? SSL_accept(ssl_) : SSL_connect(ssl_);
        if (rc == 1)
            break;
        const int error = SSL_get_error(ssl_, rc);
        if (!wantsIo(error))
            return fail(ErrorCode::Unauthenticated, "TLS handshake failed");
        if (!waitForTls(fd_, error, deadline))
            return fail(ErrorCode::Timeout, "TLS handshake timed out");
    }
    X509Ptr peer(SSL_get1_peer_certificate(ssl_));
    if (!peer)
        return fail(ErrorCode::Unauthenticated, "peer presented no certificate");
    auto fp = fingerprintOf(peer.get());
    if (!fp)
        return std::unexpected(fp.error());
    peerFingerprint_ = std::move(*fp);
    return {};
}

Result<std::unique_ptr<Connection>> Connection::connect(Context& ctx, const std::string& host, std::uint16_t port,
                                                        std::chrono::milliseconds timeout) {
    auto fd = tcpConnect(host, port, timeout);
    if (!fd)
        return std::unexpected(fd.error());
    std::unique_ptr<Connection> c(new Connection());
    c->fd_ = *fd;
    if (auto s = c->handshake(ctx, false, timeout); !s)
        return std::unexpected(s.error());
    return c;
}

Result<std::unique_ptr<Connection>> Connection::accept(Context& ctx, int fd, std::chrono::milliseconds timeout) {
    std::unique_ptr<Connection> c(new Connection());
    c->fd_ = fd;
    if (auto s = c->handshake(ctx, true, timeout); !s)
        return std::unexpected(s.error());
    return c;
}

Result<Bytes32> Connection::exportKeyingMaterial(std::string_view label, std::string_view context) {
    Bytes32 out{};
    const auto* ctx = reinterpret_cast<const unsigned char*>(context.data());
    if (SSL_export_keying_material(ssl_, out.data(), out.size(), label.data(), label.size(),
                                   context.empty() ? nullptr : ctx, context.size(), context.empty() ? 0 : 1) != 1)
        return fail(ErrorCode::Internal, "TLS exporter failed");
    return out;
}

Status Connection::writeAll(std::span<const std::uint8_t> data) {
    const auto deadline = Clock::now() + ioTimeout_;
    std::size_t off = 0;
    while (off < data.size()) {
        if (Clock::now() >= deadline)
            return fail(ErrorCode::Timeout, "write timed out");
        ERR_clear_error();
        int n = SSL_write(ssl_, data.data() + off, static_cast<int>(data.size() - off));
        if (n <= 0) {
            int e = SSL_get_error(ssl_, n);
            if (wantsIo(e)) {
                if (waitForTls(fd_, e, deadline))
                    continue;
                return fail(ErrorCode::Timeout, "write timed out");
            }
            return fail(ErrorCode::IoError, "TLS write failed");
        }
        off += static_cast<std::size_t>(n);
    }
    return {};
}

Status Connection::readExact(std::span<std::uint8_t> out, Deadline deadline) {
    std::size_t off = 0;
    while (off < out.size()) {
        if (Clock::now() >= deadline)
            return fail(ErrorCode::Timeout, "read timed out");
        ERR_clear_error();
        int n = SSL_read(ssl_, out.data() + off, static_cast<int>(out.size() - off));
        if (n <= 0) {
            int e = SSL_get_error(ssl_, n);
            if (wantsIo(e)) {
                if (waitForTls(fd_, e, deadline))
                    continue;
                return fail(ErrorCode::Timeout, "read timed out");
            }
            if (off == 0 && (e == SSL_ERROR_ZERO_RETURN || e == SSL_ERROR_SYSCALL || e == SSL_ERROR_SSL))
                return fail(ErrorCode::Unavailable, "eof");
            return fail(ErrorCode::IoError, "TLS read failed");
        }
        off += static_cast<std::size_t>(n);
    }
    return {};
}

void Connection::setIoTimeout(std::chrono::milliseconds timeout) {
    ioTimeout_ = std::max(timeout, std::chrono::milliseconds(1));
}

RelayResult Connection::relay(int plainFd, const std::function<bool()>& shouldStop) {
    RelayResult result;
    if (plainFd < 0 || !ssl_ || !setBlocking(fd_, false) || !setBlocking(plainFd, false))
        return result;

    constexpr std::size_t kBuf = 64 * 1024;
    std::vector<std::uint8_t> toPlain(kBuf), toTls(kBuf);
    std::size_t toPlainLen = 0, toPlainOff = 0;  // decrypted bytes waiting for plainFd
    std::size_t toTlsLen = 0, toTlsOff = 0;      // plain bytes waiting for SSL_write
    bool tlsEof = false, plainEof = false, failed = false;
    std::optional<Clock::time_point> drainDeadline;  // set once one side is gone

    for (;;) {
        bool progress = false;
        bool tlsIn = false, tlsOut = false, plainIn = false, plainOut = false;

        if (!tlsEof && toPlainLen == 0) {
            ERR_clear_error();
            const int n = SSL_read(ssl_, toPlain.data(), static_cast<int>(toPlain.size()));
            if (n > 0) {
                toPlainLen = static_cast<std::size_t>(n);
                toPlainOff = 0;
                progress = true;
            } else {
                const int e = SSL_get_error(ssl_, n);
                if (e == SSL_ERROR_WANT_READ)
                    tlsIn = true;
                else if (e == SSL_ERROR_WANT_WRITE)
                    tlsOut = true;
                else {
                    tlsEof = true;  // close_notify, reset, or a protocol error: the stream is over
                    failed = failed || e == SSL_ERROR_SSL;
                    progress = true;
                }
            }
        }
        if (toPlainLen > 0) {
            const SSizeT n = sendNoSignal(plainFd, toPlain.data() + toPlainOff, toPlainLen - toPlainOff);
            if (n > 0) {
                toPlainOff += static_cast<std::size_t>(n);
                result.tlsToPlain += static_cast<std::uint64_t>(n);
                if (toPlainOff == toPlainLen)
                    toPlainLen = toPlainOff = 0;
                progress = true;
            } else if (n < 0 && sockWouldBlock(lastSockError())) {
                plainOut = true;
            } else {
                plainEof = true;  // receiver is gone: nothing more can be delivered
                toPlainLen = toPlainOff = 0;
                toTlsLen = toTlsOff = 0;
                progress = true;
            }
        }
        if (!plainEof && toTlsLen == 0) {
            const SSizeT n = recvSome(plainFd, toTls.data(), toTls.size());
            if (n > 0) {
                toTlsLen = static_cast<std::size_t>(n);
                toTlsOff = 0;
                progress = true;
            } else if (n < 0 && sockWouldBlock(lastSockError())) {
                plainIn = true;
            } else {
                plainEof = true;
                progress = true;
            }
        }
        if (toTlsLen > 0 && !tlsEof) {
            ERR_clear_error();
            // The buffer is stable across retries, as OpenSSL requires for a repeated SSL_write.
            const int n = SSL_write(ssl_, toTls.data() + toTlsOff, static_cast<int>(toTlsLen - toTlsOff));
            if (n > 0) {
                toTlsOff += static_cast<std::size_t>(n);
                result.plainToTls += static_cast<std::uint64_t>(n);
                if (toTlsOff == toTlsLen)
                    toTlsLen = toTlsOff = 0;
                progress = true;
            } else {
                const int e = SSL_get_error(ssl_, n);
                if (e == SSL_ERROR_WANT_WRITE)
                    tlsOut = true;
                else if (e == SSL_ERROR_WANT_READ)
                    tlsIn = true;
                else {
                    tlsEof = true;
                    failed = failed || e == SSL_ERROR_SSL;
                    progress = true;
                }
            }
        }

        // One side gone: finish once what it sent has been delivered (or cannot be).
        if (tlsEof && (toPlainLen == 0 || plainEof)) {
            result.end = failed ? RelayResult::End::Error : RelayResult::End::TlsPeerClosed;
            return result;
        }
        if (plainEof && toTlsLen == 0) {
            result.end = RelayResult::End::PlainClosed;
            return result;
        }
        if (tlsEof || plainEof) {
            if (!drainDeadline)
                drainDeadline = Clock::now() + std::chrono::seconds(2);
            else if (Clock::now() >= *drainDeadline) {
                result.end = tlsEof ? RelayResult::End::TlsPeerClosed : RelayResult::End::PlainClosed;
                return result;
            }
        }
        if (shouldStop && shouldStop()) {
            result.end = RelayResult::End::Stopped;
            return result;
        }
        if (progress)
            continue;

#ifdef _WIN32
        pollfd fds[2] = {{sk(fd_), 0, 0}, {sk(plainFd), 0, 0}};
#else
        pollfd fds[2] = {{fd_, 0, 0}, {plainFd, 0, 0}};
#endif
        if (tlsIn)
            fds[0].events |= POLLIN;
        if (tlsOut)
            fds[0].events |= POLLOUT;
        if (plainIn)
            fds[1].events |= POLLIN;
        if (plainOut)
            fds[1].events |= POLLOUT;
        if (fds[0].events == 0 && fds[1].events == 0) {  // WSAPoll rejects an all-empty set
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        (void)pollFds(fds, 2, 100);
    }
}

Status writeFrame(Connection& c, const std::string& payload) {
    if (payload.size() > kMaxFrame)
        return fail(ErrorCode::ResourceExhausted, "frame too large");
    std::vector<std::uint8_t> buf(4 + payload.size());
    const auto n = static_cast<std::uint32_t>(payload.size());
    buf[0] = static_cast<std::uint8_t>(n >> 24);
    buf[1] = static_cast<std::uint8_t>(n >> 16);
    buf[2] = static_cast<std::uint8_t>(n >> 8);
    buf[3] = static_cast<std::uint8_t>(n);
    std::memcpy(buf.data() + 4, payload.data(), payload.size());
    return c.writeAll(buf);
}

Result<std::string> readFrame(Connection& c) {
    const auto deadline = Clock::now() + c.ioTimeout_;
    std::uint8_t hdr[4];
    if (auto s = c.readExact(hdr, deadline); !s)
        return std::unexpected(s.error());
    const std::uint32_t n =
        (std::uint32_t{hdr[0]} << 24) | (std::uint32_t{hdr[1]} << 16) | (std::uint32_t{hdr[2]} << 8) | hdr[3];
    if (n > kMaxFrame)
        return fail(ErrorCode::ProtocolError, "oversized frame");
    std::string payload(n, '\0');
    if (n > 0) {
        if (auto s = c.readExact({reinterpret_cast<std::uint8_t*>(payload.data()), n}, deadline); !s)
            return fail(s.error().code == ErrorCode::Unavailable ? ErrorCode::ProtocolError : s.error().code,
                        "truncated frame");
    }
    return payload;
}

}  // namespace remotewm::companion::tls
