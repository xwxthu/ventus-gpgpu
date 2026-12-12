#pragma once

// Shared by the two GVM cores. Include after the local gvm.hpp.
// The optional symbol keeps the register-only backend usable with older Spike builds.
extern "C" int gvmref_get_last_store(uint32_t, uint32_t, uint32_t*, uint32_t*, uint32_t*) __attribute__((weak));

inline bool gvm_t::unexpectedStoreCompletion(const dut_active_warp_t& warp, const insn_t& insn, const char* source) {
    if (!gvm_store::enabled() || !gvm_store::is_sw(insn.insn))
        return false;
    // Never let an unrelated writeback (even with the same dispatch ID)
    // complete a selected SW or consume the corresponding Spike log.
    if (coverage)
        ++coverage->store_protocol_errors;
    logger->error(
        "GVM ERROR[STORE_PROTOCOL]: unexpected {} completion sm_id={} hw_warp_id={} dispatch_id={} pc=0x{:08x}",
        source, warp.sm_id, warp.hardware_warp_id, insn.dispatch_id, insn.pc
    );
    return true;
}

inline void gvm_t::getDutScalarStores() {
    for (const auto& event : g_scalar_store_data) {
        auto* warp = findWarpByHw(event.sm, event.hw_warp);
        auto reject = [&](const char* reason) {
            if (coverage)
                ++coverage->store_protocol_errors;
            logger->error(
                "GVM ERROR[STORE_PROTOCOL]: {} sm_id={} hw_warp_id={} dispatch_id={} pc=0x{:08x} insn=0x{:08x}", reason,
                event.sm, event.hw_warp, event.id, event.pc, event.insn
            );
        };
        if (!warp || !warp->stores.count(event.id)) {
            reject("no pending SW");
            continue;
        }
        auto& insn = warp->insns.at(event.id);
        if (insn.pc != event.pc || insn.insn != event.insn) {
            reject("identity mismatch");
            continue;
        }
        if (insn.done) {
            reject("duplicate request");
            continue;
        }
        warp->stores.at(event.id) = event;
        insn.done = true;
        insn.single_insn_cmp.dut_done = true;
    }
}

inline void gvm_t::checkScalarStore(dut_active_warp_t& warp, insn_t& insn, const gvmref_step_return_info_t& step) {
    // SW gates retirement until the LSU handshake, so both records are now available.
    // Consume the REF log here, before another step on this warp can replace it.
    const auto& dut = warp.stores.at(insn.dispatch_id);
    uint32_t address = 0, bytes = 0, data = 0;
    const int writes = gvmref_get_last_store(warp.software_wg_id, warp.software_warp_id, &address, &bytes, &data);
    const bool valid = writes == 1 && bytes == 4 && (address & 3u) == 0;
    const uint32_t mask = valid ? 0xfu : 0u;
    const bool pass = valid && static_cast<uint32_t>(step.pc) == insn.pc && step.insn == insn.insn
        && step.insn_result.insn_type == DONT_CARE && dut.write && dut.only_lane0 && dut.address == address
        && dut.byte_mask == mask && dut.data == data;
    if (!pass) {
        logger->error(
            "GVM ERROR[STORE]: sm_id={} hw_warp_id={} sw_wg={} sw_warp={} dispatch_id={} pc=0x{:08x} insn=0x{:08x} "
            "DUT address=0x{:08x} mask=0x{:x} data=0x{:08x} write={} only_lane0={} shared={} "
            "REF address=0x{:08x} mask=0x{:x} data=0x{:08x} writes={} bytes={} pc=0x{:08x} insn=0x{:08x} type={}",
            dut.sm, dut.hw_warp, warp.software_wg_id, warp.software_warp_id, dut.id, dut.pc, dut.insn, dut.address,
            dut.byte_mask, dut.data, dut.write, dut.only_lane0, dut.shared, address, mask, data, writes, bytes,
            static_cast<uint32_t>(step.pc), step.insn, static_cast<int>(step.insn_result.insn_type)
        );
    }
    auto& cmp = insn.single_insn_cmp;
    cmp.ref_done = true;
    cmp.cmp_pass = pass ? 1 : -1;
    if (coverage) {
        coverage->opcode(insn.insn).compared(cmp.cmp_pass);
        ++coverage->store_compared;
        coverage->store_failed += !pass;
    }
    warp.stores.erase(insn.dispatch_id);
}
