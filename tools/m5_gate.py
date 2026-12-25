#!/usr/bin/env python3
"""The digital gate (docs/rebuild.md, M5): RTL to GDS through openvlsi-mcp alone, then the chip under test.

    python3 tools/m5_gate.py --mcp build/openvlsi-mcp [--workspace DIR] [--platform ihp-sg13g2] [--reuse design/run.N]

Steps:
1. flow_run takes gcd from Verilog to GDS: clean means timing met, DRC clean and LVS matched, all read from the tools' reports.
2. The same testbench on the RTL, and on the routed netlist with its layout's delays, passes at the run's clock.
3. Clocked faster than its timing allows, the routed netlist fails while the RTL still passes: the delays are real.
4. A wrong expectation fails at both levels: the testbench's verdict is what counts.
5. Waveforms recorded at gate level hold the right answer at the outputs.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

G_FAIL = []
G_PASS = 0

TESTBENCH = r"""`timescale 1ns/1ps
// gcd(a, b) through its request and response handshake, on several pairs
module tb;
  reg clk = 0, reset = 1, req_val = 0, resp_rdy = 1;
  reg [31:0] req_msg = 0;
  wire req_rdy, resp_val;
  wire [15:0] resp_msg;
  integer errors = 0;
  gcd dut(.clk(clk), .req_msg(req_msg), .req_rdy(req_rdy), .req_val(req_val), .reset(reset), .resp_msg(resp_msg), .resp_rdy(resp_rdy), .resp_val(resp_val));
  always #(`PERIOD / 2.0) clk = ~clk;

  task check(input [15:0] a, input [15:0] b, input [15:0] expected);
    integer waited;
    begin
      @(negedge clk);
      req_msg = {a, b};
      req_val = 1;
      waited = 0;
      while (req_rdy !== 1'b1 && waited < 1000) begin @(negedge clk); waited = waited + 1; end
      @(negedge clk);
      req_val = 0;
      waited = 0;
      while (resp_val !== 1'b1 && waited < 2000) begin @(negedge clk); waited = waited + 1; end
      if (resp_val !== 1'b1 || resp_msg !== expected) begin
        $display("mismatch: gcd(%0d, %0d) gave %0d, wanted %0d", a, b, resp_msg, expected);
        errors = errors + 1;
      end
      @(negedge clk);
    end
  endtask

  initial begin
    repeat (5) @(negedge clk);
    reset = 0;
    check(16'd12, 16'd18, `FIRST);
    check(16'd1071, 16'd462, 16'd21);
    check(16'd48, 16'd180, 16'd12);
    check(16'd65535, 16'd255, 16'd255);
    check(16'd17, 16'd13, 16'd1);
    if (errors == 0) $display("PASS"); else $display("FAIL %0d", errors);
    $finish;
  end
endmodule
"""


def check(ok, what):
    global G_PASS
    print(f"  [{'PASS' if ok else 'FAIL'}] {what}", flush=True)
    if ok:
        G_PASS += 1
    else:
        G_FAIL.append(what)


class Mcp:
    def __init__(self, exe, workspace):
        self.p = subprocess.Popen([exe, "--workspace", workspace], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.n = 0
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "m5_gate", "version": "1"}})
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}) + "\n")

    def rpc(self, method, params):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        reply = json.loads(self.p.stdout.readline())
        if "error" in reply:
            raise RuntimeError(f"{method}: {reply['error']}")
        return reply["result"]

    def __call__(self, tool, **args):
        r = self.rpc("tools/call", {"name": tool, "arguments": args})
        text = r["content"][0]["text"]
        if r.get("isError"):
            raise RuntimeError(f"{tool}: {text}")
        try:
            return json.loads(text)
        except json.JSONDecodeError:
            return text


GCD3 = """// The greatest common divisor of three numbers: one gcd block's result, with the third number, into another
module gcd3 (input clk, input reset, input [15:0] a, input [15:0] b, input [15:0] c, input start, output busy, output [15:0] y, output done);
  reg [15:0] held;
  reg waiting;
  wire rdy1, rdy2, val1;
  wire [15:0] mid;
  gcd first  (.clk(clk), .reset(reset), .req_msg({a, b}), .req_val(start & ~waiting), .req_rdy(rdy1), .resp_msg(mid), .resp_val(val1), .resp_rdy(rdy2));
  gcd second (.clk(clk), .reset(reset), .req_msg({mid, held}), .req_val(val1), .req_rdy(rdy2), .resp_msg(y), .resp_val(done), .resp_rdy(1'b1));
  always @(posedge clk)
    if (reset) waiting <= 1'b0;
    else if (start & rdy1 & ~waiting) begin held <= c; waiting <= 1'b1; end
    else if (done) waiting <= 1'b0;
  assign busy = waiting;
endmodule
"""
GCD3_TB = """`timescale 1ns/1ps
module tb;
  reg clk = 0, reset = 1, start = 0;
  reg [15:0] a = 0, b = 0, c = 0;
  wire busy, done;
  wire [15:0] y;
  integer errors = 0;
  gcd3 dut (.clk(clk), .reset(reset), .a(a), .b(b), .c(c), .start(start), .busy(busy), .y(y), .done(done));
  always #(`PERIOD / 2.0) clk = ~clk;
  task check(input [15:0] p, input [15:0] q, input [15:0] r, input [15:0] expected);
    integer waited;
    begin
      @(negedge clk); a = p; b = q; c = r; start = 1;
      @(negedge clk); start = 0; waited = 0;
      while (done !== 1'b1 && waited < 2000) begin @(negedge clk); waited = waited + 1; end
      if (done !== 1'b1 || y !== expected) begin $display("mismatch: gcd(%0d, %0d, %0d) gave %0d, wanted %0d", p, q, r, y, expected); errors = errors + 1; end
      repeat (3) @(negedge clk);
    end
  endtask
  initial begin
    repeat (5) @(negedge clk);
    reset = 0;
    check(12, 18, 27, 3);
    check(1071, 462, 98, 7);
    check(360, 840, 600, 120);
    if (errors == 0) $display("PASS"); else $display("FAIL");
    $finish;
  end
endmodule
"""


def step_blocks(m, a, gcd, work):
    """Hierarchy: the design built as a block, and a design that places two: clean, timed, proven and simulated through them."""
    print("A block, and a design that places two", flush=True)
    block = m("flow_run", design="gcd_block", verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=4.0, block=True)
    rep = m("flow_report", run=block["run"])
    base = os.path.join(block["dir"], "results", a.platform, "gcd_block", "base")
    views = [f for f in ("gcd.lef", "gcd_slow.lib", "gcd_typ.lib", "gcd_fast.lib") if os.path.isfile(os.path.join(base, f))]
    check(rep["clean"] and len(views) == 4, f"{block['run']}, built as a block, is clean {rep['not_clean']}, and has its outline and its timing at three corners: {views}")
    top, tb = os.path.join(work, "gcd3.v"), os.path.join(work, "gcd3_tb.v")
    open(top, "w").write(GCD3)
    open(tb, "w").write(GCD3_TB)
    args = dict(design="gcd3", top="gcd3", platform=a.platform, clock_period_ns=5.0)
    plain = next((r["run"] for r in m("flow_list") if r["design"] != "gcd_block" and not r.get("block")), None)
    def refused(**more):
        try:
            m("flow_run", verilog=[top], **more, **args)
        except RuntimeError as e:
            return str(e)
        return ""
    if plain:
        check("not built as a block" in refused(blocks=[plain]), f"{plain}, not built as a block, cannot be placed as one")
    # the block's own source is there too: what is placed is the block as built
    chip = m("flow_run", verilog=[top, gcd], blocks=[block["run"]], **args)
    rep = m("flow_report", run=chip["run"])
    synth = next(s for s in rep["stages"] if s["stage"] == "synth")
    check(rep["clean"], f"{chip['run']}: two blocks and the logic between them: timing met, DRC clean, LVS matched, no ERC finding {rep['not_clean']} {chip.get('error', '')}")
    netlist = open(os.path.join(chip["dir"], "results", a.platform, "gcd3", "base", "6_final.v")).read()
    check(len(re.findall(r"^ gcd \w+ \(", netlist, re.M)) == 2, "its netlist holds two gcd instances, not their cells")
    t = m("timing_analyze", run=chip["run"])
    libs = {c["corner"]: c["liberty"] for c in t["corners"]}
    through = [p for p in t["setup"] if any(s["cell"] == "gcd" for s in p.get("steps", []))]
    check(set(libs) == {"slow", "typ", "fast"} and all(f"gcd_{k}.lib" in v for k, v in libs.items()) and through,
          f"timing at three corners reads the block's own at each; {len(through)} of its worst paths go through a block")
    e = m("formal_equivalence", flow_run=chip["run"])
    check(e["equivalent"] and e["points"] > 0, f"the routed netlist is proven to do what gcd3 says, the blocks by their pins: {e['points']} points {e['differ'][:2]}")
    swapped = os.path.join(work, "gcd3_swapped.v")
    at = netlist.index(" gcd second")
    body = netlist[at:netlist.index(");", at)]
    bits = re.search(r"\.req_msg\(\{(.*?)\}\)", body, re.S).group(1)
    first, second, rest = bits.split(",", 2)
    open(swapped, "w").write(netlist[:at] + body.replace(bits, ",".join([second, first, rest])) + netlist[at + len(body):])
    wrong = m("formal_equivalence", flow_run=chip["run"], netlist=swapped)
    check(not wrong["equivalent"] and wrong["differ"] == ["second.req_msg"], f"and with two wires into a block traded it is not: {wrong['differ']}")
    good = m("test_run", name="gcd3", testbench=[tb], top="tb", dut="tb.dut", level="gate", flow_run=chip["run"], defines=["PERIOD=8.0"])
    check(good["passed"], f"simulated with the layout's delays, the blocks' own inside them, it gives the right answers at 8 ns {good.get('error', '')}")
    bad = m("test_run", name="gcd3", testbench=[tb], top="tb", dut="tb.dut", level="gate", flow_run=chip["run"], defines=["PERIOD=1.6"])
    check(not bad["passed"], f"and not at 1.6 ns, faster than a block can go: {bad.get('error', '')}")


def step_variation(m, run):
    """The run's timing with its cells' own mismatch at 3 sigma (lib_variation: some twenty minutes the first time), against the means and a flat derate"""
    print("On-chip variation from the transistors' mismatch, in the design's timing", flush=True)
    v = m("lib_variation", flow_run=run)
    plain, three, flat = (m("timing_analyze", run=run, corners=["typ"], **k) for k in ({}, {"variation": 3}, {"ocv": {"typ": {"early": 0.95, "late": 1.05}}}))
    slack = {n: (r["setup"][0]["slack_ns"], r["hold"][0]["slack_ns"], r["clocks"][0]["min_period_ns"]) for n, r in (("plain", plain), ("3 sigma", three), ("5 %", flat))}
    first = three["setup"][0]
    check(slack["plain"][0] > slack["3 sigma"][0] > slack["5 %"][0] and slack["plain"][1] > slack["3 sigma"][1] and slack["plain"][2] < slack["3 sigma"][2] < slack["5 %"][2],
          f"{len(v['cells'])} cells; setup slack, hold slack and period, ns: {slack}: 3 sigma costs both checks something, and less than 5 % on every path does")
    check(abs(first["mean_slack_ns"] - plain["setup"][0]["slack_ns"]) < 1e-3 and (first["slack_ns"] >= 0 or abs(three["wns_ns"] - first["slack_ns"]) < 1e-6) and all(p["slack_ns"] < p["mean_slack_ns"] for p in three["setup"] + three["hold"]),
          f"each path has its mean and its slack at 3 sigma, and WNS is the worst of these: {three['wns_ns']:.4f} ns, TNS {three['tns_ns']:.4f}")


def on_a_tester(m, p):
    """The patterns' STIL, played on the routed netlist by a reader that knows only the file: on the good chip, and with an output held low"""
    import stil_play
    st = m("flow_status", run=p["flow_run"])
    made = os.path.dirname(p["stil"])
    sources = [os.path.join(st["dir"], "results", st["platform"], st["design"], "base", "6_final.v")] + [os.path.join(made, f) for f in ("cells.v", "boxes.v", "clock_gates.v")]
    good, bad = (stil_play.play(p["stil"], "gcd", sources, force) for force in (None, ("req_rdy", 0)))
    check(good[0] > 10 * p["patterns"] and good[1] == 0 and bad[1] > 0, f"as STIL, the {p['kind']} patterns pass on the netlist: {good[0]} outputs compared, {good[1]} differ; with req_rdy held low {bad[1]} do")


def step_eco(m, a, run):
    """Small changes to the finished layout: what was asked for changes and nothing else, the result is clean, proven, and timed as asked."""
    print("Changes to the finished layout (ECO)", flush=True)
    t = m("timing_analyze", run=run)
    steps = t["setup"][0]["steps"]
    cells = [s for s in steps if "/" in s["pin"] and s.get("net")]
    outs, ins = cells[0::2], cells[1::2]  # a path's pins: out of a cell, into the next
    choice = {s["pin"]: [x["cell"] for x in m("flow_cell_alternatives", run=run, cell=s["cell"])["alternatives"] if "dly" not in x["cell"]] for s in outs}
    gate = next(s for s in outs[1:] if choice[s["pin"]])
    name, other = gate["pin"].rsplit("/", 1)[0], choice[gate["pin"]][0]
    hold = {c["corner"]: c["hold_slack_ns"] for c in t["corners"]}
    margin = round(hold["typ"] + 0.1, 2)
    asked = {"swapped": dict(swap=[{"instance": name, "cell": other}], buffer=[{"cell": "sg13g2_buf_2", "net": outs[2]["net"]}]),
             "moved": dict(connect=[{"pin": ins[3]["pin"], "net": outs[0]["net"]}]), "held": dict(hold_margin_ns=margin), "none": dict(swap=[{"instance": "nobody", "cell": other}])}
    runs = {k: m("flow_eco", run=run, wait=False, **v)["run"] for k, v in asked.items()}
    while any(m("flow_status", run=r)["state"] == "running" for r in runs.values()):
        time.sleep(1)
    design = run.split("/")[0]
    def netlist(r):
        text = open(os.path.join(m("flow_status", run=r)["dir"], "results", a.platform, design, "base", "6_final.v")).read()
        return {i: (c, " ".join(pins.split())) for c, i, pins in re.findall(r"^ (sg13g2_\w+) (\S+) \((.*?)\);", text, re.M | re.S) if "fill" not in c and "decap" not in c and "antenna" not in c}
    was, now = netlist(run), netlist(runs["swapped"])
    new, changed = [i for i in now if i not in was], {i: (was[i][0], now[i][0]) for i in was if i in now and was[i] != now[i]}
    rep = m("flow_report", run=runs["swapped"])
    check(rep["clean"] and len(now) == len(was) + 1 and new[0].startswith("eco_buffer") and changed.get(name) == (gate["cell"], other) and len(changed) <= 2,
          f"{name} from {gate['cell']} to {other} and a buffer on {outs[2]['net']}: clean {rep['not_clean']}, and of {len(was)} cells only those differ: {changed}, {new}")
    e = m("formal_equivalence", flow_run=runs["swapped"])
    check(e["equivalent"], f"and it is proven to do what the RTL says ({e['points']} points)")
    e = m("formal_equivalence", flow_run=runs["moved"])
    check(not e["equivalent"] and e["differ"], f"an input moved to another net is not: {len(e['differ'])} points differ, {e['differ'][:2]}")
    after = {c["corner"]: c["hold_slack_ns"] for c in m("timing_analyze", run=runs["held"])["corners"]}
    rep = m("flow_report", run=runs["held"])
    check(rep["clean"] and after["typ"] > margin - 0.02, f"hold repaired to {margin} ns to spare: {hold['typ']:.3f} ns becomes {after['typ']:.3f} at typ, clean {rep['not_clean']}")
    failed = m("flow_status", run=runs["none"])
    check(failed["state"] == "failed" and "no cell nobody" in failed["error"], "a cell the design does not have stops it, and says so")


def step_crosstalk(m, a, run, work):
    """What neighbouring wires do, in the run's timing; with the PDK's models, its predictions against the cells' transistors on the extracted wires."""
    print("Crosstalk", flush=True)
    alone = {c["corner"]: c for c in m("timing_analyze", run=run)["corners"]}
    t = m("timing_analyze", run=run, crosstalk=True)
    by = {c["corner"]: c for c in t["corners"]}
    cost = {k: (c["crosstalk"]["setup_slack_without_ns"] - c["setup_slack_ns"], c["crosstalk"]["hold_slack_without_ns"] - c["hold_slack_ns"]) for k, c in by.items()}
    check(set(by) == {"slow", "typ", "fast"} and all(s > 0 and h > -1e-3 for s, h in cost.values()) and all(abs(c["crosstalk"]["setup_slack_without_ns"] - alone[k]["setup_slack_ns"]) < 0.02 for k, c in by.items()),
          "counting the neighbours takes from both checks at every corner, from what the plain analysis gives: " + ", ".join(f"{k} setup {s * 1e3:.0f} ps, hold {h * 1e3:.1f} ps" for k, (s, h) in cost.items()))
    x = by["typ"]["crosstalk"]
    check(0.1 < x["coupled_part"] < 0.9 and 1 < x["most_loaded"]["factor"] <= 3 and x["noise"]["worst"], f"{x['coupled_part']:.0%} of the wires' capacitance is to neighbours; {x['most_loaded']['net']} may see {x['most_loaded']['factor']:.2f} times its own; "
          f"the largest bump, on {x['noise']['worst'][0]['net']}, {x['noise']['worst'][0]['peak']:.2f} of the supply")
    strict = m("timing_analyze", run=run, crosstalk=True, corners=["typ"], noise_limit=0.05)["corners"][0]["crosstalk"]["noise"]["over"]
    check(strict > x["noise"]["over"], f"a limit of 5 % flags more of them: {strict} against {x['noise']['over']}")
    if not (a.pdk and a.osdi):
        return
    import crosstalk_check
    if "sg13g2" not in m("workspace_libraries"):
        m("pdk_install", pdk="ihp-sg13g2", root=os.path.abspath(a.pdk), osdi=os.path.abspath(a.osdi))
    if "sg13g2_stdcell" not in m("workspace_libraries"):
        m("pdk_install_cells", set="stdcell")
    design, _ = run.split("/")
    extracted = os.path.join(work, "implementation", run, "results", a.platform, design, "base", "6_final.spef")
    names, nets, _ = crosstalk_check.spef(extracted)
    held = {i: crosstalk_check.driver(n) for i, n in nets.items()}
    # the nets with most of their load on neighbours, and a few from the middle
    ranked = sorted((i for i in nets if held[i] and nets[i]["cap"]), key=lambda i: -sum(c for _, b, c in nets[i]["cap"] if b) / float(held[i][1].rsplit("_", 1)[1]))
    pick = [names[i] for i in ranked[:5] + ranked[len(ranked) // 4:len(ranked) // 4 + 3]]
    ohm = {names[i]: 3009 / float(held[i][1].rsplit("_", 1)[1]) for i in ranked}  # an inverter's, pulling down, in the typical Liberty
    models = [".param mc_mismatch=0", f'.osdi "{os.path.abspath(a.osdi)}"', f'.lib "{work}/sg13g2_lv.lib" mos_tt', ".temp 25"]
    got = crosstalk_check.check(extracted, os.path.join(work, "sg13g2_stdcell.sp"), models, os.path.join(a.flowdir, "platforms", a.platform, "lib/sg13g2_stdcell_typ_1p20V_25C.lib"),
                                os.path.join(os.path.dirname(os.path.abspath(a.mcp)), "treespice"), pick, resistance=ohm)
    for g in got:
        print(f"    {g['net']}: {g['quiet']:.0f} ps alone, {g['against']:.0f} with its neighbours against it, {g['bound']:.0f} predicted; bump {g['bump']:.3f}, {g['bump_model']:.3f} predicted", flush=True)
    off = [g["bound"] / g["against"] - 1 for g in got]
    check(all(-0.05 < o < 0.10 for o in off) and max(g["against"] / g["quiet"] for g in got) > 1.1, f"the transistors, their neighbours switching at the worst moment, are as late as predicted: {min(off):+.1%} to {max(off):+.1%}, where the neighbours add up to {max(g['against'] / g['quiet'] - 1 for g in got):.0%}")
    over = [g["bump_model"] / g["bump"] for g in got if g["bump"] > 0.02]
    check(over and all(1 <= o < 2.2 for o in over), f"and a quiet net is bumped less than predicted: {min(over):.2f} to {max(over):.2f} times the transistors'")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--mcp", required=True)
    p.add_argument("--workspace")
    p.add_argument("--platform", default="ihp-sg13g2")
    p.add_argument("--reuse", help="an implementation run already in the workspace")
    p.add_argument("--flowdir", default=os.path.expanduser("~/eda/orfs/flow"))
    p.add_argument("--pdk", help="ihp-sg13g2: with --osdi, the chip also runs at transistor level")
    p.add_argument("--osdi")
    p.add_argument("--spice-ns", type=float, default=300.0)
    p.add_argument("--spice-fail-ns", type=float, default=18.0)
    p.add_argument("--spice-corner-ns", type=float, default=30.0)  # the first sample that differs on gcd is at 15.5 ns
    p.add_argument("--blocks", action="store_true", help="also build it as a block and place two in another design (about 3 minutes)")
    p.add_argument("--scan", action="store_true", help="also build it with a scan chain and make its test patterns (about 2 minutes)")
    p.add_argument("--variation", action="store_true", help="also statistical timing from the cells' mismatch: needs --pdk and --osdi")
    p.add_argument("--gating", action="store_true", help="also build it with clock gates, and compare its power; and with a scan chain too (about 3 minutes)")
    p.add_argument("--settings-run", action="store_true", help="also run the flow once more with a setting (about 2 minutes)")
    a = p.parse_args()
    gcd = os.path.join(a.flowdir, "designs/src/gcd/gcd.v")
    if not os.path.exists(gcd):
        print("SKIP: no ORFS (scripts/setup_eda_tools.sh)")
        return 0
    work = os.path.abspath(a.workspace) if a.workspace else tempfile.mkdtemp(prefix="m5gate")
    os.makedirs(work, exist_ok=True)
    m = Mcp(os.path.abspath(a.mcp), os.path.join(work, "openvlsi.libs"))
    missing = [t["name"] for t in m("flow_tools") if not t["found"]]
    if missing:
        print("SKIP: missing", missing)
        return 0

    print("RTL to GDS", flush=True)
    if a.reuse:
        run = a.reuse
    else:
        st = m("flow_run", design="gcd", verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=10.0)
        run = st["run"]
        check(st["state"] == "done", f"flow_run finishes: {st['state']}")
    report = m("flow_report", run=run)
    check(report["clean"], f"{run} is clean: timing met, DRC clean, LVS matched {report['not_clean']}")
    lvs_stage = next(s for s in report["stages"] if s["stage"] == "lvs")["metrics"]
    erc = m("verify_erc", flow_run=run)
    sides = erc["sides"]
    check(lvs_stage.get("erc_violations") == 0 and erc["clean"] and sides["layout"]["devices"] == sides["schematic"]["devices"] > 1000,
          f"the electrical rules pass on the whole chip, flat: {sides['layout']['devices']} transistors a side, supplies {sides['layout']['power']} and {sides['layout']['ground']}")
    swapped = m("verify_erc", flow_run=run, power=sides["layout"]["ground"], ground=sides["layout"]["power"])
    bulks = [v for r in swapped["rules"] if r["rule"] == "bulk_supply" for v in r["violations"]]
    check(len(bulks) == sides["layout"]["devices"] + sides["schematic"]["devices"] and all(len(v["boxes"]) == (v["side"] == "layout") for v in bulks),
          f"with the supplies' names swapped, every transistor's bulk is on the wrong one, each layout one with its place: {len(bulks)}")
    bench = os.path.join(work, "tb_gcd.v")
    with open(bench, "w") as f:
        f.write(TESTBENCH)

    def test(name, level, period, first=6):
        args = dict(name=name, testbench=[bench], top="tb", level=level, flow_run=run, defines=[f"PERIOD={period}", f"FIRST={first}"], time_limit_ns=period * 200000)
        if level == "gate":
            args["dut"] = "tb.dut"
        return m("test_run", **args)

    print("The chip under test", flush=True)
    rtl = test("rtl", "rtl", 10)
    check(rtl["passed"], f"the RTL passes at 10 ns: {rtl.get('error', '')}")
    counted = m("test_run", name="rtl_coverage", testbench=[bench], top="tb", level="rtl", flow_run=run, defines=["PERIOD=10", "FIRST=6"], coverage=True)
    check(counted["passed"], f"and in Verilator, its coverage counted ({counted['seconds']:.1f} s): {counted.get('error', '')}")
    cover = m("test_coverage", runs=[counted["run"]])
    # No b in this testbench is 512 or more, and the answer is always taken at once: what a person would add a test for
    said = {x["what"] for x in cover["missed"]}
    check(cover["coverage"]["line"]["percent"] == 100 and 80 < cover["coverage"]["toggle"]["percent"] < 100 and {"req_msg[15:9] never toggles", "resp_rdy never falls"} <= said,
          f"test_coverage: every line runs, {cover['coverage']['toggle']['percent']:.0f} % of the signals' bits go both ways, and it names those that do not, as req_msg[15:9] (no b here has them)")
    gate = test("gate", "gate", 10)
    check(gate["passed"], f"the routed netlist with its layout's delays passes at 10 ns ({gate['seconds']:.1f} s): {gate.get('error', '')}")
    answer = m("test_value", run=gate["run"], signal="tb.resp_msg")
    check(answer["count"] > 0, f"the waveforms recorded its outputs ({answer['count']} changes, last value 0x{answer['value']})")
    hex_values = [c[1] for c in answer["changes"]]
    check("0006" in hex_values or "6" in hex_values or any(v.lstrip("0") == "6" for v in hex_values), "gcd(12, 18) = 6 appears on resp_msg")

    fast_rtl = test("rtl_fast", "rtl", 1)
    check(fast_rtl["passed"], "at 1 ns the RTL, which has no delays, still passes")
    fast_gate = test("gate_fast", "gate", 1)
    check(not fast_gate["passed"], f"at 1 ns the routed netlist fails: its delays are real ({fast_gate.get('error', 'it passed')})")

    print("Sign-off", flush=True)
    t = m("timing_analyze", run=run)
    check(t["state"] == "done" and t["met"], f"timing_analyze: met at every corner, WNS {t.get('wns_ns')} ns, TNS {t.get('tns_ns')} ns, parasitics {t.get('parasitics')} {t.get('error', '')}")
    corner = {c["corner"]: c for c in t["corners"]}
    print("    " + "; ".join(f"{n}: setup {c['setup_slack_ns']:.3f} ns, hold {c['hold_slack_ns']:.3f} ns, minimum period {c['clocks'][0]['min_period_ns']:.3f} ns" for n, c in corner.items()), flush=True)
    check(sorted(corner) == ["fast", "slow", "typ"], f"the platform's three corners: {sorted(corner)}")
    periods_by = {n: c["clocks"][0]["min_period_ns"] for n, c in corner.items()}
    check(periods_by["slow"] > periods_by["typ"] > periods_by["fast"], f"slow is slower than typ, and typ than fast: {periods_by}")
    check(corner["fast"]["hold_slack_ns"] < corner["slow"]["hold_slack_ns"], "hold is tightest at the fast corner")
    check(t["setup"][0]["corner"] == "slow" and t["hold"][0]["corner"] == "fast", f"the worst setup path is slow's, the worst hold path fast's: {t['setup'][0]['corner']}, {t['hold'][0]['corner']}")
    check(t["clocks"][0]["corner"] == "slow" and abs(t["clocks"][0]["min_period_ns"] - periods_by["slow"]) < 1e-9, "the report's minimum period is the slowest corner's")
    slacks = [p["slack_ns"] for p in t["setup"]]
    check(slacks == sorted(slacks), "paths across corners come worst first")
    min_period = periods_by["typ"]  # what the flow closed timing at, and what the tests below run with unless they say
    final = next(s for s in report["stages"] if s["stage"] == "finish")["metrics"]
    check(abs(corner["typ"]["setup_slack_ns"] - final["setup_slack_ns"]) < 0.02, f"typ's worst slack {corner['typ']['setup_slack_ns']:.3f} ns agrees with the flow's own report {final['setup_slack_ns']:.3f} ns")
    check(0 < min_period < 10, f"a minimum period of {min_period:.3f} ns under the 10 ns clock")
    one = m("timing_analyze", run=run, corners=["typ"])
    check([c["corner"] for c in one["corners"]] == ["typ"] and abs(one["setup"][0]["slack_ns"] - corner["typ"]["setup_slack_ns"]) < 1e-9, "one corner alone gives that corner's numbers")
    refused = None
    try:
        m("timing_analyze", run=run, corners=["tepid"])
    except RuntimeError as e:
        refused = str(e)
    check(refused is not None and "slow, typ, fast" in refused, f"an unknown corner is refused, naming the ones there are: {refused}")

    def refusal(**args):
        try:
            m("timing_analyze", run=run, **args)
        except RuntimeError as e:
            return str(e)
        return ""

    # The open PDKs extract one RC corner: each timing corner derates it
    rc = {"slow": {"r": 1.2, "c": 1.2}, "fast": {"r": 0.8, "c": 0.8}}
    derated = m("timing_analyze", run=run, rc=rc)
    by = {c["corner"]: c for c in derated["corners"]}
    derated_period = {n: c["clocks"][0]["min_period_ns"] for n, c in by.items()}
    print("    " + "; ".join(f"{n}: R x{c['rc']['r']} C x{c['rc']['c']}, minimum period {derated_period[n]:.3f} ns (as extracted {periods_by[n]:.3f})" for n, c in by.items()), flush=True)
    check(derated_period["slow"] > periods_by["slow"] and derated_period["fast"] < periods_by["fast"] and abs(derated_period["typ"] - periods_by["typ"]) < 1e-9,
          "with R and C 20 % up at slow and down at fast, slow is slower, fast faster, and typ as it was")
    check(by["slow"]["rc"] == rc["slow"] and by["typ"]["rc"] == {"r": 1, "c": 1} and derated["analysis"]["rc"] == rc and m("timing_report", run=run)["analysis"]["rc"] == rc,
          "each corner says its derate, and the report keeps what was asked")
    c_only = m("timing_analyze", run=run, corners=["slow"], rc={"slow": {"c": 1.2}})["corners"][0]
    check(c_only["rc"] == {"r": 1, "c": 1.2} and periods_by["slow"] < c_only["clocks"][0]["min_period_ns"] <= derated_period["slow"] + 1e-9,
          f"capacitance alone accounts for part of it: {c_only['clocks'][0]['min_period_ns']:.3f} ns")
    check("not a corner analysed" in refusal(rc={"tepid": {"r": 1.1}}) and "factor above 0" in refusal(rc={"slow": {"r": 0}}) and "takes r and c" in refusal(rc={"slow": {"l": 2}}),
          "a derate for no corner, of zero, or of something else is refused")
    # Modes: the same chip under other constraints
    own = os.path.join(work, "implementation", run, "results", a.platform, "gcd", "base", "6_final.sdc")
    turbo = os.path.join(work, "turbo.sdc")
    text = open(own).read()
    check("-period 10.0000" in text, "the run's constraints give its 10 ns clock")
    open(turbo, "w").write(text.replace("-period 10.0000", "-period 6.0000"))
    mm = m("timing_analyze", run=run, modes=[{"name": "func"}, {"name": "turbo", "sdc": turbo}])
    views = {(c["mode"], c["corner"]): c for c in mm["corners"]}
    check(sorted(views) == sorted((mode, n) for mode in ("func", "turbo") for n in ("slow", "typ", "fast")), f"two modes at three corners are six views: {sorted(views)}")
    gaps = [views[("func", n)]["setup_slack_ns"] - views[("turbo", n)]["setup_slack_ns"] for n in ("slow", "typ", "fast")]
    check(all(abs(g - 4.0) < 1e-3 for g in gaps), f"a clock 4 ns shorter leaves 4 ns less slack at each corner: {[round(g, 4) for g in gaps]}")
    check(all(abs(views[("func", n)]["hold_slack_ns"] - views[("turbo", n)]["hold_slack_ns"]) < 1e-9 for n in ("slow", "typ", "fast")), "and hold does not move with the period")
    check(mm["setup"][0]["mode"] == "turbo" and mm["setup"][0]["corner"] == "slow" and abs(mm["wns_ns"] - min(0, views[("turbo", "slow")]["setup_slack_ns"])) < 1e-6,
          f"the worst path is turbo's at slow: {mm['setup'][0]['mode']} {mm['setup'][0]['corner']}, slack {mm['setup'][0]['slack_ns']:.3f} ns")
    tight = os.path.join(work, "tight.sdc")
    open(tight, "w").write(text.replace("-period 10.0000", "-period 3.0000"))
    failing = m("timing_analyze", run=run, modes=[{"name": "func"}, {"name": "tight", "sdc": tight}])
    check(failing["met"] is False and failing["wns_ns"] < 0 and all(c["met"] == (c["mode"] == "func") for c in failing["corners"]),
          f"a mode whose clock is too fast is not met while func still is: WNS {failing['wns_ns']:.3f} ns")
    check("named once each" in refusal(modes=[{"name": "a"}, {"name": "a"}]) and "no constraints file" in refusal(modes=[{"name": "a", "sdc": os.path.join(work, "none.sdc")}])
          and "letters, digits" in refusal(modes=[{"name": "a b"}]) and "at least one" in refusal(modes=[]), "a mode named twice, with no file, with a bad name, or none at all is refused")
    empty = os.path.join(work, "empty.sdc")
    open(empty, "w").write("# no clock\n")
    noclock = m("timing_analyze", run=run, modes=[{"name": "idle", "sdc": empty}])
    check(noclock["state"] == "failed" and "idle" in noclock.get("error", ""), f"constraints with no clock are an error, not a pass: {noclock.get('error')}")
    t = m("timing_analyze", run=run)
    check(t["analysis"] == {"paths": 20} and [c["mode"] for c in t["corners"]] == ["func"] * 3, "with nothing asked, one mode, func, as extracted")
    step = t["setup"][0]["steps"][-1]
    arrivals = [s["arrival_ns"] for s in t["setup"][0]["steps"]]
    check(arrivals == sorted(arrivals) and len(arrivals) > 2, f"a path's arrivals only grow, over {len(arrivals)} steps, ending at {step['pin']}")
    above = test("gate_above", "gate", round(min_period * 1.3, 3))
    check(above["passed"], f"the routed netlist passes at 1.3 x STA's minimum period, {min_period * 1.3:.2f} ns: {above.get('error', '')}")
    below = test("gate_below", "gate", round(min_period * 0.4, 3))
    check(not below["passed"], f"and fails at 0.4 x it, {min_period * 0.4:.2f} ns: simulation and STA tell one story")

    base = {c["corner"]: c for c in t["corners"]}
    varied = m("timing_analyze", run=run, corners=["slow"], ocv={"slow": {"early": 0.95, "late": 1.05}})["corners"][0]
    check(varied["setup_slack_ns"] < base["slow"]["setup_slack_ns"] and varied["hold_slack_ns"] < base["slow"]["hold_slack_ns"],
          f"on-chip variation of 5 % takes from both checks: setup {base['slow']['setup_slack_ns']:.3f} to {varied['setup_slack_ns']:.3f} ns, hold {base['slow']['hold_slack_ns']:.3f} to {varied['hold_slack_ns']:.3f} ns")
    check("early, above 0 to 1" in refusal(ocv={"slow": {"early": 1.2}}), "an early path that is slower than nominal is refused")
    m("timing_analyze", run=run)

    print("Formal: the routed netlist against the RTL", flush=True)
    same = m("formal_equivalence", flow_run=run)
    check(same["equivalent"] and same["registers_matched"] == 32, f"the routed netlist is proven to do what the RTL says: {same['points']} points, {same['registers_matched']} registers matched, {same['registers_followed']} followed from reset")
    routed = next(f for f in m("flow_artifacts", run=run)["results"] if f.endswith("6_final.v"))
    text = open(routed).read()
    first = text.index("sg13g2_nand2_1 ")
    wrong = os.path.join(work, "wrong.v")
    with open(wrong, "w") as f:
        f.write(text[:first] + "sg13g2_nor2_1 " + text[first + len("sg13g2_nand2_1 "):])
    broken = m("formal_equivalence", flow_run=run, netlist=wrong)
    check(not broken["equivalent"] and broken["differ_count"] > 0, f"with one NAND2 turned into a NOR2 it is not: {broken['differ'][:3]}")

    p_ = m("power_analyze", run=run)
    check(p_["state"] == "done" and len(p_.get("nets", [])) == 2, f"power_analyze: both rails {p_.get('error', '')}")
    vdd = next(n for n in p_["nets"] if n["net"] == "VDD")
    check(0 < vdd["worst_drop_mv"] < 0.05 * p_["supply_v"] * 1e3, f"VDD's worst drop is real and small: {vdd['worst_drop_mv']:.3f} mV at {vdd['worst_instance']}, {vdd['nodes']:.0f} nodes")
    check(vdd["average_drop_mv"] <= vdd["worst_drop_mv"], "the average is under the worst")
    mp = m("power_map", run=run, net="VDD")
    check(abs(max(n[2] for n in mp["nodes"]) - vdd["worst_drop_mv"]) < 1e-6 and len(mp["nodes"]) == vdd["nodes"], "power_map holds the same nodes and the same worst")
    busy = m("power_analyze", run=run, test=gate["run"])
    est, real = p_["power"]["total"]["total_mw"], busy["power"]["total"]["total_mw"]
    check(busy["state"] == "done" and busy["pins_from_test"] > 0.8 and 0 < real < est and abs(busy["clock_period_ns"] - 10) < 0.01,
          f"with the gate-level test's activity ({busy.get('pins_from_test', 0):.0%} of the pins) it takes {real:.3f} mW, at the test's {busy['clock_period_ns']:g} ns clock, not the {est:.3f} estimated {busy.get('error', '')}")
    em = [n["em"] for n in busy["nets"]]
    check(all(0 < e["worst_of_limit"] < 1 and e["over_limit"] == 0 and e["judged"] > 1000 for e in em), f"electromigration: at most {max(e['worst_of_limit'] for e in em):.1%} of the process's limits, {sum(e['judged'] for e in em):.0f} wires and vias judged")
    try:
        m("power_analyze", run=run, test=rtl["run"])
        why = ""
    except RuntimeError as e:
        why = str(e)
    check("not a gate-level test" in why, "an RTL test's activity is refused: its names are not the netlist's")
    try:
        m("power_analyze", run=run, dynamic=True)
        why = ""
    except RuntimeError as e:
        why = str(e)
    check("needs a gate-level test" in why, "a drop over time without a test is refused")
    coarse = m("power_analyze", run=run, test=gate["run"], dynamic=True)
    fine = m("power_analyze", run=run, test=gate["run"], dynamic=True, step_ps=4)
    d, f_ = coarse.get("dynamic", {}), fine.get("dynamic", {})
    check(d and f_, f"power_analyze over time: {coarse.get('error', '')} {fine.get('error', '')}")
    # the charge its cycles draw is what its events spend; OpenSTA's average is higher: it takes a flip-flop's data and what it holds for unrelated, and an edge that
    # finds them apart costs three times one that does not (tools/drop_check.py holds all this to the transistors)
    watts = sum(g["internal_mw"] + g["switching_mw"] for k, g in coarse["power"].items() if k == "total")
    drawn = d["average_cycle_pc"] * coarse["supply_v"] / coarse["clock_period_ns"]
    check(abs(drawn / d["power_mw"] - 1) < 0.05 and 0.4 < d["power_mw"] / watts < 1, f"its cells draw {d['average_cycle_pc']:.2f} pC a cycle, {drawn:.3f} mW: the {d['power_mw']:.3f} its events cost by state (the averages say {watts:.3f})")
    still = max(n["worst_drop_mv"] for n in coarse["nets"])
    check(d["cycle_pc"] > d["average_cycle_pc"] and d["worst_drop_mv"] > 5 * still and abs(d["worst_drop_mv"] / f_["worst_drop_mv"] - 1) < 0.08,
          f"in cycle {d['cycle']:.0f} of {d['cycles']:.0f}, the busiest, {d['worst_instance']} loses {d['worst_drop_mv']:.1f} mV for a moment ({f_['worst_drop_mv']:.1f} at a 4 ps step), where the average current costs {still:.2f}")
    wired, cut = (m("power_analyze", run=run, test=gate["run"], dynamic=True, package={"r_mohm": 50, "l_nh": l})["dynamic"]["worst_drop_mv"] for l in (4, 1000))
    alone = d["cycle_pc"] / d["capacitance_pf"] * 1e3
    check(d["worst_drop_mv"] < wired < cut < alone and cut > 0.6 * alone, f"through 4 nH of bond wire it loses {wired:.1f} mV; through one that lets nothing in in time {cut:.1f}, near the {alone:.1f} of the cycle's charge from its own capacitance alone")
    fine = m("power_analyze", run=run, test=gate["run"], dynamic=True, step_ps=4)
    around = m("power_map", run=run, net="dynamic")
    check(len(around["nodes"]) > 500 and abs(around["worst_mv"] - f_["worst_drop_mv"]) < 0.1, f"and each of {len(around['nodes'])} cells' worst moment is on the map")
    files = m("flow_artifacts", run=run)
    check(any(f.endswith("6_final.gds") for f in files["results"]) and any(f.endswith("6_final.spef") for f in files["results"]), "flow_artifacts lists the GDS and the SPEF")

    print("The layout at each stage, and the flow's own settings", flush=True)
    counts = {}
    for stage in ("floorplan", "place", "cts", "route"):
        where = m("flow_stage_layout", run=run, stage=stage)
        info = m("layout_info", **where)
        counts[stage] = info
        print(f"    {stage}: {info['instances']} instances, {info['shapes']} shapes, {info['box']['x1'] - info['box']['x0']:.1f} um wide", flush=True)
    final_box = m("layout_info", library=m("flow_import_layout", run=run)["library"], cell="gcd")["box"]
    check(counts["floorplan"]["instances"] < counts["place"]["instances"], f"placement adds its cells: floorplan {counts['floorplan']['instances']}, place {counts['place']['instances']}")
    check(counts["place"]["shapes"] < counts["route"]["shapes"], f"routing adds its wires: place {counts['place']['shapes']} shapes, route {counts['route']['shapes']}")
    wide = counts["route"]["box"]["x1"] - counts["route"]["box"]["x0"]
    check(abs(wide - (final_box["x1"] - final_box["x0"])) < 2, f"the stages share the die: {wide:.1f} um against the final {final_box['x1'] - final_box['x0']:.1f} um")
    step_crosstalk(m, a, run, work)
    if a.platform == "ihp-sg13g2":
        step_eco(m, a, run)
    if a.variation and a.pdk and a.osdi:
        step_variation(m, run)
    if a.blocks:
        step_blocks(m, a, gcd, work)
    if a.scan:
        print("Manufacturing test: the design with a scan chain, and patterns for its stuck-at faults", flush=True)
        scan = m("flow_run", design="gcd_scan", verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=10.0, scan_chains=1)
        sr = m("flow_report", run=scan["run"])
        check(sr["clean"], f"{scan['run']} with scan registers is clean {sr['not_clean']} {scan.get('error', '')}")
        off = m("formal_equivalence", flow_run=scan["run"])
        check(off["equivalent"], f"with the scan enable off it is proven to do what the RTL says {off['differ'][:3]}")
        chain = re.search(r"Scan chain at scan_in_0: (\d+) registers, (\d+) um of wire by name, (\d+) by place", open(os.path.join(scan["dir"], "flow.log")).read())
        check(chain and int(chain[1]) == 35 and int(chain[3]) < 0.9 * int(chain[2]), f"the chain is ordered by where its registers are: {chain[2] if chain else '?'} um of wire becomes {chain[3] if chain else '?'}")
        p = m("dft_patterns", run=scan["run"], sample=200)
        check(p["test_coverage"] == 1 and p["fault_coverage"] > 0.95 and p["undecided"] == 0,
              f"{p['patterns']} patterns show {p['detected']} of {p['faults']} faults, the chain {p['by_chain_test']} more; {p['untestable']} are proven to be beyond any pattern: {p['fault_coverage']:.1%} of all")
        check(p["checked"].get("faults_seen") == 200, "in Icarus, on the routed netlist, the patterns pass, and fail with each of 200 faults forced")
        p = m("dft_patterns", run=scan["run"], faults="transition", sample=200)
        check(p["test_coverage"] == 1 and p["fault_coverage"] > 0.8 and p["undecided"] == 0 and p["checked"].get("faults_seen") == 200,
              f"at speed, {p['patterns']} patterns, each launched and captured {p['period_ns']:g} ns apart, show {p['detected']} of {p['faults']} slow rises and falls ({p['fault_coverage']:.1%}), the rest proven beyond "
              "two clocks; in Icarus the good chip passes and each of 200 nets held back over the second clock fails")
        on_a_tester(m, p)
        p = m("dft_patterns", run=scan["run"], faults="bridge", sample=200)
        b = p["bridges"]
        check(p["test_coverage"] == 1 and p["undecided"] == 0 and p["fault_coverage"] > 0.8 and p["checked"].get("faults_seen") == 200 and p["faults"] + b["loops"] + b["clock_or_scan"] == 4 * b["pairs"] and b["pairs_unknown"] == 0,
              f"of the {b['pairs']:.0f} pairs of nets with the most coupling, {p['patterns']} patterns show {p['detected']} of {p['faults']} shorts, the rest proven beyond any pattern; in Icarus each of 200 neighbours shorted fails")
        on_a_tester(m, p)
        try:
            m("dft_patterns", run=run)
            why = ""
        except RuntimeError as e:
            why = str(e)
        check("no scan input" in why, "a run without scan is refused")
    if a.gating:
        print("Clock gating", flush=True)
        common = dict(verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=10.0, clock_gating=True, wait=False)
        both = m("flow_run", design="gcd_both", scan_chains=1, **common)["run"]
        held = m("flow_run", design="gcd_gated", **common)["run"]
        while any(m("flow_status", run=r)["state"] == "running" for r in (both, held)):
            time.sleep(1)
        held = m("flow_status", run=held)
        rep = m("flow_report", run=held["run"])
        gates = open(os.path.join(held["dir"], "results", a.platform, "gcd_gated", "base", "6_final.v")).read().count("sg13g2_lgcp_1 ")
        check(rep["clean"] and gates >= 2, f"{held['run']}: {gates} clock gates, clean {rep['not_clean']} {held.get('error', '')}")
        t = m("test_run", name="gated", testbench=[bench], top="tb", dut="tb.dut", level="gate", flow_run=held["run"], defines=["PERIOD=10", "FIRST=6"])
        less, was = (m("power_analyze", run=r, test=x)["power"]["total"]["total_mw"] for r, x in ((held["run"], t["run"]), (run, gate["run"])))
        check(t["passed"] and less < 0.92 * was, f"it gives the right answers, on {less:.3f} mW where {was:.3f} did {t.get('error', '')}")
        e = m("formal_equivalence", flow_run=held["run"])
        check(e["equivalent"], f"and is proven to do what the RTL says, its registers held as their enables say ({e['points']} points)")
        # With scan chains too: gates that the scan enable opens
        rep, e = m("flow_report", run=both), m("formal_equivalence", flow_run=both)
        t = m("test_run", name="both", testbench=[bench], top="tb", dut="tb.dut", level="gate", flow_run=both, defines=["PERIOD=10", "FIRST=6"])
        check(rep["clean"] and e["equivalent"] and t["passed"], f"{both}, with a scan chain too: clean {rep['not_clean']}, proven, and right under a testbench that knows nothing of the scan {t.get('error', '')}")
        stuck, slow = (m("dft_patterns", run=both, faults=k, sample=100) for k in ("stuck", "transition"))
        check(all(p["test_coverage"] == 1 and p["undecided"] == 0 and p["checked"]["faults_seen"] == 100 for p in (stuck, slow)) and stuck["fault_coverage"] > 0.95 and slow["fault_coverage"] > 0.8,
              f"its patterns, through the clock gates, show {stuck['fault_coverage']:.1%} of the stuck nets and {slow['fault_coverage']:.1%} of the slow; Icarus agrees on 100 of each")
        for p in (stuck, slow):
            on_a_tester(m, p)
    if a.settings_run:
        dense = m("flow_run", design="gcd", verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=10.0, power_grid={k: {"width_um": 4.4, "pitch_um": 37.8} for k in ("TopMetal1", "TopMetal2")})
        drop = [max(n["worst_drop_mv"] for n in m("power_analyze", run=r)["nets"]) for r in (run, dense["run"])]
        check(m("flow_report", run=dense["run"])["clean"] and drop[1] < 0.6 * drop[0], f"power straps twice as wide and as close: the worst drop {drop[0]:.2f} mV becomes {drop[1]:.2f}, and the chip is clean {dense.get('error', '')}")
        tall = m("flow_run", design="gcd", verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=10.0, settings={"CORE_ASPECT_RATIO": "2"})
        where = m("flow_stage_layout", run=tall["run"], stage="floorplan")
        box = m("layout_info", **where)["box"]
        ratio = (box["y1"] - box["y0"]) / (box["x1"] - box["x0"])
        check(ratio > 1.5, f"a setting reaches the flow: CORE_ASPECT_RATIO=2 makes it {ratio:.2f} times as tall as wide")
    refused = None
    try:
        m("flow_run", design="gcd", verilog=[gcd], top="gcd", platform=a.platform, clock_period_ns=10.0, settings={"PLATFORM": "x"})
    except RuntimeError as e:
        refused = str(e)
    check(refused is not None and "PLATFORM" in refused, f"a setting cannot override what the app sets: {refused}")

    print("Clock sweep, and the chip at transistor level", flush=True)
    periods = [round(min_period * f, 3) for f in (0.3, 0.6, 1.0, 1.5, 2.0)]
    sweep = m("test_shmoo", name="shmoo", flow_run=run, testbench=[bench], top="tb", dut="tb.dut", periods_ns=periods, defines=["FIRST=6"])
    print("    " + ", ".join(f"{p['period_ns']} ns {'pass' if p['passed'] else 'FAIL'}" for p in sweep["points"]), flush=True)
    check(sweep["consistent"] and "fastest_pass_ns" in sweep and "slowest_fail_ns" in sweep, f"test_shmoo finds where it stops: passes down to {sweep.get('fastest_pass_ns')} ns, fails at {sweep.get('slowest_fail_ns')} ns, against STA's {min_period:.2f} ns")
    # The same chip, slow: a finer sweep between where typ fails and where slow's STA says it is safe
    lo, hi = sweep["slowest_fail_ns"], periods_by["slow"] * 1.2
    fine = [round(lo + (hi - lo) * k / 7, 3) for k in range(8)]
    by_corner = {}
    for name in ("slow", "typ", "fast"):
        r = m("test_shmoo", name="shmoo_" + name, flow_run=run, testbench=[bench], top="tb", dut="tb.dut", periods_ns=fine, defines=["FIRST=6"], corner=name)
        by_corner[name] = r
        print(f"    {name}: " + ", ".join(f"{p['period_ns']} {'pass' if p['passed'] else 'FAIL'}" for p in r["points"]), flush=True)
    check(all(r["consistent"] for r in by_corner.values()), "each corner's sweep has one threshold")
    check(by_corner["slow"].get("fastest_pass_ns", 1e9) > by_corner["fast"].get("fastest_pass_ns", 0), f"the slow chip stops working at a longer period than the fast one: {by_corner['slow'].get('fastest_pass_ns')} ns against {by_corner['fast'].get('fastest_pass_ns')} ns")
    check(by_corner["slow"].get("fastest_pass_ns", 1e9) <= periods_by["slow"] * 1.2 + 1e-9, f"and works where its own STA says it does ({periods_by['slow']:.2f} ns)")

    if a.pdk and a.osdi:
        if "sg13g2" not in m("workspace_libraries"):  # a reused workspace may have it already
            m("pdk_install", pdk="ihp-sg13g2", root=os.path.abspath(a.pdk), osdi=os.path.abspath(a.osdi))
        # Independent simulations: side by side, a few threads each
        asked = {"chip": dict(recording=gate["run"], stop_ns=a.spice_ns), "hurried": dict(recording=fast_rtl["run"], stop_ns=a.spice_fail_ns)}
        asked.update({name: dict(recording=gate["run"], stop_ns=a.spice_corner_ns, corner=name) for name in ("slow", "typ", "fast")})
        each = {k: m("test_spice", name="chip" if k == "chip" else "chip_" + k, flow_run=run, dut="tb.dut", threads=max(1, (os.cpu_count() or 5) // 5), wait=False, **v)["run"] for k, v in asked.items()}
        ended = {}
        while len(ended) < len(each):
            time.sleep(1)
            for k, r in each.items():
                if k not in ended and (st := m("test_status", run=r))["state"] != "running":
                    ended[k] = st
        spice = ended["chip"]
        print(f"    {spice.get('transistors'):.0f} transistors, {spice.get('parasitic_pf', 0):.1f} pF on {spice.get('parasitic_nets', 0):.0f} nets, {spice.get('stop_ns')} ns of chip time in {spice.get('seconds', 0):.1f} s, {spice.get('steps', 0):.0f} steps", flush=True)
        check(spice.get("passed") is True, f"TreeSPICE, on the routed transistors, gives the recording's outputs: {spice.get('samples')} samples, {spice.get('mismatches')} differ {spice.get('error', '')}")
        check(spice.get("wire_resistors", 0) > 1000 and spice.get("couplings", 0) > 500 and spice.get("lumped_nets") == 0,
              f"every net carries its own RC network from the SPEF: {spice.get('wire_resistors', 0):.0f} resistors, {spice.get('lumped_nets')} nets left as one capacitor")
        # At each corner of the timing analysis: its MOS models, supply and temperature. The first req_rdy edge after reset is
        # one clock-to-output path, from the same state everywhere, so its delay should follow STA's corners.
        delays = {}
        for name in ("slow", "typ", "fast"):
            at = ended[name]
            check(at.get("passed") is True and at.get("corner") == name, f"at {name} ({at.get('supply_v')} V, {at.get('temperature_c')} C) the transistors give the recording's outputs: {at.get('samples')} samples {at.get('error', '')}")
            folder = os.path.dirname(at["raw"])
            half = at["supply_v"] / 2
            delays[name] = m("wave_eval", run=folder, expression=f"cross(VT(req_rdy), {half})") - m("wave_eval", run=folder, expression=f"cross(VT(clk), {half})")
        print("    clock to req_rdy: " + ", ".join(f"{n} {d * 1e12:.0f} ps" for n, d in delays.items()) + f"; STA's minimum period slow/typ {periods_by['slow'] / periods_by['typ']:.2f}, fast/typ {periods_by['fast'] / periods_by['typ']:.2f}", flush=True)
        check(delays["slow"] > delays["typ"] > delays["fast"] > 0, "slow is slower than typ, and typ than fast, at transistor level too")
        for name in ("slow", "fast"):
            ratio, sta = delays[name] / delays["typ"], periods_by[name] / periods_by["typ"]
            check(abs(ratio / sta - 1) < 0.15, f"{name}'s delay over typ's, {ratio:.2f}, is STA's {sta:.2f} within 15 %")
        # It must be able to fail: the RTL's recording at 1 ns asks the chip for what its delays cannot give
        hurried = ended["hurried"]
        print(f"    {hurried.get('stop_ns')} ns of chip time in {hurried.get('seconds', 0):.1f} s: {hurried.get('error', '')}", flush=True)
        check(hurried.get("passed") is False and hurried.get("mismatches", 0) > 0 and "differ; first" in hurried.get("error", ""),
              f"replaying the RTL's 1 ns recording, the transistors do not keep up: {hurried.get('mismatches')} of {hurried.get('samples')} samples differ")

    wrong = test("wrong", "rtl", 10, first=7)
    check(not wrong["passed"] and "failure" in wrong.get("error", ""), "a wrong expectation fails")
    m.p.stdin.close()
    m.p.wait()
    print(("PASSED" if not G_FAIL else "FAILED") + f": {G_PASS} of {G_PASS + len(G_FAIL)} checks")
    return 1 if G_FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
