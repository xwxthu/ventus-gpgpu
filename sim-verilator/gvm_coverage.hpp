#pragma once

#include "gvm_effects.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <sys/types.h>

// Session-local dynamic counts. One bin per 7-bit opcode, never per PC, lane or dispatch ID.
struct gvm_coverage_t {
    struct opcode_counts_t {
        uint64_t tracked = 0;
        uint64_t rgis = 0;
        uint64_t pics = 0;
        uint64_t skipped_x0 = 0;
        uint64_t skipped_mstatus = 0;
        uint64_t retired = 0;
        uint64_t passed = 0;
        uint64_t failed = 0;
        uint64_t unknown = 0;
        uint64_t discarded_unretired = 0;
        uint64_t discarded_pending = 0;

        void dispatch(bool gates_retirement, bool selected, bool x0, bool mstatus) {
            ++tracked;
            rgis += gates_retirement;
            if (selected)
                ++pics;
            else if (x0)
                ++skipped_x0;
            else if (mstatus)
                ++skipped_mstatus;
        }

        void compared(int cmp_pass) {
            if (cmp_pass == 1)
                ++passed;
            else if (cmp_pass == -1)
                ++failed;
            else
                ++unknown;
        }
    };

    // A terminal boundary may retire the trailing non-RGIS suffix. Keep it
    // separate from the SW switch, and active even without a coverage sink.
    static bool drainEnabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("VENTUS_GVM_DRAIN");
            return value && value[0] == '1' && value[1] == '\0';
        }();
        return enabled || gvm_effects::enabled();
    }

    static bool disasmCacheEnabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("VENTUS_GVM_DISASM_CACHE");
            return value && value[0] == '1' && value[1] == '\0';
        }();
        return enabled;
    }

    uint64_t idle_skipped = 0;
    uint64_t ref_released = 0;
    uint64_t int_eligible = 0;
    uint64_t int_selected = 0;
    uint64_t rob_peak = 0;
    uint64_t coordinate_csrs = 0;
    uint64_t coordinate_padding = 0;
    uint64_t coordinate_mask_errors = 0;
    uint64_t disasm_hits = 0;
    uint64_t disasm_scans = 0;
    uint64_t overlap_reuses = 0;
    uint64_t late_vreg_expected = 0;
    uint64_t late_vreg_received = 0;
    uint64_t drain_started = 0;
    uint64_t drain_completed = 0;
    uint64_t drain_retired = 0;
    uint64_t vreg_active_lanes = 0;
    uint64_t vreg_compared_lanes = 0;
    uint64_t vreg_failed_lanes = 0;
    uint64_t vreg_repaired_lanes = 0;
    uint64_t endprg = 0;
    uint64_t no_warp = 0;
    uint64_t duplicate_dispatch = 0;
    uint64_t retire_batches = 0;
    uint64_t barrier_retries = 0;
    uint64_t pc_checks = 0;
    uint64_t pc_mismatches = 0;
    uint64_t ref_calls = 0;
    uint64_t ref_executed = 0;
    uint64_t ref_no_result = 0;
    struct effect_counts_t {
        uint64_t selected = 0, compared = 0, failed = 0, beats = 0, lanes = 0, shared_beats = 0;
    };
    std::array<effect_counts_t, 5> effect_counts{};
    uint64_t effect_protocol_errors = 0;
    uint64_t store_selected = 0;
    uint64_t store_compared = 0;
    uint64_t store_failed = 0;
    uint64_t store_protocol_errors = 0;
    uint64_t mstatus_checks = 0;
    uint64_t mstatus_raw_differences = 0;
    uint64_t fp_repair_calls = 0;

    static std::unique_ptr<gvm_coverage_t> fromEnv(const char* backend);
    ~gvm_coverage_t() { finish("destroyed"); }
    opcode_counts_t& opcode(uint32_t insn) { return bins[insn & 0x7f]; }
    void finish(const char* event, const char* detail = nullptr) noexcept;

private:
    std::array<opcode_counts_t, 128> bins {};
    std::string path;
    const char* backend = nullptr;
    pid_t owner = 0;
    bool finished = false;
};
