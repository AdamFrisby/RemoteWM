#include "remotewm/stream/fec.h"

#include <algorithm>
#include <array>

namespace remotewm::stream::fec {
namespace {

struct Tables {
    std::array<std::uint8_t, 512> exp{};
    std::array<int, 256> log{};
    std::array<std::array<std::uint8_t, 256>, 256> mul{};
    Tables() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = static_cast<std::uint8_t>(x);
            log[x] = i;
            x <<= 1;
            if (x & 0x100)
                x ^= 0x11D;
        }
        for (int i = 255; i < 512; ++i)
            exp[i] = exp[i - 255];
        log[0] = -1;
        for (int a = 0; a < 256; ++a)
            for (int b = 0; b < 256; ++b)
                mul[a][b] = (a == 0 || b == 0) ? 0 : exp[log[a] + log[b]];
    }
    std::uint8_t inv(std::uint8_t a) const { return exp[255 - log[a]]; }
};
const Tables& T() {
    static const Tables t;
    return t;
}

std::uint8_t coeff(std::size_t j, std::size_t i) {  // C[j][i] = 1 / ((32 + j) ^ i)
    return T().inv(static_cast<std::uint8_t>((32 + j) ^ i));
}

void mulAdd(std::span<std::uint8_t> dst, std::span<const std::uint8_t> src, std::uint8_t c) {
    if (c == 0)
        return;
    const std::size_t n = std::min(dst.size(), src.size());
    if (c == 1) {
        for (std::size_t i = 0; i < n; ++i)
            dst[i] ^= src[i];
        return;
    }
    const auto& row = T().mul[c];
    for (std::size_t i = 0; i < n; ++i)
        dst[i] ^= row[src[i]];
}

}  // namespace

void encodeParity(std::span<const std::span<const std::uint8_t>> data, std::size_t j, std::span<std::uint8_t> out) {
    std::fill(out.begin(), out.end(), std::uint8_t{0});
    if (j >= kMaxParity || data.size() > kMaxData)
        return;
    for (std::size_t i = 0; i < data.size(); ++i)
        mulAdd(out, data[i], coeff(j, i));
}

bool recover(std::size_t k, std::span<std::vector<std::uint8_t>> dataSlots, std::span<const std::uint8_t> dataPresent,
             std::span<const std::vector<std::uint8_t>> parity, std::span<const std::size_t> parityIndex,
             std::size_t shardBytes) {
    if (k == 0 || k > kMaxData || dataSlots.size() < k || dataPresent.size() < k || parity.size() != parityIndex.size())
        return false;
    std::vector<std::size_t> missing;
    for (std::size_t i = 0; i < k; ++i)
        if (!dataPresent[i])
            missing.push_back(i);
    if (missing.empty())
        return true;
    const std::size_t e = missing.size();
    if (parity.size() < e)
        return false;
    for (std::size_t p = 0; p < e; ++p) {
        if (parityIndex[p] >= kMaxParity || parity[p].size() != shardBytes)
            return false;
        for (std::size_t q = 0; q < p; ++q)
            if (parityIndex[q] == parityIndex[p])
                return false;
    }
    // rhs_r = P_{j_r} - sum over received data of C[j_r][i] * D_i
    std::vector<std::vector<std::uint8_t>> rhs(e);
    for (std::size_t r = 0; r < e; ++r) {
        rhs[r] = parity[r];
        for (std::size_t i = 0; i < k; ++i)
            if (dataPresent[i]) {
                if (dataSlots[i].size() != shardBytes)
                    return false;
                mulAdd(rhs[r], dataSlots[i], coeff(parityIndex[r], i));
            }
    }
    // A[r][c] = C[j_r][missing_c]; invert by Gauss-Jordan on [A | I].
    std::vector<std::vector<std::uint8_t>> a(e, std::vector<std::uint8_t>(2 * e, 0));
    for (std::size_t r = 0; r < e; ++r) {
        for (std::size_t c = 0; c < e; ++c)
            a[r][c] = coeff(parityIndex[r], missing[c]);
        a[r][e + r] = 1;
    }
    const auto& t = T();
    for (std::size_t col = 0; col < e; ++col) {
        std::size_t piv = col;
        while (piv < e && a[piv][col] == 0)
            ++piv;
        if (piv == e)
            return false;  // cannot happen for a Cauchy matrix; defensive
        std::swap(a[piv], a[col]);
        const std::uint8_t inv = t.inv(a[col][col]);
        for (auto& v : a[col])
            v = t.mul[inv][v];
        for (std::size_t r = 0; r < e; ++r) {
            if (r == col || a[r][col] == 0)
                continue;
            const std::uint8_t f = a[r][col];
            for (std::size_t c = 0; c < 2 * e; ++c)
                a[r][c] ^= t.mul[f][a[col][c]];
        }
    }
    for (std::size_t c = 0; c < e; ++c) {
        auto& out = dataSlots[missing[c]];
        out.assign(shardBytes, 0);
        for (std::size_t r = 0; r < e; ++r)
            mulAdd(out, rhs[r], a[c][e + r]);
    }
    return true;
}

}  // namespace remotewm::stream::fec
