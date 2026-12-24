#pragma once

// The optional accessors keep non-effects mode usable with old REF builds.
extern "C" int gvmref_get_write_lanes(uint32_t, uint32_t, uint32_t*, uint32_t*, uint32_t*, uint32_t*)
    __attribute__((weak));
extern "C" int gvmref_get_csr_after(uint32_t, uint32_t, uint32_t*) __attribute__((weak));
extern "C" void gvmref_get_xreg(gvmref_xreg_t*, uint32_t, uint32_t) __attribute__((weak));

inline void gvm_t::getDutEffects() {
    using namespace gvm_effects;
    for (const auto& c : commits) effects.linearized[c.address].push_back(c);
    commits.clear();
    for (const auto& e : arrivals) {
        auto reject = [&](const char* reason) {
            if (coverage) ++coverage->effect_protocol_errors;
            logger->error(
                "GVM ERROR[EFFECT_PROTOCOL]: {} sm_id={} hw_warp_id={} dispatch_id={} pc=0x{:08x} insn=0x{:08x}",
                reason, e.sm, e.hw, e.id, e.pc, e.insn);
        };
        auto* warp = findWarpByHw(e.sm, e.hw);
        if (!warp || !warp->insns.contains(e.id)) {
            reject("no dispatch");
            continue;
        }
        auto& insn = warp->insns.at(e.id);
        auto it = effects.active.find({warp->software_wg_id, warp->software_warp_id, e.id});
        if (it == effects.active.end() || insn.pc != e.pc || insn.insn != e.insn) {
            reject("identity mismatch");
            continue;
        }
        auto& dut = it->second;
        const auto k = classify(insn.insn);
        const bool valid_kind = store(k) ? e.opcode == 1 : k == kind::csr ? e.opcode == 3
            : e.opcode == 2 && !e.shared && e.param == atomic_param(insn.insn);
        if (!valid_kind || dut.last || (dut.mask & e.mask) || (k != kind::vector_store && !e.last)) {
            reject("wrong kind, parameter, continuation or overlapping lane");
            dut.protocol = false;
        }
        if (coverage && e.shared) ++coverage->effect_counts[unsigned(k)].shared_beats;
        for (uint32_t bits = e.mask; bits; bits &= bits - 1) {
            const auto i = std::countr_zero(bits);
            dut.lanes[i] = e.lanes[i];
        }
        dut.mask |= e.mask;
        if (e.shared) dut.shared_mask |= e.mask;
        ++dut.beats;
        dut.last |= e.last;
        // AMO and CSR also need their own XReg writeback.
        if (store(k) && dut.last) {
            insn.done = true;
            insn.single_insn_cmp.dut_done = true;
        }
    }
    arrivals.clear();
}

inline void gvm_t::checkEffect(dut_active_warp_t& warp, insn_t& insn, const gvmref_step_return_info_t& step,
                              uint32_t prefix, uint32_t operand) {
    using namespace gvm_effects;
    const auto k = classify(insn.insn);
    const uint32_t wg = warp.software_wg_id, sw = warp.software_warp_id;
    auto it = effects.active.find({wg, sw, insn.dispatch_id});
    if (it == effects.active.end()) {
        setFatalMismatch("selected memory or CSR operation retired without dispatch");
        return;
    }
    auto& cmp = insn.single_insn_cmp;
    const auto& dut = it->second;
    const auto& ref = step.insn_result;
    // Ventus exposes only MSIE, MTIE and MEIE. Require all other DUT bits
    // to be zero even when Spike implements additional interrupt enables.
    auto matches = [&](uint32_t actual, uint32_t reference) {
        if (k == kind::csr && (insn.insn >> 20) == 0x304) reference &= 0x888u;
        return gvm_compare::scalar_matches(insn.insn, actual, reference);
    };
    bool pass = cmp.dut_done && dut.last && dut.protocol && step.insn == insn.insn && uint32_t(step.pc) == insn.pc
        && (!insn.extended || gvm_compare::is_register_prefix(prefix));
    if (!store(k)) {
        const auto rd = gvm_compare::scalar_destination(prefix, insn.insn);
        const auto& x = cmp.dut_result.xreg_result;
        const bool x_ok = cmp.dut_result.insn_type == InsnType::XREG && x.reg_idx == rd &&
            (rd == 0 ? ref.insn_type == DONT_CARE :
             ref.insn_type == XREG && ref.xreg_result.reg_idx == rd &&
             matches(x.rd, ref.xreg_result.rd));
        if (!x_ok) {
            logger->error("GVM ERROR[EFFECT_XREG]: dispatch_id={} pc=0x{:08x} rd={} DUT x{}=0x{:08x} REF type={} value=0x{:08x}",
                          insn.dispatch_id, insn.pc, rd, x.reg_idx, x.rd, int(ref.insn_type),
                          ref.insn_type == XREG ? ref.xreg_result.rd : 0u);
            pass = false;
        }
    } else {
        pass &= ref.insn_type == DONT_CARE;
    }
    uint32_t active = 1;
    if (k == kind::csr) {
        uint32_t after = 0;
        if (gvmref_get_csr_after(wg, sw, &after) || dut.mask != 1 ||
            !matches(dut.lanes[0].data, after)) {
            logger->error("GVM ERROR[EFFECT_CSR]: dispatch_id={} pc=0x{:08x} csr=0x{:03x} DUT=0x{:08x} REF=0x{:08x}",
                          insn.dispatch_id, insn.pc, insn.insn >> 20, dut.lanes[0].data, after);
            pass = false;
        }
        if (coverage && gvm_compare::is_mstatus(insn.insn)) {
            ++coverage->mstatus_checks;
            coverage->mstatus_raw_differences += after != dut.lanes[0].data;
        }
    } else {
        uint32_t address[32]{}, width[32]{}, data[32]{};
        active = 0;
        const int n = gvmref_get_write_lanes(wg, sw, &active, address, width, data);
        pass &= n == std::popcount(active) && active == dut.mask;
        if (!effects.lds_bytes && (ventus_rtlsim_get_parameter("LDS_BASE", &effects.lds_base) ||
                ventus_rtlsim_get_parameter("sharemem_size", &effects.lds_bytes) || !effects.lds_bytes)) {
            setFatalMismatch("cannot query RTL shared-memory range for effect comparison");
            return;
        }
        for (uint32_t bits = active; bits; bits &= bits - 1) {
            const auto i = std::countr_zero(bits);
            const auto& lane = dut.lanes[i];
            const auto bytes = width[i];
            const uint32_t expected = k == kind::atomic ? operand : data[i];
            const bool aligned = (bytes == 1 || bytes == 2 || bytes == 4) && !(address[i] & (bytes - 1));
            const uint32_t strobe = aligned ? ((1u << bytes) - 1) << (address[i] & 3u) : 0;
            const uint32_t bits_used = bytes == 1 ? 0xff : bytes == 2 ? 0xffff : 0xffffffff;
            const bool shared = (address[i] - effects.lds_base) < effects.lds_bytes;
            if (!aligned || shared != bool(dut.shared_mask & (1u << i)) || lane.address != (address[i] & ~3u) || lane.strobe != strobe ||
                ((lane.data ^ expected) & bits_used)) {
                logger->error(
                    "GVM ERROR[EFFECT_LANE]: dispatch_id={} pc=0x{:08x} lane={} "
                    "DUT address=0x{:08x} strobe=0x{:x} data=0x{:08x} shared={} "
                    "REF address=0x{:08x} strobe=0x{:x} data=0x{:08x} shared={}",
                    insn.dispatch_id, insn.pc, i, lane.address, lane.strobe, lane.data,
                    bool(dut.shared_mask & (1u << i)), address[i], strobe, expected, shared);
                pass = false;
            }
        }
        if (k == kind::atomic) {
            auto queue = effects.linearized.find(address[0]);
            if (queue == effects.linearized.end()) {
                logger->error("GVM ERROR[EFFECT_ATOMIC]: missing commit dispatch_id={} address=0x{:08x}",
                              insn.dispatch_id, address[0]);
                pass = false;
            } else {
                const auto c = queue->second.front();
                queue->second.pop_front();
                if (queue->second.empty()) effects.linearized.erase(queue);
                if (active != 1 || width[0] != 4 || c.data != data[0] ||
                    (ref.insn_type == XREG && c.old != ref.xreg_result.rd)) {
                    logger->error("GVM ERROR[EFFECT_ATOMIC]: dispatch_id={} address=0x{:08x} "
                                  "DUT old=0x{:08x} new=0x{:08x} REF new=0x{:08x}",
                                  insn.dispatch_id, c.address, c.old, c.data, data[0]);
                    pass = false;
                }
            }
        }
    }
    if (!pass) {
        logger->error("GVM ERROR[EFFECT]: kind={} sm_id={} hw_warp_id={} sw_wg={} sw_warp={} dispatch_id={} "
                      "pc=0x{:08x} insn=0x{:08x} beats={} last={} DUT mask=0x{:08x} REF mask=0x{:08x}",
                      names[unsigned(k)], warp.sm_id, warp.hardware_warp_id, wg, sw, insn.dispatch_id,
                      insn.pc, insn.insn, dut.beats, dut.last, dut.mask, active);
    }
    cmp.ref_done = true;
    cmp.cmp_pass = pass ? 1 : -1;
    if (coverage) {
        coverage->opcode(insn.insn).compared(cmp.cmp_pass);
        auto& bin = coverage->effect_counts[unsigned(k)];
        ++bin.compared;
        bin.failed += !pass;
        bin.beats += dut.beats;
        bin.lanes += std::popcount(active);
        if (store(k)) {
            ++coverage->store_compared;
            coverage->store_failed += !pass;
        }
    }
    effects.active.erase(it);
}
