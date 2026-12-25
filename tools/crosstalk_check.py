"""Crosstalk's bounds against the truth: nets of a routed design with their neighbours, as extracted, driven by the cells' transistors and simulated on TreeSPICE.

    check(extracted, cells, models, liberty, treespice, nets)

For each net: its delay with its neighbours still, with every neighbour switching against it at the worst moment (swept), and with each capacitance scaled by
flow/crosstalk's factor for the edges these drivers make; and the bump on it held still while they all switch. A cell whose output is buffered (X, Q) is driven
as the inverter of its strength; receivers are their pins' capacitances; a neighbour's own neighbours are grounded.
"""
import concurrent.futures
import math
import os
import re
import subprocess
import tempfile


def spef(path):
    names, nets, cur, part = {}, {}, None, None
    for line in open(path):
        w = line.split()
        if not w:
            continue
        if w[0] == "*D_NET":
            cur = nets[w[1]] = {"id": w[1], "conn": [], "cap": [], "res": []}
        elif cur is None and w[0][0] == "*" and len(w) == 2:
            names[w[0]] = w[1].replace("\\", "")
        elif w[0] in ("*CONN", "*CAP", "*RES", "*END"):
            part = w[0]
        elif cur and part == "*CONN" and w[0] in ("*I", "*P"):
            cur["conn"].append((w[1], w[2], w[w.index("*D") + 1] if "*D" in w else None))
        elif cur and part == "*CAP":
            cur["cap"].append((w[1], w[2] if len(w) == 4 else None, float(w[-1])))
        elif cur and part == "*RES":
            cur["res"].append((w[1], w[2], float(w[3])))
    owner = {pin: i for i, n in nets.items() for pin, _, _ in n["conn"]}
    return names, nets, lambda node: owner.get(node, node.split(":")[0])


def pin_caps(liberty):
    caps, cell, pin = {}, None, None
    for line in open(liberty):
        if m := re.match(r'\s*cell\s*\(\s*"?([^")\s]+)', line): cell = m[1]
        elif m := re.match(r'\s*pin\s*\(\s*"?([^")\s]+)', line): pin = m[1]
        elif (m := re.match(r"\s*capacitance\s*:\s*([\d.eE+-]+)", line)) and cell and (cell, pin) not in caps: caps[cell, pin] = float(m[1])
    return caps


def driver(net):  # its strength, when an inverter stands for it
    out = [(pin, cell) for pin, way, cell in net["conn"] if way == "O"]
    if len(out) != 1 or not out[0][1] or out[0][0].split(":")[1] not in ("X", "Q"):
        return None
    return out[0][0], "sg13g2_inv_" + out[0][1].rsplit("_", 1)[1]


def check(extracted, cells, models, liberty, treespice, wanted, supply=1.2, resistance={}, delays=True):
    names, nets, owner = spef(extracted)  # its 6_final.spef
    caps = pin_caps(liberty)
    node = lambda n: "n" + re.sub(r"\W", "_", n)  # noqa: E731
    edge, late = 0.05, 1.0  # the inputs' whole ramp, and when the victim's starts, ns

    def deck(i, mode, offset, factor=1.0):
        """mode: quiet | against (neighbours fall as it rises) | bound, loaded (its capacitances by the factor, all grounded: its delay, its edge) | fall (it falls, alone) | bump (it is held low, they rise)"""
        net = nets[i]
        out = ["* " + names[i], *models, f".include \"{cells}\"", ".options reltol=1e-4", f"VDD vdd 0 {supply}"]
        around = sorted({owner(b) if owner(a) == i else owner(a) for a, b, _ in net["cap"] if b} - {i})
        if mode in ("bound", "fall", "loaded"):
            around = []
        n = [0]

        def put(kind, a, b, v):
            n[0] += 1
            out.append(f"{kind}{n[0]} {a} {b} {v:.6g}")
        for j in [i] + around:
            for a, b, r in nets[j]["res"]: put("R", node(a), node(b), max(r, 1e-3))
            for a, b, c in nets[j]["cap"]:
                if not b: put("C", node(a), 0, c * factor * 1e-12)
                elif {owner(a), owner(b)} == {i, j} and j != i: continue  # it is in the victim's own list
                elif j == i and mode not in ("bound", "fall", "loaded") and owner(a) != owner(b): put("C", node(a), node(b), c * 1e-12)
                else: put("C", node(a if owner(a) == j else b), 0, c * factor * 1e-12)
            for pin, way, cell in nets[j]["conn"]:
                if way == "I" and cell: put("C", node(pin), 0, caps.get((cell, pin.split(":")[1]), 0.003) * 1e-12)
            pin, inv = driver(nets[j]) or (next((p for p, way, _ in nets[j]["conn"] if way in ("O", "I") and True), None), "sg13g2_inv_2")
            up = (j == i) if mode in ("quiet", "against", "bound", "loaded") else (j != i)  # its output rises
            moves = (j == i and mode != "bump") or (j != i and mode in ("against", "bump"))
            t = late + (0 if j == i else offset)
            a, b = (supply, 0) if up else (0, supply)
            level = 0 if j != i or mode != "bump" else supply  # still: a neighbour's output high, or the bumped net held low
            src = f"PWL(0 {a} {t}n {a} {t + edge}n {b})" if moves else f"DC {level}"
            out.append(f"V{j[1:]}in in{j[1:]} 0 {src}")
            out.append(f"X{j[1:]} {node(pin)} in{j[1:]} vdd 0 {inv}")
        out += [".tran 1p 4n", ".end"]
        return "\n".join(out) + "\n"

    def run(i, mode, offset=0.0, factor=1.0):
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "x.cir"), "w").write(deck(i, mode, offset, factor))
            p = subprocess.run([treespice, "-b", "--cpu", "-r", os.path.join(d, "x.raw"), os.path.join(d, "x.cir")], capture_output=True, text=True)
            if p.returncode:
                raise RuntimeError(p.stderr[-400:])
            v = raw(os.path.join(d, "x.raw"))
        pins = [node(pin).lower() for pin, way, _ in nets[i]["conn"] if way == "I" or pin.count(":") == 0] or [node(nets[i]["conn"][-1][0]).lower()]
        t = v["time"]
        if mode in ("loaded", "fall"):  # the driver's edge, 20 to 80 %, ns
            y = v[f"v({node(driver(nets[i])[0] if driver(nets[i]) else nets[i]['conn'][0][0]).lower()})"]
            if mode == "fall": y = [supply - x for x in y]
            at = [next(t[k - 1] + (level * supply - y[k - 1]) / (y[k] - y[k - 1]) * (t[k] - t[k - 1]) for k in range(1, len(t)) if y[k - 1] < level * supply <= y[k]) for level in (0.2, 0.8)]
            return (at[1] - at[0]) * 1e9
        if mode == "bump":
            return max(max(v[f"v({p})"]) for p in pins) / supply
        last = 0
        for p in pins:
            y = v[f"v({p})"]
            for k in range(1, len(t)):
                if y[k - 1] < supply / 2 <= y[k]: last = max(last, t[k - 1] + (supply / 2 - y[k - 1]) / (y[k] - y[k - 1]) * (t[k] - t[k - 1]))
        return last * 1e9 - late - edge / 2

    falls = {}

    def fall(j):
        if j not in falls: falls[j] = run(j, "fall")
        return falls[j]

    def bump(i):  # flow/crosstalk's, with every neighbour lined up, from the driver's resistance as it pulls down (ohm)
        by = {}
        for a, b, c in nets[i]["cap"]:
            j = b and (owner(b) if owner(a) == i else owner(a))
            if j and j != i: by[j] = by.get(j, 0) + c
        r = resistance[names[i]] * 0.4 + sum(x for _, _, x in nets[i]["res"]) / 2
        pins = sum(caps.get((cell, pin.split(":")[1]), 0) for pin, way, cell in nets[i]["conn"] if way == "I" and cell)
        tau = r * (sum(c for _, _, c in nets[i]["cap"]) + pins) * 1e-3
        return sum(r * c * 1e-3 / t * (1 - math.exp(-t / tau)) for t, c in ((fall(j) / 0.6, c) for j, c in by.items()))

    def one(name):
        i = next(k for k, v in names.items() if v == name and k in nets)
        if not delays: return {"net": name, "bump": run(i, "bump"), "bump_model": bump(i)}
        # the factor as flow/crosstalk has it, from the edges these drivers make; the net's own is slower with its neighbours against it, as the tool's next pass finds
        total, factor = sum(c for _, _, c in nets[i]["cap"]), 1.0
        for _ in range(3):
            mine, part = run(i, "loaded", factor=factor), 0.0
            for a, b, c in nets[i]["cap"]:
                j = b and (owner(b) if owner(a) == i else owner(a))
                if j and j != i: part += 2 * c * min(1.0, mine / 2 / fall(j))
            factor = 1 + part / total
        quiet, bound = run(i, "quiet"), run(i, "bound", factor=factor)
        against = max(run(i, "against", o / 1000) for o in range(-120, 161, 20))
        return {"net": name, "quiet": quiet * 1e3, "against": against * 1e3, "bound": bound * 1e3, "factor": factor, "bump": run(i, "bump"), **({"bump_model": bump(i)} if resistance else {})}
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        return list(pool.map(one, wanted))


def raw(path):
    import struct
    b = open(path, "rb").read()
    i = b.index(b"Binary:\n")
    head = b[:i].decode().split("\n")
    n, points = (int(next(h for h in head if h.startswith(k)).split(":")[1]) for k in ("No. Variables", "No. Points"))
    at = next(k for k, h in enumerate(head) if h.startswith("Variables:"))
    v = [h.split()[1].lower() for h in head[at + 1:at + 1 + n]]
    d = struct.unpack(f"<{n * points}d", b[i + 8:i + 8 + 8 * n * points])
    return {x: d[k::n] for k, x in enumerate(v)}
