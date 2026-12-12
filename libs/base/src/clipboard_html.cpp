// Windows HTML Format uses byte offsets. Validate the full range before extracting a fragment.
#include "remotewm/base/clipboard_html.h"

#include <algorithm>
#include <cstdio>
#include <optional>

namespace remotewm::clipboard {
namespace {
// ---------- HTML Format ----------
constexpr std::string_view kHtmlPrefix = "<html><body>\r\n<!--StartFragment-->";
constexpr std::string_view kHtmlSuffix = "<!--EndFragment-->\r\n</body></html>";

// Appends `in` as valid UTF-8 (invalid sequences -> U+FFFD, NULs dropped).
void appendSanitizedUtf8(std::string& out, std::string_view in) {
    const auto* p = reinterpret_cast<const unsigned char*>(in.data());
    const std::size_t n = in.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        if (c == 0) {
            ++i;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        std::size_t len = 0;
        std::uint32_t cp = 0, min = 0;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
            min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
            min = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
            min = 0x10000;
        }
        bool ok = len != 0 && i + len <= n;
        for (std::size_t k = 1; ok && k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80)
                ok = false;
            else
                cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (ok && (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)))
            ok = false;
        if (ok) {
            out.append(in.substr(i, len));
            i += len;
        } else {
            out.append("\xEF\xBF\xBD");
            ++i;
        }
    }
}

// Finds "Key:<digits>" at the start of a header line; returns the value or nullopt.
std::optional<std::int64_t> headerValue(std::string_view header, std::string_view key) {
    std::size_t pos = 0;
    while (pos < header.size()) {
        std::size_t eol = header.find_first_of("\r\n", pos);
        if (eol == std::string_view::npos)
            eol = header.size();
        std::string_view line = header.substr(pos, eol - pos);
        if (line.size() > key.size() + 1 && line.substr(0, key.size()) == key && line[key.size()] == ':') {
            std::string_view v = line.substr(key.size() + 1);
            bool neg = false;
            if (!v.empty() && v.front() == '-') {
                neg = true;
                v.remove_prefix(1);
            }
            if (v.empty() || v.size() > 18)
                return std::nullopt;
            std::int64_t n = 0;
            for (char ch : v) {
                if (ch < '0' || ch > '9')
                    return std::nullopt;
                n = n * 10 + (ch - '0');
            }
            return neg ? -n : n;
        }
        pos = eol + 1;
    }
    return std::nullopt;
}

}  // namespace

Result<std::vector<std::uint8_t>> htmlToClipboardHtmlFormat(std::string_view fragment, std::size_t capBytes) {
    if (fragment.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    std::string body;
    body.reserve(fragment.size());
    appendSanitizedUtf8(body, fragment);
    // Header with fixed-width (10 digit) offsets so its own length is known up front.
    char header[160];
    const int headerLen = std::snprintf(
        header, sizeof header,
        "Version:0.9\r\nStartHTML:%010d\r\nEndHTML:%010d\r\nStartFragment:%010d\r\nEndFragment:%010d\r\n", 0, 0, 0, 0);
    if (headerLen <= 0 || static_cast<std::size_t>(headerLen) >= sizeof header)
        return fail(ErrorCode::Internal, "header");
    const std::uint64_t startHtml = static_cast<std::uint64_t>(headerLen);
    const std::uint64_t startFragment = startHtml + kHtmlPrefix.size();
    const std::uint64_t endFragment = startFragment + body.size();
    const std::uint64_t endHtml = endFragment + kHtmlSuffix.size();
    if (endHtml + 1 > capBytes || endHtml > 999999999ull)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    std::snprintf(
        header, sizeof header,
        "Version:0.9\r\nStartHTML:%010llu\r\nEndHTML:%010llu\r\nStartFragment:%010llu\r\nEndFragment:%010llu\r\n",
        static_cast<unsigned long long>(startHtml), static_cast<unsigned long long>(endHtml),
        static_cast<unsigned long long>(startFragment), static_cast<unsigned long long>(endFragment));
    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(endHtml) + 1);
    out.insert(out.end(), header, header + headerLen);
    out.insert(out.end(), kHtmlPrefix.begin(), kHtmlPrefix.end());
    out.insert(out.end(), body.begin(), body.end());
    out.insert(out.end(), kHtmlSuffix.begin(), kHtmlSuffix.end());
    out.push_back(0);
    return out;
}

Result<std::string> clipboardHtmlFormatToHtml(std::span<const std::uint8_t> data, std::size_t capBytes) {
    if (data.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    std::string_view all(reinterpret_cast<const char*>(data.data()), data.size());
    // The description header is ASCII and precedes the first '<'; only look at a bounded prefix.
    std::string_view header = all.substr(0, std::min<std::size_t>(all.size(), 1024));
    if (const auto lt = header.find('<'); lt != std::string_view::npos)
        header = header.substr(0, lt);
    if (header.substr(0, 8) != "Version:")
        return fail(ErrorCode::ProtocolError, "not an HTML Format payload");
    auto range = [&](std::string_view a, std::string_view b) -> std::optional<std::pair<std::size_t, std::size_t>> {
        const auto s = headerValue(header, a), e = headerValue(header, b);
        if (!s || !e || *s < 0 || *e < *s || static_cast<std::uint64_t>(*e) > all.size())
            return std::nullopt;
        return std::pair{static_cast<std::size_t>(*s), static_cast<std::size_t>(*e)};
    };
    auto r = range("StartFragment", "EndFragment");
    if (!r)
        r = range("StartHTML", "EndHTML");
    if (!r)
        return fail(ErrorCode::ProtocolError, "HTML Format offsets missing or out of bounds");
    std::string_view frag = all.substr(r->first, r->second - r->first);
    // Some producers include the markers inside the fragment range.
    constexpr std::string_view kStart = "<!--StartFragment-->", kEnd = "<!--EndFragment-->";
    if (const auto p = frag.find(kStart); p != std::string_view::npos)
        frag = frag.substr(p + kStart.size());
    if (const auto p = frag.rfind(kEnd); p != std::string_view::npos)
        frag = frag.substr(0, p);
    std::string out;
    out.reserve(frag.size());
    appendSanitizedUtf8(out, frag);
    if (out.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    return out;
}

}  // namespace remotewm::clipboard
