#include "remotewm/transfer/sanitize.h"

#include <algorithm>
#include <map>
#include <set>

namespace remotewm::transfer {

TargetOs hostOs() noexcept {
#if defined(_WIN32)
    return TargetOs::Windows;
#elif defined(__APPLE__)
    return TargetOs::MacOS;
#else
    return TargetOs::Linux;
#endif
}

const char* toString(TargetOs os) noexcept {
    switch (os) {
        case TargetOs::Linux:
            return "linux";
        case TargetOs::Windows:
            return "windows";
        case TargetOs::MacOS:
            return "macos";
    }
    return "?";
}

namespace {

std::size_t decode(std::string_view s, std::size_t i, std::uint32_t& cp) noexcept {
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

bool dangerous(std::uint32_t cp) noexcept {
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))
        return true;
    if (cp >= 0x202A && cp <= 0x202E)
        return true;
    if (cp >= 0x2066 && cp <= 0x2069)
        return true;
    return cp == 0x200E || cp == 0x200F || cp == 0xFEFF;
}

bool forbidden(std::uint32_t cp, TargetOs os) noexcept {
    if (cp == '/')
        return true;
    switch (os) {
        case TargetOs::Windows:
            return cp == '<' || cp == '>' || cp == ':' || cp == '"' || cp == '\\' || cp == '|' || cp == '?' ||
                   cp == '*';
        case TargetOs::MacOS:
            return cp == ':';
        case TargetOs::Linux:
            return false;
    }
    return false;
}

// Length of `s` in the unit the target OS limits names by.
std::size_t lengthUnits(std::string_view s, TargetOs os) {
    if (os == TargetOs::Linux)
        return s.size();
    std::size_t units = 0;
    for (std::size_t i = 0; i < s.size();) {
        std::uint32_t cp = 0;
        std::size_t n = decode(s, i, cp);
        if (n == 0)
            n = 1;
        units += cp >= 0x10000 ? 2 : 1;
        i += n;
    }
    return units;
}

// Cuts a valid UTF-8 string to at most `max` units on a code point boundary.
std::string cut(std::string_view s, std::size_t max, TargetOs os) {
    std::size_t units = 0, i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        std::size_t n = decode(s, i, cp);
        if (n == 0)
            n = 1;
        const std::size_t u = os == TargetOs::Linux ? n : (cp >= 0x10000 ? 2 : 1);
        if (units + u > max)
            break;
        units += u;
        i += n;
    }
    return std::string(s.substr(0, i));
}

// Fits name to `max` units, keeping a short extension when there is one.
std::string fit(const std::string& name, std::size_t max, TargetOs os) {
    if (lengthUnits(name, os) <= max)
        return name;
    const std::size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0 && name.size() - dot <= 16) {
        const std::string ext = name.substr(dot);
        const std::size_t extUnits = lengthUnits(ext, os);
        if (extUnits < max)
            return cut(name.substr(0, dot), max - extUnits, os) + ext;
    }
    return cut(name, max, os);
}

std::string lowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string suffixed(const std::string& name, int n, bool directory, std::size_t max, TargetOs os) {
    const std::string suffix = " (" + std::to_string(n) + ")";
    std::string stem = name, ext;
    if (!directory) {
        const std::size_t dot = name.rfind('.');
        if (dot != std::string::npos && dot > 0 && name.size() - dot <= 16) {
            stem = name.substr(0, dot);
            ext = name.substr(dot);
        }
    }
    const std::size_t fixed = lengthUnits(suffix, os) + lengthUnits(ext, os);
    if (fixed >= max)
        return cut(suffix, max, os);
    return cut(stem, max - fixed, os) + suffix + ext;
}

}  // namespace

bool isWindowsReservedName(std::string_view name) noexcept {
    // The device name is what precedes the first '.', trailing spaces ignored (CON .txt is CON too).
    std::string base(name.substr(0, name.find('.')));
    while (!base.empty() && base.back() == ' ')
        base.pop_back();
    base = lowerAscii(base);
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" || base == "conin$" || base == "conout$")
        return true;
    if (base.size() >= 4 && (base.starts_with("com") || base.starts_with("lpt"))) {
        const std::string_view d = std::string_view(base).substr(3);
        if (d.size() == 1 && d[0] >= '1' && d[0] <= '9')
            return true;
        // Superscript digits ¹ ² ³ (U+00B9, U+00B2, U+00B3) are device names too.
        if (d == "\xC2\xB9" || d == "\xC2\xB2" || d == "\xC2\xB3")
            return true;
    }
    return false;
}

std::string sanitizeName(std::string_view in, TargetOs os, std::size_t maxUnits) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size();) {
        std::uint32_t cp = 0;
        const std::size_t n = decode(in, i, cp);
        if (n == 0) {
            out += '_';
            ++i;
            continue;
        }  // invalid UTF-8 byte
        if (cp == 0 || dangerous(cp) || forbidden(cp, os))
            out += '_';
        else
            out.append(in.substr(i, n));
        i += n;
    }
    if (os == TargetOs::Windows) {
        while (!out.empty() && (out.back() == '.' || out.back() == ' '))
            out.pop_back();
        if (isWindowsReservedName(out))
            out.insert(out.begin(), '_');
    }
    if (out.empty())
        out = "_";
    if (out == ".")
        out = "_";
    if (out == "..")
        out = "__";
    out = fit(out, std::max<std::size_t>(maxUnits, 8), os);
    if (os == TargetOs::Windows) {  // a cut may have exposed a trailing dot / space again
        while (out.size() > 1 && (out.back() == '.' || out.back() == ' '))
            out.pop_back();
        if (out.back() == '.' || out.back() == ' ')
            out = "_";
    }
    return out;
}

Result<std::vector<std::string>> localPaths(const Manifest& m, TargetOs os, std::size_t maxUnits) {
    const bool foldCase = os != TargetOs::Linux;
    std::vector<std::string> out;
    out.reserve(m.entries.size());
    std::map<std::string, std::size_t> byWirePath;  // wire path -> index (directories only)
    // Per local parent directory, the (case-folded) names in use.
    std::map<std::string, std::set<std::string>> used;
    for (std::size_t i = 0; i < m.entries.size(); ++i) {
        const Entry& e = m.entries[i];
        const std::size_t slash = e.path.rfind('/');
        std::string parentLocal;
        if (slash != std::string::npos) {
            auto it = byWirePath.find(e.path.substr(0, slash));
            if (it == byWirePath.end())
                return fail(ErrorCode::ProtocolError, "parent directory not listed before its entry");
            parentLocal = out[it->second];
        }
        const std::string wireName = slash == std::string::npos ? e.path : e.path.substr(slash + 1);
        const bool dir = e.kind == EntryKind::Directory;
        std::string name = sanitizeName(wireName, os, maxUnits);
        auto& names = used[parentLocal];
        auto key = [&](const std::string& n) { return foldCase ? lowerAscii(n) : n; };
        if (names.contains(key(name))) {
            std::string candidate;
            int n = 2;
            for (; n < 100000; ++n) {
                candidate = suffixed(name, n, dir, std::max<std::size_t>(maxUnits, 8), os);
                if (!names.contains(key(candidate)))
                    break;
            }
            if (n == 100000)
                return fail(ErrorCode::ResourceExhausted, "too many name collisions");
            name = candidate;
        }
        names.insert(key(name));
        out.push_back(parentLocal.empty() ? name : parentLocal + "/" + name);
        if (dir)
            byWirePath[e.path] = i;
    }
    return out;
}

}  // namespace remotewm::transfer
