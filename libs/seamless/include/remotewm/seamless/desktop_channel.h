#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "remotewm/base/web_link.h"

namespace remotewm::seamless {

// Optional v4 binary type 4. Clipboard offers carry only a format and a session-local
// token. A read of that exact offer is required before any contents leave the Host.
struct DesktopPacket {
    enum Kind : std::uint8_t {
        Subscribe = 1,
        Permissions,
        Offer,
        Read,
        Data,
        Write,
        Written,
        Refused,
        Playback,
        SelectPlayback,
        PlaybackSelected,
        Microphone,
        OpenWebLink,
        WebLinkResult
    };
    enum Format : std::uint8_t { Text = 1, Html, Png };
    static constexpr std::uint8_t clipboard = 1, sound = 2, microphone = 4, webLinks = 8;
    static constexpr std::size_t maxData = 1u << 20;
    Kind kind{};
    std::uint8_t flags = 0;
    std::string token;
    std::string data;

    bool valid(bool fromHost) const {
        if (kind == Subscribe || kind == Permissions)
            return fromHost == (kind == Permissions) && flags <= 15 && token.empty() && data.empty();
        if (kind == OpenWebLink)
            return !fromHost && flags == 0 && token.empty() && validWebLink(data);
        if (kind == WebLinkResult)
            return fromHost && flags <= 1 && token.empty() && data.empty();
        // Microphone is mono signed PCM16 at 16 kHz, 60 ms at most. Never accept it from a Host.
        if (kind == Microphone)
            return !fromHost && flags == 0 && token.empty() && !data.empty() && data.size() <= 1920 &&
                   data.size() % 2 == 0;
        // A catalogue window id, never a controller-supplied PID. Zero restores the desktop mix.
        if (kind == SelectPlayback || kind == PlaybackSelected)
            return fromHost == (kind == PlaybackSelected) && flags <= (fromHost ? 1 : 0) && token.empty() &&
                   !data.empty() && data.size() <= 20 && data.find_first_not_of("0123456789") == std::string::npos;
        // Stereo signed PCM16, 48 kHz, up to 50 ms per packet.
        if (kind == Playback)
            return fromHost && flags == 0 && token.empty() && !data.empty() && data.size() <= 9600 &&
                   data.size() % 4 == 0;
        if (kind < Offer || kind > Refused || fromHost == (kind == Read || kind == Write) || token.size() != 16 ||
            flags < Text || flags > Png)
            return false;
        return kind == Data || kind == Write ? !data.empty() && data.size() <= maxData : data.empty();
    }

    std::string encode() const {
        std::string wire{"\xf5W\x04\0", 4};
        const auto n = 2 + token.size() + data.size();
        for (int i = 0; i < 4; ++i)
            wire.push_back(static_cast<char>(n >> (8 * i)));
        wire.push_back(static_cast<char>(kind));
        wire.push_back(static_cast<char>(flags));
        return wire + token + data;
    }

    static std::optional<DesktopPacket> parse(std::string_view payload, bool fromHost) {
        if (payload.size() < 2 || payload.size() > maxData + 18)
            return {};
        DesktopPacket p{static_cast<Kind>(payload[0]), static_cast<std::uint8_t>(payload[1]), {}, {}};
        payload.remove_prefix(2);
        if (p.kind >= Offer && p.kind <= Refused) {
            if (payload.size() < 16)
                return {};
            p.token = payload.substr(0, 16);
            payload.remove_prefix(16);
        }
        p.data = payload;
        if (!p.valid(fromHost))
            return {};
        return p;
    }
};
}  // namespace remotewm::seamless
