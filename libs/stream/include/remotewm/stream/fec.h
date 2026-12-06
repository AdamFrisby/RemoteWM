// Systematic Reed-Solomon erasure code over GF(2^8) with a Cauchy generator (any k of k+m shards recover the block).
// Data shard i (0 <= i < k <= 32) is sent as is; parity shard j (0 <= j < kMaxParity) is
//   P_j = sum_i C[j][i] * D_i,   C[j][i] = 1 / (x_j + y_i),  y_i = i,  x_j = 32 + j   (+ is XOR in GF(2^8)).
// Every square sub-matrix of a Cauchy matrix is invertible, so the code is MDS for any parity subset. The sender can
// therefore answer a NACK with *new* parity indices instead of tracking which data shard was lost.
// Arithmetic: polynomial 0x11D, scalar table multiply (one 256-byte row per coefficient). SIMD (PSHUFB split-nibble)
// is the obvious next step if FEC ever shows up in a profile; at LAN loss rates it is a few microseconds per block.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace remotewm::stream::fec {

inline constexpr std::size_t kMaxData = 32;
inline constexpr std::size_t kMaxParity = 223;  // x_j = 32 + j must stay < 256 and distinct from every y_i

// out = P_j over `data` (all shards the same length; shorter shards must be zero-padded by the caller).
void encodeParity(std::span<const std::span<const std::uint8_t>> data, std::size_t j, std::span<std::uint8_t> out);

// Recovers missing data shards in place. `shards` holds k data slots followed by any parity slots the caller has;
// present[i] says whether slot i holds a received shard; parityIndex[p] is the parity index j of slot k + p.
// Returns false if fewer than k shards are present or the input is inconsistent.
bool recover(std::size_t k, std::span<std::vector<std::uint8_t>> dataSlots, std::span<const std::uint8_t> dataPresent,
             std::span<const std::vector<std::uint8_t>> parity, std::span<const std::size_t> parityIndex,
             std::size_t shardBytes);

}  // namespace remotewm::stream::fec
