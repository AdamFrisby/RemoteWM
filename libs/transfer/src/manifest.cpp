#include "remotewm/transfer/manifest.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <random>
#include <set>
#include <unordered_set>

namespace remotewm::transfer {

namespace fs = std::filesystem;

// ---- TransferId -----------------------------------------------------------------------------------------------
TransferId TransferId::random() {
    std::random_device rd;  // getrandom() on Linux
    TransferId id;
    for (std::size_t i = 0; i < id.bytes.size(); i += 4) {
        const std::uint32_t v = rd();
        for (std::size_t k = 0; k < 4; ++k)
            id.bytes[i + k] = static_cast<std::uint8_t>(v >> (8 * k));
    }
    if (id.isNull())
        id.bytes[0] = 1;
    return id;
}

std::optional<TransferId> TransferId::parse(std::string_view hex) {
    if (hex.size() != 32)
        return std::nullopt;
    TransferId id;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < 16; ++i) {
        const int hi = nib(hex[2 * i]), lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return std::nullopt;
        id.bytes[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    if (id.isNull())
        return std::nullopt;
    return id;
}

std::string TransferId::str() const {
    return toHex(bytes);
}
bool TransferId::isNull() const noexcept {
    return std::all_of(bytes.begin(), bytes.end(), [](std::uint8_t b) { return b == 0; });
}

std::string toHex(std::span<const std::uint8_t> bytes) {
    static const char* d = "0123456789abcdef";
    std::string s;
    s.reserve(bytes.size() * 2);
    for (auto b : bytes) {
        s += d[b >> 4];
        s += d[b & 15];
    }
    return s;
}

// ---- Manifest -------------------------------------------------------------------------------------------------
std::uint64_t Manifest::totalBytes() const noexcept {
    std::uint64_t t = 0;
    for (const auto& e : entries)
        if (e.kind == EntryKind::File)
            t += e.size;
    return t;
}
std::size_t Manifest::fileCount() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(entries.begin(), entries.end(), [](const Entry& e) { return e.kind == EntryKind::File; }));
}
const Entry* Manifest::find(std::uint32_t id) const noexcept {
    for (const auto& e : entries)
        if (e.id == id)
            return &e;
    return nullptr;
}

namespace {
// Decodes one code point; returns length or 0 when invalid.
std::size_t decodeUtf8(std::string_view s, std::size_t i, std::uint32_t& cp) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
        cp = b0;
        return 1;
    }
    std::size_t n;
    std::uint32_t min;
    if ((b0 & 0xE0) == 0xC0) {
        n = 2;
        cp = b0 & 0x1F;
        min = 0x80;
    } else if ((b0 & 0xF0) == 0xE0) {
        n = 3;
        cp = b0 & 0x0F;
        min = 0x800;
    } else if ((b0 & 0xF8) == 0xF0) {
        n = 4;
        cp = b0 & 0x07;
        min = 0x10000;
    } else
        return 0;
    if (i + n > s.size())
        return 0;
    for (std::size_t k = 1; k < n; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0) != 0x80)
            return 0;
        cp = cp << 6 | (b & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;
    return n;
}
}  // namespace

std::optional<std::size_t> utf16Units(std::string_view s) noexcept {
    std::size_t units = 0;
    for (std::size_t i = 0; i < s.size();) {
        std::uint32_t cp;
        const std::size_t n = decodeUtf8(s, i, cp);
        if (n == 0)
            return std::nullopt;
        units += cp >= 0x10000 ? 2 : 1;
        i += n;
    }
    return units;
}
bool validUtf8(std::string_view s) noexcept {
    return utf16Units(s).has_value();
}

Status validateManifest(const Manifest& m, const Limits& limits) {
    if (m.entries.size() > limits.maxEntries)
        return fail(ErrorCode::ResourceExhausted, "too many entries");
    std::uint64_t total = 0;
    std::unordered_set<std::uint32_t> ids;
    std::unordered_set<std::string_view> paths, dirs;
    ids.reserve(m.entries.size());
    paths.reserve(m.entries.size());
    for (const Entry& e : m.entries) {
        if (e.id == 0 || !ids.insert(e.id).second)
            return fail(ErrorCode::ProtocolError, "entry id zero or duplicate");
        if (e.kind != EntryKind::File && e.kind != EntryKind::Directory)
            return fail(ErrorCode::ProtocolError, "bad entry kind");
        if (e.kind == EntryKind::Directory && e.size != 0)
            return fail(ErrorCode::ProtocolError, "directory with a size");
        if (e.path.empty() || e.path.size() > limits.maxPathBytes)
            return fail(ErrorCode::ResourceExhausted, "path empty or too long");
        if (!validUtf8(e.path))
            return fail(ErrorCode::ProtocolError, "path is not UTF-8");
        std::uint32_t depth = 0;
        std::size_t start = 0;
        for (;;) {
            const std::size_t slash = e.path.find('/', start);
            const std::string_view comp =
                std::string_view(e.path).substr(start, slash == std::string::npos ? std::string::npos : slash - start);
            if (comp.empty() || comp == "." || comp == ".." || comp.find('\0') != std::string_view::npos)
                return fail(ErrorCode::ProtocolError, "bad path component");
            if (*utf16Units(comp) > limits.maxNameUnits)
                return fail(ErrorCode::ResourceExhausted, "name too long");
            if (++depth > limits.maxDepth)
                return fail(ErrorCode::ResourceExhausted, "path too deep");
            if (slash == std::string::npos)
                break;
            start = slash + 1;
        }
        if (const std::size_t slash = e.path.rfind('/'); slash != std::string::npos) {
            if (!dirs.contains(std::string_view(e.path).substr(0, slash)))
                return fail(ErrorCode::ProtocolError, "parent directory not listed before its entry");
        }
        if (!paths.insert(e.path).second)
            return fail(ErrorCode::ProtocolError, "duplicate path");
        if (e.kind == EntryKind::Directory)
            dirs.insert(e.path);
        if (e.kind == EntryKind::File) {
            if (e.size > limits.maxTotalBytes || total + e.size > limits.maxTotalBytes)
                return fail(ErrorCode::ResourceExhausted, "total size over the limit");
            total += e.size;
        }
    }
    return {};
}

// ---- buildManifest --------------------------------------------------------------------------------------------
namespace {

std::int64_t mtimeOf(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec)
        return 0;
    const auto sys = std::chrono::file_clock::to_sys(t);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(sys.time_since_epoch()).count();
}

std::string withSuffix(const std::string& name, int n, bool directory) {
    const std::string suffix = " (" + std::to_string(n) + ")";
    if (directory)
        return name + suffix;
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0)
        return name + suffix;
    return name.substr(0, dot) + suffix + name.substr(dot);
}

struct Builder {
    const Limits& limits;
    LocalManifest out;
    std::uint64_t total = 0;
    std::uint32_t nextId = 1;

    bool nameOk(const std::string& name) {
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
            name.find('\0') != std::string::npos)
            return false;
        auto u = utf16Units(name);
        return u && *u <= limits.maxNameUnits;
    }

    Status add(const fs::path& local, const std::string& rel, std::uint32_t depth) {
        if (depth > limits.maxDepth)
            return fail(ErrorCode::ResourceExhausted, "directory tree deeper than the limit");
        if (rel.size() > limits.maxPathBytes) {
            out.skipped.push_back({local.string(), "bad_name"});
            return {};
        }
        std::error_code ec;
        const auto st = fs::symlink_status(local, ec);  // never follows
        if (ec) {
            out.skipped.push_back({local.string(), "unreadable"});
            return {};
        }
        if (fs::is_symlink(st)) {
            out.skipped.push_back({local.string(), "symlink"});
            return {};
        }
        if (fs::is_regular_file(st)) {
            const std::uint64_t size = fs::file_size(local, ec);
            if (ec) {
                out.skipped.push_back({local.string(), "unreadable"});
                return {};
            }
            if (out.manifest.entries.size() >= limits.maxEntries)
                return fail(ErrorCode::ResourceExhausted, "too many files");
            if (size > limits.maxTotalBytes - total)
                return fail(ErrorCode::ResourceExhausted, "files larger than the limit");
            total += size;
            out.manifest.entries.push_back(Entry{nextId++, rel, EntryKind::File, size, mtimeOf(local)});
            out.localPaths.push_back(local.string());
            return {};
        }
        if (!fs::is_directory(st)) {
            out.skipped.push_back({local.string(), "special_file"});
            return {};
        }
        if (out.manifest.entries.size() >= limits.maxEntries)
            return fail(ErrorCode::ResourceExhausted, "too many files");
        out.manifest.entries.push_back(Entry{nextId++, rel, EntryKind::Directory, 0, mtimeOf(local)});
        out.localPaths.push_back(local.string());
        std::vector<fs::path> children;
        fs::directory_iterator it(local, fs::directory_options::none, ec);
        if (ec) {
            out.skipped.push_back({local.string(), "unreadable"});
            return {};
        }
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            if (ec)
                break;
            children.push_back(it->path());
            if (children.size() > limits.maxEntries)
                return fail(ErrorCode::ResourceExhausted, "too many files");
        }
        std::sort(children.begin(), children.end());  // deterministic order
        for (const auto& child : children) {
            const std::string name = child.filename().string();
            if (!nameOk(name)) {
                out.skipped.push_back({child.string(), "bad_name"});
                continue;
            }
            if (auto s = add(child, rel + "/" + name, depth + 1); !s)
                return s;
        }
        return {};
    }
};

}  // namespace

Result<LocalManifest> buildManifest(std::span<const std::string> paths, const Limits& limits) {
    Builder b{limits, {}};
    std::set<std::string> topNames;
    for (const std::string& p : paths) {
        fs::path local(p);
        if (!local.is_absolute())
            return fail(ErrorCode::InvalidArgument, "manifest paths must be absolute");
        local = local.lexically_normal();
        if (local.filename().empty())
            local = local.parent_path();  // trailing '/'
        std::string name = local.filename().string();
        if (!b.nameOk(name)) {
            b.out.skipped.push_back({p, "bad_name"});
            continue;
        }
        std::error_code ec;
        const bool dir = fs::is_directory(fs::symlink_status(local, ec));
        std::string unique = name;
        for (int n = 2; topNames.contains(unique); ++n)
            unique = withSuffix(name, n, dir);
        if (!b.nameOk(unique)) {
            b.out.skipped.push_back({p, "bad_name"});
            continue;
        }
        const std::size_t before = b.out.manifest.entries.size();
        if (auto s = b.add(local, unique, 1); !s)
            return std::unexpected(s.error());
        if (b.out.manifest.entries.size() > before)
            topNames.insert(unique);
    }
    if (auto s = validateManifest(b.out.manifest, limits); !s)
        return std::unexpected(s.error());
    return std::move(b.out);
}

// ---- SHA-256 --------------------------------------------------------------------------------------------------
namespace {
constexpr std::uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
constexpr std::uint32_t rotr(std::uint32_t x, int n) noexcept {
    return x >> n | x << (32 - n);
}
}  // namespace

Sha256::Sha256() noexcept {
    reset();
}
void Sha256::reset() noexcept {
    h_ = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    used_ = 0;
    total_ = 0;
}
void Sha256::block(const std::uint8_t* p) noexcept {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = std::uint32_t(p[4 * i]) << 24 | std::uint32_t(p[4 * i + 1]) << 16 | std::uint32_t(p[4 * i + 2]) << 8 |
               p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + kK[i] + w[i];
        const std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += h;
}
void Sha256::update(const void* data, std::size_t size) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    total_ += size;
    if (used_) {
        const std::size_t take = std::min(size, 64 - used_);
        std::memcpy(buf_.data() + used_, p, take);
        used_ += take;
        p += take;
        size -= take;
        if (used_ < 64)
            return;
        block(buf_.data());
        used_ = 0;
    }
    for (; size >= 64; p += 64, size -= 64)
        block(p);
    if (size) {
        std::memcpy(buf_.data(), p, size);
        used_ = size;
    }
}
void Sha256::update(std::span<const std::uint8_t> d) noexcept {
    update(d.data(), d.size());
}
std::array<std::uint8_t, 32> Sha256::finish() noexcept {
    const std::uint64_t bits = total_ * 8;
    const std::uint8_t pad = 0x80;
    update(&pad, 1);
    const std::uint8_t zero = 0;
    while (used_ != 56)
        update(&zero, 1);
    std::uint8_t len[8];
    for (int i = 0; i < 8; ++i)
        len[i] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
    update(len, 8);
    std::array<std::uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < 4; ++k)
            out[4 * i + k] = static_cast<std::uint8_t>(h_[i] >> (24 - 8 * k));
    return out;
}
std::array<std::uint8_t, 32> Sha256::of(std::span<const std::uint8_t> data) noexcept {
    Sha256 s;
    s.update(data);
    return s.finish();
}

}  // namespace remotewm::transfer
