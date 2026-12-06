#include "fuzz_entry.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    return remotewm::rfb::fuzz::runOne(data, size);
}
