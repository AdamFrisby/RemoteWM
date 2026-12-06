// Own minimal RFB server implementation (MIT) written from RFC 6143 / rfbproto.
#include "remotewm/rfb_testing/synthetic_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>
#ifdef REMOTEWM_RFB_HAVE_TURBOJPEG
#include <turbojpeg.h>
#endif

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <utility>

#include "remotewm/rfb/apple_auth.h"
#include "remotewm/rfb/des.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace remotewm::rfb::testing {
namespace {

using Bytes = std::vector<std::uint8_t>;
void p8(Bytes& b, unsigned v) {
    b.push_back(static_cast<std::uint8_t>(v));
}
void p16(Bytes& b, unsigned v) {
    p8(b, v >> 8);
    p8(b, v);
}
void p32(Bytes& b, std::uint32_t v) {
    p16(b, v >> 16);
    p16(b, v & 0xFFFF);
}

struct Conn {
    int fd;
    std::atomic<bool>& stop;
    bool sendAll(const void* data, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        while (n > 0) {
            if (stop)
                return false;
            const ssize_t k = ::send(fd, p, n, MSG_NOSIGNAL);
            if (k <= 0) {
                if (k < 0 && (errno == EINTR))
                    continue;
                return false;
            }
            p += k;
            n -= static_cast<std::size_t>(k);
        }
        return true;
    }
    bool sendAll(const Bytes& b) { return sendAll(b.data(), b.size()); }
    // waits up to timeoutMs for readability; returns 1 readable, 0 timeout, -1 stop/error
    int waitReadable(int timeoutMs) {
        pollfd pfd{fd, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, timeoutMs);
        if (stop)
            return -1;
        if (rc < 0)
            return errno == EINTR ? 0 : -1;
        return rc > 0 ? 1 : 0;
    }
    bool recvAll(void* data, std::size_t n) {
        auto* p = static_cast<std::uint8_t*>(data);
        while (n > 0) {
            const int w = waitReadable(100);
            if (w < 0)
                return false;
            if (w == 0)
                continue;
            const ssize_t k = ::recv(fd, p, n, 0);
            if (k <= 0)
                return false;
            p += k;
            n -= static_cast<std::size_t>(k);
        }
        return true;
    }
};

// ---- Apple authentication, server side (test only) ----

struct AppleCreds {
    std::string user, pass;
    bool paddingRandom = false;
};
// Splits the decrypted 128-byte block into its NUL-terminated fields.
bool unpackApple(const std::uint8_t* block, AppleCreds& out) {
    for (int f = 0; f < 2; ++f) {
        const std::uint8_t* field = block + f * 64;
        const void* nul = std::memchr(field, 0, 64);
        if (!nul)
            return false;
        const auto len = static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul) - field);
        (f == 0 ? out.user : out.pass).assign(reinterpret_cast<const char*>(field), len);
        for (std::size_t i = len + 1; i < 64; ++i)
            out.paddingRandom = out.paddingRandom || field[i] != 0;
    }
    return true;
}

// Type 30: sends the DH parameters, reads the client's answer and decrypts the credentials.
bool appleDhServer(Conn& c, std::uint16_t keyBytes, AppleCreds& out) {
    BIGNUM* p = nullptr;
    if (keyBytes == 128)
        p = BN_get_rfc2409_prime_1024(nullptr);
    else if (keyBytes == 256)
        p = BN_get_rfc3526_prime_2048(nullptr);
    else {
        p = BN_new();
        if (p && !BN_generate_prime_ex(p, keyBytes * 8, 1, nullptr, nullptr, nullptr)) {
            BN_free(p);
            p = nullptr;
        }
    }
    if (!p)
        return false;
    Bytes prime(keyBytes), priv(keyBytes), pub(keyBytes);
    BIGNUM *x = BN_new(), *y = BN_new(), *g = BN_new(), *range = BN_dup(p);
    BN_CTX* ctx = BN_CTX_new();
    bool ok = x && y && g && range && ctx && BN_set_word(g, 2) && BN_sub_word(range, 3) && BN_rand_range(x, range) &&
              BN_add_word(x, 2) && BN_mod_exp(y, g, x, p, ctx) && BN_bn2binpad(p, prime.data(), keyBytes) == keyBytes &&
              BN_bn2binpad(x, priv.data(), keyBytes) == keyBytes && BN_bn2binpad(y, pub.data(), keyBytes) == keyBytes;
    BN_free(p);
    BN_clear_free(x);
    BN_free(y);
    BN_free(g);
    BN_free(range);
    BN_CTX_free(ctx);
    if (!ok)
        return false;
    Bytes b;
    p16(b, 2);
    p16(b, keyBytes);
    b.insert(b.end(), prime.begin(), prime.end());
    b.insert(b.end(), pub.begin(), pub.end());
    if (!c.sendAll(b))
        return false;
    Bytes answer(128 + keyBytes);
    if (!c.recvAll(answer.data(), answer.size()))
        return false;
    auto key = apple::dhSharedKey(prime, priv, {answer.data() + 128, keyBytes});
    if (!key)
        return false;
    std::uint8_t plain[128];
    if (!apple::aes128Ecb(*key, {answer.data(), 128}, plain, false))
        return false;
    return unpackApple(plain, out);
}

struct PkeyDel {
    void operator()(EVP_PKEY* k) const noexcept { EVP_PKEY_free(k); }
};

// Type 33: key request -> public key -> credential packet -> U32 0. Format: see remotewm/rfb/apple_auth.h.
bool appleRsaServer(Conn& c, unsigned bits, AppleCreds& out) {
    std::uint8_t req[14];
    if (!c.recvAll(req, sizeof(req)))
        return false;
    const std::uint8_t expect[14] = {0, 0, 0, 10, 1, 0, 'R', 'S', 'A', '1', 0, 0, 0, 0};
    if (std::memcmp(req, expect, sizeof(req)) != 0)
        return false;
    std::unique_ptr<EVP_PKEY, PkeyDel> key(EVP_RSA_gen(bits));
    if (!key)
        return false;
    unsigned char* der = nullptr;
    const int derLen = i2d_PUBKEY(key.get(), &der);
    if (derLen <= 0)
        return false;
    Bytes b;
    p32(b, static_cast<std::uint32_t>(2 + 4 + derLen + 1));
    p16(b, 0x0100);
    p32(b, static_cast<std::uint32_t>(derLen));
    b.insert(b.end(), der, der + derLen);
    p8(b, 0);
    OPENSSL_free(der);
    if (!c.sendAll(b))
        return false;
    std::uint8_t lenBytes[4];
    if (!c.recvAll(lenBytes, 4))
        return false;
    const std::uint32_t len =
        (static_cast<std::uint32_t>(lenBytes[0]) << 24) | (lenBytes[1] << 16) | (lenBytes[2] << 8) | lenBytes[3];
    const std::size_t rsaLen = bits / 8;
    if (len != 2 + 4 + 2 + 128 + 2 + rsaLen)
        return false;
    Bytes body(len);
    if (!c.recvAll(body.data(), len))
        return false;
    if (body[0] != 1 || body[1] != 0 || std::memcmp(body.data() + 2, "RSA1", 4) != 0 || body[6] != 0 || body[7] != 1 ||
        body[136] != 0 || body[137] != 1)
        return false;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(key.get(), nullptr);
    std::uint8_t aesKey[512];
    std::size_t keyLen = sizeof(aesKey);
    const bool dec = ctx && EVP_PKEY_decrypt_init(ctx) == 1 &&
                     EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PADDING) == 1 &&
                     EVP_PKEY_decrypt(ctx, aesKey, &keyLen, body.data() + 138, rsaLen) == 1;
    EVP_PKEY_CTX_free(ctx);
    if (!dec || keyLen != 16)
        return false;
    std::uint8_t plain[128];
    if (!apple::aes128Ecb(std::span<const std::uint8_t, 16>(aesKey, 16), {body.data() + 8, 128}, plain, false))
        return false;
    Bytes zero;
    p32(zero, 0);
    if (!c.sendAll(zero))
        return false;
    return unpackApple(plain, out);
}

struct Deflater {
    z_stream z{};
    bool init = false;
    ~Deflater() {
        if (init)
            deflateEnd(&z);
    }
    Bytes run(const Bytes& in) {
        if (!init) {
            deflateInit(&z, 6);
            init = true;
        }
        Bytes out(deflateBound(&z, static_cast<uLong>(in.size())) + 64);
        z.next_in = const_cast<Bytef*>(in.data());
        z.avail_in = static_cast<uInt>(in.size());
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        deflate(&z, Z_SYNC_FLUSH);
        out.resize(out.size() - z.avail_out);
        return out;
    }
};

struct Image {
    std::uint32_t w = 0, h = 0;
    std::vector<Bgra> px;
    Bgra at(std::uint32_t x, std::uint32_t y) const { return px[y * w + x]; }
};

// Collect the distinct colours of a region (up to `cap`+1).
std::vector<Bgra> colours(const Image& im, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                          std::size_t cap) {
    std::vector<Bgra> out;
    for (std::uint32_t j = 0; j < h; ++j)
        for (std::uint32_t i = 0; i < w; ++i) {
            const Bgra c = im.at(x + i, y + j);
            if (std::find(out.begin(), out.end(), c) == out.end()) {
                out.push_back(c);
                if (out.size() > cap)
                    return out;
            }
        }
    return out;
}

void rectHeader(Bytes& b, unsigned x, unsigned y, unsigned w, unsigned h, std::int32_t enc) {
    p16(b, x);
    p16(b, y);
    p16(b, w);
    p16(b, h);
    p32(b, static_cast<std::uint32_t>(enc));
}

struct Encoder {
    PixelCodec codec;
    Deflater zrle;
    Deflater tight[4];
    bool jpeg = false;                                  // many-colour Tight rectangles go out as JPEG
    bool jpegWrongSize = false, jpegTruncated = false;  // misbehaviours
    std::size_t jpegRects = 0;

    void pix(Bytes& b, Bgra c) {
        std::uint8_t t[4];
        codec.writePixel(t, c);
        b.insert(b.end(), t, t + codec.bpp());
    }
    void cpix(Bytes& b, Bgra c) {
        std::uint8_t t[4];
        codec.writeCPixel(t, c);
        b.insert(b.end(), t, t + codec.cpixel());
    }
    void tpix(Bytes& b, Bgra c) {
        std::uint8_t t[4];
        codec.writeTPixel(t, c);
        b.insert(b.end(), t, t + codec.tpixel());
    }

    void raw(Bytes& b, const Image& im, unsigned x, unsigned y, unsigned w, unsigned h) {
        for (unsigned j = 0; j < h; ++j)
            for (unsigned i = 0; i < w; ++i)
                pix(b, im.at(x + i, y + j));
    }

    void rre(Bytes& b, const Image& im, unsigned x, unsigned y, unsigned w, unsigned h) {
        const Bgra bg = im.at(x, y);
        Bytes subs;
        std::uint32_t n = 0;
        for (unsigned j = 0; j < h; ++j) {
            unsigned i = 0;
            while (i < w) {
                const Bgra c = im.at(x + i, y + j);
                unsigned run = 1;
                while (i + run < w && im.at(x + i + run, y + j) == c)
                    ++run;
                if (c != bg) {
                    pix(subs, c);
                    p16(subs, i);
                    p16(subs, j);
                    p16(subs, run);
                    p16(subs, 1);
                    ++n;
                }
                i += run;
            }
        }
        p32(b, n);
        pix(b, bg);
        b.insert(b.end(), subs.begin(), subs.end());
    }

    void hextile(Bytes& b, const Image& im, unsigned x, unsigned y, unsigned w, unsigned h) {
        bool haveBg = false, haveFg = false;
        Bgra lastBg = 0, lastFg = 0;
        for (unsigned ty = 0; ty < h; ty += 16)
            for (unsigned tx = 0; tx < w; tx += 16) {
                const unsigned tw = std::min(16u, w - tx), th = std::min(16u, h - ty);
                const auto cols = colours(im, x + tx, y + ty, tw, th, 4);
                if (cols.size() > 4) {
                    p8(b, 1);
                    raw(b, im, x + tx, y + ty, tw, th);
                    haveBg = haveFg = false;  // raw tiles invalidate carried colours (be conservative)
                    continue;
                }
                const Bgra bg = cols[0];
                unsigned flags = 0;
                Bytes body;
                if (!haveBg || lastBg != bg)
                    flags |= 2;
                if (cols.size() == 1) {
                    p8(b, flags);
                    if (flags & 2)
                        pix(b, bg);
                    haveBg = true;
                    lastBg = bg;
                    continue;
                }
                const bool coloured = cols.size() > 2;
                flags |= 8;
                if (coloured)
                    flags |= 16;
                else if (!haveFg || lastFg != cols[1])
                    flags |= 4;
                unsigned nsub = 0;
                for (unsigned j = 0; j < th; ++j) {
                    unsigned i = 0;
                    while (i < tw) {
                        const Bgra c = im.at(x + tx + i, y + ty + j);
                        unsigned run = 1;
                        while (i + run < tw && im.at(x + tx + i + run, y + ty + j) == c)
                            ++run;
                        if (c != bg) {
                            if (coloured)
                                pix(body, c);
                            p8(body, (i << 4) | j);
                            p8(body, ((run - 1) << 4) | 0);
                            ++nsub;
                        }
                        i += run;
                    }
                }
                if (nsub > 255) {  // cannot express: fall back to raw
                    p8(b, 1);
                    raw(b, im, x + tx, y + ty, tw, th);
                    haveBg = haveFg = false;
                    continue;
                }
                p8(b, flags);
                if (flags & 2)
                    pix(b, bg);
                if (flags & 4)
                    pix(b, cols[1]);
                p8(b, nsub);
                b.insert(b.end(), body.begin(), body.end());
                haveBg = true;
                lastBg = bg;
                if (coloured)
                    haveFg = false;  // decoder's fg is now the last sub-rect colour
                else {
                    haveFg = true;
                    lastFg = cols[1];
                }
            }
    }

    static void runLength(Bytes& b, unsigned run) {
        unsigned v = run - 1;
        while (v >= 255) {
            p8(b, 255);
            v -= 255;
        }
        p8(b, v);
    }

    void zrleRect(Bytes& b, const Image& im, unsigned x, unsigned y, unsigned w, unsigned h) {
        Bytes plain;
        unsigned tileNo = 0;
        for (unsigned ty = 0; ty < h; ty += 64)
            for (unsigned tx = 0; tx < w; tx += 64, ++tileNo) {
                const unsigned tw = std::min(64u, w - tx), th = std::min(64u, h - ty);
                const auto cols = colours(im, x + tx, y + ty, tw, th, 16);
                auto indexOf = [&](Bgra c) {
                    return static_cast<unsigned>(std::find(cols.begin(), cols.end(), c) - cols.begin());
                };
                if (cols.size() == 1) {
                    p8(plain, 1);
                    cpix(plain, cols[0]);
                } else if (cols.size() <= 16 && tileNo % 2 == 0) {  // packed palette
                    const unsigned n = static_cast<unsigned>(cols.size());
                    p8(plain, n);
                    for (Bgra c : cols)
                        cpix(plain, c);
                    const unsigned bits = n == 2 ? 1 : (n <= 4 ? 2 : 4);
                    for (unsigned j = 0; j < th; ++j) {
                        unsigned acc = 0, nbits = 0;
                        for (unsigned i = 0; i < tw; ++i) {
                            acc = (acc << bits) | indexOf(im.at(x + tx + i, y + ty + j));
                            nbits += bits;
                            if (nbits == 8) {
                                p8(plain, acc);
                                acc = 0;
                                nbits = 0;
                            }
                        }
                        if (nbits > 0)
                            p8(plain, acc << (8 - nbits));
                    }
                } else if (cols.size() <= 16) {  // palette RLE
                    const unsigned n = static_cast<unsigned>(cols.size());
                    p8(plain, 128 + n);
                    for (Bgra c : cols)
                        cpix(plain, c);
                    const unsigned total = tw * th;
                    unsigned k = 0;
                    while (k < total) {
                        const Bgra c = im.at(x + tx + k % tw, y + ty + k / tw);
                        unsigned run = 1;
                        while (k + run < total && im.at(x + tx + (k + run) % tw, y + ty + (k + run) / tw) == c)
                            ++run;
                        if (run == 1)
                            p8(plain, indexOf(c));
                        else {
                            p8(plain, indexOf(c) | 0x80);
                            runLength(plain, run);
                        }
                        k += run;
                    }
                } else if (tileNo % 2 == 0) {  // raw
                    p8(plain, 0);
                    for (unsigned j = 0; j < th; ++j)
                        for (unsigned i = 0; i < tw; ++i)
                            cpix(plain, im.at(x + tx + i, y + ty + j));
                } else {  // plain RLE
                    p8(plain, 128);
                    const unsigned total = tw * th;
                    unsigned k = 0;
                    while (k < total) {
                        const Bgra c = im.at(x + tx + k % tw, y + ty + k / tw);
                        unsigned run = 1;
                        while (k + run < total && im.at(x + tx + (k + run) % tw, y + ty + (k + run) / tw) == c)
                            ++run;
                        cpix(plain, c);
                        runLength(plain, run);
                        k += run;
                    }
                }
            }
        const Bytes z = zrle.run(plain);
        p32(b, static_cast<std::uint32_t>(z.size()));
        b.insert(b.end(), z.begin(), z.end());
    }

    static void compactLen(Bytes& b, std::size_t n) {
        if (n < 0x80)
            p8(b, static_cast<unsigned>(n));
        else if (n < 0x4000) {
            p8(b, static_cast<unsigned>((n & 0x7F) | 0x80));
            p8(b, static_cast<unsigned>(n >> 7));
        } else {
            p8(b, static_cast<unsigned>((n & 0x7F) | 0x80));
            p8(b, static_cast<unsigned>(((n >> 7) & 0x7F) | 0x80));
            p8(b, static_cast<unsigned>(n >> 14));
        }
    }
    void tightData(Bytes& b, const Bytes& data, unsigned stream) {
        if (data.size() < 12) {
            b.insert(b.end(), data.begin(), data.end());
            return;
        }
        const Bytes z = tight[stream].run(data);
        compactLen(b, z.size());
        b.insert(b.end(), z.begin(), z.end());
    }
    bool jpegRect([[maybe_unused]] Bytes& b, [[maybe_unused]] const Image& im, [[maybe_unused]] unsigned x,
                  [[maybe_unused]] unsigned y, [[maybe_unused]] unsigned w, [[maybe_unused]] unsigned h) {
#ifdef REMOTEWM_RFB_HAVE_TURBOJPEG
        if (jpegWrongSize && w > 1)
            --w;
        std::vector<Bgra> region(static_cast<std::size_t>(w) * h);
        for (unsigned j = 0; j < h; ++j)
            for (unsigned i = 0; i < w; ++i)
                region[j * w + i] = im.at(x + i, y + j);
        tjhandle tj = tjInitCompress();
        if (!tj)
            return false;
        unsigned char* out = nullptr;
        unsigned long outSize = 0;
        const int rc = tjCompress2(tj, reinterpret_cast<const unsigned char*>(region.data()), static_cast<int>(w),
                                   static_cast<int>(w) * 4, static_cast<int>(h), TJPF_BGRX, &out, &outSize, TJSAMP_444,
                                   95, TJFLAG_ACCURATEDCT);
        if (rc == 0 && jpegTruncated)
            outSize /= 2;
        const bool ok = rc == 0 && outSize < (1u << 22);
        if (ok) {
            p8(b, 0x90);
            compactLen(b, outSize);
            b.insert(b.end(), out, out + outSize);
            ++jpegRects;
        }
        tjFree(out);
        tjDestroy(tj);
        return ok;
#else
        return false;
#endif
    }
    // One Tight rectangle body (caller wrote the rect header).
    void tightRect(Bytes& b, const Image& im, unsigned x, unsigned y, unsigned w, unsigned h) {
        const auto cols = colours(im, x, y, w, h, 256);
        if (cols.size() == 1) {
            p8(b, 0x80);
            tpix(b, cols[0]);
            return;
        }
        if (jpeg && cols.size() > 256 && codec.bpp() == 4 && jpegRect(b, im, x, y, w, h))
            return;
        Bytes data;
        if (cols.size() <= 256) {
            const unsigned stream = cols.size() == 2 ? 1 : 2;
            p8(b, (stream | 4) << 4);
            p8(b, 1);  // palette filter
            p8(b, static_cast<unsigned>(cols.size() - 1));
            for (Bgra c : cols)
                tpix(b, c);
            std::map<Bgra, unsigned> index;
            for (unsigned i = 0; i < cols.size(); ++i)
                index[cols[i]] = i;
            for (unsigned j = 0; j < h; ++j) {
                if (cols.size() == 2) {
                    unsigned acc = 0, nbits = 0;
                    for (unsigned i = 0; i < w; ++i) {
                        acc = (acc << 1) | index[im.at(x + i, y + j)];
                        if (++nbits == 8) {
                            p8(data, acc);
                            acc = 0;
                            nbits = 0;
                        }
                    }
                    if (nbits)
                        p8(data, acc << (8 - nbits));
                } else {
                    for (unsigned i = 0; i < w; ++i)
                        p8(data, index[im.at(x + i, y + j)]);
                }
            }
            tightData(b, data, stream);
            return;
        }
        p8(b, 0x00);  // basic, stream 0, copy filter
        for (unsigned j = 0; j < h; ++j)
            for (unsigned i = 0; i < w; ++i)
                tpix(data, im.at(x + i, y + j));
        tightData(b, data, 0);
    }
};

}  // namespace

Bgra patternPixel(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::uint32_t frame) {
    // moving box
    const std::uint32_t bx = (frame * 7) % (w > 24 ? w - 24 : 1), by = (frame * 3) % (h > 24 ? h - 24 : 1);
    if (frame > 0 && x >= bx && x < bx + 24 && y >= by && y < by + 24)
        return 0xFFFFFF00u;
    const bool left = x < w / 2, top = y < h / 2;
    if (left && top) {  // two-colour checker with solid tiles
        return (((x / 32) + (y / 32)) % 2 == 0) ? 0xFF2040C0u
                                                : (((x % 32) < 3 && (y / 32) % 2 == 1) ? 0xFFFFFFFFu : 0xFF10A030u);
    }
    if (!left && top) {  // smooth gradient: many colours
        const std::uint32_t r = (x * 255u) / (w ? w : 1), g = (y * 2u * 255u) / (h ? h : 1), b = (x + y) & 0xFF;
        return 0xFF000000u | (r << 16) | ((g & 0xFF) << 8) | b;
    }
    if (left) {  // few-colour bars
        static const Bgra bars[5] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFF808080u, 0xFF000000u};
        return bars[((x / 8) + (y / 40)) % 5];
    }
    std::uint32_t v = x * 374761393u + y * 668265263u;  // deterministic noise
    v = (v ^ (v >> 13)) * 1274126177u;
    return 0xFF000000u | ((v ^ (v >> 16)) & 0x00FFFFFFu);
}

SyntheticServer::SyntheticServer(SyntheticServerOptions options) : opt_(std::move(options)) {
    curW_ = opt_.width;
    curH_ = opt_.height;
}

SyntheticServer::~SyntheticServer() {
    stop();
}

bool SyntheticServer::jpegSupported() noexcept {
#ifdef REMOTEWM_RFB_HAVE_TURBOJPEG
    return true;
#else
    return false;
#endif
}

bool SyntheticServer::start() {
    listenFd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listenFd_ < 0)
        return false;
    int one = 1;
    ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(opt_.port);
    if (::bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(listenFd_, 8) < 0) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    socklen_t len = sizeof(addr);
    ::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    stop_ = false;
    thread_ = std::thread([this] { acceptLoop(); });
    return true;
}

void SyntheticServer::stop() {
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    if (listenFd_ >= 0)
        ::close(listenFd_);
    listenFd_ = -1;
}

std::vector<AuthAttempt> SyntheticServer::authAttempts() const {
    std::lock_guard lock(mu_);
    return auth_;
}

std::vector<InputEvent> SyntheticServer::events() const {
    std::lock_guard lock(mu_);
    return events_;
}

void SyntheticServer::record(InputEvent e) {
    if (opt_.verbose) {
        switch (e.kind) {
            case InputEvent::Kind::Key:
                std::fprintf(stderr, "key keysym=0x%x %s\n", e.keysym, e.down ? "down" : "up");
                break;
            case InputEvent::Kind::Pointer:
                std::fprintf(stderr, "pointer x=%u y=%u buttons=0x%x\n", e.x, e.y, e.buttons);
                break;
            case InputEvent::Kind::CutText:
                std::fprintf(stderr, "cut-text bytes=%zu\n", e.text.size());
                break;
            case InputEvent::Kind::SetDesktopSize:
                std::fprintf(stderr, "set-desktop-size %ux%u\n", e.w, e.h);
                break;
            case InputEvent::Kind::SetEncodings:
                std::fprintf(stderr, "set-encodings %s\n", e.text.c_str());
                break;
            case InputEvent::Kind::SetPixelFormat:
                std::fprintf(stderr, "set-pixel-format\n");
                break;
            case InputEvent::Kind::UpdateRequest:
                break;
        }
    }
    std::lock_guard lock(mu_);
    if (events_.size() < 100000)
        events_.push_back(std::move(e));
}

void SyntheticServer::acceptLoop() {
    while (!stop_) {
        pollfd pfd{listenFd_, POLLIN, 0};
        if (::poll(&pfd, 1, 50) <= 0)
            continue;
        const int fd = ::accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        serve(fd);
        ::close(fd);
        ++connections_;
    }
}

void SyntheticServer::serve(int fd) {
    Conn c{fd, stop_};
    const Misbehaviour mis = opt_.misbehave;
    if (mis == Misbehaviour::StallHandshake) {
        while (c.waitReadable(100) == 0) {
        }
        return;
    }
    if (mis == Misbehaviour::GarbageVersion) {
        c.sendAll("HTTP/1.1 400\n", 12);
        return;
    }
    if (opt_.version.size() != 12 || !c.sendAll(opt_.version.data(), 12))
        return;
    char clientVersion[12];
    if (!c.recvAll(clientVersion, 12))
        return;
    const int minor = (clientVersion[8] - '0') * 100 + (clientVersion[9] - '0') * 10 + (clientVersion[10] - '0');
    std::vector<std::uint8_t> offered = opt_.securityTypes;
    if (offered.empty() || mis == Misbehaviour::UnknownSecurity)
        offered = {mis == Misbehaviour::UnknownSecurity ? std::uint8_t{99}
                                                        : (opt_.vncAuth ? std::uint8_t{2} : std::uint8_t{1})};
    std::uint8_t secType = offered.front();
    Bytes b;
    if (minor >= 7) {
        p8(b, static_cast<unsigned>(offered.size()));
        b.insert(b.end(), offered.begin(), offered.end());
        if (!c.sendAll(b))
            return;
        std::uint8_t chosen = 0;
        if (!c.recvAll(&chosen, 1) || std::find(offered.begin(), offered.end(), chosen) == offered.end())
            return;
        secType = chosen;
    } else {
        p32(b, secType);
        if (!c.sendAll(b))
            return;
    }
    if (secType == 30 || secType == 33) {
        AppleCreds creds;
        const bool got =
            secType == 30 ? appleDhServer(c, opt_.appleDhKeyBytes, creds) : appleRsaServer(c, opt_.appleRsaBits, creds);
        if (!got)
            return;
        const bool ok = !opt_.appleUsername.empty() && creds.user == opt_.appleUsername && creds.pass == opt_.password;
        {
            std::lock_guard lock(mu_);
            auth_.push_back(AuthAttempt{secType, creds.user, ok, creds.paddingRandom});
        }
        b.clear();
        p32(b, ok ? 0 : 1);
        if (!ok) {
            const std::string reason = "Authentication failed";
            p32(b, static_cast<std::uint32_t>(reason.size()));
            b.insert(b.end(), reason.begin(), reason.end());
        }
        if (ok && opt_.serverInitDelayMs) {
            // macOS-style approval wait: the result arrives only once "the person at the Mac" has agreed.
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(opt_.serverInitDelayMs);
            while (std::chrono::steady_clock::now() < until)
                if (c.waitReadable(20) < 0 || stop_)
                    return;
        }
        if (!c.sendAll(b) || !ok)
            return;
    } else if (secType != 1 && secType != 2) {
        return;  // offered for negotiation tests only
    } else if (secType == 2) {
        std::uint8_t challenge[16], expected[16], got[16];
        std::mt19937 rng(std::random_device{}());
        for (auto& ch : challenge)
            ch = static_cast<std::uint8_t>(rng());
        if (!c.sendAll(challenge, 16) || !c.recvAll(got, 16))
            return;
        vncAuthResponse({reinterpret_cast<const std::uint8_t*>(opt_.password.data()), opt_.password.size()}, challenge,
                        expected);
        b.clear();
        if (std::memcmp(expected, got, 16) != 0) {
            p32(b, 1);
            if (minor >= 8) {
                const std::string reason = "Authentication failed";
                p32(b, static_cast<std::uint32_t>(reason.size()));
                b.insert(b.end(), reason.begin(), reason.end());
            }
            c.sendAll(b);
            return;
        }
        p32(b, 0);
        if (!c.sendAll(b))
            return;
    } else if (minor >= 8) {
        b.clear();
        p32(b, 0);
        if (!c.sendAll(b))
            return;
    }
    std::uint8_t shared = 0;
    if (!c.recvAll(&shared, 1))
        return;

    std::uint32_t W = opt_.width, H = opt_.height;
    curW_ = static_cast<std::uint16_t>(W);
    curH_ = static_cast<std::uint16_t>(H);
    Encoder enc;
    enc.codec = PixelCodec(opt_.nativeFormat);
    b.clear();
    if (mis == Misbehaviour::HugeDimensions) {
        p16(b, 65535);
        p16(b, 65535);
    } else {
        p16(b, W);
        p16(b, H);
    }
    std::uint8_t pf[16];
    opt_.nativeFormat.serialize(pf);
    b.insert(b.end(), pf, pf + 16);
    if (mis == Misbehaviour::HugeName)
        p32(b, 0x7FFFFFFFu);
    else
        p32(b, static_cast<std::uint32_t>(opt_.desktopName.size()));
    b.insert(b.end(), opt_.desktopName.begin(), opt_.desktopName.end());
    if (!c.sendAll(b))
        return;
    if (opt_.sendExtensionMessages) {
        Bytes x;
        p8(x, 150);  // EndOfContinuousUpdates
        p8(x, 248);
        p8(x, 0);
        p8(x, 0);
        p8(x, 0);
        p32(x, 0);
        p8(x, 4);
        p32(x, 0x12345678);  // ServerFence
        p8(x, 250);
        p8(x, 0);
        p8(x, 1);
        p8(x, 0);  // xvp fail
        if (!c.sendAll(x))
            return;
    }

    std::vector<std::int32_t> clientEncodings = {0};
    auto clientHas = [&](std::int32_t e) {
        return std::find(clientEncodings.begin(), clientEncodings.end(), e) != clientEncodings.end();
    };
    const auto t0 = std::chrono::steady_clock::now();
    auto frameNow = [&]() -> std::uint32_t {
        if (!opt_.animate)
            return 0;
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() / 100);
    };
    bool pendingRequest = false, needFull = true, cursorSent = false, extSent = false;
    bool continuous = false;  // EnableContinuousUpdates: behaves like a request that is always pending
    std::int64_t sentFrame = -1;
    unsigned updatesSent = 0;
    int pendingResizeReply = -1;  // status code to report for a client SetDesktopSize
    Bytes pendingOut;             // queued non-update messages (cut text, bell)
    // Extended clipboard (rfbproto): messages ride in Client/ServerCutText with a negative length.
    constexpr std::uint32_t kText = 1u << 0, kCaps = 1u << 24, kRequest = 1u << 25, kPeek = 1u << 26,
                            kNotify = 1u << 27, kProvide = 1u << 28;
    bool extClip = false;  // client advertised the pseudo-encoding and we sent our caps
    std::string clipEcho;  // text handed to the client when it requests our clipboard
    auto queueExtClip = [&](std::uint32_t flags, const Bytes& payload) {
        p8(pendingOut, 3);
        p8(pendingOut, 0);
        p8(pendingOut, 0);
        p8(pendingOut, 0);
        p32(pendingOut, 0u - static_cast<std::uint32_t>(4 + payload.size()));
        p32(pendingOut, flags);
        pendingOut.insert(pendingOut.end(), payload.begin(), payload.end());
    };
    auto echoCutText = [&](std::string text) {  // shared by the legacy and the extended path
        if (text == "bell")
            p8(pendingOut, 2);
        else if (extClip) {
            clipEcho = "echo:" + text;
            queueExtClip(kNotify | kText, {});
        } else {
            const std::string reply = "echo:" + text;
            p8(pendingOut, 3);
            p8(pendingOut, 0);
            p8(pendingOut, 0);
            p8(pendingOut, 0);
            p32(pendingOut, static_cast<std::uint32_t>(reply.size()));
            pendingOut.insert(pendingOut.end(), reply.begin(), reply.end());
        }
        record({.kind = InputEvent::Kind::CutText, .text = std::move(text)});
    };

    auto sendUpdate = [&]() -> bool {
        const std::uint32_t frame = frameNow();
        Bytes u;
        unsigned nrects = 0;
        Bytes rects;
        if (mis == Misbehaviour::ResizeMidStream && updatesSent == 1 && clientHas(-223)) {
            W = std::max<std::uint32_t>(16, W / 2);
            H = std::max<std::uint32_t>(16, H / 2);
            curW_ = static_cast<std::uint16_t>(W);
            curH_ = static_cast<std::uint16_t>(H);
            rectHeader(rects, 0, 0, W, H, -223);
            ++nrects;
        }
        if (opt_.extendedDesktopSize && clientHas(-308) && (!extSent || pendingResizeReply >= 0)) {
            const unsigned reason = pendingResizeReply >= 0 ? 1 : 0,
                           status = pendingResizeReply >= 0 ? static_cast<unsigned>(pendingResizeReply) : 0;
            rectHeader(rects, reason, status, W, H, -308);
            p8(rects, 1);
            p8(rects, 0);
            p8(rects, 0);
            p8(rects, 0);
            p32(rects, 1);
            p16(rects, 0);
            p16(rects, 0);
            p16(rects, W);
            p16(rects, H);
            p32(rects, 0);
            ++nrects;
            extSent = true;
            pendingResizeReply = -1;
        }
        if (opt_.sendCursor && clientHas(-239) && !cursorSent) {
            const unsigned cw = 12, ch = 10;
            rectHeader(rects, 2, 3, cw, ch, -239);
            for (unsigned j = 0; j < ch; ++j)
                for (unsigned i = 0; i < cw; ++i)
                    enc.pix(rects, (i + j) % 2 ? 0xFFFFFFFFu : 0xFF000000u);
            for (unsigned j = 0; j < ch; ++j) {  // mask: left 8 columns opaque, rest transparent
                p8(rects, 0xFF);
                p8(rects, 0x00);
            }
            ++nrects;
            cursorSent = true;
        }
        Image im;
        im.w = W;
        im.h = H;
        im.px.resize(static_cast<std::size_t>(W) * H);
        for (std::uint32_t y = 0; y < H; ++y)
            for (std::uint32_t x = 0; x < W; ++x)
                im.px[y * W + x] = enc.codec.quantise(patternPixel(x, y, W, H, frame));
        std::int32_t use = 0;
        if (opt_.forceEncoding != -1000)
            use = opt_.forceEncoding;
        else
            for (std::int32_t e : clientEncodings)
                if (e >= 0 && e != 1 &&
                    std::find(opt_.enabledEncodings.begin(), opt_.enabledEncodings.end(), e) !=
                        opt_.enabledEncodings.end()) {
                    use = e;
                    break;
                }
        if (mis == Misbehaviour::OversizedRect) {
            rectHeader(rects, W - 8, H - 8, 64, 64, 0);
            rects.resize(rects.size() + 64 * 64 * 4);
            ++nrects;
        } else if (mis == Misbehaviour::ZlibBomb) {
            rectHeader(rects, 0, 0, 16, 16, 16);
            Bytes bomb(64u << 20, 0);
            const Bytes z = enc.zrle.run(bomb);
            p32(rects, static_cast<std::uint32_t>(z.size()));
            rects.insert(rects.end(), z.begin(), z.end());
            ++nrects;
        } else {
            // Split into bands so every update exercises multi-rect parsing.
            const unsigned bandH = use == 7 ? 48 : 100, bandW = use == 7 ? 160 : W;
            for (unsigned y = 0; y < H; y += bandH)
                for (unsigned x = 0; x < W; x += bandW) {
                    const unsigned w = std::min<unsigned>(bandW, W - x), h = std::min<unsigned>(bandH, H - y);
                    rectHeader(rects, x, y, w, h, use);
                    switch (use) {
                        case 2:
                            enc.rre(rects, im, x, y, w, h);
                            break;
                        case 5:
                            enc.hextile(rects, im, x, y, w, h);
                            break;
                        case 16:
                            enc.zrleRect(rects, im, x, y, w, h);
                            break;
                        case 7:
                            enc.tightRect(rects, im, x, y, w, h);
                            break;
                        default:
                            enc.raw(rects, im, x, y, w, h);
                            break;
                    }
                    ++nrects;
                }
            if (clientHas(1) &&
                std::find(opt_.enabledEncodings.begin(), opt_.enabledEncodings.end(), 1) !=
                    opt_.enabledEncodings.end() &&
                opt_.forceEncoding == -1000 && W >= 64 && H >= 64) {
                // CopyRect: duplicate the top-left 32x32 block to (W-32, H-32).
                rectHeader(rects, W - 32, H - 32, 32, 32, 1);
                p16(rects, 0);
                p16(rects, 0);
                ++nrects;
            }
        }
        const bool useLastRect = clientHas(-224) && (updatesSent % 2 == 1);
        p8(u, 0);
        p8(u, 0);
        p16(u, useLastRect ? 0xFFFF : nrects);
        u.insert(u.end(), rects.begin(), rects.end());
        if (useLastRect)
            rectHeader(u, 0, 0, 0, 0, -224);
        if (mis == Misbehaviour::TruncatedStream) {
            c.sendAll(u.data(), u.size() / 2);
            return false;
        }
        sentFrame = frame;
        needFull = false;
        ++updatesSent;
        jpegRects_ = jpegRects_.load() + std::exchange(enc.jpegRects, 0);
        return c.sendAll(u);
    };

    for (;;) {
        if (!pendingOut.empty()) {
            if (!c.sendAll(pendingOut))
                return;
            pendingOut.clear();
        }
        if (pendingRequest &&
            (needFull || pendingResizeReply >= 0 || static_cast<std::int64_t>(frameNow()) != sentFrame ||
             (mis == Misbehaviour::ResizeMidStream && updatesSent == 1))) {
            pendingRequest = continuous;
            if (mis == Misbehaviour::HugeCutText) {
                Bytes t;
                p8(t, 3);
                p8(t, 0);
                p8(t, 0);
                p8(t, 0);
                p32(t, 0x7FFFFFF0u);  // (lengths >= 2^31 are extended clipboard messages)
                t.resize(t.size() + 4096, 'A');
                c.sendAll(t);
                // then behave: the client must skip the bogus text without allocating; we just close.
                return;
            }
            if (!sendUpdate())
                return;
        }
        const int w = c.waitReadable(opt_.animate ? 20 : 100);
        if (w < 0)
            return;
        if (w == 0)
            continue;
        std::uint8_t type = 0;
        if (!c.recvAll(&type, 1))
            return;
        std::uint8_t m[32];
        switch (type) {
            case 0: {
                if (!c.recvAll(m, 19))
                    return;
                record({.kind = InputEvent::Kind::SetPixelFormat});
                if (!opt_.ignoreSetPixelFormat) {
                    const PixelFormat npf = PixelFormat::parse(m + 3);
                    if (npf.valid() && npf.trueColour)
                        enc.codec = PixelCodec(npf);
                }
                break;
            }
            case 2: {
                if (!c.recvAll(m, 3))
                    return;
                const unsigned n = (m[1] << 8) | m[2];
                clientEncodings.clear();
                std::string list;
                for (unsigned i = 0; i < n; ++i) {
                    if (!c.recvAll(m, 4))
                        return;
                    const auto e = static_cast<std::int32_t>((static_cast<std::uint32_t>(m[0]) << 24) | (m[1] << 16) |
                                                             (m[2] << 8) | m[3]);
                    clientEncodings.push_back(e);
                    list += std::to_string(e) + " ";
                }
                record({.kind = InputEvent::Kind::SetEncodings, .text = list});
                enc.jpeg = false;
                enc.jpegWrongSize = mis == Misbehaviour::JpegWrongSize;
                enc.jpegTruncated = mis == Misbehaviour::JpegTruncated;
                if (opt_.tightJpeg || enc.jpegWrongSize || enc.jpegTruncated)
                    for (std::int32_t e : clientEncodings)
                        enc.jpeg = enc.jpeg || (e >= -32 && e <= -23);
                if (opt_.extendedClipboard && !extClip && clientHas(static_cast<std::int32_t>(0xC0A1E5CEu))) {
                    extClip = true;
                    Bytes sizes;
                    p32(sizes, 0);  // text: no unsolicited provide, announce first (as TigerVNC does)
                    queueExtClip(kCaps | kText | kRequest | kPeek | kNotify | kProvide, sizes);
                }
                break;
            }
            case 3: {
                if (!c.recvAll(m, 9))
                    return;
                pendingRequest = true;
                if (m[0] == 0)
                    needFull = true;
                record({.kind = InputEvent::Kind::UpdateRequest, .incremental = m[0] != 0});
                break;
            }
            case 4: {
                if (!c.recvAll(m, 7))
                    return;
                const std::uint32_t ks = (static_cast<std::uint32_t>(m[3]) << 24) | (m[4] << 16) | (m[5] << 8) | m[6];
                record({.kind = InputEvent::Kind::Key, .keysym = ks, .down = m[0] != 0});
                break;
            }
            case 5: {
                if (!c.recvAll(m, 5))
                    return;
                record({.kind = InputEvent::Kind::Pointer,
                        .x = static_cast<std::uint16_t>((m[1] << 8) | m[2]),
                        .y = static_cast<std::uint16_t>((m[3] << 8) | m[4]),
                        .buttons = m[0]});
                break;
            }
            case 6: {
                if (!c.recvAll(m, 7))
                    return;
                std::uint32_t len = (static_cast<std::uint32_t>(m[3]) << 24) | (m[4] << 16) | (m[5] << 8) | m[6];
                const bool extended = extClip && (len & 0x80000000u) != 0;
                if (extended)
                    len = 0u - len;
                if (len > (8u << 20))
                    return;
                std::string text(len, '\0');
                if (len && !c.recvAll(text.data(), len))
                    return;
                if (!extended) {  // legacy Latin-1: echo back as ServerCutText
                    echoCutText(std::move(text));
                    break;
                }
                if (len < 4)
                    return;
                const auto* body = reinterpret_cast<const std::uint8_t*>(text.data());
                const std::uint32_t flags =
                    (static_cast<std::uint32_t>(body[0]) << 24) | (body[1] << 16) | (body[2] << 8) | body[3];
                if (flags & kCaps)
                    break;  // the client's capabilities
                if ((flags & kNotify) && (flags & kText))
                    queueExtClip(kRequest | kText, {});  // fetch what it announced
                else if (flags & kPeek)
                    queueExtClip(kNotify | (clipEcho.empty() ? 0u : kText), {});
                else if ((flags & kRequest) && (flags & kText)) {
                    Bytes plain;
                    p32(plain, static_cast<std::uint32_t>(clipEcho.size() + 1));
                    plain.insert(plain.end(), clipEcho.begin(), clipEcho.end());
                    p8(plain, 0);
                    Deflater z;  // one stream per message
                    queueExtClip(kProvide | kText, z.run(plain));
                } else if ((flags & kProvide) && (flags & kText)) {
                    Bytes plain(len * 64 + 1024);  // test server: generous, bounded by the 8 MiB message cap
                    z_stream z{};
                    if (inflateInit(&z) != Z_OK)
                        return;
                    z.next_in = const_cast<Bytef*>(body + 4);
                    z.avail_in = static_cast<uInt>(len - 4);
                    z.next_out = plain.data();
                    z.avail_out = static_cast<uInt>(plain.size());
                    const int rc = inflate(&z, Z_SYNC_FLUSH);
                    plain.resize(plain.size() - z.avail_out);
                    inflateEnd(&z);
                    if ((rc != Z_OK && rc != Z_STREAM_END) || plain.size() < 4)
                        return;
                    const std::uint32_t n =
                        (static_cast<std::uint32_t>(plain[0]) << 24) | (plain[1] << 16) | (plain[2] << 8) | plain[3];
                    if (n == 0 || n > plain.size() - 4 || plain[4 + n - 1] != 0)
                        return;  // must be NUL-terminated
                    std::string got;
                    for (std::uint32_t i = 0; i + 1 < n; ++i) {  // CRLF on the wire -> LF
                        const char ch = static_cast<char>(plain[4 + i]);
                        if (ch == '\r' && i + 2 < n && plain[4 + i + 1] == '\n')
                            continue;
                        got.push_back(ch);
                    }
                    echoCutText(std::move(got));
                }
                break;
            }
            case 251: {
                if (!c.recvAll(m, 7))
                    return;
                const unsigned w2 = (m[1] << 8) | m[2], h2 = (m[3] << 8) | m[4], n = m[5];
                for (unsigned i = 0; i < n; ++i) {
                    std::uint8_t s[16];
                    if (!c.recvAll(s, 16))
                        return;
                }
                record({.kind = InputEvent::Kind::SetDesktopSize,
                        .w = static_cast<std::uint16_t>(w2),
                        .h = static_cast<std::uint16_t>(h2)});
                if (opt_.ignoreSetDesktopSize)
                    break;  // a server that never answers
                if (opt_.allowResize && w2 >= 16 && h2 >= 16 && w2 <= 4096 && h2 <= 4096) {
                    W = opt_.resizeGrantWidth ? opt_.resizeGrantWidth : w2;
                    H = opt_.resizeGrantHeight ? opt_.resizeGrantHeight : h2;
                    curW_ = static_cast<std::uint16_t>(W);
                    curH_ = static_cast<std::uint16_t>(H);
                    pendingResizeReply = 0;
                    needFull = true;
                } else {
                    pendingResizeReply = opt_.resizeRefusalStatus;  // default 1: administratively prohibited
                }
                pendingRequest = true;
                break;
            }
            case 150: {  // EnableContinuousUpdates: enable, x, y, w, h
                if (!c.recvAll(m, 9))
                    return;
                continuous = m[0] != 0;
                record({.kind = InputEvent::Kind::UpdateRequest, .incremental = true});
                if (continuous) {
                    pendingRequest = true;
                } else {
                    Bytes e;
                    p8(e, 150);  // EndOfContinuousUpdates confirms the disable
                    pendingOut.insert(pendingOut.end(), e.begin(), e.end());
                }
                break;
            }
            case 248: {  // ClientFence: 3 padding, flags, length, payload
                if (!c.recvAll(m, 8))
                    return;
                const std::size_t len = m[7];
                if (len > 64)
                    return;
                std::uint8_t payload[64];
                if (len && !c.recvAll(payload, len))
                    return;
                break;
            }
            default:
                return;
        }
    }
}

}  // namespace remotewm::rfb::testing
