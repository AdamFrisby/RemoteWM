#include <cstddef>
#include <cstdint>

namespace remotewm::stream {
int fuzzStreamOne(const std::uint8_t*, std::size_t);
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    return remotewm::stream::fuzzStreamOne(data, size);
}
