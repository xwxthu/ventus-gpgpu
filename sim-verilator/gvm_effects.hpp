#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
#include <tuple>
#include <vector>

namespace gvm_effects {
inline bool enabled() {
    static const bool on = [] {
        const char* p = std::getenv("VENTUS_GVM_EFFECTS");
        return p && p[0] == '1' && !p[1];
    }();
    return on;
}

enum class kind { none, scalar_store, vector_store, atomic, csr };
inline unsigned atomic_param(uint32_t word);
inline kind classify(uint32_t word) {
    uint32_t op = word & 127, f = (word >> 12) & 7;
    if (op == 0x23 && f <= 2) return kind::scalar_store;
    const unsigned mode = (word >> 26) & 7;
    if ((op == 0x27 && f == 6 && !(word >> 29)
         && ((mode == 0 && ((word >> 20) & 31) == 0) || mode == 2 || mode == 3))
        || (op == 0x2b && (word >> 31) && f <= 2)
        || (op == 0x7b && (f == 3 || f == 6 || f == 7))) return kind::vector_store;
    if (op == 0x2f && f == 2 && !(word & 0x06000000u) && atomic_param(word) < 16) return kind::atomic;
    if (op == 0x73 && (f & 3)) {
        switch (word >> 20) {
        case 1: case 2: case 3: case 0x300: case 0x304:
        case 0x340: case 0x341: case 0x342: case 0x343:
            return kind::csr;
        }
    }
    return kind::none;
}
inline constexpr const char* names[] = {"none", "scalar_store", "vector_store", "atomic", "csr"};
inline kind selected(uint32_t word) { return enabled() ? classify(word) : kind::none; }
inline bool store(kind k) { return k == kind::scalar_store || k == kind::vector_store; }
inline unsigned atomic_param(uint32_t word) {
    switch (word >> 27) {
    case 0: return 0;
    case 1: return 15;
    case 4: return 1;
    case 8: return 2;
    case 12: return 3;
    case 16: return 4;
    case 20: return 5;
    case 24: return 6;
    case 28: return 7;
    default: return 16;
    }
}

struct lane { uint32_t address, strobe, data; };
struct event {
    uint32_t sm, hw, pc, insn, id, mask, opcode, param;
    bool last, shared;
    std::array<lane, 32> lanes;
};
struct commit { uint32_t address, old, data; };
// The simulator has one DPI stream. Move pending transactions into the
// owning GVM object on every getDut(), just as with other DUT probes.
inline std::vector<event> arrivals;
inline std::vector<commit> commits;
struct pending {
    uint32_t mask = 0, shared_mask = 0;
    unsigned beats = 0;
    bool last = false;
    bool protocol = true;
    std::array<lane, 32> lanes{};
};
struct state {
    using key = std::tuple<uint32_t, uint32_t, uint32_t>; // software WG, warp, dispatch
    uint32_t lds_base = 0, lds_bytes = 0;
    std::map<key, pending> active;
    std::map<uint32_t, std::deque<commit>> linearized;
};
} // namespace gvm_effects
