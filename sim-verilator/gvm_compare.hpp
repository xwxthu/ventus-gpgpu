#pragma once

#include <bit>
#include <cmath>
#include <cstdint>

namespace gvm_compare {
// REGEXT and REGEXTI share imm[2:0] as rd[7:5]. The other extension
// fields can be nonzero even when the true destination is still x0.
inline bool is_register_prefix(uint32_t word) {
    const auto op = word & 0x707fu;
    return op == 0x200bu || op == 0x300bu;
}

inline uint32_t scalar_destination(uint32_t prefix, uint32_t insn) {
    return (((prefix >> 20) & 7u) << 5) | ((insn >> 7) & 31u);
}

// CSR.scala implements only MIE and MPIE as writable state. MPP is tied to 3,
// and all other DUT bits are tied to zero. Spike owns its own extension state.
inline constexpr uint32_t mstatus_live = (1u << 3) | (1u << 7);
inline constexpr uint32_t mstatus_fixed = 3u << 11;

// Only seven Ventus coordinate CSRs drive the vector result port (CSR.scala).
inline bool is_coordinate_csr(uint32_t insn) {
    const auto addr = insn >> 20;
    return (insn & 0x707fu) == 0x2072u && addr >= 0x80d && addr <= 0x813;
}

inline bool is_mstatus(uint32_t insn) {
    return (insn & 0xfff0007f) == 0x30000073 && (insn & 0x3000) != 0;
}

inline bool scalar_matches(uint32_t insn, uint32_t dut, uint32_t ref) {
    if (!is_mstatus(insn)) return dut == ref;
    return dut == (mstatus_fixed | (ref & mstatus_live));
}

// Use the same acceptance predicate for comparison and any REF resynchronization.
// Equal encodings (including infinities and NaNs) match. Nonidentical nonfinite
// encodings and opposite signed zeros do not. Avoid 'inf > inf' and unordered
// NaN comparisons silently reporting success.
inline bool fp32_matches(uint32_t dut, uint32_t ref, float atol, float rtol) {
    if (dut == ref) return true;
    const float d = std::bit_cast<float>(dut), r = std::bit_cast<float>(ref);
    if (!std::isfinite(d) || !std::isfinite(r) || (d == 0 && r == 0)) return false;
    return std::abs(double(d) - double(r)) <= double(atol) + double(rtol) * std::abs(double(r));
}
}  // namespace gvm_compare
