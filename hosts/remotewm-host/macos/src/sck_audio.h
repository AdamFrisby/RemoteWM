#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace remotewm::host::mac {

class SckAudio {
public:
    SckAudio();
    ~SckAudio();
    void stop();
    std::string poll(std::uint32_t window, std::uint32_t pid, bool& failed);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

}  // namespace remotewm::host::mac
