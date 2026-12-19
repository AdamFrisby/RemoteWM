#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>

struct pw_core;

namespace remotewm::wayland_agent {

// Numeric node IDs can be reused. A serial identifies one lifetime.
struct PlaybackGraph {
    struct Source {
        std::uint32_t pid = 0;
        std::uint64_t serial = 0;
    };
    struct Link {
        std::uint32_t input, output;
    };
    std::map<std::uint32_t, Source> sources;
    std::map<std::uint32_t, Link> links;

    std::uint32_t select(std::uint32_t pid) const {
        for (const auto& [id, s] : sources)
            if (id && pid && s.pid == pid && s.serial)
                return id;
        return 0;
    }

    bool isolated(std::uint32_t input, std::uint32_t output, Source expected) const {
        const auto it = sources.find(output);
        if (!input || input == UINT32_MAX || !output || !expected.pid || !expected.serial || it == sources.end() ||
            it->second.pid != expected.pid || it->second.serial != expected.serial)
            return false;
        bool found = false;
        for (const auto& [id, link] : links) {
            if (link.input != input)
                continue;
            if (link.output != output)
                return false;
            found = true;
        }
        return found;
    }
};

class AppPlayback {
public:
    explicit AppPlayback(pw_core* core);
    ~AppPlayback();
    void stop();
    std::string poll(std::uint32_t pid, bool& failed);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace remotewm::wayland_agent
