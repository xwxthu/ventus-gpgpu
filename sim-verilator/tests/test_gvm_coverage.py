"""Run the GVM C++ cores with synthetic probes. No Verilator build or Spike library required."""

import json
import os
from pathlib import Path
import resource
import shlex
import signal
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
REF = Path(os.environ.get("GVM_REF_INCLUDE_DIR", ROOT.parents[1] / "spike/gvmref")).resolve()
ENV = "VENTUS_GVM_COVERAGE"
BACKENDS = {"gvm-with-cache": ROOT, "gvm-no-cache": ROOT.parent / "sim-verilator-nocache"}


def disable_core_dump():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


class CoverageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.work = Path(temp.name)
        for backend, src in BACKENDS.items():
            subprocess.run(
                [
                    *shlex.split(os.environ.get("CXX", "c++")),
                    *shlex.split(os.environ.get("GVM_TEST_CXXFLAGS", "-O0 -D_GLIBCXX_DEBUG")),
                    "-std=c++20", "-UNDEBUG", "-DSPDLOG_COMPILED_LIB", "-DENABLE_GVM=1",
                    f"-I{src}", f"-I{REF}",
                    ROOT / "tests/gvm_coverage_test.cpp", ROOT / "gvm_coverage.cpp",
                    src / "gvm.cpp", src / "gvm_dpic.cpp", src / "gvm_care_insns.cpp", src / "gvm_global_var.cpp",
                    "-lspdlog", "-lfmt", "-pthread", "-o", cls.work / backend,
                ],
                check=True,
            )

    def run_case(self, backend, scenario, output, code=0, store=False, drain=False, cache=False):
        env = os.environ.copy()
        env.pop(ENV, None)
        env.pop("VENTUS_GVM_STORE", None)
        env.pop("VENTUS_GVM_DRAIN", None)
        env["VENTUS_GVM_DISASM_CACHE"] = str(int(cache))
        if drain:
            env["VENTUS_GVM_DRAIN"] = "1"
        if store:
            env["VENTUS_GVM_STORE"] = "1"
        if output is not None:
            env[ENV] = str(output)
        proc = subprocess.run(
            [self.work / backend, scenario], cwd=self.work, timeout=10,
            env=env, capture_output=True, text=True, preexec_fn=disable_core_dump,
        )
        self.assertEqual(proc.returncode, code, (backend, scenario, proc.stderr))
        return proc

    def summary(self, backend, scenario, event="finish"):
        path = self.work / f"{backend}-{scenario}.jsonl"
        self.run_case(backend, scenario, path, 0 if event == "finish" else -signal.SIGABRT)
        row = json.loads(path.read_text())
        self.assertEqual((row["schema"], row["version"]), ("ventus.gvm.coverage", 1))
        self.assertEqual((row["backend"], row["event"]), (backend, event))
        total = row["totals"]
        bins = row["by_opcode"].values()
        for key, count in total.items():
            self.assertEqual(count, sum(b[key] for b in bins), key)
        self.assertEqual(row["dispatch_events"], total["tracked"] + row["endprg"]
                         + row["no_warp"] + row["duplicate_dispatch"])
        for b in [total, *bins]:
            self.assertEqual(b["tracked"], b["retired"] + b["unretired"])
            self.assertEqual(b["tracked"], b["pics"] + b["skipped"])
            self.assertEqual(b["pics"], b["compared"] + b["unknown"] + b["pending"])
            self.assertEqual(b["compared"], b["passed"] + b["failed"])
            self.assertEqual(b["skipped"], b["skipped_x0"] + b["skipped_mstatus"] + b["skipped_other"])
            self.assertLessEqual(b["discarded_pending"], b["pending"])
            self.assertLessEqual(b["discarded_unretired"], b["unretired"])
        return row

    def check_counts(self, row, **expected):
        self.assertEqual({key: row[key] for key in expected}, expected)

    def test_store_missing_symbol(self):
        for backend in BACKENDS:
            path = self.work / f"{backend}-missing-store.jsonl"
            self.run_case(backend, "empty", path, -signal.SIGABRT, store=True)
            row = json.loads(path.read_text())
            self.check_counts(row, event="fatal_mismatch", store_enabled=True, store_selected=0)
            self.assertIn("gvmref_get_last_store", row["detail"])

    def test_extended_scalar_destinations(self):
        for backend in BACKENDS:
            for case, skipped, failed in (("xreg_match", 2, 0), ("xreg_value", 2, 510), ("xreg_index", 0, 512)):
                with self.subTest(backend=backend, case=case):
                    row = self.summary(backend, case)
                    self.check_counts(row["totals"], tracked=512, retired=512, skipped_x0=skipped,
                                      compared=512-skipped, failed=failed, pending=0, unknown=0)
            for case in ("xreg_prefix", "xreg_ref"):
                row = self.summary(backend, case, "fatal_mismatch")
                self.assertIn("inconsistent scalar REF", row["detail"])

    def test_rv32m_scalar(self):
        for backend in BACKENDS:
            row = self.summary(backend, "rv32m")
            self.check_counts(row["by_opcode"]["51"], tracked=32, rgis=32, pics=24, retired=32,
                              passed=8, failed=16, skipped_x0=8, pending=0)

    def test_loads(self):
        for backend in BACKENDS:
            row = self.summary(backend, "loads")
            self.check_counts(row["by_opcode"]["3"], tracked=18, rgis=15, pics=10, retired=18,
                              passed=5, failed=5, skipped_x0=5, skipped_other=3, pending=0)
            self.check_counts(row["totals"], passed=6, failed=5, unretired=0, unknown=0)

    def test_mma(self):
        for backend in BACKENDS:
            for case in ("mma_reverse", "mma_data", "mma_address", "mma_duplicate"):
                with self.subTest(backend=backend, case=case):
                    row = self.summary(backend, case)
                    failed = int(case != "mma_reverse")
                    self.check_counts(row["by_opcode"]["10"], tracked=1, rgis=1, pics=1,
                                      retired=1, passed=1-failed, failed=failed, pending=0)
                    self.check_counts(row, fp_repair_calls=0, vreg_failed_lanes=int(case=="mma_data"),
                                      vreg_compared_lanes=224 if case in ("mma_address","mma_duplicate") else 256)
            row = self.summary(backend, "mma_missing", "fatal_mismatch")
            self.assertIn("incomplete MMA", row["detail"])
            self.check_counts(row["by_opcode"]["10"], retired=0, pending=1, passed=0, failed=0)

    def test_mixed(self):
        for backend in BACKENDS:
            row = self.summary(backend, "mixed")
            self.check_counts(row, dispatch_events=13, endprg=1, no_warp=1, fp_repair_calls=1,
                              ref_no_result=1, retire_batches=1, pc_checks=10)
            self.check_counts(row["totals"], tracked=11, rgis=6, pics=9, retired=10, skipped_x0=1,
                              skipped_other=1, passed=4, failed=3, unknown=0, pending=2,
                              discarded_pending=2, discarded_unretired=1)
            self.check_counts(row["by_opcode"]["87"], tracked=4, retired=4, passed=2, failed=1, pending=1)

    def test_terminal_drain(self):
        for backend in BACKENDS:
            for case in ("ok", "bad", "missing"):
                with self.subTest(backend=backend, case=case):
                    path = self.work / f"{backend}-drain-{case}.jsonl"
                    proc = self.run_case(backend, "drain_" + case, path, drain=True)
                    row = json.loads(path.read_text())
                    missing, bad = int(case == "missing"), int(case == "bad")
                    self.check_counts(row, drain_enabled=True, drain_started=2-missing,
                                      drain_completed=2-2*missing, drain_pending=missing,
                                      drain_retired=4-missing, endprg=2-missing,
                                      vreg_active_lanes=2-2*missing, vreg_compared_lanes=2-2*missing,
                                      vreg_failed_lanes=2*bad)
                    self.check_counts(row["totals"], tracked=4-missing, retired=4-missing,
                                      pending=missing, discarded_pending=0, compared=3-2*missing, failed=bad)
                    self.assertEqual("DRAIN_PENDING" in proc.stderr, bool(missing))
                    self.run_case(backend, "drain_" + case, None, drain=True)

    def test_coordinate_writes(self):
        for backend in BACKENDS:
            row = self.summary(backend, "coords")
            self.check_counts(row, coordinate_csrs=7, coordinate_padding=210, coordinate_mask_errors=2,
                              vreg_compared_lanes=6, vreg_failed_lanes=1)
            self.check_counts(row["totals"], tracked=9, retired=9, passed=2, failed=6, skipped_x0=1)

    def test_disasm_cache_collision(self):
        for backend in BACKENDS:
            for cache in (False, True):
                path = self.work / f"{backend}-cache-{cache}.jsonl"
                self.run_case(backend, "cache", path, cache=cache)
                row = json.loads(path.read_text())
                self.check_counts(row, disasm_cache=cache, disasm_hits=2*cache, disasm_scans=6-2*cache)
                self.check_counts(row["totals"], tracked=6, retired=6, passed=6)

    def test_overlap_reuse(self):
        for backend in BACKENDS:
            for case in ("same_cycle", "good", "bad"):
                scenario = "reuse_" + case
                path = self.work / f"{backend}-{scenario}.jsonl"
                self.run_case(backend, scenario, path, drain=True)
                self.run_case(backend, scenario, None, drain=True)
                row = json.loads(path.read_text())
                self.check_counts(row, overlap_reuses=1, late_vreg_expected=1, late_vreg_received=1,
                                  drain_started=2, drain_completed=2, drain_pending=0, no_warp=0)
                self.check_counts(row["totals"], tracked=4, retired=4, compared=4,
                                  failed=int(case == "bad"), pending=0, unknown=0)

    def test_reuse_guards(self):
        for backend in BACKENDS:
            for case, substring in [("live", "without ENDPRG"), ("dup", "duplicate live software"),
                                    ("collision", "dispatch ID reused"), ("meta", "inconsistent instruction"),
                                    ("unretired", "before retirement")]:
                scenario = "reuse_" + case
                path = self.work / f"{backend}-{scenario}.jsonl"
                self.run_case(backend, scenario, path, -signal.SIGABRT, drain=True)
                row = json.loads(path.read_text())
                self.assertEqual(row["event"], "fatal_mismatch")
                self.assertIn(substring, row["detail"])

    def test_barrier(self):
        for backend in BACKENDS:
            row = self.summary(backend, "barrier")
            self.check_counts(row, retire_batches=2, pc_checks=5, ref_calls=5, barrier_retries=2)
            self.check_counts(row["totals"], retired=2, tracked=2, skipped=2, passed=0)

    def test_extended(self):
        for backend in BACKENDS:
            row = self.summary(backend, "extended")
            self.check_counts(row, pc_checks=1, ref_calls=3, ref_executed=2, retire_batches=1)
            self.check_counts(row["totals"], tracked=1, passed=1, retired=1)

    def test_vector_target_and_repair(self):
        for backend in BACKENDS:
            for case in ("wrong", "ext_wrong", "ext_match", "fp_wrong", "fp_mask", "fp_partial"):
                with self.subTest(backend=backend, case=case):
                    row = self.summary(backend, "vreg_" + case)
                    match = case in ("ext_match", "fp_partial")
                    self.check_counts(row["totals"], pics=1, passed=int(match), failed=int(not match))
                    self.check_counts(row, fp_repair_calls=int(case == "fp_partial"),
                                      vreg_repaired_lanes=int(case == "fp_partial"),
                                      vreg_active_lanes=1 if case in ("fp_partial", "fp_mask") else 2,
                                      vreg_compared_lanes=1 if case == "fp_partial" else 2 * int(match))

    def test_no_vector_write(self):
        for backend in BACKENDS:
            for case in ("no_ref", "empty_no_ref", "empty"):
                with self.subTest(backend=backend, case=case):
                    row = self.summary(backend, "vreg_" + case)
                    active = case == "no_ref"
                    self.check_counts(row["totals"], pics=1, passed=0, failed=int(active),
                                      unknown=int(not active), pending=0)
                    self.check_counts(row, ref_no_result=int(case != "empty"))

    def test_masked_csr_and_integer_policy(self):
        for backend in BACKENDS:
            row = self.summary(backend, "policy")
            self.check_counts(row, mstatus_checks=6, mstatus_raw_differences=6)
            self.check_counts(row["totals"], rgis=9, skipped_mstatus=0, passed=4, failed=5)

    def test_fp_edges(self):
        for backend in BACKENDS:
            row = self.summary(backend, "fp_edges")
            self.check_counts(row, fp_repair_calls=1)
            self.check_counts(row["totals"], passed=3, failed=7)

    def test_abort(self):
        for backend in BACKENDS:
            row = self.summary(backend, "fatal", "fatal_mismatch")
            self.assertIn("PC mismatch", row["detail"])
            self.check_counts(row, pc_checks=1, pc_mismatches=1, retire_batches=0)
            self.check_counts(row["totals"], pending=1, retired=0, compared=0)
            row = self.summary(backend, "duplicate", "internal_assert")
            self.check_counts(row, dispatch_events=2, duplicate_dispatch=1)
            self.check_counts(row["totals"], tracked=1, pending=1)

    def test_fork_empty_append(self):
        for backend in BACKENDS:
            path = self.work / f"{backend}-append.jsonl"
            for case in ("fork", "empty"):
                self.run_case(backend, case, path)
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            self.assertEqual([row["event"] for row in rows], ["finish", "finish"])
            self.assertTrue(all(not row["by_opcode"] and not any(row["totals"].values()) for row in rows))

    def test_disabled_and_unwritable(self):
        for backend in BACKENDS:
            for off in (None, ""):
                proc = self.run_case(backend, "mixed", off)
                self.assertEqual(proc.stderr, "")
            proc = self.run_case(backend, "mixed", self.work / "missing/coverage.jsonl")
            self.assertIn("GVM coverage: cannot open", proc.stderr)


if __name__ == "__main__":
    unittest.main()
