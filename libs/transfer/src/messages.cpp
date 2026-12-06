#include "remotewm/transfer/messages.h"

#include <cstring>

namespace remotewm::transfer {

namespace {

constexpr std::uint8_t kVersion = 1;
enum : std::uint8_t {
    kOffer = 1,
    kAccept,
    kRead,
    kData,
    kReadFailed,
    kDigestRequest,
    kDigest,
    kComplete,
    kCancel,
    kPull,
};

struct Writer {
    std::vector<std::uint8_t> b;
    void u8(std::uint8_t v) { b.push_back(v); }
    void u16(std::uint16_t v) {
        for (int i = 0; i < 2; ++i)
            b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i)
            b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void raw(const void* p, std::size_t n) {
        const auto* c = static_cast<const std::uint8_t*>(p);
        b.insert(b.end(), c, c + n);
    }
    void head(std::uint8_t type, const TransferId& id) {
        u8(type);
        u8(kVersion);
        raw(id.bytes.data(), 16);
    }
    void reason(const std::string& r) {
        const std::size_t n = std::min<std::size_t>(r.size(), 255);
        u8(static_cast<std::uint8_t>(n));
        raw(r.data(), n);
    }
};

struct Reader {
    std::span<const std::uint8_t> s;
    std::size_t p = 0;
    bool ok = true;
    bool need(std::size_t n) {
        if (!ok || s.size() - p < n)
            ok = false;
        return ok;
    }
    std::uint64_t le(int n) {
        if (!need(static_cast<std::size_t>(n)))
            return 0;
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i)
            v |= std::uint64_t(s[p + i]) << (8 * i);
        p += static_cast<std::size_t>(n);
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(le(1)); }
    std::uint16_t u16() { return static_cast<std::uint16_t>(le(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(le(4)); }
    std::uint64_t u64() { return le(8); }
    std::string str(std::size_t n) {
        if (!need(n))
            return {};
        std::string r(reinterpret_cast<const char*>(s.data() + p), n);
        p += n;
        return r;
    }
    std::size_t left() const { return s.size() - p; }
};

}  // namespace

const TransferId& transferIdOf(const Message& m) noexcept {
    return std::visit([](const auto& v) -> const TransferId& { return v.id; }, m);
}

const char* typeName(const Message& m) noexcept {
    static const char* names[] = {"offer",          "accept", "read",     "data",   "read_failed",
                                  "digest_request", "digest", "complete", "cancel", "pull"};
    return names[m.index()];
}

std::size_t maxMessageBytes(const Limits& limits) noexcept {
    return std::max<std::size_t>(limits.maxManifestBytes, std::size_t(limits.maxReadBytes) + 64);
}

std::vector<std::uint8_t> encode(const Message& message) {
    Writer w;
    std::visit(
        [&](const auto& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, Offer>) {
                w.head(kOffer, m.id);
                w.u8(m.speculative ? 1 : 0);
                w.u32(static_cast<std::uint32_t>(m.manifest.entries.size()));
                for (const Entry& e : m.manifest.entries) {
                    w.u32(e.id);
                    w.u8(static_cast<std::uint8_t>(e.kind));
                    w.u64(e.size);
                    w.u64(static_cast<std::uint64_t>(e.mtimeNs));
                    const std::size_t n = std::min<std::size_t>(e.path.size(), 0xFFFF);
                    w.u16(static_cast<std::uint16_t>(n));
                    w.raw(e.path.data(), n);
                }
            } else if constexpr (std::is_same_v<T, Accept>) {
                w.head(kAccept, m.id);
            } else if constexpr (std::is_same_v<T, ReadRequest>) {
                w.head(kRead, m.id);
                w.u32(m.req);
                w.u32(m.entry);
                w.u64(m.offset);
                w.u32(m.length);
                w.u8(static_cast<std::uint8_t>(m.priority));
            } else if constexpr (std::is_same_v<T, Data>) {
                w.head(kData, m.id);
                w.u32(m.req);
                w.u32(m.entry);
                w.u64(m.offset);
                w.u8(m.flags);
                w.u32(static_cast<std::uint32_t>(m.bytes.size()));
                w.raw(m.bytes.data(), m.bytes.size());
            } else if constexpr (std::is_same_v<T, ReadFailed>) {
                w.head(kReadFailed, m.id);
                w.u32(m.req);
                w.reason(m.reason);
            } else if constexpr (std::is_same_v<T, DigestRequest>) {
                w.head(kDigestRequest, m.id);
                w.u32(m.entry);
            } else if constexpr (std::is_same_v<T, DigestReply>) {
                w.head(kDigest, m.id);
                w.u32(m.entry);
                w.raw(m.sha256.data(), 32);
            } else if constexpr (std::is_same_v<T, Complete>) {
                w.head(kComplete, m.id);
            } else if constexpr (std::is_same_v<T, Cancel>) {
                w.head(kCancel, m.id);
                w.reason(m.reason);
            } else if constexpr (std::is_same_v<T, Pull>) {
                w.head(kPull, m.id);
            }
        },
        message);
    return std::move(w.b);
}

namespace {
bool validReason(const std::string& r) {
    if (r.empty())
        return false;
    for (char c : r)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
            return false;
    return true;
}
}  // namespace

Result<Message> decode(std::span<const std::uint8_t> payload, const Limits& limits) {
    if (payload.size() > maxMessageBytes(limits))
        return fail(ErrorCode::ResourceExhausted, "transfer message too large");
    Reader r{payload};
    const std::uint8_t type = r.u8();
    const std::uint8_t version = r.u8();
    TransferId id;
    if (r.need(16)) {
        std::memcpy(id.bytes.data(), payload.data() + r.p, 16);
        r.p += 16;
    }
    if (!r.ok)
        return fail(ErrorCode::ProtocolError, "truncated transfer message");
    if (version != kVersion)
        return fail(ErrorCode::ProtocolError, "unknown transfer message version");
    if (id.isNull())
        return fail(ErrorCode::ProtocolError, "null transfer id");
    auto reasonField = [&](std::string& out) -> bool {
        const std::uint8_t n = r.u8();
        if (n > limits.maxReasonBytes) {
            r.ok = false;
            return false;
        }
        out = r.str(n);
        return r.ok && validReason(out);
    };
    Message m;
    switch (type) {
        case kOffer: {
            Offer o;
            o.id = id;
            const std::uint8_t flags = r.u8();
            if (flags & ~1u)
                return fail(ErrorCode::ProtocolError, "unknown offer flags");
            o.speculative = flags & 1;
            const std::uint32_t count = r.u32();
            if (!r.ok)
                return fail(ErrorCode::ProtocolError, "truncated offer");
            if (count > limits.maxEntries)
                return fail(ErrorCode::ResourceExhausted, "too many entries");
            constexpr std::size_t kMinEntry = 4 + 1 + 8 + 8 + 2;
            if (count > r.left() / kMinEntry)
                return fail(ErrorCode::ProtocolError, "entry count larger than the message");
            o.manifest.entries.reserve(count);
            for (std::uint32_t i = 0; i < count && r.ok; ++i) {
                Entry e;
                e.id = r.u32();
                const std::uint8_t kind = r.u8();
                if (kind > 1)
                    return fail(ErrorCode::ProtocolError, "bad entry kind");
                e.kind = static_cast<EntryKind>(kind);
                e.size = r.u64();
                e.mtimeNs = static_cast<std::int64_t>(r.u64());
                const std::uint16_t n = r.u16();
                if (n > limits.maxPathBytes)
                    return fail(ErrorCode::ResourceExhausted, "path too long");
                e.path = r.str(n);
                o.manifest.entries.push_back(std::move(e));
            }
            if (!r.ok)
                return fail(ErrorCode::ProtocolError, "truncated offer");
            if (auto s = validateManifest(o.manifest, limits); !s)
                return std::unexpected(s.error());
            m = std::move(o);
            break;
        }
        case kAccept:
            m = Accept{id};
            break;
        case kRead: {
            ReadRequest q;
            q.id = id;
            q.req = r.u32();
            q.entry = r.u32();
            q.offset = r.u64();
            q.length = r.u32();
            const std::uint8_t pr = r.u8();
            if (!r.ok)
                return fail(ErrorCode::ProtocolError, "truncated read");
            if (pr > 1)
                return fail(ErrorCode::ProtocolError, "bad priority");
            if (q.length == 0 || q.length > limits.maxReadBytes)
                return fail(ErrorCode::ResourceExhausted, "read length out of range");
            q.priority = static_cast<Priority>(pr);
            m = q;
            break;
        }
        case kData: {
            Data d;
            d.id = id;
            d.req = r.u32();
            d.entry = r.u32();
            d.offset = r.u64();
            d.flags = r.u8();
            const std::uint32_t n = r.u32();
            if (!r.ok)
                return fail(ErrorCode::ProtocolError, "truncated data");
            if (n > limits.maxReadBytes)
                return fail(ErrorCode::ResourceExhausted, "data larger than a read");
            if (!r.need(n))
                return fail(ErrorCode::ProtocolError, "truncated data");
            d.bytes.assign(payload.begin() + static_cast<std::ptrdiff_t>(r.p),
                           payload.begin() + static_cast<std::ptrdiff_t>(r.p + n));
            r.p += n;
            m = std::move(d);
            break;
        }
        case kReadFailed: {
            ReadFailed f;
            f.id = id;
            f.req = r.u32();
            if (!reasonField(f.reason))
                return fail(ErrorCode::ProtocolError, "bad reason");
            m = std::move(f);
            break;
        }
        case kDigestRequest:
            m = DigestRequest{id, r.u32()};
            break;
        case kDigest: {
            DigestReply d;
            d.id = id;
            d.entry = r.u32();
            if (r.need(32)) {
                std::memcpy(d.sha256.data(), payload.data() + r.p, 32);
                r.p += 32;
            }
            m = d;
            break;
        }
        case kComplete:
            m = Complete{id};
            break;
        case kCancel: {
            Cancel c;
            c.id = id;
            if (!reasonField(c.reason))
                return fail(ErrorCode::ProtocolError, "bad reason");
            m = std::move(c);
            break;
        }
        case kPull:
            m = Pull{id};
            break;
        default:
            return fail(ErrorCode::ProtocolError, "unknown transfer message type");
    }
    if (!r.ok)
        return fail(ErrorCode::ProtocolError, "truncated transfer message");
    if (r.left() != 0)
        return fail(ErrorCode::ProtocolError, "trailing bytes in transfer message");
    return m;
}

}  // namespace remotewm::transfer
