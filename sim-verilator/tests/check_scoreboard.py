#!/usr/bin/env python3
"""Prove the isolated ENDPRG change and estimate the cost of one Scoreboard.

Given the original and modified full FIRRTL designs, lower one Scoreboard
with a synchronous reset, expose all DFFs and prove a one-step contract over
arbitrary two-state inputs and current state. This does not prove that external
handshakes reach the module or that the entire core eventually makes progress.
See docs/scoreboard-endprg.md for the configuration and replay commands.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def run(directory, name, *command):
    with (directory / (name + ".log")).open("w") as log:
        subprocess.run(command, cwd=directory, stdout=log, stderr=subprocess.STDOUT, check=True)


def extract(path):
    with path.open() as file:
        header = next(file)
        start = next(line for line in file if line.startswith("  module Scoreboard :"))
        body = [start]
        for line in file:
            if line.strip() and not line.startswith("    "):
                break
            body.append(line)
    block = "".join(body)
    if block.count("input reset : Reset ") != 1 or block.count("connect io.delay,") != 1:
        raise ValueError("Unsupported FIRRTL format or reset")
    # Isolated abstract Reset cannot be inferred. The pipeline uses a synchronous reset.
    return header + "circuit Scoreboard :\n" + block.replace("input reset : Reset ", "input reset : UInt<1> ")


def prepare(out, side, path):
    (out / (side + ".fir")).write_text(extract(path))
    run(out, side + ".lower", "firtool", "--verilog",
        "--lowering-options=disallowLocalVariables,disallowPortDeclSharing,locationInfoStyle=none",
        side + ".fir", "-o", side + ".sv")
    read = f"read_verilog -sv -DSYNTHESIS {side}.sv; "
    run(out, side + ".cut", "yosys", "-Q", "-T", "-p", read +
        f"proc; opt_clean; expose -sep __ -evert-dff -dff; rename Scoreboard {side}; "
        f"write_json {side}.ports.json; write_rtlil {side}.il")
    module = json.loads((out / f"{side}.ports.json").read_text())["modules"][side]
    ports = {k: (v["direction"], len(v["bits"])) for k, v in module["ports"].items()}
    run(out, side + ".area", "yosys", "-Q", "-T", "-p", read +
        f"synth -top Scoreboard -noabc; abc -lut 6; clean; tee -o {side}.area.json stat -json; ltp -noff")
    counts = json.loads((out / f"{side}.area.json").read_text())["design"]["num_cells_by_type"]
    log = (out / f"{side}.area.log").read_text()
    length = int(re.search(r"Longest topological path in Scoreboard \(length=(\d+)\)", log)[1])
    return ports, dict(cells=counts, depth=length, source=str(path), sha256=digest(path))


def make_miter(ports):
    inputs = {k: n for k, (d, n) in ports.items() if d == "input"}
    outputs = {k: n for k, (d, n) in ports.items() if d == "output"}
    state = {k[:-3]: n for k, n in inputs.items() if k.endswith("__q")}
    if state != {"_readm_T": 256, "_r_1": 256, "readb": 1,
                 "read_op_colV": 1, "read_op_colX": 1, "_readf_T_1": 1}:
        raise ValueError(f"Unknown state mapping: {state}")
    if outputs != {"io_delay": 1, **{k + "__d": n for k, n in state.items()},
                   **{k + "__c": 1 for k in state}}:
        raise ValueError("Unexpected scoreboard outputs")
    pins = [f"input [{n - 1}:0] {k}" for k, n in inputs.items()]
    pins.extend(["output bad", "output only_x", "output only_v", "output only_mem"])
    body = ["module miter(\n" + ",\n".join(pins) + ");"]
    for side in ("baseline", "candidate"):
        body.extend(f"wire [{n - 1}:0] {side}_{k};" for k, n in outputs.items())
        links = [f".{k}({k})" for k in inputs] + [f".{k}({side}_{k})" for k in outputs]
        body.append(f"{side} dut_{side}(\n" + ",\n".join(links) + ");")
    diffs = [f"(baseline_{k} != candidate_{k})" for k in outputs if k != "io_delay"]
    body.append("wire state_diff = " + " || ".join(diffs) + ";")
    # Check the meaning of the two register vectors by an independent next-state
    # equation. A writeback has priority over a reservation to the same address.
    body.append("""
wire [255:0] destination = 256'd1 << io_if_ctrl_reg_idxw;
wire [255:0] reserve_x = io_if_fire && io_if_ctrl_wxd ? destination : 0;
wire [255:0] reserve_v = io_if_fire && io_if_ctrl_wvd ? destination : 0;
wire [255:0] release_x = io_wb_x_fire && io_wb_x_ctrl_wxd ? 256'd1 << io_wb_x_ctrl_reg_idxw : 0;
wire [255:0] release_v = io_wb_v_fire && io_wb_v_ctrl_wvd ? 256'd1 << io_wb_v_ctrl_reg_idxw : 0;
wire [255:0] next_x = reset ? 0 : (_r_1__q | reserve_x) & ~release_x;
wire [255:0] next_v = reset ? 0 : (_readm_T__q | reserve_v) & ~release_v;
wire x = _r_1__q[255:1] != 0;
wire v = _readm_T__q != 0;
wire mem = !io_fence_end;
wire terminal = io_ibuffer_if_ctrl_barrier && io_ibuffer_if_ctrl_simt_stack_op;
wire expected = baseline_io_delay || (terminal && (x || v || mem));
assign bad = state_diff || (candidate_io_delay != expected)
           || (candidate__r_1__d[255:1] != next_x[255:1])
           || (candidate__readm_T__d != next_v);
wire changed = !reset && !baseline_io_delay && candidate_io_delay;
assign only_x = changed && x && !v && !mem;
assign only_v = changed && !x && v && !mem;
assign only_mem = changed && !x && !v && mem;
endmodule
""")
    return "\n".join(body)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline", type=Path)
    p.add_argument("candidate", type=Path)
    p.add_argument("out", type=Path)
    args = p.parse_args()
    out = args.out.resolve()
    out.mkdir()
    report = dict(command=sys.argv, script=digest(Path(__file__)))
    run(out, "firtool", "firtool", "--version")
    run(out, "yosys", "yosys", "-V")
    old, report["baseline"] = prepare(out, "baseline", args.baseline.resolve())
    new, report["candidate"] = prepare(out, "candidate", args.candidate.resolve())
    if old != new:
        raise ValueError("Port mismatch")
    (out / "miter.sv").write_text(make_miter(old))
    steps = ["read_rtlil baseline.il", "read_rtlil candidate.il", "read_verilog -sv miter.sv",
             "prep -top miter -flatten", "check -assert", "sat -prove bad 0 -verify -show-outputs"]
    witnesses = ("only_x", "only_v", "only_mem")
    for reason in witnesses:
        steps.append(f"sat -set {reason} 1 -show-ports -dump_json {reason}.json")
    (out / "proof.ys").write_text("\n".join(steps) + "\n")
    run(out, "proof", "yosys", "-Q", "-T", "-s", "proof.ys")
    for reason in witnesses:
        signal = json.loads((out / f"{reason}.json").read_text())["signal"]
        waves = {s["name"]: s["wave"][0] for s in signal}
        if waves[reason] != "1" or waves["bad"] != "0":
            raise ValueError(f"Missing or inconsistent witness: {reason}")
    report.update(proof=True, witnesses=witnesses)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
