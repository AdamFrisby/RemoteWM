// BGRX <-> YUV 4:2:0 (BT.709, limited range), integer, row-parallel. Width and height must be even.
// The VAAPI path can avoid the CPU conversion entirely (VPP / RGB input, dmabuf import with a shader on the client);
// these exist for the prototype and the software codecs, and are timed separately (DecodeResult::convertNs).
#pragma once
#include <cstdint>

namespace remotewm::stream {
class ParallelFor;

void bgrxToNv12(const std::uint8_t* src, std::uint32_t srcStride, std::uint32_t w, std::uint32_t h, std::uint8_t* y,
                std::uint32_t yStride, std::uint8_t* uv, std::uint32_t uvStride, ParallelFor* pool);
void bgrxToI420(const std::uint8_t* src, std::uint32_t srcStride, std::uint32_t w, std::uint32_t h, std::uint8_t* y,
                std::uint32_t yStride, std::uint8_t* u, std::uint32_t uStride, std::uint8_t* v, std::uint32_t vStride,
                ParallelFor* pool);
void nv12ToBgrx(const std::uint8_t* y, std::uint32_t yStride, const std::uint8_t* uv, std::uint32_t uvStride,
                std::uint32_t w, std::uint32_t h, std::uint8_t* dst, std::uint32_t dstStride, ParallelFor* pool);
void i420ToBgrx(const std::uint8_t* y, std::uint32_t yStride, const std::uint8_t* u, std::uint32_t uStride,
                const std::uint8_t* v, std::uint32_t vStride, std::uint32_t w, std::uint32_t h, std::uint8_t* dst,
                std::uint32_t dstStride, ParallelFor* pool);

}  // namespace remotewm::stream
