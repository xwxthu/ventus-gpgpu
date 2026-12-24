#include "gvm_coverage.hpp"
#include "gvm_store.hpp"
#include "gvm_policy.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

using nlohmann::json;

std::unique_ptr<gvm_coverage_t> gvm_coverage_t::fromEnv(const char* backend) {
    const char* path = std::getenv("VENTUS_GVM_COVERAGE");
    if (!path || !*path)
        return nullptr;
    auto coverage = std::make_unique<gvm_coverage_t>();
    coverage->path = path;
    coverage->backend = backend;
    coverage->owner = getpid();
    return coverage;
}

static json counts(const gvm_coverage_t::opcode_counts_t& bin) {
    // Unfinished instructions survive in the totals even when endprg removed their ROB.
    const uint64_t compared = bin.passed + bin.failed;
    const uint64_t skipped = bin.tracked - bin.pics;
    return {
        { "tracked", bin.tracked },
        { "rgis", bin.rgis },
        { "pics", bin.pics },
        { "skipped", skipped },
        { "skipped_x0", bin.skipped_x0 },
        { "skipped_mstatus", bin.skipped_mstatus },
        { "skipped_other", skipped - bin.skipped_x0 - bin.skipped_mstatus },
        { "compared", compared },
        { "passed", bin.passed },
        { "failed", bin.failed },
        { "unknown", bin.unknown },
        { "pending", bin.pics - compared - bin.unknown },
        { "retired", bin.retired },
        { "unretired", bin.tracked - bin.retired },
        { "discarded_pending", bin.discarded_pending },
        { "discarded_unretired", bin.discarded_unretired },
    };
}

// Append one complete line in a single write. Coverage errors must not change the simulation verdict.
static void append_line(const std::string& path, const std::string& line) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0) {
        std::fprintf(stderr, "GVM coverage: cannot open %s: %s\n", path.c_str(), std::strerror(errno));
        return;
    }
    ssize_t written;
    do {
        written = write(fd, line.data(), line.size());
    } while (written < 0 && errno == EINTR);
    if (close(fd) != 0 || written != static_cast<ssize_t>(line.size()))
        std::fprintf(stderr, "GVM coverage: incomplete write to %s\n", path.c_str());
}

void gvm_coverage_t::finish(const char* event, const char* detail) noexcept {
    // A snapshot replay inherits the parent's counters. Never emit them twice.
    if (finished || owner != getpid())
        return;
    finished = true;
    try {
        json totals = counts({});
        json by_opcode = json::object();
        for (size_t i = 0; i < bins.size(); ++i) {
            if (bins[i].tracked == 0)
                continue;
            auto& row = by_opcode[std::to_string(i)] = counts(bins[i]);
            for (auto& [key, sum] : totals.items())
                sum = sum.get<uint64_t>() + row.at(key).get<uint64_t>();
        }
        json summary = {
            { "schema", "ventus.gvm.coverage" },
            { "version", 1 },
            { "backend", backend },
            { "pid", owner },
            { "event", event },
            { "dispatch_events", totals.at("tracked").get<uint64_t>() + endprg + no_warp + duplicate_dispatch },
            { "endprg", endprg },
            { "rgis_policy", gvm_policy::config().rgis },
            { "pics_policy", gvm_policy::config().pics },
            { "retire_log", gvm_policy::config().retire_log },
            { "idle_skipped", idle_skipped },
            { "ref_released", ref_released },
            { "int_eligible", int_eligible },
            { "int_selected", int_selected },
            { "rob_peak_per_warp", rob_peak },
            { "coordinate_csrs", coordinate_csrs },
            { "coordinate_padding", coordinate_padding },
            { "coordinate_mask_errors", coordinate_mask_errors },
            { "disasm_cache", disasmCacheEnabled() },
            { "disasm_hits", disasm_hits },
            { "disasm_scans", disasm_scans },
            { "drain_enabled", drainEnabled() },
            { "overlap_reuses", overlap_reuses },
            { "late_vreg_expected", late_vreg_expected },
            { "late_vreg_received", late_vreg_received },
            { "drain_started", drain_started },
            { "drain_completed", drain_completed },
            { "drain_pending", drain_started - drain_completed },
            { "drain_retired", drain_retired },
            { "vreg_active_lanes", vreg_active_lanes },
            { "vreg_compared_lanes", vreg_compared_lanes },
            { "vreg_failed_lanes", vreg_failed_lanes },
            { "vreg_repaired_lanes", vreg_repaired_lanes },
            { "no_warp", no_warp },
            { "duplicate_dispatch", duplicate_dispatch },
            { "retire_batches", retire_batches },
            { "barrier_retries", barrier_retries },
            { "pc_checks", pc_checks },
            { "pc_mismatches", pc_mismatches },
            { "ref_calls", ref_calls },
            { "ref_executed", ref_executed },
            { "ref_no_result", ref_no_result },
            { "store_enabled", gvm_store::enabled() || gvm_effects::enabled() },
            { "store_selected", store_selected },
            { "store_compared", store_compared },
            { "store_failed", store_failed },
            { "store_pending", store_selected - store_compared },
            { "store_protocol_errors", store_protocol_errors },
            { "mstatus_checks", mstatus_checks },
            { "mstatus_raw_differences", mstatus_raw_differences },
            { "fp_repair_calls", fp_repair_calls },
            { "totals", totals },
            { "by_opcode", by_opcode },
        };
        if (gvm_effects::enabled()) {
            summary["effect_protocol_errors"] = effect_protocol_errors;
            for (unsigned i = 1; i < effect_counts.size(); ++i) {
                const auto& bin = effect_counts[i];
                summary["effects"][gvm_effects::names[i]] = {
                    {"selected", bin.selected}, {"compared", bin.compared}, {"failed", bin.failed},
                    {"pending", bin.selected - bin.compared}, {"beats", bin.beats},
                    {"lanes", bin.lanes}, {"shared_beats", bin.shared_beats}
                };
            }
        }
        if (detail)
            summary["detail"] = detail;
        append_line(path, summary.dump() + "\n");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "GVM coverage: cannot serialize %s: %s\n", path.c_str(), error.what());
    }
}
