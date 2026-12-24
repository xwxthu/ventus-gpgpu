#pragma once

#include "../sim-verilator/gvm_compare.hpp"

// Keep the ordinary instruction path usable with pre-MMA reference builds.
extern "C" int gvmref_get_last_vregs(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t*) __attribute__((weak));

namespace gvm_mma {
constexpr bool selected(uint32_t insn) { return (insn & 127u) == 0x0a; }
constexpr unsigned groups(uint32_t insn) {
    return 1u << (((insn >> 25) & 1u) + ((insn >> 26) & 1u) + ((insn >> 12) & 1u));
}

// The reference and HardFloat can choose different NaN encodings. Preserve
// both zero signs and compare the unaffected half of a packed word exactly.
constexpr bool matches(uint32_t word, uint32_t ref, bool fp32) {
    if (word == ref) return true;
    if (fp32) return (word & 0x7fffffffu) > 0x7f800000u && (ref & 0x7fffffffu) > 0x7f800000u;
    for (int shift : {0, 16}) {
        uint16_t x = word >> shift, y = ref >> shift;
        if (x != y && ((x & 0x7fffu) <= 0x7c00u || (y & 0x7fffu) <= 0x7c00u)) return false;
    }
    return true;
}

inline void collect(dut_active_warp_t* warp, const VRegWritebackData& event, spdlog::logger& log) {
    if (!warp || !warp->mma.contains(event.dispatch_id)) {
        log.error("GVM ERROR[MMA_PROTOCOL]: unexpected fragment sm_id={} hw_warp_id={} dispatch_id={} pc=0x{:08x}",
                  event.sm_id, event.hardware_warp_id, event.dispatch_id, event.pc);
        return;
    }
    auto& entry = warp->insns.at(event.dispatch_id);
    auto& writes = warp->mma.at(event.dispatch_id);
    if (entry.done || entry.pc != event.pc || entry.insn != event.insn) {
        log.error("GVM ERROR[MMA_PROTOCOL]: inconsistent fragment sm_id={} hw_warp_id={} dispatch_id={} pc=0x{:08x}",
                  event.sm_id, event.hardware_warp_id, event.dispatch_id, event.pc);
        return;
    }
    writes.push_back(event);
    entry.done = writes.size() == groups(entry.insn);
    entry.single_insn_cmp.dut_done = entry.done;
}

// Retirement waits for all carriers. Consume the complete Spike commit group
// immediately after stepping, before a second instruction can replace the log.
inline void check(dut_active_warp_t& warp, insn_t& entry, uint32_t prefix,
                  const gvmref_step_return_info_t& step, spdlog::logger& log, gvm_coverage_t* coverage) {
    auto& writes = warp.mma.at(entry.dispatch_id);
    const unsigned count = groups(entry.insn);
    const uint32_t base = gvm_compare::scalar_destination(prefix, entry.insn);
    std::array<uint32_t, 256> ref{};
    const bool valid = step.insn_executed && static_cast<uint32_t>(step.pc) == entry.pc && step.insn == entry.insn &&
        (!entry.extended || gvm_compare::is_register_prefix(prefix)) && warp.num_thread == 32 &&
        gvmref_get_last_vregs && gvmref_get_last_vregs(warp.software_wg_id, warp.software_warp_id,
                                                       base, count, ref.data()) == 0;
    uint32_t seen = 0;
    unsigned faults = 0;
    for (const auto& wb : writes) {
        const unsigned group = wb.reg_idx - base;
        const bool unique = group < count && !(seen & (1u << group));
        if (unique) seen |= 1u << group;
        if (!valid || !unique || !wb.is_vector_wb || wb.mma_protocol_error ||
            wb.mma_lanes != UINT32_MAX || !std::all_of(wb.wvd_mask.begin(), wb.wvd_mask.end(), [](bool b){return b;})) {
            ++faults;
            log.error("GVM ERROR[MMA_PROTOCOL]: sm_id={} hardware_warp_id={} software_wg_id={} software_warp_id={} "
                      "dispatch_id={} pc=0x{:08x} insn=0x{:08x} reg={} base={} ref_valid={} unique={} "
                      "write={} callbacks=0x{:08x} protocol_error={}",
                      warp.sm_id, warp.hardware_warp_id, warp.software_wg_id, warp.software_warp_id,
                      entry.dispatch_id, entry.pc, entry.insn, wb.reg_idx, base, valid, unique,
                      wb.is_vector_wb, wb.mma_lanes, wb.mma_protocol_error);
            continue;
        }
        for (unsigned lane = 0; lane < 32; ++lane) {
            const auto expected = ref[group * 32 + lane];
            if (coverage) {
                ++coverage->vreg_active_lanes;
                ++coverage->vreg_compared_lanes;
            }
            if (!matches(wb.rd_data[lane], expected, (entry.insn >> 12) & 1u)) {
                ++faults;
                if (coverage) ++coverage->vreg_failed_lanes;
                log.error("GVM ERROR[MMA]: sm_id={} hardware_warp_id={} software_wg_id={} software_warp_id={} "
                          "dispatch_id={} pc=0x{:08x} insn=0x{:08x} reg={} lane={} DUT=0x{:08x} REF=0x{:08x}",
                          warp.sm_id, warp.hardware_warp_id, warp.software_wg_id, warp.software_warp_id,
                          entry.dispatch_id, entry.pc, entry.insn, wb.reg_idx, lane, wb.rd_data[lane], expected);
            }
        }
    }
    log.debug("GVM MMA: sm_id={} hardware_warp_id={} dispatch_id={} base={} groups={} seen=0x{:x} faults={}",
              warp.sm_id, warp.hardware_warp_id, entry.dispatch_id, base, count, seen, faults);
    auto& cmp = entry.single_insn_cmp;
    cmp.ref_done = true;
    cmp.cmp_pass = valid && !faults && seen == (1u << count) - 1 ? 1 : -1;
    if (coverage) coverage->opcode(entry.insn).compared(cmp.cmp_pass);
    warp.mma.erase(entry.dispatch_id);
}
} // namespace gvm_mma
