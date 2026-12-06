#include "remotewm/clipboard/trust.h"

namespace remotewm::clipboard {

const char* toString(TrustZone z) noexcept {
    switch (z) {
        case TrustZone::Personal:
            return "personal";
        case TrustZone::Work:
            return "work";
        case TrustZone::Production:
            return "production";
        case TrustZone::Lab:
            return "lab";
        case TrustZone::Untrusted:
            return "untrusted";
    }
    return "untrusted";
}

std::optional<TrustZone> parseTrustZone(std::string_view s) noexcept {
    for (std::size_t i = 0; i < kTrustZoneCount; ++i) {
        auto z = static_cast<TrustZone>(i);
        if (s == toString(z))
            return z;
    }
    return std::nullopt;
}

const char* toString(ClipboardFormat f) noexcept {
    switch (f) {
        case ClipboardFormat::PlainText:
            return "text/plain";
        case ClipboardFormat::Html:
            return "text/html";
        case ClipboardFormat::Rtf:
            return "text/rtf";
        case ClipboardFormat::Image:
            return "image";
        case ClipboardFormat::FileList:
            return "file-list";
        case ClipboardFormat::Other:
            return "other";
    }
    return "other";
}

const char* toString(TransferVerdict v) noexcept {
    switch (v) {
        case TransferVerdict::Allow:
            return "allow";
        case TransferVerdict::RequireConfirmation:
            return "require_confirmation";
        case TransferVerdict::Deny:
            return "deny";
    }
    return "deny";
}

TrustPolicy::TrustPolicy() {
    *this = secureDefaults();
}

TrustPolicy TrustPolicy::denyAll() {
    return TrustPolicy{NoInit{}};
}

TrustPolicy TrustPolicy::secureDefaults() {
    using enum TrustZone;
    using enum TransferVerdict;
    TrustPolicy p{NoInit{}};
    auto s = [&p](TrustZone a, TrustZone b, TransferVerdict v, bool san = false) { p.set(a, b, TransferRule{v, san}); };
    // Same zone: free, except Production (anything -> Production needs approval).
    for (TrustZone z : {Personal, Work, Lab, Untrusted})
        s(z, z, Allow, z == Untrusted);
    s(Production, Production, RequireConfirmation);
    s(Personal, Work, RequireConfirmation);  // §16.3 "Personal -> Work text: prompt"
    s(Personal, Production, RequireConfirmation);
    s(Personal, Lab, Allow);
    s(Personal, Untrusted, RequireConfirmation);
    s(Work, Personal, Deny);  // §16.3 "Work -> Personal: deny"
    s(Work, Production, RequireConfirmation);
    s(Work, Lab, RequireConfirmation);
    s(Work, Untrusted, Deny);
    s(Production, Personal, Deny);
    s(Production, Work, RequireConfirmation);
    s(Production, Lab, Allow);  // "Production -> Development: text only"
    s(Production, Untrusted, Deny);
    s(Lab, Personal, RequireConfirmation);
    s(Lab, Work, RequireConfirmation);
    s(Lab, Production, RequireConfirmation);  // "Development -> Production: prompt"
    s(Lab, Untrusted, RequireConfirmation);
    for (TrustZone z : {Personal, Work, Production, Lab})  // "Untrusted -> any: sanitise/plain text only"
        s(Untrusted, z, RequireConfirmation, true);
    return p;
}

void TrustPolicy::set(TrustZone o, TrustZone t, TransferRule r) noexcept {
    matrix_[static_cast<std::size_t>(o)][static_cast<std::size_t>(t)] = r;
}
void TrustPolicy::set(TrustZone o, TrustZone t, TransferVerdict v) noexcept {
    matrix_[static_cast<std::size_t>(o)][static_cast<std::size_t>(t)].verdict = v;
}
TransferRule TrustPolicy::rule(TrustZone o, TrustZone t) const noexcept {
    auto a = static_cast<std::size_t>(o), b = static_cast<std::size_t>(t);
    if (a >= kTrustZoneCount || b >= kTrustZoneCount)
        return TransferRule{};  // fail closed
    return matrix_[a][b];
}

TransferDecision evaluateTransfer(TrustZone origin, TrustZone target, const TrustPolicy& policy, ClipboardFormat format,
                                  std::size_t sizeBytes) {
    TransferDecision d;
    d.crossesZones = origin != target;
    if (format != ClipboardFormat::PlainText) {
        d.verdict = TransferVerdict::Deny;
        d.unsupportedFormat = true;
        d.reason = std::string("format ") + toString(format) + " is unsupported in this release (plain text only)";
        return d;
    }
    if (sizeBytes > policy.maxTextBytes) {
        d.verdict = TransferVerdict::Deny;
        d.reason = "clipboard item exceeds the configured size limit";
        return d;
    }
    const TransferRule r = policy.rule(origin, target);
    d.verdict = r.verdict;
    d.sanitise = r.sanitise;
    const std::string pair = std::string(toString(origin)) + " -> " + toString(target);
    switch (r.verdict) {
        case TransferVerdict::Allow:
            d.reason = "policy allows " + pair;
            break;
        case TransferVerdict::RequireConfirmation:
            d.reason = "policy requires confirmation for " + pair;
            break;
        case TransferVerdict::Deny:
            d.reason = "policy denies " + pair;
            break;
    }
    return d;
}

std::string sanitisePlainText(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        const auto c = static_cast<unsigned char>(in[i]);
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if (c < 0x80) {
            len = 1;
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1Fu;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0Fu;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07u;
        } else {
            ++i;
            continue;
        }
        if (i + len > in.size())
            break;
        bool ok = true;
        for (std::size_t k = 1; k < len; ++k) {
            const auto cc = static_cast<unsigned char>(in[i + k]);
            if ((cc & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (!ok) {
            ++i;
            continue;
        }
        static constexpr std::uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
        const bool overlong = cp < kMin[len];
        const bool control = (cp < 0x20 && cp != '\n' && cp != '\t') || cp == 0x7F || (cp >= 0x80 && cp < 0xA0);
        const bool bidi =
            (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200E || cp == 0x200F;
        const bool invalid = overlong || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF);
        if (!control && !bidi && !invalid)
            out.append(in.substr(i, len));
        i += len;
    }
    return out;
}

}  // namespace remotewm::clipboard
