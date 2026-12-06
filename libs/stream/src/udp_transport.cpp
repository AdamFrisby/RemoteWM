#include "remotewm/stream/udp_transport.h"

#include <sodium.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <mswsock.h>  // SIO_UDP_CONNRESET
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {
namespace {

constexpr std::uint8_t kKindClientHello = 0xA1, kKindServerHello = 0xA2, kKindData = 0xD0;
constexpr std::uint32_t kHelloMagic = 0x484D5752;  // "RWMH"
constexpr std::size_t kClientBody = 72, kServerBody = 80, kMac = 32, kHelloPadded = 1200;
constexpr std::size_t kDataHeader = 16, kTag = 16;
constexpr std::uint8_t kAeadAesGcm = 1, kAeadChaCha = 2;
constexpr std::size_t kMaxDatagram = kDataHeader + kMaxMessageBytes + kTag;

void put32(std::uint8_t* p, std::uint32_t v) {
    std::memcpy(p, &v, 4);
}
void put64(std::uint8_t* p, std::uint64_t v) {
    std::memcpy(p, &v, 8);
}
std::uint32_t get32(const std::uint8_t* p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
std::uint64_t get64(const std::uint8_t* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

#ifdef _WIN32
// Winsock: the socket is a SOCKET stored in an int (Windows handles fit in 32 bits); errors via WSAGetLastError.
using socklen_t = int;
int closeFd(int fd) {
    return ::closesocket(static_cast<SOCKET>(fd));
}
int lastSocketError() {
    return ::WSAGetLastError();
}
bool wouldBlockOrFull(int e) {
    return e == WSAEWOULDBLOCK || e == WSAENOBUFS;
}
std::string socketErrorText(int e) {
    return "winsock error " + std::to_string(e);
}
bool winsockReady() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA d{};
        ok = ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
    });
    return ok;
}
#else
int closeFd(int fd) {
    return ::close(fd);
}
int lastSocketError() {
    return errno;
}
bool wouldBlockOrFull(int e) {
    return e == EAGAIN || e == ENOBUFS;
}
std::string socketErrorText(int e) {
    return std::strerror(e);
}
#endif

remotewm::Status sodiumReady() {
    if (sodium_init() < 0)
        return fail(ErrorCode::Internal, "libsodium init failed");
    return {};
}

Result<int> makeSocket() {
#ifdef _WIN32
    if (!winsockReady())
        return fail(ErrorCode::IoError, "WSAStartup failed");
    const SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
        return fail(ErrorCode::IoError, "socket: " + socketErrorText(lastSocketError()));
    const int fd = static_cast<int>(s);
    u_long nb = 1;
    ::ioctlsocket(s, FIONBIO, &nb);
    // An ICMP port-unreachable must not turn the next recvfrom() into WSAECONNRESET (the peer may restart).
    BOOL noReset = FALSE;
    DWORD ret = 0;
    ::WSAIoctl(s, SIO_UDP_CONNRESET, &noReset, sizeof noReset, nullptr, 0, &ret, nullptr, nullptr);
#else
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return fail(ErrorCode::IoError, std::string("socket: ") + std::strerror(errno));
#endif
    int buf = 8 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
    int tos = 0xB8;  // DSCP EF: low-latency class (honoured on managed LANs / Wi-Fi WMM voice/video queues)
    ::setsockopt(fd, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof tos);
    return fd;
}

Result<sockaddr_in> resolve(const std::string& host, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res); rc != 0 || !res)
        return fail(ErrorCode::NotFound, std::string("resolve ") + host + ": " + gai_strerror(rc));
    sockaddr_in a{};
    std::memcpy(&a, res->ai_addr, sizeof a);
    ::freeaddrinfo(res);
    a.sin_port = htons(port);
    return a;
}

bool sameAddr(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

}  // namespace

struct UdpTransport::Keys {
    std::array<std::uint8_t, 32> psk{}, hsKey{}, tx{}, rx{};
    std::array<std::uint8_t, 32> esk{}, epk{};
    std::array<std::uint8_t, 32> nonce{};
    crypto_aead_aes256gcm_state txAes{}, rxAes{};
    ~Keys() { sodium_memzero(this, sizeof *this); }
};

UdpTransport::~UdpTransport() {
    if (fd_ >= 0)
        closeFd(fd_);
}

std::uint16_t UdpTransport::localPort() const {
    sockaddr_in a{};
    socklen_t len = sizeof a;
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len) != 0)
        return 0;
    return ntohs(a.sin_port);
}

static void deriveHsKey(UdpTransport::Keys& k) {
    static constexpr char label[] = "remotewm-stream-v1 handshake";
    crypto_generichash(k.hsKey.data(), 32, reinterpret_cast<const unsigned char*>(label), sizeof label - 1,
                       k.psk.data(), 32);
}

Result<std::unique_ptr<UdpTransport>> UdpTransport::listen(const std::string& bindAddress, std::uint16_t port,
                                                           std::span<const std::uint8_t> psk, UdpOptions options) {
    if (auto s = sodiumReady(); !s)
        return std::unexpected(s.error());
    if (psk.size() != 32)
        return fail(ErrorCode::InvalidArgument, "PSK must be 32 bytes");
    auto fd = makeSocket();
    if (!fd)
        return std::unexpected(fd.error());
    std::unique_ptr<UdpTransport> t(new UdpTransport());
    t->fd_ = *fd;
    t->server_ = true;
    t->options_ = options;
    t->keys_ = std::make_unique<Keys>();
    std::memcpy(t->keys_->psk.data(), psk.data(), 32);
    deriveHsKey(*t->keys_);
    auto addr = resolve(bindAddress.empty() ? "0.0.0.0" : bindAddress, port);
    if (!addr)
        return std::unexpected(addr.error());
    if (::bind(t->fd_, reinterpret_cast<const sockaddr*>(&*addr), sizeof *addr) != 0)
        return fail(ErrorCode::IoError, "bind: " + socketErrorText(lastSocketError()));
    return t;
}

Result<std::unique_ptr<UdpTransport>> UdpTransport::connect(const std::string& host, std::uint16_t port,
                                                            std::span<const std::uint8_t> psk, UdpOptions options) {
    if (auto s = sodiumReady(); !s)
        return std::unexpected(s.error());
    if (psk.size() != 32)
        return fail(ErrorCode::InvalidArgument, "PSK must be 32 bytes");
    auto fd = makeSocket();
    if (!fd)
        return std::unexpected(fd.error());
    std::unique_ptr<UdpTransport> t(new UdpTransport());
    t->fd_ = *fd;
    t->options_ = options;
    t->keys_ = std::make_unique<Keys>();
    std::memcpy(t->keys_->psk.data(), psk.data(), 32);
    deriveHsKey(*t->keys_);
    auto addr = resolve(host, port);
    if (!addr)
        return std::unexpected(addr.error());
    t->peer_ = *addr;
    t->havePeer_ = true;
    crypto_box_keypair(t->keys_->epk.data(), t->keys_->esk.data());
    randombytes_buf(t->keys_->nonce.data(), 32);
    // ClientHello: kind | magic ver role aead 0 | epk | nonce | mac | zero padding (anti-amplification: the reply
    // is smaller than the request).
    auto& h = t->clientHello_;
    h.assign(kHelloPadded, 0);
    h[0] = kKindClientHello;
    put32(&h[1], kHelloMagic);
    h[5] = 1;
    h[6] = 1;
    h[7] = static_cast<std::uint8_t>(kAeadChaCha |
                                     (options.allowAesGcm && crypto_aead_aes256gcm_is_available() ? kAeadAesGcm : 0));
    std::memcpy(&h[9], t->keys_->epk.data(), 32);
    std::memcpy(&h[41], t->keys_->nonce.data(), 32);
    crypto_generichash(&h[1 + kClientBody], kMac, &h[1], kClientBody, t->keys_->hsKey.data(), 32);
    t->sendClientHello();
    return t;
}

void UdpTransport::sendClientHello() {
    sendRaw(clientHello_);
    nextHelloNs_ = nowNs() + 200'000'000ull;
}

void UdpTransport::sendRaw(std::span<const std::uint8_t> d) {
    if (!havePeer_)
        return;
    const auto n = ::sendto(fd_, reinterpret_cast<const char*>(d.data()), static_cast<int>(d.size()), 0,
                            reinterpret_cast<const sockaddr*>(&peer_), sizeof peer_);
    if (static_cast<long long>(n) == static_cast<long long>(d.size())) {
        stats_.bytesSent += d.size();
        ++stats_.datagramsSent;
    }
}

std::string UdpTransport::describe() const {
    return std::string("udp/") + (aesgcm_ ? "aes256gcm" : "chacha20poly1305") + (server_ ? " server" : " client");
}

static bool deriveSessionKeys(UdpTransport::Keys& k, std::span<const std::uint8_t> peerEpk,
                              std::span<const std::uint8_t> clientBody, std::span<const std::uint8_t> serverBody,
                              bool server) {
    std::array<std::uint8_t, 32> shared{};
    if (crypto_scalarmult(shared.data(), k.esk.data(), peerEpk.data()) != 0)
        return false;  // low-order point
    crypto_generichash_state st;
    static constexpr char label[] = "remotewm-stream-v1 keys";
    crypto_generichash_init(&st, k.psk.data(), 32, 64);
    crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(label), sizeof label - 1);
    crypto_generichash_update(&st, shared.data(), 32);
    crypto_generichash_update(&st, clientBody.data(), clientBody.size());
    crypto_generichash_update(&st, serverBody.data(), serverBody.size());
    std::array<std::uint8_t, 64> okm{};
    crypto_generichash_final(&st, okm.data(), 64);
    std::memcpy((server ? k.rx : k.tx).data(), okm.data(), 32);       // client -> server
    std::memcpy((server ? k.tx : k.rx).data(), okm.data() + 32, 32);  // server -> client
    sodium_memzero(shared.data(), 32);
    sodium_memzero(okm.data(), 64);
    sodium_memzero(k.esk.data(), 32);  // forward secrecy: the ephemeral secret is gone once keys exist
    crypto_aead_aes256gcm_beforenm(&k.txAes, k.tx.data());
    crypto_aead_aes256gcm_beforenm(&k.rxAes, k.rx.data());
    return true;
}

void UdpTransport::handleClientHello(std::span<const std::uint8_t> d, const sockaddr_in& from) {
    if (d.size() != kHelloPadded || get32(&d[1]) != kHelloMagic || d[5] != 1 || d[6] != 1) {
        ++stats_.rejected;
        return;
    }
    std::array<std::uint8_t, kMac> mac{};
    crypto_generichash(mac.data(), kMac, &d[1], kClientBody, keys_->hsKey.data(), 32);
    if (sodium_memcmp(mac.data(), &d[1 + kClientBody], kMac) != 0) {
        ++stats_.rejected;
        return;
    }
    std::array<std::uint8_t, 32> cnonce{};
    std::memcpy(cnonce.data(), &d[41], 32);
    // Retransmitted hello of the current session: resend the cached reply.
    if (established_ && !clientHello_.empty() &&
        std::memcmp(clientHello_.data(), d.data(), 1 + kClientBody + kMac) == 0) {
        if (sameAddr(from, peer_))
            sendRaw(serverHello_);
        return;
    }
    // A fresh hello replaces a session only if that session has gone quiet; a replayed hello is refused.
    if (std::find(seenClientNonces_.begin(), seenClientNonces_.end(), cnonce) != seenClientNonces_.end()) {
        ++stats_.rejected;
        return;
    }
    if (established_ && nowNs() - lastRxNs_ < 1'000'000'000ull) {
        ++stats_.rejected;
        return;
    }
    seenClientNonces_.push_back(cnonce);
    if (seenClientNonces_.size() > 256)
        seenClientNonces_.pop_front();

    const std::uint8_t offered = d[7];
    aesgcm_ = options_.allowAesGcm && (offered & kAeadAesGcm) && crypto_aead_aes256gcm_is_available();
    if (!aesgcm_ && !(offered & kAeadChaCha)) {
        ++stats_.rejected;
        return;
    }
    crypto_box_keypair(keys_->epk.data(), keys_->esk.data());
    randombytes_buf(keys_->nonce.data(), 32);
    connId_ = randombytes_random() | 1u;
    std::vector<std::uint8_t> sh(1 + kServerBody + kMac, 0);
    sh[0] = kKindServerHello;
    put32(&sh[1], kHelloMagic);
    sh[5] = 1;
    sh[6] = 2;
    sh[7] = aesgcm_ ? kAeadAesGcm : kAeadChaCha;
    put32(&sh[9], connId_);
    std::memcpy(&sh[13], keys_->epk.data(), 32);
    std::memcpy(&sh[45], keys_->nonce.data(), 32);
    crypto_generichash_state st;
    crypto_generichash_init(&st, keys_->hsKey.data(), 32, kMac);
    crypto_generichash_update(&st, &d[1], kClientBody + kMac);
    crypto_generichash_update(&st, &sh[1], kServerBody);
    crypto_generichash_final(&st, &sh[1 + kServerBody], kMac);
    if (!deriveSessionKeys(*keys_, d.subspan(9, 32), d.subspan(1, kClientBody),
                           std::span<const std::uint8_t>(&sh[1], kServerBody), true)) {
        ++stats_.rejected;
        return;
    }
    clientHello_.assign(d.begin(), d.begin() + 1 + kClientBody + kMac);
    serverHello_ = std::move(sh);
    peer_ = from;
    havePeer_ = true;
    txCounter_ = 0;
    rxHighest_ = 0;
    rxWindow_.fill(0);
    videoQueue_.clear();
    established_ = true;
    lastRxNs_ = nowNs();
    sendRaw(serverHello_);
}

void UdpTransport::handleServerHello(std::span<const std::uint8_t> d) {
    if (established_)
        return;  // duplicate reply
    if (d.size() != 1 + kServerBody + kMac || get32(&d[1]) != kHelloMagic || d[5] != 1 || d[6] != 2) {
        ++stats_.rejected;
        return;
    }
    std::array<std::uint8_t, kMac> mac{};
    crypto_generichash_state st;
    crypto_generichash_init(&st, keys_->hsKey.data(), 32, kMac);
    crypto_generichash_update(&st, &clientHello_[1], kClientBody + kMac);
    crypto_generichash_update(&st, &d[1], kServerBody);
    crypto_generichash_final(&st, mac.data(), kMac);
    if (sodium_memcmp(mac.data(), &d[1 + kServerBody], kMac) != 0) {
        ++stats_.rejected;
        return;
    }
    const std::uint8_t chosen = d[7];
    if (chosen != kAeadChaCha && !(chosen == kAeadAesGcm && (clientHello_[7] & kAeadAesGcm))) {
        ++stats_.rejected;
        return;
    }
    aesgcm_ = chosen == kAeadAesGcm;
    connId_ = get32(&d[9]);
    if (!deriveSessionKeys(*keys_, d.subspan(13, 32), std::span<const std::uint8_t>(&clientHello_[1], kClientBody),
                           d.subspan(1, kServerBody), false)) {
        ++stats_.rejected;
        return;
    }
    established_ = true;
    lastRxNs_ = nowNs();
}

bool UdpTransport::replayCheck(std::uint64_t c) {
    // Window of 1024 counters below rxHighest_. Called only after successful authentication.
    if (c > rxHighest_) {
        const std::uint64_t shift = c - rxHighest_;
        if (shift >= 1024)
            rxWindow_.fill(0);
        else
            for (std::uint64_t s = 0; s < shift;
                 ++s) {  // shift the bitmap left by one, `shift` times (cheap: shift is small)
                std::uint64_t carry = 0;
                for (auto& w : rxWindow_) {
                    const std::uint64_t nc = w >> 63;
                    w = (w << 1) | carry;
                    carry = nc;
                }
            }
        rxWindow_[0] |= 1;  // bit 0 == rxHighest_ (new)
        rxHighest_ = c;
        return true;
    }
    const std::uint64_t back = rxHighest_ - c;
    if (back >= 1024)
        return false;
    auto& w = rxWindow_[back / 64];
    const std::uint64_t bit = 1ull << (back % 64);
    if (w & bit)
        return false;
    w |= bit;
    return true;
}

void UdpTransport::handleDatagram(std::span<const std::uint8_t> d, const sockaddr_in& from) {
    stats_.bytesReceived += d.size();
    ++stats_.datagramsReceived;
    if (d.empty())
        return;
    if (d[0] == kKindClientHello) {
        if (server_)
            handleClientHello(d, from);
        return;
    }
    if (d[0] == kKindServerHello) {
        if (!server_ && sameAddr(from, peer_))
            handleServerHello(d);
        return;
    }
    if (d[0] != kKindData || !established_ || !sameAddr(from, peer_)) {
        ++stats_.rejected;
        return;
    }
    if (d.size() < kDataHeader + kTag + 1 || d.size() > kMaxDatagram || d[1] || d[2] || d[3] ||
        get32(&d[4]) != connId_) {
        ++stats_.rejected;
        return;
    }
    const std::uint64_t counter = get64(&d[8]);
    std::array<std::uint8_t, 12> nonce{};
    put32(nonce.data(), server_ ? 0u : 1u);  // direction of the SENDER: 0 = client->server
    put64(nonce.data() + 4, counter);
    std::array<std::uint8_t, kMaxMessageBytes> plain{};
    unsigned long long plen = 0;
    const int rc = aesgcm_ ? crypto_aead_aes256gcm_decrypt_afternm(plain.data(), &plen, nullptr, &d[kDataHeader],
                                                                   d.size() - kDataHeader, d.data(), kDataHeader,
                                                                   nonce.data(), &keys_->rxAes)
                           : crypto_aead_chacha20poly1305_ietf_decrypt(plain.data(), &plen, nullptr, &d[kDataHeader],
                                                                       d.size() - kDataHeader, d.data(), kDataHeader,
                                                                       nonce.data(), keys_->rx.data());
    if (rc != 0 || !replayCheck(counter)) {
        ++stats_.rejected;
        return;
    }
    lastRxNs_ = nowNs();
    deliver(std::span<const std::uint8_t>(plain.data(), plen));
}

#ifdef _WIN32
void UdpTransport::onReadable() {
    static thread_local std::array<std::uint8_t, 1500> buf;
    for (int i = 0; i < 256; ++i) {
        sockaddr_in from{};
        int len = sizeof from;
        const int n = ::recvfrom(static_cast<SOCKET>(fd_), reinterpret_cast<char*>(buf.data()),
                                 static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n < 0) {
            if (lastSocketError() == WSAEMSGSIZE) {
                ++stats_.rejected;
                continue;
            }
            return;  // WSAEWOULDBLOCK (drained) or an error: poll again
        }
        handleDatagram(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)), from);
    }
}
#else
void UdpTransport::onReadable() {
    constexpr int kBatch = 64;
    static thread_local std::array<std::array<std::uint8_t, 1500>, kBatch> bufs;
    std::array<mmsghdr, kBatch> msgs{};
    std::array<iovec, kBatch> iov{};
    std::array<sockaddr_in, kBatch> addrs{};
    for (;;) {
        for (int i = 0; i < kBatch; ++i) {
            iov[i] = {bufs[i].data(), bufs[i].size()};
            msgs[i].msg_hdr = {};
            msgs[i].msg_hdr.msg_iov = &iov[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
            msgs[i].msg_hdr.msg_name = &addrs[i];
            msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
        }
        const int n = ::recvmmsg(fd_, msgs.data(), kBatch, MSG_DONTWAIT, nullptr);
        if (n <= 0)
            return;
        for (int i = 0; i < n; ++i) {
            if (msgs[i].msg_hdr.msg_flags & MSG_TRUNC) {
                ++stats_.rejected;
                continue;
            }
            handleDatagram(std::span<const std::uint8_t>(bufs[i].data(), msgs[i].msg_len), addrs[i]);
        }
        if (n < kBatch)
            return;
    }
}
#endif

std::uint64_t UdpTransport::nextTimeoutNs() const {
    std::uint64_t t = UINT64_MAX;
    if (!server_ && !established_)
        t = nextHelloNs_;
    if (!videoQueue_.empty() && options_.pacing.rateBitsPerSec) {
        const double deficit = static_cast<double>(videoQueue_.front().size() + kDataHeader + kTag) - tokensBytes_;
        const double ns = deficit > 0 ? deficit * 8e9 / static_cast<double>(options_.pacing.rateBitsPerSec) : 0;
        t = std::min<std::uint64_t>(t, lastRefillNs_ + static_cast<std::uint64_t>(ns) + 1);
    }
    return t;
}

void UdpTransport::onTimeout() {
    if (!server_ && !established_ && nowNs() >= nextHelloNs_)
        sendClientHello();
    flush();
}

remotewm::Status UdpTransport::sealAndSend(std::span<const std::uint8_t> msg) {
    if (msg.size() > kMaxMessageBytes)
        return fail(ErrorCode::InvalidArgument, "message too large");
    std::array<std::uint8_t, kMaxDatagram> out{};
    out[0] = kKindData;
    put32(&out[4], connId_);
    const std::uint64_t counter = ++txCounter_;
    put64(&out[8], counter);
    std::array<std::uint8_t, 12> nonce{};
    put32(nonce.data(), server_ ? 1u : 0u);
    put64(nonce.data() + 4, counter);
    unsigned long long clen = 0;
    if (aesgcm_)
        crypto_aead_aes256gcm_encrypt_afternm(&out[kDataHeader], &clen, msg.data(), msg.size(), out.data(), kDataHeader,
                                              nullptr, nonce.data(), &keys_->txAes);
    else
        crypto_aead_chacha20poly1305_ietf_encrypt(&out[kDataHeader], &clen, msg.data(), msg.size(), out.data(),
                                                  kDataHeader, nullptr, nonce.data(), keys_->tx.data());
    const std::size_t total = kDataHeader + clen;
    const auto n = ::sendto(fd_, reinterpret_cast<const char*>(out.data()), static_cast<int>(total), 0,
                            reinterpret_cast<const sockaddr*>(&peer_), sizeof peer_);
    if (n < 0) {
        const int e = lastSocketError();
        if (wouldBlockOrFull(e)) {
            ++stats_.dropped;
            return {};
        }
        return fail(ErrorCode::IoError, "sendto: " + socketErrorText(e));
    }
    stats_.bytesSent += total;
    ++stats_.datagramsSent;
    return {};
}

remotewm::Status UdpTransport::send(Channel ch, std::span<const std::uint8_t> msg, std::uint32_t) {
    if (!established_)
        return fail(ErrorCode::Unavailable, "not established");
    if (ch == Channel::Video && options_.pacing.rateBitsPerSec) {
        videoQueue_.emplace_back(msg.begin(), msg.end());
        stats_.queuedVideo = videoQueue_.size();
        return {};
    }
    std::vector<std::uint8_t> copy;
    std::span<const std::uint8_t> m = msg;
    if (ch == Channel::Video) {
        copy.assign(msg.begin(), msg.end());
        stampSendTime(copy, nowNs());
        m = copy;
    }
    return sealAndSend(m);  // control/input/feedback: never queued behind video
}

void UdpTransport::flush() {
    if (videoQueue_.empty())
        return;
    const auto& p = options_.pacing;
    const std::uint64_t now = nowNs();
    const double cap = static_cast<double>(p.burstPackets) * (kMaxMessageBytes + kDataHeader + kTag);
    if (lastRefillNs_ == 0)
        tokensBytes_ = cap;
    else
        tokensBytes_ = std::min(
            cap, tokensBytes_ + static_cast<double>(now - lastRefillNs_) * static_cast<double>(p.rateBitsPerSec) / 8e9);
    lastRefillNs_ = now;
    while (!videoQueue_.empty()) {
        auto& m = videoQueue_.front();
        const double cost = static_cast<double>(m.size() + kDataHeader + kTag);
        if (tokensBytes_ < cost)
            break;
        tokensBytes_ -= cost;
        stampSendTime(m, nowNs());
        (void)sealAndSend(m);
        videoQueue_.pop_front();
    }
    stats_.queuedVideo = videoQueue_.size();
}

}  // namespace remotewm::stream
