// Drive the actual GVM ROB, retirement and comparison code with scripted DPI events and REF replies.
#include "gvm.hpp"
#include "gvm_dpic.hpp"
#include "../gvm_mma.hpp"
#include "ventus_rtlsim.h"

#include <cassert>
#include <deque>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

constexpr uint32_t ADDI = 0x00100093, X0 = 0x13, VADD = 0xd7, VFADD = 0x10d7;
constexpr uint32_t BAR = 0x0400400b, END = 0x400b, STORE = 0x23, CSR = 0x300020f3, ORI = 0x6093;
constexpr uint32_t BASE = 0x1000;
static uint32_t next_pc = BASE;

struct Reply {
    uint32_t insn;
    gvmref_insn_type type = DONT_CARE;
    uint32_t value = 1;
    bool stall = false;
    uint32_t index = 1;
    uint32_t mask = 3;
};
static std::deque<Reply> replies;
static std::vector<gvmref_warp_single_vreg_t> repairs;

static_assert(gvm_mma::matches(0xffff0000, 0x7e000000, false));
static_assert(!gvm_mma::matches(0xffff8000, 0x7e000000, false));
static_assert(!gvm_mma::matches(0x7c000000, 0x7e000000, false));
static_assert(!gvm_mma::matches(0x80000000, 0, true));
static_assert(!gvm_mma::matches(0x7f800000, 0xff800000, true));
static_assert(gvm_mma::matches(0x7f800001, 0xffc00000, true));

extern "C" {
int gvmref_get_last_vregs(uint32_t wg, uint32_t warp, uint32_t base, uint32_t count, uint32_t* words) {
    assert(wg == 0 && warp == 0 && base == 12 && count == 8);
    for (unsigned i = 0; i < 256; ++i) words[i] = 0x40000000 + i;
    return 0;
}
int ventus_rtlsim_get_parameter(const char*, uint32_t* value) {
    *value = 1;
    return 0;
}
int gvmref_set_warp_xreg(uint32_t, uint32_t, uint32_t, gvmref_warp_xreg_t) { return 0; }
int gvmref_set_warp_vreg(uint32_t, uint32_t, uint32_t, const gvmref_warp_vreg_t&) { return 0; }
int gvmref_set_warp_single_vreg(uint32_t, uint32_t, const gvmref_warp_single_vreg_t& fix) {
    repairs.push_back(fix);
    return 0;
}
int gvmref_bind_workgroup_slot(uint32_t, uint32_t) { return 0; }
int gvmref_bind_workgroup_lds_base(uint32_t, uint64_t) { return 0; }
uint32_t gvmref_get_next_pc(uint32_t, uint32_t) { return next_pc; }
void gvmref_step(uint32_t, uint32_t, gvmref_step_return_info_t* ret) {
    assert(!replies.empty());
    const auto reply = replies.front();
    replies.pop_front();
    *ret = {};
    if (reply.insn == 0)
        return; // No target instruction this step.
    ret->insn_executed = 1;
    ret->pc = (reply.insn & 127u) == 10u ? (0xffffffff00000000ull | next_pc) : next_pc;
    ret->insn = reply.insn;
    ret->insn_result.insn_type = reply.type;
    ret->insn_result.xreg_result = { reply.value, reply.index };
    ret->insn_result.vreg_result = { { reply.value, reply.value }, reply.index, reply.mask };
    if (!reply.stall)
        next_pc += 4;
}
}

static void dispatch(uint32_t id, uint32_t insn, bool extended = false) {
    g_insn_dispatch_data.push_back({ 0, 0, BASE + id * 4, insn, id, extended });
}

static void scalar(uint32_t id, uint32_t insn, uint32_t value = 1) {
    g_xreg_wb_data.push_back({ 0, value, true, (insn >> 7) & 31, 0, BASE + id * 4, insn, id });
}

static void vector_wb(uint32_t id, uint32_t insn, uint32_t value) {
    g_vreg_wb_data[{ 0, 0, id }] = { 0, { value, value }, true, 1, 0, BASE + id * 4, insn, id, { true, true } };
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string scenario(argv[1]);
    gvm_t core;
    core.logger = std::make_shared<spdlog::logger>("test");
    auto tick = [&]() {
        core.getDut();
        const int status = core.gvmStep();
        assert(status == 0);
    };
    g_sgprUsage = g_vgprUsage = 1;
    const uint32_t lanes = scenario.starts_with("mma_") ? 32 : 2;
    g_cta2warp_data.push_back({ 0, 0, 0, 0, 0, 0, 0, 0, lanes });
    g_warp_xreg_init_data.push_back({ 0, 0, { 0 } });
    g_warp_vreg_init_data.push_back({ 0, 0, { std::vector<uint32_t>(lanes) } });
    tick();
    if (scenario.starts_with("mma_")) {
        constexpr uint32_t mma = 0x1682360a; // 16x16x16, destination v12..v19
        dispatch(0, mma);
        tick();
        // Reverse order to require matching by architectural register, then
        // corrupt just one lane or a callback without changing the reference.
        for (int group = 7; group >= 0; --group) {
            assert(next_pc == BASE);
            if (group == 0 && scenario == "mma_missing") break;
            if (group == 0) replies = {{mma}};
            for (int lane = 31; lane >= 0; --lane) {
                const bool probe = group == 3 && lane == 31;
                const int data = 0x40000000 + 32 * group + lane + (probe && scenario == "mma_data");
                int reg = 12 + group + (group == 3 && scenario == "mma_address");
                c_GvmDutVRegWriteback(0, data, true, reg, 0, BASE, mma, 0, true, lane);
                if (probe && scenario == "mma_duplicate")
                    c_GvmDutVRegWriteback(0, data, true, reg, 0, BASE, mma, 0, true, lane);
            }
            tick();
        }
        dispatch(1, END);
        tick();
        assert(next_pc == BASE + 4 && repairs.empty());
    } else if (scenario.starts_with("xreg_")) {
        uint32_t id = 0;
        for (uint32_t opcode : { 0x200bu, 0x300bu }) {
            for (uint32_t dest = 0; dest < 256; ++dest, ++id) {
                // Exercise source-only extensions at dest=0. Use the same
                // main word for x0, x32, ... and vary only prefix bits 22:20.
                const auto word = 0x00100013u | ((dest & 31u) << 7);
                auto prefix = opcode | (1u << 23) | ((dest >> 5) << 20);
                dispatch(id, word, true);
                scalar(id, word, scenario == "xreg_value" ? 2 : 1);
                auto target = dest;
                if (scenario == "xreg_index") target ^= 32u; // includes both x32 -> x0 and x0 -> x32
                g_xreg_wb_data.back().reg_idx = target;
                next_pc -= 4;
                if (scenario == "xreg_prefix") prefix = 0x13;
                if (scenario == "xreg_ref") prefix |= 1u << 20;
                replies = { {prefix}, {word, dest || scenario == "xreg_ref" ? XREG : DONT_CARE, 1, false, dest} };
                tick();
                assert(replies.empty());
            }
        }
        dispatch(id, END);
        tick();
    } else if (scenario == "mixed") {
        uint32_t id = 0;
        for (auto insn : { ADDI, X0, VADD, VADD, VADD, VFADD, ADDI, ADDI, STORE, ADDI, ADDI })
            dispatch(id++, insn);
        scalar(9, ADDI);
        tick(); // Out-of-order completion, no retirement yet.
        scalar(0, ADDI);
        scalar(1, X0);
        vector_wb(3, VADD, 2); // Both lanes fail, count just one instruction.
        vector_wb(5, VFADD, 0x3f800001);
        scalar(6, ADDI, 2);
        scalar(7, ADDI);
        replies = { { ADDI, XREG }, { X0 },
                    { VADD, VREG }, { VADD, VREG },
                    { VADD, VREG }, { VFADD, VREG, 0x3f800000 },
                    { ADDI, XREG }, { ADDI, DONT_CARE },
                    { STORE },      { ADDI, XREG } };
        tick();
        vector_wb(2, VADD, 1); // DUT completes after retirement.
        tick();
        dispatch(11, END); // Drop one retired VADD and one unretired ADDI, both pending.
        tick();
        dispatch(12, ADDI); // No active warp.
        tick();
    } else if (scenario.starts_with("drain_")) {
        dispatch(0, ADDI);
        dispatch(1, VADD);
        dispatch(2, STORE);
        tick();
        dispatch(3, END);
        tick(); // An unfinished scalar must still block the whole suffix.
        assert(next_pc == BASE);
        replies = { { ADDI, XREG }, { VADD, VREG }, { STORE } };
        scalar(0, ADDI);
        tick(); // Step the suffix. VADD has no writeback yet.
        assert(next_pc == BASE + 12);
        if (scenario != "drain_missing") {
            vector_wb(1, VADD, scenario == "drain_bad" ? 2 : 1);
            tick();
            // Reuse the hardware slot with a different software group.
            g_cta2warp_data.push_back({ 1, 0, 0, 0, 0, 0, 0, 0, 2 });
            g_warp_xreg_init_data.push_back({ 0, 0, { 0 } });
            g_warp_vreg_init_data.push_back({ 0, 0, { { 0, 0 } } });
            tick();
            dispatch(4, ADDI);
            tick();
            dispatch(5, END);
            next_pc += 4;
            replies = { { ADDI, XREG } };
            scalar(4, ADDI);
            tick(); // WB and ENDPRG in one cycle.
        }
    } else if (scenario.starts_with("reuse_")) {
        auto allocate = [&](unsigned group) {
            g_cta2warp_data.push_back({ group, 0, 0, 0, 0, 0, 0, 0, 2 });
            g_warp_xreg_init_data.push_back({ 0, 0, { 0 } });
            g_warp_vreg_init_data.push_back({ 0, 0, { { 0, 0 } } });
        };
        dispatch(0, VADD);
        if (scenario == "reuse_unretired") dispatch(1, ADDI);
        tick();
        if (scenario != "reuse_live") {
            if (scenario != "reuse_unretired") replies.push_back({ VADD, VREG });
            dispatch(scenario == "reuse_unretired" ? 2 : 1, END);
            tick();
        }
        allocate(scenario == "reuse_dup" ? 0 : 1);
        if (scenario == "reuse_same_cycle") vector_wb(0, VADD, 1);
        tick();
        if (scenario == "reuse_collision") {
            dispatch(0, VADD);
            tick();
        }
        next_pc = BASE + 8;
        dispatch(2, VADD);
        dispatch(3, ADDI);
        scalar(3, ADDI);
        replies = { { VADD, VREG, 7 }, { ADDI, XREG } };
        if (scenario == "reuse_meta") vector_wb(0, VFADD, 1);
        tick();
        if (scenario != "reuse_same_cycle") vector_wb(0, VADD, scenario == "reuse_bad" ? 7 : 1);
        vector_wb(2, VADD, 7);
        tick();
        // Retiring the prior generation must not erase the current binding.
        dispatch(4, ADDI);
        scalar(4, ADDI);
        replies.push_back({ ADDI, XREG });
        tick();
        dispatch(5, END);
        tick();
        assert(replies.empty());
    } else if (scenario == "barrier") {
        dispatch(0, X0);
        scalar(0, X0);
        dispatch(1, BAR);
        g_bar_done_data.push_back({ 0, 0, BASE + 4, BAR, 1 });
        Reply wait { BAR, DONT_CARE, 0, true };
        replies = { { X0 }, wait, wait, wait, { BAR } };
        tick();
        tick();
    } else if (scenario == "extended") {
        dispatch(0, ADDI, true);
        scalar(0, ADDI);
        next_pc -= 4;
        replies = { { 0x1 }, { 0 }, { ADDI, XREG } };
        tick();
    } else if (scenario.starts_with("vreg_")) {
        // Keep the low five bits identical for v1 and v33. Only the prefix distinguishes them.
        const bool extended = scenario.starts_with("vreg_ext");
        const bool fp = scenario.starts_with("vreg_fp");
        const uint32_t word = fp ? VFADD : VADD;
        dispatch(0, word, extended);
        dispatch(1, X0);
        scalar(1, X0);
        vector_wb(0, word, fp ? 0x3f800001 : 1);
        auto& wb = g_vreg_wb_data.at({ 0, 0, 0 });
        Reply ref { word, VREG, fp ? 0x3f800000u : 1u };
        if (extended) {
            next_pc -= 4;
            replies.push_back({ 0x1 });
            ref.index = 33;
            wb.reg_idx = scenario == "vreg_ext_match" ? 33 : 1;
        }
        if (scenario == "vreg_wrong" || scenario == "vreg_fp_wrong")
            wb.reg_idx = 2;
        if (scenario == "vreg_fp_mask" || scenario == "vreg_fp_partial") {
            wb.wvd_mask[1] = false;
            wb.rd_data[1] = 0xdeadbeef;
            if (scenario == "vreg_fp_partial")
                ref.mask = 1;
        }
        if (scenario == "vreg_no_ref" || scenario == "vreg_empty_no_ref")
            ref.type = DONT_CARE;
        if (scenario.starts_with("vreg_empty")) {
            wb.wvd_mask = {};
            ref.mask = 0;
            wb.reg_idx = 2;
        }
        replies.push_back(ref);
        replies.push_back({ X0 });
        tick();
        if (scenario == "vreg_fp_partial") {
            assert(repairs.size() == 1 && repairs[0].reg_idx == 1);
            assert(repairs[0].data.size() >= 2 && repairs[0].data[0] == 0x3f800001);
            assert(repairs[0].data[1] == 0x3f800000); // Masked lane must keep its REF value.
        }
    } else if (scenario == "coords") {
        uint32_t id = 0;
        for (uint32_t csr = 0x80d; csr <= 0x813; ++csr) {
            uint32_t word = (csr << 20) | 0x20f2;
            dispatch(id, word);
            vector_wb(id, word, 1);
            auto& wb = g_vreg_wb_data.at({ 0, 0, id });
            wb.wvd_mask.fill(true); // 32 physical lanes, 2 logical
            wb.rd_data[11] = 0xfadeu;
            if (id == 1) wb.wvd_mask[0] = false;
            if (id == 2) wb.wvd_mask[31] = false;
            if (id == 3) wb.rd_data[1] = 0xbadu;
            if (id == 4) wb.reg_idx = 2;
            Reply ref { word, VREG };
            if (id == 5) ref.mask = 1;
            replies.push_back(ref);
            ++id;
        }
        dispatch(id, VADD);
        vector_wb(id, VADD, 1);
        g_vreg_wb_data.at({ 0, 0, id }).wvd_mask.fill(true); // no projection for VADD
        replies.push_back({ VADD, VREG });
        dispatch(++id, X0);
        scalar(id, X0);
        replies.push_back({ X0 });
        tick();
    } else if (scenario == "cache") {
        constexpr uint32_t COLLISION = 0xb000093;
        static_assert((COLLISION * 0x9e3779b1u >> 24) == (ADDI * 0x9e3779b1u >> 24));
        uint32_t id = 0;
        for (uint32_t word : {ADDI, ADDI, COLLISION, ADDI, COLLISION, COLLISION}) {
            dispatch(id, word);
            scalar(id++, word);
            replies.push_back({ word, XREG });
        }
        tick();
    } else if (scenario == "rv32m") {
        // All M-extension scalar writes go through the same retirement gate,
        // even when an earlier multiply is still waiting for its result.
        uint32_t id = 0;
        for (uint32_t funct3 = 0; funct3 < 8; ++funct3) {
            const uint32_t word = 0x027300b3 | (funct3 << 12);
            for (uint32_t mode = 0; mode != 3; ++mode) {
                dispatch(id, word);
                if (id != 0) {
                    scalar(id, word, mode == 1 ? 2 : 1);
                    if (mode == 2) g_xreg_wb_data.back().reg_idx = 33;
                }
                replies.push_back({ word, XREG, 1 });
                ++id;
            }
            const uint32_t zero = word & ~0x80u;
            dispatch(id, zero);
            scalar(id++, zero);
            replies.push_back({ zero });
        }
        tick();
        assert(next_pc == BASE);
        scalar(0, 0x027300b3);
        tick();
        assert(next_pc == BASE + id * 4);
    } else if (scenario == "loads") {
        // The five scalar widths gate retirement, even for x0. Test two
        // independent writes to x1 and hold the oldest completion back.
        uint32_t id = 0;
        for (uint32_t funct3 : {0, 1, 2, 4, 5}) {
            const uint32_t word = 0x00450083 | (funct3 << 12);
            const uint32_t value = 0xffff8000 | funct3;
            dispatch(id, word);
            if (id != 0) scalar(id, word, value);
            replies.push_back({ word, XREG, value });
            dispatch(++id, word);
            scalar(id, word, value ^ 0x80000000u);
            replies.push_back({ word, XREG, value });
            const uint32_t x0 = word & ~0x80u;
            dispatch(++id, x0);
            scalar(id, x0);
            replies.push_back({ x0 });
            ++id;
        }
        // Other opcode-3 funct3 fields must not be selected on RV32.
        for (uint32_t funct3 : {3, 6, 7}) {
            const uint32_t word = 0x00450083 | (funct3 << 12);
            dispatch(id++, word);
            replies.push_back({ word });
        }
        dispatch(id, ADDI);
        scalar(id, ADDI);
        replies.push_back({ ADDI, XREG });
        tick();
        assert(next_pc == BASE);
        scalar(0, 0x00450083, 0xffff8000);
        tick();
        assert(replies.empty());
    } else if (scenario == "policy") {
        constexpr uint32_t ANDI = 0x7093;
        uint32_t id = 0;
        auto pair = [&](uint32_t insn, uint32_t dut, uint32_t ref) {
            dispatch(id, insn);
            scalar(id++, insn, dut);
            replies.push_back({ insn, XREG, ref });
        };
        pair(CSR, 0x1800, 0x80000600);  // platform-owned bits differ
        pair(CSR, 0x1888, 0x80000688);  // both writable bits agree
        pair(CSR, 0x1808, 0x80000600);  // MIE differs
        pair(CSR, 0x1800, 0x80000680);  // MPIE differs
        pair(CSR, 0x1804, 0x80000600);  // invalid tied bit
        pair(CSR, 0x1000, 0x80000600);  // invalid MPP
        pair(ORI, 1, 1);
        pair(ANDI, 3, 1);
        pair(ADDI, 1, 1);
        tick();
    } else if (scenario == "fp_edges") {
        uint32_t id = 0;
        auto pair = [&](uint32_t dut, uint32_t ref) {
            dispatch(id, VFADD);
            vector_wb(id++, VFADD, dut);
            replies.push_back({ VFADD, VREG, ref });
        };
        pair(0x7fc00000, 0x7fc00000);
        pair(0xff800000, 0xff800000);
        pair(0x3f800001, 0x3f800000);
        pair(0x7fc00000, 0x3f800000);
        pair(0x3f800000, 0x7fc00000);
        pair(0x7fc00001, 0x7fc00000);
        pair(0x7f800000, 0xff800000);
        pair(0x3f800000, 0x7f800000);
        pair(0x80000000, 0);
        pair(0x3f800000, 0x40000000);
        dispatch(id, X0);
        scalar(id, X0);
        replies.push_back({ X0 });
        tick();
    } else if (scenario == "fatal") {
        dispatch(0, ADDI);
        scalar(0, ADDI);
        next_pc += 4;
        tick();
        return 1;
    } else if (scenario == "duplicate") {
        dispatch(0, ADDI);
        dispatch(0, ADDI);
        tick();
        return 1;
    } else if (scenario == "fork") {
        const auto child = fork();
        assert(child >= 0);
        if (!child) {
            core.finishCoverage("snapshot");
            _exit(0);
        }
        int status;
        const auto result = waitpid(child, &status, 0);
        assert(result == child && status == 0);
    } else if (scenario != "empty") {
        return 2;
    }
    assert(replies.empty());
    core.finishCoverage("finish");
    core.finishCoverage("duplicate_flush");
}
