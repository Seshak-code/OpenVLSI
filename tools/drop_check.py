#!/usr/bin/env python3
"""The voltage drop over time (power_analyze {dynamic}) against the transistors: a routed SG13G2 design's layout netlist with its power grid spliced in, each cell on its own
nodes of it, over the same clock cycle. By hand, not in a gate: gcd's 5,134 transistors on a grid of 5,531 nodes take TreeSPICE about 20 minutes.

    python3 tools/drop_check.py --mcp build/openvlsi-mcp --treespice build/treespice --workspace DIR --run gcd/run.1 --test gate/run.1 --spice chip/run.1 [--cycle 5]

--test is a gate-level test of the run, --spice a test_spice of it whose recording is that test's (its deck is what the grid goes into)."""
import argparse, array, bisect, csv, os, re, statistics, subprocess, sys, tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import m5_gate as gate


def read_raw(path):
    """A binary raw file's vectors by lower-case name."""
    data = open(path, "rb").read()
    at = data.index(b"Binary:\n") + 8
    head = data[:at].decode()
    names = [line.split()[1].lower() for line in head[head.index("Variables:\n"):].split("\n")[1:-2]]
    values = array.array("d")
    values.frombytes(data[at:len(data) - (len(data) - at) % 8])
    return {n: values[k::len(names)] for k, n in enumerate(names)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ("mcp", "treespice", "workspace", "run", "test", "spice"):
        p.add_argument("--" + name, required=True)
    p.add_argument("--cycle", type=int, default=5)
    a = p.parse_args()
    m = gate.Mcp(a.mcp, os.path.join(a.workspace, "openvlsi.libs"))
    t = m("power_analyze", run=a.run, test=a.test, dynamic=True, step_ps=5, cycle=a.cycle)
    d = t["dynamic"]
    supply, power = d["worst_drop_mv"] / 10 / d["worst_percent"], f"{a.workspace}/implementation/{a.run}/signoff/power"
    flat = lambda n: re.sub(r"[^A-Za-z0-9_]", "_", n.replace("\\", ""))

    def sinks(file, prefix):
        out, cell = {}, None
        for line in open(file):
            if line.startswith("* Sink for "):
                cell = flat(line[11:].strip().rsplit("/", 1)[0])
            elif line[0] == "I":
                w = line.split()
                out.setdefault(cell, prefix + (w[2] if w[1] == "0" else w[1]))
        return out

    up, down = sinks(power + "/grid_VDD.sp", "d_"), sinks(power + "/grid_VSS.sp", "s_")
    grid = [line for line in open(power + "/dynamic/input.cir") if line[:1] in "RV"]
    kept = {n for line in grid for n in line.split()[1:3]}
    top, out, inside, cells = a.run.split("/")[0], [], False, []
    deck = open(f"{a.workspace}/testing/{a.spice}/input.cir").read()
    for line in deck.split("\n"):
        if line.startswith(f".subckt {top} "):
            inside = True
            out += [line] + [g.rstrip("\n") for g in grid]
            continue
        inside = inside and not line.startswith(".ends")
        w = line.split()
        if inside and line.startswith("X") and up.get(flat(w[0][1:])) in kept and down.get(flat(w[0][1:])) in kept:
            cells.append(flat(w[0][1:]))
            line = " ".join(up[cells[-1]] if n == "VDD" else down[cells[-1]] if n == "VSS" else n for n in w)
        out.append(line)
    text = "\n".join(out)
    chip = re.search(rf"^(X\w+) .* {top}$", text, re.M)[1]
    start, stop = d["at_ns"] - 0.5, d["at_ns"] + 1.0
    text = re.sub(r"\n\.save[^\n]*(\n\+[^\n]*)*", lambda _: "\n.save " + " ".join(f"v({chip}.{up[c]}) v({chip}.{down[c]})" for c in cells), text)
    text = re.sub(r"\n\.tran[^\n]*", f"\n.tran 2e-11 {stop * 1e-9}", text)
    with tempfile.TemporaryDirectory() as tmp:
        open(tmp + "/x.cir", "w").write(text)
        subprocess.run([a.treespice, "-b", "-r", tmp + "/x.raw", tmp + "/x.cir"], check=True, stdout=subprocess.DEVNULL)
        raw = read_raw(tmp + "/x.raw")
    first = bisect.bisect(raw["time"], start * 1e-9)
    real = {c: max(supply - (u - s) for u, s in zip(raw[f"v({chip}.{up[c]})".lower()][first:], raw[f"v({chip}.{down[c]})".lower()][first:])) * 1e3 for c in cells}
    model = {flat(r["Instance"]): (supply - float(r["Voltage"])) * 1e3 for r in csv.DictReader(open(power + "/dynamic.csv"))}
    both = [c for c in cells if c in model and real[c] > 1]
    ratio = sorted(model[c] / real[c] for c in both)
    print(f"cycle {a.cycle}: the worst drop {max(real.values()):.1f} mV on the transistors, {d['worst_drop_mv']:.1f} predicted; over {len(both)} cells predicted / real is "
          f"{statistics.mean(ratio):.2f} on average, {ratio[len(ratio) // 20]:.2f} to {ratio[-1 - len(ratio) // 20]:.2f} for nine in ten")
    return 0 if 0.9 < d["worst_drop_mv"] / max(real.values()) < 2 and 0.9 < statistics.mean(ratio) < 1.6 else 1


if __name__ == "__main__":
    sys.exit(main())
