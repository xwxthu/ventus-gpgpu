#!/usr/bin/env python3
"""Check a 32-MSHR scheduler's reservation cancellation logic after lowering.

Extract the combinational expressions for mixedVec from two actual Scheduler.sv
files. Treat owner matches and the directory result handshake as cut points.
Check the new contract for all binary inputs and preserve legacy behavior on
accepted, non-flush results with exactly one matching owner.
"""
import argparse
import json
from pathlib import Path
import re
import sys

from check_scoreboard import digest, run

PORTS = ("input valid, input ready, input flush, input [31:0] owners, "
         "input [2:0] opcode, input [95:0] status")
N = 32
MIXED = [f"mixedVec_{i}" for i in range(N)]


def extract(path, side):
    text = re.sub(r"//[^\n]*", "", path.read_text())
    compact = re.sub(r"\s+", "", text)
    if ".io_resv_clear_valid(|{" + ",".join(reversed(MIXED)) + "})" not in compact:
        raise ValueError("Unexpected reservation-clear source")
    connected = re.findall(r"\.io_mixed\s*\((\w+)\)", text)
    if connected != MIXED or ".io_result_ready(_directory_io_result_ready_T_5)" not in compact:
        raise ValueError("Unexpected MSHR or directory connection")

    wires = {name: (width or "", expr) for width, name, expr in re.findall(
        r"^  wire\s+(\[\d+:0\]\s+)?(\w+)\s*=\s*([^;]+);", text, re.M)}
    ports = {"_directory_io_result_valid": "valid", "_directory_io_result_ready_T_5": "ready",
             "_directory_io_result_bits_flush": "flush", "_directory_io_result_bits_opcode": "opcode"}
    owners = []
    for i in range(N):
        owner = f"_tagMatches_T_{7*i+6}"
        expected = (f"_mshr_ownedOH_T_{4*i+3}&_mshrs_{i}_io_status_tag==_directory_io_result_bits_tag"
                    f"&_mshrs_{i}_io_status_set==_directory_io_result_bits_set&~_directory_io_result_bits_hit")
        # The old encoder never inspects bit zero. Firtool consequently
        # inlines the first match into tagMatches instead of naming it.
        if i == 0 and owner not in wires:
            owners.append(expected)
        elif re.sub(r"\s+", "", wires[owner][1]) == expected:
            owners.append(owner)
        else:
            raise ValueError(f"Owner match changed at index {i}")
        ports[owner] = f"owners[{i}]"
        ports[f"_mshrs_{i}_io_status_opcode"] = f"status[{3*i}+:3]"

    if "assigntagMatches={" + ",".join(reversed(owners)) + "};" not in compact:
        raise ValueError("Unexpected tag match order")
    body = [f"module {side}({PORTS}, output [31:0] mixed);"]
    visited = set()

    def include(name):
        if name in visited or name in ports:
            return
        visited.add(name)
        width, expression = wires[name]
        for ref in re.findall(r"(?<![\w'])[a-zA-Z_]\w*", expression):
            include(ref)
        body.append(f"  wire {width}{name} = {expression};")

    for item in MIXED:
        include(item)
    for port, alias in ports.items():
        body.insert(1, f"  wire {'[2:0] ' if port.endswith('_opcode') else ''}{port} = {alias};")
    body.append("  assign mixed = {" + ",".join(reversed(MIXED)) + "};\nendmodule\n")
    return "\n".join(body)


def prepare(out, side, path):
    file = out / (side + ".sv")
    file.write_text(extract(path, side))
    run(out, side, "yosys", "-Q", "-T", "-p",
        f"read_verilog -sv {side}.sv; synth -top {side} -noabc; abc -lut 6; "
        f"clean; tee -o {side}.json stat -json; ltp -noff")
    cells = json.loads((out / f"{side}.json").read_text())["design"]["num_cells_by_type"]
    log = (out / f"{side}.log").read_text()
    length = int(re.search(fr"Longest topological path in {side} \(length=(\d+)\)", log)[1])
    return dict(source=str(path), sha256=digest(path), cone_sha256=digest(file), cells=cells, depth=length)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline", type=Path)
    p.add_argument("candidate", type=Path)
    p.add_argument("out", type=Path)
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir()
    report = dict(command=sys.argv, scripts={str(f): digest(f) for f in
                  [Path(__file__), Path(__file__).with_name("check_scoreboard.py")]})
    run(out, "yosys", "yosys", "-V")
    for name in ("baseline", "candidate"):
        report[name] = prepare(out, name, getattr(a, name).resolve())
    (out / "miter.sv").write_text(f"module miter({PORTS}, output bad, output spurious);\n" + """
wire [31:0] before_mixed, after_mixed, unequal;
baseline b(valid, ready, flush, owners, opcode, status, before_mixed);
candidate c(valid, ready, flush, owners, opcode, status, after_mixed);
genvar i;
generate
  for (i = 0; i < 32; i = i + 1)
    assign unequal[i] = opcode != status[i*3+:3];
endgenerate
wire accepted = valid && ready && !flush;
wire one_owner = owners != 0 && (owners & (owners - 1)) == 0;
wire [31:0] required = accepted ? (owners & unequal) : 0;
assign bad = after_mixed != required
          || (accepted && one_owner && (before_mixed != after_mixed));
assign spurious = (owners == 0 && accepted && status[2:0] == 4 && opcode == 1
                   && before_mixed == 1 && after_mixed == 0);
endmodule
""")
    (out / "proof.ys").write_text("""read_verilog -sv baseline.sv candidate.sv miter.sv
prep -top miter -flatten
check -assert
sat -prove bad 0 -verify -show-outputs
sat -set spurious 1 -show-ports -dump_json spurious.json
""")
    run(out, "proof", "yosys", "-Q", "-T", "-s", "proof.ys")
    signal = json.loads((out / "spurious.json").read_text())["signal"]
    waves = {item["name"]: item["wave"][0] for item in signal}
    if waves["bad"] != "0" or waves["spurious"] != "1":
        raise ValueError("Missing or inconsistent witness")
    report.update(proof=True, witness=True)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
