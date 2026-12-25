#!/usr/bin/env python3
"""Plays a STIL pattern file on a netlist in Icarus: what a tester would do with it, knowing nothing but the file.

    python3 tools/stil_play.py patterns.stil <top> <netlist.v> [more.v ...] [--force NET=0|1] [--iverilog PATH]

Reads what dft_patterns writes (IEEE 1450: Signals, SignalGroups, WaveformTables, Procedures with one Shift, Call, V, W, Ann). Prints how many
outputs it compared; exits 1 if any differed.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

TOKEN = re.compile(r'\{\*.*?\*\}|//[^\n]*|"[^"]*"|\'[^\']*\'|[{};=]|[^\s{};="\']+', re.S)


def tree(text):
    """A list of statements: each its words, then its block's statements or None"""
    # an annotation's text goes, and what is left of it ends there: Ann ;
    words, at = [";" if t.startswith("{*") else t for t in TOKEN.findall(text) if not t.startswith("//")], 0

    def block():
        nonlocal at
        out, now = [], []
        while at < len(words):
            w = words[at]
            at += 1
            if w == ";":
                if now:
                    out.append((now, None))
                now = []
            elif w == "{":
                out.append((now, block()))
                now = []
            elif w == "}":
                assert not now, f"{now} does not end in ;"
                return out
            else:
                now.append(w)
        assert not now, f"{now} is left at the end"
        return out

    return block()


def bare(w):
    return w.strip("\"'")


def ns(w):
    m = re.fullmatch(r"'([\d.e+-]+)ns'", w)
    assert m, f"a time in ns, not {w}"
    return float(m[1])


def events(text):
    """The file played: its signals, and (time in ns, signal, what) in order: what is driven (0, 1) or looked for (L, H)"""
    top = tree(text)
    find = lambda kind: [(w, b) for w, b in top if w[0] == kind]
    signals = {bare(w[0]): w[1] for w, _ in find("Signals")[0][1]}
    groups = {bare(w[0]): [bare(x) for x in re.findall(r'"[^"]*"', w[2])] for w, _ in find("SignalGroups")[0][1]}
    members = lambda name: groups.get(name) or [name]
    tables = {}
    for w, body in find("Timing")[0][1]:
        waves = {}
        for name, shapes in next(b for x, b in body if x[0] == "Waveforms"):
            for chars, edges in shapes:
                for k, ch in enumerate(chars[0]):
                    wave = []
                    for edge, _ in edges:
                        choice = edge[1].split("/")
                        wave.append((ns(edge[0]), choice[k] if len(choice) > 1 else choice[0]))
                    for s in members(bare(name[0])):
                        waves[s, ch] = wave
        tables[bare(w[1])] = (ns(next(x for x, _ in body if x[0] == "Period")[1]), waves)
    procedures = {bare(w[0]): b for w, b in find("Procedures")[0][1]}
    chains = {}
    for w, body in find("ScanStructures")[0][1]:
        of = {x[0]: x[1:] for x, _ in body}
        assert int(of["ScanLength"][0]) == len([x for x in of["ScanCells"] if x != "!"]), "a chain is as long as its cells"
        chains[bare(w[1])] = (bare(of["ScanIn"][0]), bare(of["ScanOut"][0]))

    out, held, state = [], {}, {"now": 0.0, "table": None}

    def assign(body, given=None, step=None):
        for w, _ in body:
            assert w[1] == "=", w
            to, chars = members(bare(w[0])), "".join(w[2:])
            if chars == "#":
                chars = given[bare(w[0])][step]
            assert len(chars) == len(to), f"{w[0]} has {len(to)} signals and {len(chars)} values"
            held.update(zip(to, chars))

    def vector(body, given=None, step=None):
        assign(body, given, step)
        period, waves = tables[state["table"]]
        for s, ch in held.items():
            for t, what in waves[s, ch]:
                if what != "X":
                    out.append((state["now"] + t, s, {"D": "0", "U": "1"}.get(what, what)))
        state["now"] += period

    def run(body, given=None):
        for w, b in body:
            if w[0] == "W":
                state["table"] = bare(w[1])
            elif w[0] == "V":
                vector(b, given)
            elif w[0] == "Call":
                run(procedures[bare(w[1])], {bare(x[0]): "".join(x[2:]) for x, _ in b})
            elif w[0] == "Shift":
                lengths = {len(v) for v in given.values()}
                assert len(lengths) == 1, "the chains' data are of one length"
                for step in range(lengths.pop()):
                    vector(b[0][1], given, step)
            elif w[0] != "Ann":
                raise ValueError(f"cannot play {w}")

    burst = next(b for w, b in find("PatternBurst") if w[1] == find("PatternExec")[0][1][0][0][1])
    for names, _ in burst[0][1]:
        run(next(b for w, b in find("Pattern") if w[1] == names[0]))
    return signals, sorted(out, key=lambda e: e[0])  # in one time step, in the file's order


def bench(top, signals, force):
    ports = {}
    for k, s in enumerate(signals):
        m = re.fullmatch(r"(.*?)(?:\[(\d+)\])?", s)
        ports.setdefault(m[1], {})[int(m[2] or 0)] = f"pin[{k}]"
    wires = ", ".join(f".{p}({{{', '.join(bits[i] for i in sorted(bits, reverse=True))}}})" for p, bits in ports.items())
    given = "".join(f"  assign pin[{k}] = drive[{k}];\n" for k, d in enumerate(signals.values()) if d == "In")
    hold = f"    force dut.{force[0]} = 1'b{force[1]};\n" if force else ""
    return f"""`timescale 1ns/1ps
module play;
  wire [{len(signals) - 1}:0] pin;
  reg [{len(signals) - 1}:0] drive;
{given}  {top} dut ({wires});
  integer f, k, looked = 0, bad = 0;
  real at;
  reg [7:0] what;
  initial begin
{hold}    f = $fopen("events.txt", "r");
    while ($fscanf(f, "%f %d %c", at, k, what) == 3) begin
      if (at > $realtime) #(at - $realtime);
      if (what == "0" || what == "1") drive[k] = what == "1";
      else begin
        looked = looked + 1;
        if (pin[k] !== (what == "H")) begin bad = bad + 1; if (bad <= 5) $display("at %0t ps pin %0d is %b, not %c", $time, k, pin[k], what); end
      end
    end
    $display("compared %0d differ %0d", looked, bad);
    $finish;
  end
endmodule
"""


def play(stil, top, sources, force=None, iverilog="iverilog"):
    """(outputs compared, how many differed)"""
    signals, ev = events(open(stil).read())
    number = {s: k for k, s in enumerate(signals)}
    with tempfile.TemporaryDirectory() as d:
        open(d + "/bench.v", "w").write(bench(top, signals, force))
        with open(d + "/events.txt", "w") as f:
            now = {}
            for t, s, what in ev:
                if what in "01" and now.get(s) == what:
                    continue
                if what in "01":
                    now[s] = what
                f.write(f"{t:.6f} {number[s]} {what}\n")
        subprocess.run([iverilog, "-g2012", "-s", "play", "-o", d + "/play.vvp", d + "/bench.v", *map(os.path.abspath, sources)], check=True)
        said = subprocess.run([os.path.join(os.path.dirname(iverilog), "vvp"), "-n", "play.vvp"], cwd=d, capture_output=True, text=True, check=True).stdout
    m = re.search(r"compared (\d+) differ (\d+)", said)
    assert m, said
    return int(m[1]), int(m[2]), said


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("stil")
    p.add_argument("top")
    p.add_argument("sources", nargs="+")
    p.add_argument("--force")
    p.add_argument("--iverilog", default="iverilog")
    a = p.parse_args()
    looked, bad, said = play(a.stil, a.top, a.sources, a.force.rsplit("=", 1) if a.force else None, a.iverilog)
    print(said, end="")
    sys.exit(1 if bad or not looked else 0)
