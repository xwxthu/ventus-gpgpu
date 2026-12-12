#pragma once

#include <cstdint>
#include <cstdlib>

// Set once before opening a simulator. The baseline policy remains the default.
namespace gvm_store {
inline bool enabled() {
    static const bool on = [] {
        const char* value = std::getenv("VENTUS_GVM_STORE");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return on;
}

inline bool is_sw(uint32_t insn) { return (insn & 0x707fu) == 0x2023u; }

// Address reconstructed from the accepted LSU request. Only SW is supported.
struct request_t {
    uint32_t sm, hw_warp, pc, insn, id;
    uint32_t address, byte_mask, data;
    bool write, only_lane0, shared;
};
} // namespace gvm_store
