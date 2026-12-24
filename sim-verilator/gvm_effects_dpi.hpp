#pragma once
#include "gvm_effects.hpp"

extern "C" void c_GvmDutMemoryEffect(int sm, int warp, int pc, int inst, int id, int mask, int kind, int param,
                                    uint8_t final_beat, uint8_t shared_mem, const uint32_t* addresses,
                                    const uint32_t* strobes, const uint32_t* data) {
    using namespace gvm_effects;
    if (!enabled()) return;
    auto& e = arrivals.emplace_back();
    e.sm = sm;
    e.hw = warp;
    e.pc = pc;
    e.insn = inst;
    e.id = id;
    e.mask = mask;
    e.opcode = kind;
    e.param = param;
    e.last = final_beat;
    e.shared = shared_mem;
    for (uint32_t bits = e.mask; bits; bits &= bits - 1) {
        unsigned i = std::countr_zero(bits);
        e.lanes[i] = {addresses[i], (strobes[i/8] >> ((i%8)*4)) & 15u, data[i]};
    }
}

extern "C" void c_GvmDutCsrEffect(int sm, int warp, int pc, int inst, int id, int data) {
    using namespace gvm_effects;
    if (!enabled()) return;
    auto& e = arrivals.emplace_back();
    e.sm = sm;
    e.hw = warp;
    e.pc = pc;
    e.insn = inst;
    e.id = id;
    e.mask = 1;
    e.last = true;
    e.opcode = 3;
    e.lanes[0].data = data;
}

extern "C" void c_GvmDutAtomicCommit(int address, int prior, int data) {
    if (gvm_effects::enabled())
        gvm_effects::commits.push_back({uint32_t(address), uint32_t(prior), uint32_t(data)});
}
