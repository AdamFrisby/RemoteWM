#pragma once

#include <string_view>

namespace remotewm {

// Narrow subset shared by the local chooser, core and native Host. The shell sends an
// ASCII URL with a DNS name (including ACE) or IPv4 address and percent-encoded path.
inline bool validWebLink(std::string_view url) {
    if (url.size() > 4096)
        return false;
    if (url.starts_with("https://"))
        url.remove_prefix(8);
    else if (url.starts_with("http://"))
        url.remove_prefix(7);
    else
        return false;
    constexpr std::string_view digits = "0123456789";
    constexpr std::string_view dns = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
    const auto hex = [](char c) -> int {
        if ('0' <= c && c <= '9')
            return c - '0';
        if ('a' <= c && c <= 'f')
            return c - 'a' + 10;
        if ('A' <= c && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    auto host = url.substr(0, url.find_first_of("/?#"));
    if (auto colon = host.find(':'); colon != host.npos) {
        const auto port = host.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of(digits) != port.npos ||
            (port.size() == 5 && port > "65535") || port.find_first_not_of('0') == port.npos)
            return false;
        host = host.substr(0, colon);
    }
    if (host.size() > 253)
        return false;
    for (;;) {
        const auto dot = host.find('.');
        const auto label = host.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of(dns) != label.npos)
            return false;
        if (dot == host.npos)
            break;
        host.remove_prefix(dot + 1);
    }
    for (std::size_t i = 0; i < url.size(); ++i) {
        if (url[i] <= ' ' || url[i] >= 127 || std::string_view("\\\"<>^|{}").find(url[i]) != url.npos)
            return false;
        if (url[i] == '%') {
            if (i + 2 >= url.size())
                return false;
            const int hi = hex(url[i + 1]), lo = hex(url[i + 2]);
            if (hi < 2 || lo < 0 || (hi == 7 && lo == 15))
                return false;
            i += 2;
        }
    }
    return true;
}

}  // namespace remotewm
