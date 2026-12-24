#pragma once

#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace gvm_policy {
// Only unmasked integer OP-V instructions with a guaranteed VReg WB are
// eligible. Never promote memory operations, FP or control dependencies.
inline constexpr bool integer(uint32_t insn) {
    if ((insn & 0x0200007fu) != 0x02000057u)
        return false;
    const auto form = (insn >> 12) & 7u;
    if (form != 0 && form != 3 && form != 4) return false; // VV, VI, VX
    switch (insn >> 26) {
    case 0x02: return form != 3; // SUB
    case 0x00: // ADD
    case 0x09: // AND
    case 0x0a: // OR
    case 0x0b: // XOR
    case 0x25: // SLL
    case 0x28: // SRL
    case 0x29: // SRA
        return true;
    default: return false;
    }
}

struct Config {
    enum Rgis { Anchor, Gate, Early } rgis = Anchor;
    enum Pics { Full, Sample2, OmitInt } pics = Full;
    bool retire_log = true;
    Config() {
        if (const char* value = std::getenv("VENTUS_GVM_RGIS")) {
            const std::string_view mode(value);
            if (mode == "gate") rgis = Gate;
            else if (mode == "early") rgis = Early;
            else if (mode != "anchor") throw std::invalid_argument("invalid VENTUS_GVM_RGIS");
        }
        if (const char* value = std::getenv("VENTUS_GVM_PICS")) {
            const std::string_view mode(value);
            if (mode == "sample2") pics = Sample2;
            else if (mode == "omit-int") pics = OmitInt;
            else if (mode != "full") throw std::invalid_argument("invalid VENTUS_GVM_PICS");
        }
        if (const char* value = std::getenv("VENTUS_GVM_RETIRE_LOG"))
            retire_log = std::string_view(value) != "0";
    }
    bool gate(uint32_t insn) const { return rgis == Gate && integer(insn); }
    bool select(uint32_t insn, uint32_t id) const {
        return pics == Full || !integer(insn) || (pics == Sample2 && !(id & 1u));
    }
};

inline const Config& config() {
    static const Config cfg;
    return cfg;
}
} // namespace gvm_policy
