#include "remotewm/stream/quic_transport.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>

#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {
namespace {

constexpr unsigned char kAlpn[] = "\x11remotewm-stream/1";
constexpr std::size_t kCidLen = 8;
constexpr std::size_t kMaxUdpPayload = 1400;  // LAN Ethernet; real deployments rely on PMTUD
constexpr std::uint64_t kAppErrorStale = 0x10;

std::string hex(const unsigned char* p, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s.push_back(d[p[i] >> 4]);
        s.push_back(d[p[i] & 15]);
    }
    return s;
}

std::string fingerprintOf(X509* cert) {
    unsigned char* der = nullptr;
    const int len = i2d_X509(cert, &der);
    if (len <= 0)
        return {};
    unsigned char md[32];
    unsigned int mdlen = 0;
    EVP_Digest(der, static_cast<std::size_t>(len), md, &mdlen, EVP_sha256(), nullptr);
    OPENSSL_free(der);
    return hex(md, 32);
}

std::string sslErrors() {
    std::string s;
    unsigned long e;
    while ((e = ERR_get_error()) != 0) {
        char b[256];
        ERR_error_string_n(e, b, sizeof b);
        if (!s.empty())
            s += "; ";
        s += b;
    }
    return s;
}

}  // namespace

Result<std::string> certificateFingerprint(const std::string& pemFile) {
    FILE* f = std::fopen(pemFile.c_str(), "r");
    if (!f)
        return fail(ErrorCode::NotFound, "certificate " + pemFile);
    X509* c = PEM_read_X509(f, nullptr, nullptr, nullptr);
    std::fclose(f);
    if (!c)
        return fail(ErrorCode::InvalidArgument, "not a PEM certificate: " + pemFile);
    std::string fp = fingerprintOf(c);
    X509_free(c);
    return fp;
}

struct QuicTransport::Impl {
    QuicTransport* self = nullptr;
    SSL_CTX* sslCtx = nullptr;
    SSL* ssl = nullptr;
    ngtcp2_crypto_ossl_ctx* osslCtx = nullptr;
    ngtcp2_conn* conn = nullptr;
    ngtcp2_crypto_conn_ref connRef{};
    sockaddr_in local{}, remote{};
    ngtcp2_path_storage ps{};
    std::array<std::uint8_t, 32> resetSecret{};
    ngtcp2_cc_algo cc = NGTCP2_CC_ALGO_CUBIC;

    struct OutStream {
        std::int64_t id = -1;
        std::vector<std::uint8_t> buf;  // length-prefixed messages not yet accepted by ngtcp2
        std::size_t off = 0;
        bool fin = false, finSent = false, blocked = false;
        std::uint32_t frameId = 0;
    };
    // control streams (opened lazily: client Input + Config, server Cursor)
    std::map<Channel, OutStream> ctl;
    // video stream-per-frame (server)
    std::deque<OutStream> videoStreams;
    // datagrams: control first (Feedback/Status/Input-as-datagram), then video
    std::deque<std::vector<std::uint8_t>> dgCtl, dgVideo;
    std::deque<std::uint32_t> dgVideoFrame;
    std::deque<std::uint64_t> dgVideoQueuedNs;
    std::uint64_t dgId = 0;
    std::uint32_t newestVideoFrame = 0;
    // inbound stream reassembly: per stream, partial length-prefixed message
    std::map<std::int64_t, std::vector<std::uint8_t>> inbound;
    std::array<std::uint8_t, 16> lastFailedDg{};
    int dgRefusals = 0;

    ~Impl() {
        if (ssl)
            SSL_set_app_data(ssl, nullptr);
        if (conn)
            ngtcp2_conn_del(conn);
        if (osslCtx)
            ngtcp2_crypto_ossl_ctx_del(osslCtx);
        if (ssl)
            SSL_free(ssl);
        if (sslCtx)
            SSL_CTX_free(sslCtx);
    }

    static ngtcp2_conn* getConn(ngtcp2_crypto_conn_ref* r) { return static_cast<Impl*>(r->user_data)->conn; }

    static void randCb(uint8_t* dest, size_t n, const ngtcp2_rand_ctx*) { RAND_bytes(dest, static_cast<int>(n)); }

    static int newCidCb(ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t cidlen, void* ud) {
        auto* self = static_cast<Impl*>(ud);
        if (RAND_bytes(cid->data, static_cast<int>(cidlen)) != 1)
            return NGTCP2_ERR_CALLBACK_FAILURE;
        cid->datalen = cidlen;
        if (ngtcp2_crypto_generate_stateless_reset_token(token, self->resetSecret.data(), self->resetSecret.size(),
                                                         cid) != 0)
            return NGTCP2_ERR_CALLBACK_FAILURE;
        return 0;
    }

    static int handshakeCompletedCb(ngtcp2_conn*, void* ud) {
        auto* self = static_cast<Impl*>(ud);
        X509* peer = SSL_get0_peer_certificate(self->ssl);
        if (!peer) {
            self->self->failure_ = "peer presented no certificate";
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        const std::string fp = fingerprintOf(peer);
        if (fp.empty() || fp != self->self->opts_.peerFingerprintSha256) {
            self->self->failure_ = "peer certificate fingerprint does not match the pin (identity mismatch)";
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        self->self->established_ = true;
        return 0;
    }

    static int recvDatagramCb(ngtcp2_conn*, uint32_t, const uint8_t* data, size_t len, void* ud) {
        auto* self = static_cast<Impl*>(ud);
        if (!self->self->established_)
            return 0;
        self->self->deliver(std::span<const std::uint8_t>(data, len));
        return 0;
    }

    static int recvStreamDataCb(ngtcp2_conn* conn, uint32_t flags, int64_t sid, uint64_t, const uint8_t* data,
                                size_t len, void* ud, void*) {
        auto* self = static_cast<Impl*>(ud);
        ngtcp2_conn_extend_max_stream_offset(conn, sid, len);
        ngtcp2_conn_extend_max_offset(conn, len);
        if (!self->self->established_)
            return 0;
        auto& b = self->inbound[sid];
        b.insert(b.end(), data, data + len);
        std::size_t off = 0;
        while (b.size() - off >= 2) {
            std::uint16_t n;
            std::memcpy(&n, b.data() + off, 2);
            if (n == 0 || n > kMaxMessageBytes)
                return NGTCP2_ERR_CALLBACK_FAILURE;  // hostile framing: drop connection
            if (b.size() - off - 2 < n)
                break;
            self->self->deliver(std::span<const std::uint8_t>(b.data() + off + 2, n));
            off += 2 + n;
        }
        b.erase(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(off));
        if (b.size() > 2 * kMaxMessageBytes)
            return NGTCP2_ERR_CALLBACK_FAILURE;
        if (flags & NGTCP2_STREAM_DATA_FLAG_FIN)
            self->inbound.erase(sid);
        return 0;
    }

    static int streamCloseCb(ngtcp2_conn*, uint32_t, int64_t sid, uint64_t, void* ud, void*) {
        static_cast<Impl*>(ud)->inbound.erase(sid);
        return 0;
    }
    static int streamResetCb(ngtcp2_conn*, int64_t sid, uint64_t, uint64_t, void* ud, void*) {
        static_cast<Impl*>(ud)->inbound.erase(sid);  // a stale video frame: its partial data is useless
        return 0;
    }

    void callbacks(ngtcp2_callbacks& cb, bool server) {
        std::memset(&cb, 0, sizeof cb);
        if (server)
            cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
        else {
            cb.client_initial = ngtcp2_crypto_client_initial_cb;
            cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
        }
        cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        cb.encrypt = ngtcp2_crypto_encrypt_cb;
        cb.decrypt = ngtcp2_crypto_decrypt_cb;
        cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
        cb.update_key = ngtcp2_crypto_update_key_cb;
        cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
        cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        cb.rand = randCb;
        cb.get_new_connection_id = newCidCb;
        cb.handshake_completed = handshakeCompletedCb;
        cb.recv_datagram = recvDatagramCb;
        cb.recv_stream_data = recvStreamDataCb;
        cb.stream_close = streamCloseCb;
        cb.stream_reset = streamResetCb;
    }

    void settings(ngtcp2_settings& s, const QuicOptions& o) {
        ngtcp2_settings_default(&s);
        s.initial_ts = nowNs();
        s.cc_algo = cc;
        s.initial_rtt = o.initialRttNs;
        s.max_tx_udp_payload_size = kMaxUdpPayload;
        s.no_tx_udp_payload_size_shaping = 1;  // use the full LAN payload from the start (not 1200)
        s.max_window = 64ull << 20;
        s.max_stream_window = 16ull << 20;
        s.handshake_timeout = 10'000'000'000ull;
    }

    void params(ngtcp2_transport_params& p, const QuicOptions& o) {
        ngtcp2_transport_params_default(&p);
        p.initial_max_data = 64ull << 20;
        p.initial_max_stream_data_bidi_local = 4ull << 20;
        p.initial_max_stream_data_bidi_remote = 4ull << 20;
        p.initial_max_stream_data_uni = 8ull << 20;
        p.initial_max_streams_bidi = 4;
        p.initial_max_streams_uni = 4096;  // stream-per-frame video; ngtcp2 replenishes as streams close
        p.max_idle_timeout = 30'000'000'000ull;
        p.max_datagram_frame_size = 65535;
        p.max_ack_delay = o.maxAckDelayNs;  // we ack within 1 ms: the sender's CC/loss recovery reacts in LAN time
        p.active_connection_id_limit = 4;
    }

    bool setupTls(bool server, const QuicOptions& o, std::string& err) {
        sslCtx = SSL_CTX_new(TLS_method());
        SSL_CTX_set_min_proto_version(sslCtx, TLS1_3_VERSION);
        SSL_CTX_set_max_proto_version(sslCtx, TLS1_3_VERSION);
        if (SSL_CTX_use_certificate_chain_file(sslCtx, o.certFile.c_str()) != 1 ||
            SSL_CTX_use_PrivateKey_file(sslCtx, o.keyFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(sslCtx) != 1) {
            err = "certificate/key: " + sslErrors();
            return false;
        }
        // Trust = the pinned fingerprint, checked in handshake_completed; the chain itself is not CA-verified.
        SSL_CTX_set_verify(sslCtx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                           [](int, X509_STORE_CTX*) { return 1; });
        if (server)
            SSL_CTX_set_alpn_select_cb(
                sslCtx,
                [](SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen,
                   void*) {
                    for (unsigned int i = 0; i < inlen; i += 1u + in[i])
                        if (in[i] == kAlpn[0] && i + 1u + in[i] <= inlen &&
                            std::memcmp(in + i + 1, kAlpn + 1, kAlpn[0]) == 0) {
                            *out = in + i + 1;
                            *outlen = in[i];
                            return SSL_TLSEXT_ERR_OK;
                        }
                    return SSL_TLSEXT_ERR_ALERT_FATAL;
                },
                nullptr);
        ssl = SSL_new(sslCtx);
        connRef.get_conn = getConn;
        connRef.user_data = this;
        SSL_set_app_data(ssl, &connRef);
        if (server) {
            if (ngtcp2_crypto_ossl_configure_server_session(ssl) != 0) {
                err = "configure server session";
                return false;
            }
            SSL_set_accept_state(ssl);
        } else {
            if (ngtcp2_crypto_ossl_configure_client_session(ssl) != 0) {
                err = "configure client session";
                return false;
            }
            SSL_set_connect_state(ssl);
            SSL_set_alpn_protos(ssl, kAlpn, sizeof kAlpn - 1);
        }
        if (ngtcp2_crypto_ossl_ctx_new(&osslCtx, ssl) != 0) {
            err = "ossl ctx";
            return false;
        }
        return true;
    }
};

namespace {
Result<sockaddr_in> resolve4(const std::string& host, std::uint16_t port) {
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

Result<int> udpSocket() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return fail(ErrorCode::IoError, std::string("socket: ") + std::strerror(errno));
    int buf = 8 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    int tos = 0xB8;
    ::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    return fd;
}

remotewm::Status checkKeyFile(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0)
        return fail(ErrorCode::NotFound, "key " + path);
    if ((st.st_mode & 077) != 0 || st.st_uid != ::getuid())
        return fail(ErrorCode::PermissionDenied, "private key must be 0600 and ours: " + path);
    return {};
}

ngtcp2_cc_algo ccOf(const std::string& s) {
    if (s == "bbr")
        return NGTCP2_CC_ALGO_BBR;
    if (s == "reno")
        return NGTCP2_CC_ALGO_RENO;
    return NGTCP2_CC_ALGO_CUBIC;
}
}  // namespace

QuicTransport::QuicTransport() : impl_(std::make_unique<Impl>()) {
    impl_->self = this;
}

QuicTransport::~QuicTransport() {
    if (impl_ && impl_->conn && established_) {  // polite close
        std::array<std::uint8_t, kMaxUdpPayload> buf{};
        ngtcp2_ccerr ce;
        ngtcp2_ccerr_default(&ce);
        ngtcp2_pkt_info pi{};
        const auto n =
            ngtcp2_conn_write_connection_close(impl_->conn, &impl_->ps.path, &pi, buf.data(), buf.size(), &ce, nowNs());
        if (n > 0)
            ::sendto(fd_, buf.data(), static_cast<std::size_t>(n), 0, reinterpret_cast<sockaddr*>(&impl_->remote),
                     sizeof impl_->remote);
    }
    impl_.reset();
    if (fd_ >= 0)
        ::close(fd_);
}

std::string QuicTransport::describe() const {
    return std::string("quic/ngtcp2 ") + opts_.cc +
           (opts_.videoStreams ? " video=stream-per-frame" : " video=datagram") +
           (opts_.inputDatagrams ? " input=datagram" : " input=stream") + (server_ ? " server" : " client");
}

Result<std::unique_ptr<QuicTransport>> QuicTransport::listen(const std::string& bindAddress, std::uint16_t port,
                                                             QuicOptions o) {
    if (o.peerFingerprintSha256.size() != 64)
        return fail(ErrorCode::InvalidArgument, "QUIC needs the peer's certificate fingerprint pin");
    if (auto s = checkKeyFile(o.keyFile); !s)
        return std::unexpected(s.error());
    ngtcp2_crypto_ossl_init();
    auto fd = udpSocket();
    if (!fd)
        return std::unexpected(fd.error());
    std::unique_ptr<QuicTransport> t(new QuicTransport());
    t->fd_ = *fd;
    t->server_ = true;
    t->opts_ = o;
    t->impl_->cc = ccOf(o.cc);
    auto a = resolve4(bindAddress.empty() ? "0.0.0.0" : bindAddress, port);
    if (!a)
        return std::unexpected(a.error());
    if (::bind(t->fd_, reinterpret_cast<sockaddr*>(&*a), sizeof *a) != 0)
        return fail(ErrorCode::IoError, std::string("bind: ") + std::strerror(errno));
    t->impl_->local = *a;
    RAND_bytes(t->impl_->resetSecret.data(), 32);
    return t;
}

Result<std::unique_ptr<QuicTransport>> QuicTransport::connect(const std::string& host, std::uint16_t port,
                                                              QuicOptions o) {
    if (o.peerFingerprintSha256.size() != 64)
        return fail(ErrorCode::InvalidArgument, "QUIC needs the peer's certificate fingerprint pin");
    if (auto s = checkKeyFile(o.keyFile); !s)
        return std::unexpected(s.error());
    ngtcp2_crypto_ossl_init();
    auto fd = udpSocket();
    if (!fd)
        return std::unexpected(fd.error());
    std::unique_ptr<QuicTransport> t(new QuicTransport());
    t->fd_ = *fd;
    t->opts_ = o;
    auto& im = *t->impl_;
    im.cc = ccOf(o.cc);
    auto r = resolve4(host, port);
    if (!r)
        return std::unexpected(r.error());
    im.remote = *r;
    if (::connect(t->fd_, reinterpret_cast<sockaddr*>(&im.remote), sizeof im.remote) != 0)
        return fail(ErrorCode::IoError, std::string("connect: ") + std::strerror(errno));
    socklen_t ll = sizeof im.local;
    ::getsockname(t->fd_, reinterpret_cast<sockaddr*>(&im.local), &ll);
    RAND_bytes(im.resetSecret.data(), 32);
    std::string err;
    if (!im.setupTls(false, o, err))
        return fail(ErrorCode::Internal, "TLS: " + err);
    ngtcp2_cid dcid{}, scid{};
    dcid.datalen = 16;
    RAND_bytes(dcid.data, 16);
    scid.datalen = kCidLen;
    RAND_bytes(scid.data, kCidLen);
    ngtcp2_path_storage_init(&im.ps, reinterpret_cast<sockaddr*>(&im.local), sizeof im.local,
                             reinterpret_cast<sockaddr*>(&im.remote), sizeof im.remote, nullptr);
    ngtcp2_callbacks cb;
    im.callbacks(cb, false);
    ngtcp2_settings s;
    im.settings(s, o);
    ngtcp2_transport_params p;
    im.params(p, o);
    if (int rv =
            ngtcp2_conn_client_new(&im.conn, &dcid, &scid, &im.ps.path, NGTCP2_PROTO_VER_V1, &cb, &s, &p, nullptr, &im);
        rv != 0)
        return fail(ErrorCode::Internal, std::string("ngtcp2_conn_client_new: ") + ngtcp2_strerror(rv));
    ngtcp2_conn_set_tls_native_handle(im.conn, im.osslCtx);
    t->flush();
    return t;
}

void QuicTransport::onReadable() {
    auto& im = *impl_;
    std::array<std::uint8_t, 65536> buf{};
    for (;;) {
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        const ssize_t n =
            ::recvfrom(fd_, buf.data(), buf.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0)
            break;
        stats_.bytesReceived += static_cast<std::uint64_t>(n);
        ++stats_.datagramsReceived;
        if (server_ && !im.conn) {
            ngtcp2_pkt_hd hd;
            if (ngtcp2_accept(&hd, buf.data(), static_cast<std::size_t>(n)) != 0) {
                ++stats_.rejected;
                continue;
            }
            std::string err;
            if (!im.setupTls(true, opts_, err)) {
                failure_ = "TLS: " + err;
                return;
            }
            im.remote = from;
            ngtcp2_path_storage_init(&im.ps, reinterpret_cast<sockaddr*>(&im.local), sizeof im.local,
                                     reinterpret_cast<sockaddr*>(&im.remote), sizeof im.remote, nullptr);
            ngtcp2_cid scid{};
            scid.datalen = kCidLen;
            RAND_bytes(scid.data, kCidLen);
            ngtcp2_callbacks cb;
            im.callbacks(cb, true);
            ngtcp2_settings s;
            im.settings(s, opts_);
            ngtcp2_transport_params p;
            im.params(p, opts_);
            p.original_dcid = hd.dcid;
            p.original_dcid_present = 1;
            RAND_bytes(p.stateless_reset_token, sizeof p.stateless_reset_token);
            p.stateless_reset_token_present = 1;
            if (int rv = ngtcp2_conn_server_new(&im.conn, &hd.scid, &scid, &im.ps.path, hd.version, &cb, &s, &p,
                                                nullptr, &im);
                rv != 0) {
                failure_ = std::string("ngtcp2_conn_server_new: ") + ngtcp2_strerror(rv);
                return;
            }
            ngtcp2_conn_set_tls_native_handle(im.conn, im.osslCtx);
        }
        if (!im.conn)
            continue;
        if (from.sin_addr.s_addr != im.remote.sin_addr.s_addr || from.sin_port != im.remote.sin_port) {
            ++stats_.rejected;
            continue;
        }
        ngtcp2_path path = im.ps.path;
        ngtcp2_pkt_info pi{};
        const int rv = ngtcp2_conn_read_pkt(im.conn, &path, &pi, buf.data(), static_cast<std::size_t>(n), nowNs());
        if (rv != 0) {
            if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING)
                failure_ = "connection closed by peer";
            else if (failure_.empty())
                failure_ = std::string("read_pkt: ") + ngtcp2_strerror(rv);
            return;
        }
    }
    flush();
}

std::uint64_t QuicTransport::nextTimeoutNs() const {
    if (!impl_->conn)
        return UINT64_MAX;
    return ngtcp2_conn_get_expiry(impl_->conn);
}

void QuicTransport::onTimeout() {
    if (!impl_->conn)
        return;
    const std::uint64_t now = nowNs();
    if (ngtcp2_conn_get_expiry(impl_->conn) <= now) {
        if (int rv = ngtcp2_conn_handle_expiry(impl_->conn, now); rv != 0) {
            failure_ = std::string("expiry: ") + ngtcp2_strerror(rv);
            return;
        }
    }
    flush();
}

remotewm::Status QuicTransport::send(Channel ch, std::span<const std::uint8_t> msg, std::uint32_t frameId) {
    auto& im = *impl_;
    if (!established_)
        return fail(ErrorCode::Unavailable, "not established");
    if (msg.empty() || msg.size() > kMaxMessageBytes)
        return fail(ErrorCode::InvalidArgument, "message size");
    auto lengthPrefixed = [&](std::vector<std::uint8_t>& b) {
        const auto n = static_cast<std::uint16_t>(msg.size());
        const auto at = b.size();
        b.resize(at + 2);
        std::memcpy(b.data() + at, &n, 2);
        b.insert(b.end(), msg.begin(), msg.end());
    };
    const bool streamCh =
        ch == Channel::Cursor || ch == Channel::Config || (ch == Channel::Input && !opts_.inputDatagrams);
    if (streamCh) {
        auto& s = im.ctl[ch];
        lengthPrefixed(s.buf);
        return {};
    }
    if (ch == Channel::Video && opts_.videoStreams && frameId) {
        if (im.videoStreams.empty() || im.videoStreams.back().frameId != frameId) {
            if (!im.videoStreams.empty())
                im.videoStreams.back().fin = true;
            Impl::OutStream s;
            s.frameId = frameId;
            im.videoStreams.push_back(std::move(s));
        }
        std::vector<std::uint8_t> copy(msg.begin(), msg.end());
        stampSendTime(copy, nowNs());  // stream data: stamped when queued (ngtcp2 copies nothing; send time ~ now)
        std::span<const std::uint8_t> m(copy);
        const auto n = static_cast<std::uint16_t>(m.size());
        auto& b = im.videoStreams.back().buf;
        const auto at = b.size();
        b.resize(at + 2);
        std::memcpy(b.data() + at, &n, 2);
        b.insert(b.end(), m.begin(), m.end());
        im.newestVideoFrame = std::max(im.newestVideoFrame, frameId);
        return {};
    }
    if (ch == Channel::Video) {
        im.dgVideo.emplace_back(msg.begin(), msg.end());
        im.dgVideoFrame.push_back(frameId);
        im.dgVideoQueuedNs.push_back(nowNs());
        if (frameId)
            im.newestVideoFrame = std::max(im.newestVideoFrame, frameId);
    } else {
        im.dgCtl.emplace_back(msg.begin(), msg.end());
    }
    return {};
}

void QuicTransport::flush() {
    auto& im = *impl_;
    if (!im.conn || !failure_.empty())
        return;
    const std::uint64_t now = nowNs();
    // Stale video (stream-per-frame): a frame two behind the newest that is still being sent is reset.
    if (opts_.videoStreams)
        for (auto& s : im.videoStreams)
            if (s.id >= 0 && !s.finSent && s.frameId + 2 <= im.newestVideoFrame && s.off < s.buf.size()) {
                ngtcp2_conn_shutdown_stream_write(im.conn, 0, s.id, kAppErrorStale);
                s.finSent = true;
                s.off = s.buf.size();
                ++stats_.dropped;
            }
    while (!im.videoStreams.empty() && im.videoStreams.front().finSent && im.videoStreams.size() > 1)
        im.videoStreams.pop_front();
    // Datagram video that is two frames behind the newest, or has waited for the congestion window longer than
    // max(60 ms, 3 RTT), is dropped before it is ever sent: late video is useless and only delays what follows
    // (the receiver's NACK / resync logic recovers).
    ngtcp2_conn_info ci;
    ngtcp2_conn_get_conn_info(im.conn, &ci);
    const std::uint64_t maxQueueNs = std::max<std::uint64_t>(60'000'000ull, 3 * ci.smoothed_rtt);
    while (!im.dgVideo.empty() && ((im.dgVideoFrame.front() && im.dgVideoFrame.front() + 2 <= im.newestVideoFrame) ||
                                   now - im.dgVideoQueuedNs.front() > maxQueueNs)) {
        im.dgVideo.pop_front();
        im.dgVideoFrame.pop_front();
        im.dgVideoQueuedNs.pop_front();
        ++stats_.dropped;
    }
    // Video may only use the congestion window down to a reserve of a few packets, so input / control / feedback
    // never wait behind video for window (they bypass the queue, but not the congestion controller).
    // (One packet of reserve: CUBIC's minimum window is two packets, so a larger reserve would starve video.)
    auto videoAllowed = [&] { return ngtcp2_conn_get_cwnd_left(im.conn) > kMaxUdpPayload; };

    std::array<std::uint8_t, kMaxUdpPayload> pkt{};
    for (int guard = 0; guard < 100000; ++guard) {
        ngtcp2_pkt_info pi{};
        ngtcp2_ssize nwrite = 0;
        // 1) control streams, 2) control datagrams, 3) video (stream or datagram), 4) nothing: acks/handshake.
        Impl::OutStream* st = nullptr;
        Channel stCh{};
        if (established_) {
            for (auto& [ch, s] : im.ctl)
                if (!s.blocked && s.off < s.buf.size()) {
                    st = &s;
                    stCh = ch;
                    break;
                }
            if (!st && im.dgCtl.empty() && videoAllowed())
                for (auto& s : im.videoStreams)
                    if (!s.blocked && (s.off < s.buf.size() || (s.fin && !s.finSent))) {
                        st = &s;
                        break;
                    }
        }
        (void)stCh;
        if (st) {
            if (st->id < 0) {
                std::int64_t id = -1;
                if (ngtcp2_conn_open_uni_stream(im.conn, &id, nullptr) != 0) {
                    st->blocked = true;
                    continue;
                }
                st->id = id;
            }
            ngtcp2_vec v{st->buf.data() + st->off, st->buf.size() - st->off};
            ngtcp2_ssize ndata = -1;
            std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
            if (st->fin)
                flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
            nwrite = ngtcp2_conn_writev_stream(im.conn, &im.ps.path, &pi, pkt.data(), pkt.size(), &ndata, flags, st->id,
                                               &v, 1, now);
            if (ndata >= 0) {
                st->off += static_cast<std::size_t>(ndata);
                if (st->fin && st->off == st->buf.size())
                    st->finSent = true;
                if (st->off == st->buf.size() && !st->fin) {
                    st->buf.clear();
                    st->off = 0;
                }
            }
            if (nwrite == NGTCP2_ERR_WRITE_MORE)
                continue;
            if (nwrite == NGTCP2_ERR_STREAM_DATA_BLOCKED || nwrite == NGTCP2_ERR_STREAM_SHUT_WR ||
                nwrite == NGTCP2_ERR_STREAM_NOT_FOUND) {
                st->blocked = true;
                continue;
            }
        } else if (established_ && (!im.dgCtl.empty() || (!im.dgVideo.empty() && videoAllowed()))) {
            const bool ctl = !im.dgCtl.empty();
            auto& m = ctl ? im.dgCtl.front() : im.dgVideo.front();
            if (!ctl)
                stampSendTime(m, now);
            ngtcp2_vec v{m.data(), m.size()};
            int accepted = 0;
            nwrite = ngtcp2_conn_writev_datagram(im.conn, &im.ps.path, &pi, pkt.data(), pkt.size(), &accepted,
                                                 NGTCP2_WRITE_DATAGRAM_FLAG_MORE, ++im.dgId, &v, 1, now);
            // Not accepted = the packet was full (or only ACK/probe space was allowed): it goes into the next packet.
            // Every app message (<= 1240 B) fits an empty 1400-byte packet, so nothing is dropped here.
            if (accepted) {
                if (ctl)
                    im.dgCtl.pop_front();
                else {
                    im.dgVideo.pop_front();
                    im.dgVideoFrame.pop_front();
                    im.dgVideoQueuedNs.pop_front();
                }
            }
            if (nwrite == NGTCP2_ERR_WRITE_MORE)
                continue;
        } else {
            nwrite = ngtcp2_conn_writev_stream(im.conn, &im.ps.path, &pi, pkt.data(), pkt.size(), nullptr,
                                               NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, now);
        }
        if (nwrite < 0) {
            failure_ = std::string("write: ") + ngtcp2_strerror(static_cast<int>(nwrite));
            return;
        }
        if (nwrite == 0)
            break;  // congestion window / pacing / nothing to send
        const ssize_t sent = ::sendto(fd_, pkt.data(), static_cast<std::size_t>(nwrite), 0,
                                      reinterpret_cast<sockaddr*>(&im.remote), sizeof im.remote);
        if (sent > 0) {
            stats_.bytesSent += static_cast<std::uint64_t>(sent);
            ++stats_.datagramsSent;
        }
    }
    ngtcp2_conn_update_pkt_tx_time(im.conn, now);
    for (auto& [ch, s] : im.ctl)
        s.blocked = false;
    for (auto& s : im.videoStreams)
        s.blocked = false;
    stats_.queuedVideo = im.dgVideo.size();
}

TransportStats QuicTransport::stats() const {
    TransportStats s = stats_;
    if (impl_->conn) {
        ngtcp2_conn_info ci;
        ngtcp2_conn_get_conn_info(impl_->conn, &ci);
        s.smoothedRttNs = ci.smoothed_rtt;
        s.cwndBytes = ci.cwnd;
    }
    return s;
}

}  // namespace remotewm::stream
