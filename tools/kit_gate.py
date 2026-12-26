#!/usr/bin/env python3
"""A process that exists nowhere, from nothing to a checked layout, through openvlsi-mcp alone (docs/kits.md).

    python3 tools/kit_gate.py --mcp build/openvlsi-mcp [--keep DIR]

1. A kit made and filled in value by value: what kit_check says on the way, and what a kit built in refuses.
2. Every kind of design rule: a shape that just keeps it and one that just breaks it, side by side under the check made from the kit.
3. A block drawn by hand, three of it generated into a cell and routed: joined, and clean under those rules.
4. A kit that extends SG13G2 with one rule changed; and with no LVS deck: one layout extracted with IHP's deck and without, the same wiring.
5. A device no recipe knows, drawn by the kit's own script: an inverter of nanotube transistors, generated from its schematic, routed and clean; compared, its wires
   extracted from the heights the kit gives them (against formulas), and simulated with the kit's own models.
6. SkyWater 130, whose kit is numbers alone: transistors, ties, rings, matched pairs, mirrors and capacitors, and six cells from its own netlists, routed, clean under
   SkyWater's deck (with OpenROAD-flow-scripts' sky130hd; without it, this step is left out and said so).
   With SkyWater's published models (datasets/pdk/sky130_fd_pr, datasets/osdi/bsim4.osdi): its cells' delays against its own Liberty, and every corner.
KLayout does the checking; without it the gate is skipped (exit code 77).
"""
import argparse
import json
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import m3_gate
from m3_gate import Mcp, check

UM = 100  # this process's database unit is 10 nm


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mcp", required=True)
    ap.add_argument("--keep")
    a = ap.parse_args()
    work = Path(a.keep or tempfile.mkdtemp(prefix="kit_gate_")).resolve()
    work.mkdir(parents=True, exist_ok=True)
    os.environ["OPENVLSI_KITS"] = str(work / "mine")
    m = Mcp(str(Path(a.mcp).resolve()), str(work / "w.libs"))

    if not next(t["found"] for t in m("flow_tools") if t["name"] == "klayout"):
        print("no KLayout (scripts/setup_eda_tools.sh): skipped")
        return 77

    print("[1] a kit from nothing")
    names = {k["name"]: k for k in m("kit_list")}
    check({"asap7", "ihp-sg13g2", "sky130hd"} <= set(names) and all(names[k]["where"] == "built in" for k in ("asap7", "ihp-sg13g2", "sky130hd")), f"the kits that come with it: {', '.join(names)}")
    check("built in" in m.refused("kit_set", kit="ihp-sg13g2", path=["title"], value="mine"), "one built in is not changed")
    r = m("kit_create", kit="nano1", title="Nano 1", about="a made-up process")
    check(r["ok"] and {w["part"] for w in r["without"]} >= {"checks.drc.deck", "checks.lvs.deck", "digital"}, "kit_create: sound from the start, and it says what it does without")

    def put(value, *path):
        return m("kit_set", kit="nano1", path=list(path), value=value)
    r = put(0.01, "layout", "unit_um")
    r = put(0.05, "layout", "grid_um")
    r = put(0.5, "layout", "metals", "Metal1", "min_width_um")
    check(r["ok"], "a value changed by its path")
    r = put(0.52, "layout", "metals", "Metal2", "min_width_um")
    check(not r["ok"] and any("layout.metals[1].min_width_um is 0.52 um, off the 0.05 um grid" in p for p in r["problems"]), "a width off the grid is said, with its place")
    check("no process" in m.refused("layout_tech_set", library=lib(m, "x"), tech="nano1"), "a kit with a problem is not used")
    for path, value in {
        ("layout", "metals", "Metal2", "min_width_um"): 0.6, ("layout", "metals", "Metal2", "min_space_um"): 0.6, ("layout", "metals", "Metal2", "min_area_um2"): 1.0,
        ("layout", "metals", "Metal1", "min_space_um"): 0.5, ("layout", "metals", "Metal1", "min_area_um2"): 1.0,
        ("layout", "metals", "Metal1", "wide_over_um"): 2.0, ("layout", "metals", "Metal1", "wide_space_um"): 1.0,
        ("layout", "layers", "Metal3"): {"gds": "30/0", "color": "#d80000"}, ("layout", "layers", "Via2"): {"gds": "29/0"},
        ("layout", "metals", "Metal3"): {"min_width_um": 1.0, "min_space_um": 1.0},
        ("layout", "vias", "Via1"): {"from": "Metal1", "to": "Metal2", "cut_um": 0.4, "space_um": 0.4, "from_enclosure_um": 0.05, "from_endcap_um": 0.15, "to_enclosure_um": 0.1},
        ("layout", "vias", "Via2"): {"from": "Metal2", "to": "Metal3", "cut_um": 0.5, "space_um": 0.5, "from_enclosure_um": 0.1, "to_enclosure_um": 0.25},
        ("layout", "layers", "Tube"): {"gds": "1/0", "about": "aligned nanotubes"}, ("layout", "layers", "Gate"): {"gds": "2/0"},
        ("layout", "layers", "Cap"): {"gds": "5/0"}, ("layout", "layers", "Keep"): {"gds": "3/0"}, ("layout", "layers", "Pore"): {"gds": "4/0"},
    }.items():
        r = put(value, *path)
    rules = {"T.w": ("width", "Tube", None, 1.0), "T.s": ("space", "Tube", None, 0.8), "T.a": ("area", "Tube", None, 4.0), "P.z": ("size", "Pore", None, 0.5), "P.in": ("enclosure", "Pore", "Tube", 0.3),
             "G.x": ("extension", "Gate", "Tube", 0.4), "G.k": ("separation", "Gate", "Keep", 0.7), "C.on": ("inside", "Cap", "Tube", None), "T.k": ("forbidden", "Tube", "Keep", None)}
    for name, (kind, layer, other, value) in rules.items():
        row = {"check": kind, "layer": layer}
        if other:
            row["other"] = other
        if value is not None:
            row["um2" if kind == "area" else "um"] = value
        r = put(row, "layout", "rules", name)
    check(r["ok"], f"three metals, two vias, five more layers and {len(rules)} rules of its own: sound {r['problems']}")
    r = put({"gds": "77/0"}, "layout", "layers", "x\nsystem(1)")
    check(not r["ok"] and "letters, digits" in r["problems"][0], "a layer's name is plain: it goes into the check's script")
    put(None, "layout", "layers", "x\nsystem(1)")
    r = put({"check": "widht", "layer": "Tub", "um": 1}, "layout", "rules", "bad")
    check(len(r["problems"]) == 2, f"both mistakes in a row are named at once: {r['problems']}")
    check(put(None, "layout", "rules", "bad")["ok"], "null takes the row out")
    text = (work / "mine/nano1/kit.json").read_text()
    check('      {"name": "Metal3", "gds": "30/0", "color": "#d80000"}' in text, "kit.json stays a file a person reads: a row a line")

    lost = 0
    for k in range(600):  # edits of one size, as fast as they come: none may start from an older file than the last one left
        put(k % 10, "layout", "pin_datatype")
        lost += m("kit_get", kit="nano1")["layout"]["pin_datatype"] != k % 10
    check(lost == 0, f"600 quick edits, each there at once ({lost} lost)")
    put(2, "layout", "pin_datatype"), put(25, "layout", "label_datatype")

    print("[2] each rule, just kept and just broken")
    m("layout_tech_set", library="x", tech="nano1")
    kinds = {"Metal1.width": ([("Metal1", 0, 0, .5, 4)], [("Metal1", 0, 0, .45, 4)]), "Metal1.space": ([("Metal1", 0, 0, 1, 4), ("Metal1", 1.5, 0, 2.5, 4)], [("Metal1", 0, 0, 1, 4), ("Metal1", 1.45, 0, 2.5, 4)]),
             "Metal1.area": ([("Metal1", 0, 0, 1, 1)], [("Metal1", 0, 0, 1, .95)]), "Metal1.wide": ([("Metal1", 0, 0, 3, 4), ("Metal1", 4, 0, 5, 4)], [("Metal1", 0, 0, 3, 4), ("Metal1", 3.95, 0, 5, 4)]),
             "Via1.size": ([via()], [via(cut=.45)]), "Via1.space": ([via(), ("Via1", .8, 0, 1.2, .4)], [via(), ("Via1", .75, 0, 1.15, .4)]), "Via1.in.Metal2": ([via()], [via(up=.05)]),
             "Via1.in.Metal1": ([via()], [via(low=0)]), "Via1.in.Metal1cap": ([via(), ("Metal1", .2, -1, 3, 2)], [via(cap=.1)]),
             "T.w": ([("Tube", 0, 0, 1, 9)], [("Tube", 0, 0, .95, 9)]), "T.s": ([("Tube", 0, 0, 1, 9), ("Tube", 1.8, 0, 3, 9)], [("Tube", 0, 0, 1, 9), ("Tube", 1.75, 0, 3, 9)]), "T.a": ([("Tube", 0, 0, 2, 2)], [("Tube", 0, 0, 2, 1.95)]),
             "P.z": ([("Tube", 0, 0, 4, 4), ("Pore", 1, 1, 1.5, 1.5)], [("Tube", 0, 0, 4, 4), ("Pore", 1, 1, 1.5, 1.6)]), "P.in": ([("Tube", 0, 0, 4, 4), ("Pore", .3, 1, .8, 1.5)], [("Tube", 0, 0, 4, 4), ("Pore", .25, 1, .75, 1.5)]),
             "C.on": ([("Tube", 0, 0, 4, 4), ("Cap", 1, 1, 4, 2)], [("Tube", 0, 0, 4, 4), ("Cap", 3.5, 1, 4.05, 2)]),
             "G.x": ([("Tube", 0, 0, 4, 4), ("Gate", 1, -.4, 2, 4.4)], [("Tube", 0, 0, 4, 4), ("Gate", 1, -.35, 2, 4.4)]), "G.k": ([("Gate", 0, 0, 1, 4), ("Keep", 1.7, 0, 3, 4)], [("Gate", 0, 0, 1, 4), ("Keep", 1.65, 0, 3, 4)]),
             "T.k": ([("Tube", 0, 0, 4, 4), ("Keep", 5, 0, 7, 4)], [("Tube", 0, 0, 4, 4), ("Keep", 3, 0, 7, 4)])}
    x = 0
    where = {}
    for cell, which in (("good", 0), ("bad", 1)):
        m("cell_create", library="x", cell=cell)
        m("view_create", library="x", cell=cell, view="layout", type="layout")
    for k, (name, both) in enumerate(kinds.items()):
        x = 20 * k
        where[name] = x
        for cell, shapes in zip(("good", "bad"), both):
            for s in flat(shapes):
                rect(m, "x", cell, s[0], x + s[1], s[2], x + s[3], s[4])
    good, bad = m("verify_drc", library="x", cell="good"), m("verify_drc", library="x", cell="bad")
    check(good.get("clean") is True, f"shapes that just keep every rule are clean {'' if good.get('clean') else m('verify_markers', run=good['run'])}"[:900])
    found = {c["rule"]: c["markers"] for c in m("verify_markers", run=bad["run"])["rules"]} if "error" not in bad else {}
    for name, x in where.items():
        spots = found.get(name, [])
        here = [s for s in spots if x - 2 <= at(s) <= x + 18]
        check(len(here) > 0 and len(here) == len(spots), f"{name}: broken where it is, and nowhere else ({len(here)} of {len(spots)})")
    rect(m, "x", "bad", "Metal1", 500, 0, 502.03, 4)
    again = m("verify_markers", run=m("verify_drc", library="x", cell="bad")["run"])["rules"]
    check(any(c["rule"] == "Metal1.grid" for c in again), "a corner off the grid is found")

    print("[3] a block by hand, three of them routed")
    # each one's b on the next one's a
    deck = work / "ring.sp"
    deck.write_text(".subckt stage a b\n.ends\n.subckt top n1 n2 n3\nx1 n1 n2 stage\nx2 n2 n3 stage\nx3 n3 n1 stage\n.ends\n")
    m("netlist_import", file=str(deck), library="x")
    m("view_create", library="x", cell="stage", view="layout", type="layout")
    for pin, x0 in (("a", 0), ("b", 6)):
        m("layout_pin_add", library="x", cell="stage", name=pin, metal="Metal1", box=[x0 * UM, 0, (x0 + 2) * UM, 3 * UM])
    m("layout_generate", library="x", cell="top")
    r = m("layout_route", library="x", cell="top")
    check(r["clean"] and not r["failed"] and len(r["routed"]) >= 3, f"three in a ring, every net joined: {[(n['net'], round(n['length_um'], 1)) for n in r['routed']]} {r['failed']} {r['open']}")
    d = m("verify_drc", library="x", cell="top")
    check(d.get("clean") is True, f"and clean under the kit's own rules {'' if d.get('clean') else [(c['rule'], c['count']) for c in m('verify_markers', run=d['run'])['rules']]}")

    print("[4] a kit that extends another")
    r = m("kit_create", kit="sg13-ours", extends="ihp-sg13g2", workspace=True)
    r = m("kit_set", kit="sg13-ours", path=["layout", "metals", "Metal2", "min_width_um"], value=0.4)
    check((work / "kits/sg13-ours/kit.json").exists() and len(json.loads((work / "kits/sg13-ours/kit.json").read_text())["layout"]["metals"]) == 1, "it is the workspace's, and holds only what differs")
    whole, base = m("kit_get", kit="sg13-ours"), m("kit_get", kit="ihp-sg13g2")
    differ = [x["layer"] for x, y in zip(whole["layout"]["metals"], base["layout"]["metals"]) if x != y]
    check(r["ok"] or not Path(next(t["path"] for t in m("flow_tools") if t["name"] == "OpenROAD-flow-scripts") or "/none").exists(), f"it finds the files of the kit it extends {r['problems'][:1]}")
    check(differ == ["Metal2"] and whole["layout"]["layers"] == base["layout"]["layers"] and whole["digital"] == base["digital"], "all else is SG13G2's")
    check("sg13-ours" in m("layout_tech_get") and "sg13g2" in m("layout_tech_get"), "both are there to attach")
    (work / "kits/sg13-ours/kit.json").write_text('{"extends": "ihp-sg13g2",\n "layout": {,}}')
    r = m("kit_check", kit="sg13-ours")
    check(not r["ok"] and "line 2" in r["problems"][0], f"a file that is not JSON says where: {r['problems']}")

    print("[5] a device drawn by the kit's own script")
    (work / "mine/nano1/cnfet.py").write_text(CNFET)
    refused = m("kit_set", kit="nano1", path=["devices", "cells", "cnfet_n"], value={"make": "script", "script": "nothere.py"})
    check(not refused["ok"] and "nothere.py" in refused["problems"][0], "a script the kit does not have is said")
    for name, polarity in (("cnfet_n", "n"), ("cnfet_p", "p")):
        r = m("kit_set", kit="nano1", path=["devices", "cells", name], value={
            "make": "script", "script": "cnfet.py", "polarity": polarity, "about": "tubes under a gate", "pins": ["D", "G", "S"], "params": {"tubes": "4", "l": "2u"},
            "netlist": {"prefix": "X", "template": f"[|D] [|G] [|S] {name} tubes=[@tubes] l=[@l:um]"}})
    check(r["ok"] and [d["name"] for d in m("layout_devices", library="x")] == ["cnfet_n", "cnfet_p"], "two devices, one script")
    one, same = (m("layout_device", library="x", device="cnfet_n", params={"tubes": "3", "l": "2u"}) for _ in range(2))
    other = m("layout_device", library="x", device="cnfet_n", params={"tubes": "5", "l": "2u"})
    count = lambda cell: sum(o["layer"] == 1 for o in m("layout_objects_get", library="x", cell=cell)["shapes"])
    check(one == same and one != other and (count(one), count(other)) == (3, 5), "as many tubes as asked for, one cell per set of parameters")
    check("one tube at least" in m.refused("layout_device", library="x", device="cnfet_n", params={"tubes": "0", "l": "2u"}), "what the script says against a size is what the user reads")
    made = m("kit_install", kit="nano1")
    symbol = m("view_get", library="nano1", cell="cnfet_p", view="symbol")
    check(set(made["added"]) == {"cnfet_n", "cnfet_p"} and {p["name"] for p in symbol["pins"]} == {"D", "G", "S"}, f"kit_install: its devices as cells to place, each with a symbol: {made}")
    m("kit_set", kit="nano1", path=["devices", "cells", "cnfet_p", "params", "tubes"], value="6")
    again = m("kit_install", kit="nano1")
    check(again["added"] == [] and json.loads(json.dumps(m("cell_prop_get", library="nano1", cell="cnfet_p", key="params")))["tubes"] == "6", "and again after the kit changed: brought up to date")
    deck.write_text(".subckt cntinv a y vdd vss\nxn y a vss cnfet_n tubes=3\nxp y a vdd cnfet_p tubes=6\n.ends\n")
    m("netlist_import", file=str(deck), library="x")
    m("layout_generate", library="x", cell="cntinv")
    r = m("layout_route", library="x", cell="cntinv")
    check(r["clean"] and not r["failed"], f"an inverter of them, from its schematic, every net joined: {[n['net'] for n in r['routed']]} {r['failed']} {r['open']} {r['shorts']}")
    d = m("verify_drc", library="x", cell="cntinv")
    check(d.get("clean") is True, f"and clean {'' if d.get('clean') else [(c['rule'], c['count']) for c in m('verify_markers', run=d['run'])['rules']]}")

    faults(m, "x", "cntinv", "LVS made for a process with no deck", {"tubes": "4"})
    extracted(m, work, put)
    veriloga(m, work)

    flow = Path(next(t["path"] for t in m("flow_tools") if t["name"] == "OpenROAD-flow-scripts") or "/none")
    if (flow / "platforms/ihp-sg13g2/lef").exists():
        both_ways(m, work)
    print("[6] SkyWater 130, by its kit's numbers alone")
    platform = Path(next(t["path"] for t in m("flow_tools") if t["name"] == "OpenROAD-flow-scripts") or "/none") / "platforms/sky130hd"
    if (platform / "drc/sky130hd.lydrc").exists():
        skywater(m, work, platform)
    else:
        print("  (left out: no sky130hd platform)")

    print(f"\nPASSED: {m3_gate.G_PASS} of {m3_gate.G_PASS + len(m3_gate.G_FAIL)}")
    return 1 if m3_gate.G_FAIL else 0


# Parallel tubes under one gate, a contact pad at each end; "tubes" and "l" are its schematic's
CNFET = '''
import json, sys
asked = json.loads(sys.argv[1])
n, l = int(asked["si"]["tubes"]), asked["si"]["l"] * 1e6
if n < 1:
    sys.exit("one tube at least")
across = 1.8 * n - 0.8                              # tubes 1 um wide, 0.8 apart (T.w, T.s)
shapes, x = [], round(l + 4, 2)                     # from one pad's far edge to the other's
for k in range(n):
    y = round(1.8 * k, 2)
    shapes.append({"layer": "Tube", "rect": [0, y, x, round(y + 1, 2)]})
left, right = [0, 0, 1.5, max(1, round(across, 2))], [round(x - 1.5, 2), 0, x, max(1, round(across, 2))]
gate = [2, -0.4, round(2 + l, 2), round(across + 2.4, 2)]
bar = [2, round(across + 1.4, 2), round(2 + l, 2), round(across + 2.4, 2)]
shapes += [{"layer": "Gate", "rect": gate}] + [{"layer": "Metal1", "rect": r} for r in (left, right, bar)]
print(json.dumps({"shapes": shapes, "terminals": {"S": [{"metal": "Metal1", "rect": left}], "D": [{"metal": "Metal1", "rect": right}], "G": [{"metal": "Metal1", "rect": bar}]}}))
'''


MODELS = """* nanotube transistors, as square-law ones
.model cntn nmos level=1 vto=0.3 kp=60u
.model cntp pmos level=1 vto=-0.3 kp=60u
.subckt cnfet_n d g s tubes=4 l=2
m1 d g s s cntn w={tubes*1u} l={l*1u}
c1 g s {tubes*l*0.2f}
.ends
.subckt cnfet_p d g s tubes=4 l=2
m1 d g s s cntp w={tubes*1u} l={l*1u}
c1 g s {tubes*l*0.2f}
.ends
"""


def extracted(m, work, put):
    """The wiring of cells of the made-up process, from its cross-section alone, against formulas; and simulated"""
    inv = dict(library="x", cell="cntinv")
    run = m("verify_lvs", **inv)["run"]
    refused = m.refused("verify_extract", run=run)
    check("height_um" in refused and "Metal1, Metal2, Metal3" in refused, f"with nothing said of its wires, an extraction says what it needs: {refused}")
    stack = {"Metal1": (0.5, 0.3, 0.1), "Metal2": (1.3, 0.4, 0.08), "Metal3": (2.5, 0.6, 0.05)}
    er = 3.9
    put(er, "layout", "permittivity")
    for name, (h, t, ohm) in stack.items():
        for key, value in (("height_um", h), ("thickness_um", t), ("ohm_sq", ohm)):
            put(value, "layout", "metals", name, key)
    for name in ("Via1", "Via2"):
        r = put(5, "layout", "vias", name, "ohm")
    wrong = put(0.7, "layout", "metals", "Metal2", "height_um")
    check(r["ok"] and not wrong["ok"] and "Metal1 below it reaches to 0.8" in wrong["problems"][0], f"its wires' heights, a metal inside another refused: {wrong['problems']}")
    put(1.3, "layout", "metals", "Metal2", "height_um")
    (work / "mine/nano1/models").mkdir(exist_ok=True)
    (work / "mine/nano1/models/cnt.lib").write_text(MODELS)
    r = m("kit_set", kit="nano1", path=["devices", "models"], value=[{"file": "models/cnt.lib"}])
    m("kit_install", kit="nano1")

    ext = m("verify_extract", run=run)
    lines = [x for x in ext["netlist"].splitlines() if "cnfet" in x]
    check(r["ok"] and ext["devices"] == 2 and lines == ["Xn y a vss cnfet_n tubes=3 l=2", "Xp y a vdd cnfet_p tubes=6 l=2"], f"extracted: its two devices, as the kit has a simulation read them: {lines}")
    # Sakurai and Tamaru's formula for a wire over a plane (1983; good to 6 %), for the least width
    e, width, off = er * 8.8541878e-3, {"Metal1": 0.5, "Metal2": 0.6, "Metal3": 1.0}, []
    for n in ext["nets"]:
        for name, had in n["layers"].items():
            (h, t, _), w = stack[name], width[name]
            hand = had["area_um2"] * e / h + had["perimeter_um"] * e * (1.15 * w / h + 2.80 * (t / h) ** 0.222 - w / h) / 2
            off.append(had["c_ff"] / hand - 1)
    check(off and max(map(abs, off)) < 0.08, f"each net's capacitance is that of Sakurai and Tamaru's formula for its area and edge, within {100 * max(map(abs, off)):.1f} %")

    # 60 um of the least wire, from a transistor's drain to its pin
    (work / "one.sp").write_text(".subckt one d g s\nx1 d g s cnfet_n tubes=3\n.ends\n")
    m("netlist_import", file=str(work / "one.sp"), library="x")
    one = dict(library="x", cell="one")
    m("layout_generate", **one)
    m("layout_route", **one, nets=["g", "s"])
    shapes = m("layout_objects_get", **one)["shapes"]
    x, y = next(s for s in shapes if s["kind"] == "text" and s["text"] == "d")["points"][0]
    over = lambda s: min(q[0] for q in s["points"]) <= x <= max(q[0] for q in s["points"]) and min(q[1] for q in s["points"]) <= y <= max(q[1] for q in s["points"])  # noqa: E731
    m("layout_objects_delete", **one, shapes=[s["id"] for s in shapes if over(s)])
    rect(m, "x", "one", "Metal1", 5.5, 2, 66, 2.5)  # the drain's pad ends at 6
    m("layout_pin_add", **one, name="d", metal="Metal1", box=[6590, 200, 6600, 250])
    lvs = m("verify_lvs", **one)
    got = m("verify_extract", run=lvs["run"], to="rc", resistance=True, coupling=True) if lvs.get("matched") else {"netlist": ""}
    wire = [x.split() for x in got["netlist"].splitlines() if x.startswith("Rpar") and x.split()[1].split(":")[0] == "d"]
    ohms, hand = sum(float(x[3]) for x in wire), 59.95 / 0.5 * 0.1
    check(lvs.get("matched") is True and len(wire) > 0 and abs(ohms / hand - 1) < 0.02, f"60 um of the least wire between a drain and its pin: {ohms:.3f} ohm, {hand:.3f} by hand")

    # The inverter, in a test bench: its schematic, then its layout
    seen = {}
    m("verify_extract", run=run)
    full = m("verify_extract", run=run, to="rcc", resistance=True, coupling=True)
    tb = dict(library="x", cell="tb")
    m("cell_create", **tb)
    m("view_create", **tb, view="schematic", type="schematic")
    m3_gate.place(m, "x", "tb", "X1", "x", "cntinv", 0, 0, {"a": "a", "y": "y", "vdd": "vdd", "vss": "gnd!"})
    m3_gate.place(m, "x", "tb", "VDD", "analogLib", "vdc", -1500, 0, {"PLUS": "vdd", "MINUS": "gnd!"}, {"vdc": "1"})
    m3_gate.place(m, "x", "tb", "VIN", "analogLib", "vpulse", -2500, 0, {"PLUS": "a", "MINUS": "gnd!"}, {"v1": "0", "v2": "1", "td": "1n", "tr": "50p", "tf": "50p", "pw": "10n", "per": "20n"})
    for view, first in (("schematic", None), ("laidout", "extracted"), ("laidout_rcc", "rcc")):
        if first:
            m("config_set", **tb, view=view, top="x/tb/schematic", viewList=[first, "schematic", "spice"])
        r = m("simulate", **tb, view=view, cards=[".tran 10p 20n"])
        seen[view] = m("wave_eval", run=r["run"], expression="delay(VT(a), 0.5, VT(y), 0.5)") * 1e12
    check(full["resistors"] > 4 and full["coupling_ff"] > 0 and 0 < seen["schematic"] < seen["laidout"] and seen["schematic"] < seen["laidout_rcc"],
          f"simulated with the kit's own models: {seen['schematic']:.0f} ps from its schematic, {seen['laidout']:.0f} with its layout's capacitance, {seen['laidout_rcc']:.0f} with its resistance and coupling too")


def veriloga(m, work):
    """A device whose model is Verilog-A, in the kit with what it includes: compiled as it is installed, simulated, and compiled again when an included file changes"""
    if not (os.environ.get("OPENVAF") or shutil.which("openvaf-r") or os.path.exists(os.path.expanduser("~/eda/bin/openvaf-r"))):
        print("  (left out: no OpenVAF to compile Verilog-A)")
        return
    models = work / "mine/nano1/models"
    (models / "cntfet.va").write_text(CNTFET)
    (models / "cnt_constants.vams").write_text("`define KTUBE 20e-6\n")
    (models / "cards.lib").write_text("* its card\n.model cntcard cntfet vth=0.25\n")
    m("kit_set", kit="nano1", path=["devices", "models"], value=[{"file": "models/cnt.lib"}, {"file": "models/cntfet.va"}, {"file": "models/cards.lib"}])
    r = m("kit_set", kit="nano1", path=["devices", "cells", "cntfet"], value={"make": "script", "script": "cnfet.py", "pins": ["D", "G", "S"], "params": {"tubes": "4", "l": "2u"},
                                                                          "netlist": {"prefix": "N", "template": "[|D] [|G] [|S] cntcard tubes=[@tubes]"}})
    m("kit_install", kit="nano1")
    tb = dict(library="x", cell="vatb")
    m("cell_create", **tb)
    m("view_create", **tb, view="schematic", type="schematic")
    m3_gate.place(m, "x", "vatb", "N1", "nano1", "cntfet", 0, 0, {"D": "d", "G": "g", "S": "gnd!"}, {"tubes": "3"})
    m3_gate.place(m, "x", "vatb", "VD", "analogLib", "vdc", -1500, 0, {"PLUS": "d", "MINUS": "gnd!"}, {"vdc": "1"})
    m3_gate.place(m, "x", "vatb", "VG", "analogLib", "vdc", -2500, 0, {"PLUS": "g", "MINUS": "gnd!"}, {"vdc": "0.75"})
    amps = lambda: -m("simulate", **tb, view="schematic", cards=[".op"])["plots"][0]["values"]["i(vd)"]  # noqa: E731
    first = amps()
    (models / "cnt_constants.vams").write_text("`define KTUBE 40e-6\n")
    m("kit_install", kit="nano1")
    second, hand = amps(), 3 * 20e-6 * 0.5 ** 2
    check(r["ok"] and abs(first / hand - 1) < 1e-4 and abs(second / hand - 2) < 1e-4, f"a model in Verilog-A, compiled from the kit: {first * 1e6:.3f} uA, {hand * 1e6:.3f} by its equation; and {second * 1e6:.3f} once a file it includes says twice")
    (models / "cntfet.va").write_text(CNTFET.replace("I(d, s) <+", "I(d, s) <+ nothing *"))
    refused = m.refused("kit_install", kit="nano1")
    check("models/cntfet.va does not compile" in refused and "nothing" in refused, f"one that does not compile says why: {refused[:200]}")
    (models / "cntfet.va").write_text(CNTFET)


CNTFET = """`include "disciplines.vams"
`include "cnt_constants.vams"
module cntfet(d, g, s);
    inout d, g, s;
    electrical d, g, s;
    (* type="instance" *) parameter real tubes = 1 from (0:inf);
    parameter real vth = 0.3;
    real on;
    analog begin
        on = V(g, s) > vth ? V(g, s) - vth : 0.0;
        I(d, s) <+ tubes * `KTUBE * on * on;
        I(g, s) <+ ddt(1e-16 * tubes * V(g, s));
    end
endmodule
"""


def faults(m, library, cell, what, resized):
    """LVS matches a routed cell as it is, and does not with a fault in it. resized: parameters its first device is not drawn with"""
    at = dict(library=library, cell=cell)

    def matches():
        return m("verify_lvs", **at).get("matched")
    instance = m("view_get", **at, view="schematic")["instances"][0]["name"]
    tech, shapes = m("layout_tech_get", library=library), m("layout_objects_get", **at)["shapes"]
    names = {(x["layer"], x["datatype"]): x["name"] for x in tech["layers"]}
    metals = [x["name"] for x in tech["metals"]]

    def box(s):
        xs, ys = [q[0] for q in s["points"]], [q[1] for q in s["points"]]
        return min(xs), min(ys), max(xs), max(ys)
    pins = [s for s in shapes if s["kind"] == "text"]
    wires = [box(s) + (s["id"],) for s in shapes if s["kind"] != "text" and names.get((s["layer"], s["datatype"])) in metals]
    wires = [w for w in wires if not any(w[0] <= t["points"][0][0] <= w[2] and w[1] <= t["points"][0][1] <= w[3] for t in pins)]
    longest = max(wires, key=lambda w: w[2] - w[0] + w[3] - w[1])[4]
    (ax, ay), (bx, by) = pins[0]["points"][0], pins[1]["points"][0]

    def label(shape, text):
        m("layout_shape_add", **at, layer=f"{shape['layer']}/{shape['datatype']}", kind="text", points=shape["points"], text=text)

    def traded():
        m("layout_objects_delete", **at, shapes=[pins[0]["id"], pins[1]["id"]])
        label(pins[0], pins[1]["text"])
        label(pins[1], pins[0]["text"])
    seen = {"as drawn": matches()}
    for fault, undo, change in (
            ("a wire gone", 1, lambda: m("layout_objects_delete", **at, shapes=[longest])),
            ("two nets joined", 1, lambda: m("layout_shape_add", **at, layer=metals[0], kind="rect", points=[[min(ax, bx) - 10, min(ay, by)], [max(ax, bx) + 10, max(ay, by)]])),
            ("two pins traded", 3, traded),
            ("another size", 1, lambda: m("instance_set_params", **at, view="schematic", instance=instance, params=resized))):
        change()
        seen[fault] = matches()
        for _ in range(undo):
            m("edit_undo", library=library)
    seen["mended"] = matches()
    check(seen.pop("as drawn") is True and seen.pop("mended") is True and set(seen.values()) == {False}, f"{what}: {cell} matches its schematic, and does not with a fault in it: {seen}")


def skywater(m, work, platform):
    lib(m, "sky")
    m("layout_tech_set", library="sky", tech="sky130")
    made = []
    for kind in ("nmos", "pmos", "sky130_fd_pr__pfet_01v8_hvt"):
        for wf, l, ng in ((420, 150, 1), (1000, 150, 1), (420, 150, 3), (5000, 500, 4), (3000, 150, 16), (1000, 4000, 1)):
            made.append(m("layout_pcell_mos", library="sky", type=kind, w=wf * ng, l=l, ng=ng))
    for kind in ("nmos", "pmos"):
        made += [m("layout_pcell_pair", library="sky", type=kind, w=40000, l=500, ng=8, rows=rows) for rows in (1, 2)]
        made.append(m("layout_pcell_mirror", library="sky", type=kind, finger_w=1000, l=500, ng=[2, 4]))
    made += [m("layout_pcell_tap", library="sky", type=kind) for kind in ("ptap", "ntap")] + [m("layout_pcell_cap", library="sky", w=w, l=w) for w in (2000, 20000)]
    m("cell_create", library="sky", cell="all")
    m("view_create", library="sky", cell="all", view="layout", type="layout")
    x, ringed = 0, []

    def beside(cell):
        nonlocal x
        b = m("layout_info", library="sky", cell=cell, view="layout")["box"]
        x0, x1 = (b[0], b[2]) if isinstance(b, list) else (b["x0"], b["x1"])
        at = m("layout_instance_add", library="sky", cell="all", master=cell, at=[round(x - x0 * 1000) // 5 * 5, 0])
        x += round((x1 - x0) * 1000) + 6000
        return at
    for cell in made:
        at = beside(cell)
        if cell in made[1:12:6]:
            ringed.append(at)
    for at, kind in zip(ringed, ("ptap", "ntap")):
        m("layout_guard_ring", library="sky", cell="all", type=kind, instances=[at])
    m("kit_install", kit="sky130hd")
    cdl, text, cells = (platform / "cdl/sky130hd.cdl").read_text().replace("\n+", " "), "", ["inv_1", "nand2_1", "a21oi_1", "xor2_1", "mux2_1", "o221a_1", "lpflow_lsbuf_lh_isowell_tap_1"]  # the last with p-devices in two wells
    um = lambda v: f"{float(v[:-1]) / 1e6 if v.endswith('u') else float(v):g}u"  # noqa: E731  (1.0, or 1000000u)
    for cell in cells:
        ports, body = re.search(rf"(?ms)^\.SUBCKT sky130_fd_sc_hd__{cell} (.*?)\n(.*?)^\.ENDS", cdl).groups()
        text += f".subckt {cell} {ports}\n"
        for f in (line.split() for line in body.splitlines() if line.startswith("M")):
            p = dict(x.split("=") for x in f[6:] if "=" in x)
            text += f"{' '.join(f[:5])} sky130_fd_pr__{f[5]} w={um(p['w'])} l={um(p['l'])}\n"
        text += ".ends\n"
    (work / "sky.sp").write_text(text)
    m("netlist_import", file=str(work / "sky.sp"), library="sky")
    joined = []
    for cell in cells:
        m("layout_generate", library="sky", cell=cell)
        joined.append(m("layout_route", library="sky", cell=cell)["clean"])
        beside(cell)
    check(all(joined), f"{len(cells)} of its cells, from its own netlists, laid out and routed on li1 and up")
    check(all(m("verify_lvs", library="sky", cell=cell).get("matched") for cell in cells), "each is its schematic by SkyWater's LVS deck")
    ext = m("verify_extract", run=m("verify_lvs", library="sky", cell="a21oi_1")["run"], resistance=True, coupling=True)
    mos = [x for x in ext["netlist"].splitlines() if "fet_01v8" in x]
    check(ext["devices"] == 6 and len(mos) == 6 and all(re.search(r" w=(0\.65|1) l=0\.15 .*as=0\.\d+ ad=0\.\d+ ps=[0-9.]+ pd=", x) for x in mos) and ext["resistors"] > 30 and 0.5 < ext["coupling_ff"] < 20,
          f"a21oi_1 extracted on SkyWater: six transistors with their diffusions, {ext['resistors']} resistors, {ext['total_ff']:.2f} fF to ground and {ext['coupling_ff']:.2f} between nets, as {mos[0] if mos else mos}")
    sky_timing(m, work, platform)
    faults(m, "sky", "a21oi_1", "SkyWater's LVS deck", {"w": "0.8u"})
    faults(m, "sky", "inv_1", "SkyWater's LVS deck", {"m": "2"})
    d = m("verify_drc", library="sky", cell="all")
    check(d.get("clean") is True, f"those, and {len(made)} devices of every kind and two guard rings: clean under SkyWater's deck "
          f"{'' if d.get('clean') else d.get('error') or [(c['rule'], c['count']) for c in m('verify_markers', run=d['run'])['rules']]}")


def sky_timing(m, work, platform):
    """SkyWater's published transistor models, in the kit's library: its cells' delays, from their schematics and their layouts, against its own Liberty"""
    root = Path(__file__).resolve().parent.parent / "datasets"
    models, osdi = root / "pdk/sky130_fd_pr", root / "osdi"
    if not (models / "cells/nfet_01v8_lvt").exists() or not (osdi / "bsim4.osdi").exists():
        print("  (left out: SkyWater's models are not in datasets/pdk/sky130_fd_pr, or bsim4.osdi not in datasets/osdi)")
        return
    bare = m("kit_install", kit="sky130hd")
    refused = m.refused("kit_install", kit="sky130hd", models=str(work), osdi=str(osdi))
    check("github.com/google/skywater" in bare["note"] and "lod.spice, which is not there" in refused, f"without its models, where to get them; and the wrong folder said to be so: {refused}")
    made = m("kit_install", kit="sky130hd", models=str(models), osdi=str(osdi))
    again = m("kit_install", kit="sky130hd")
    lib_file = made["models"][1]["file"]
    check(made["models"] == again["models"] and "note" not in again and Path(lib_file).is_relative_to(work), f"with them, remembered the next time: {[Path(x['file']).name for x in again['models']]}")
    text = (platform / "lib/sky130_fd_sc_hd__tt_025C_1v80.lib").read_text()
    numbers = lambda t: [float(x) for x in re.findall(r"[-+0-9.eE]+", t)]  # noqa: E731

    def liberty(cell, pin, what, slew, load):  # the table's value at two of its indices
        block = text[text.index(f'cell ("sky130_fd_sc_hd__{cell}")'):].split("\n    cell (")[0]
        arc = next(a for a in block.split("timing ()")[1:] if re.search(rf'related_pin : "{pin}"', a))
        i1, i2, values = re.search(rf'{what} \([^)]*\) {{\s*index_1\("([^"]*)"\);\s*index_2\("([^"]*)"\);\s*values\((.*?)\);', arc, re.S).groups()
        i1, i2, values = numbers(i1), numbers(i2), numbers(values)
        return i1[slew], i2[load], values[slew * len(i2) + load]

    worst, seen = {"schematic": 0, "laidout": 0}, []
    for cell, others in (("inv_1", {}), ("nand2_1", {"B": "vdd"})):
        slew, load, _ = liberty(cell, "A", "cell_rise", 2, 3)
        run = m("verify_lvs", library="sky", cell=cell)["run"]
        m("verify_extract", run=run)
        tb = dict(library="sky", cell=f"tb_{cell}")
        m("cell_create", **tb)
        m("view_create", **tb, view="schematic", type="schematic")
        m3_gate.place(m, "sky", tb["cell"], "VDD", "analogLib", "vdc", -1500, 0, {"PLUS": "vdd", "MINUS": "gnd!"}, {"vdc": "1.8"})
        edge = f"{slew / 0.6:.6g}n"  # 20 to 80 % of a straight one
        for k, (a, y, v1, v2) in enumerate((("up", "falls", "0", "1.8"), ("down", "rises", "1.8", "0"))):  # one copy for each edge
            m3_gate.place(m, "sky", tb["cell"], f"X{k}", "sky", cell, 0, 3000 * k, {"A": a, "Y": y, "VPWR": "vdd", "VPB": "vdd", "VGND": "gnd!", "VNB": "gnd!", **others})
            m3_gate.place(m, "sky", tb["cell"], f"VIN{k}", "analogLib", "vpulse", -2500, 3000 * k, {"PLUS": a, "MINUS": "gnd!"}, {"v1": v1, "v2": v2, "td": "0.5n", "tr": edge, "tf": edge, "pw": "5n", "per": "20n"})
            m3_gate.place(m, "sky", tb["cell"], f"CL{k}", "analogLib", "cap", 2500, 3000 * k, {"PLUS": y, "MINUS": "gnd!"}, {"c": f"{load}p"})
        for view, first in (("schematic", None), ("laidout", "extracted")):
            if first:
                m("config_set", **tb, view=view, top=f"sky/{tb['cell']}/schematic", viewList=[first, "schematic", "spice"])
            got = m("simulate", **tb, view=view, cards=[".tran 1p 3n", ".temp 25"])["run"]
            for what, a, y in (("cell_fall", "up", "falls"), ("cell_rise", "down", "rises")):
                ps, theirs = m("wave_eval", run=got, expression=f"delay(VT({a}), 0.9, VT({y}), 0.9)") * 1e12, liberty(cell, "A", what, 2, 3)[2] * 1e3
                worst[view] = max(worst[view], abs(ps / theirs - 1))
                seen.append(f"{cell} {what[5:]} {view} {ps:.1f} (Liberty {theirs:.1f})")
    check(worst["laidout"] < 0.08 and worst["schematic"] < 0.15, f"delays in ps against SkyWater's Liberty, 25 C, 1.8 V: {'; '.join(seen)}")

    # what a schematic takes for granted of a transistor, its diffusions and how near their ends are, is what is drawn for it
    (work / "fingers.sp").write_text(".subckt fingers d3 d4 g s b\nx3 d3 g s b sky130_fd_pr__nfet_01v8 w=3u l=0.15u ng=3\nx4 d4 g s b sky130_fd_pr__nfet_01v8_lvt w=4u l=0.5u ng=4\n.ends\n")
    m("netlist_import", file=str(work / "fingers.sp"), library="sky")
    m("layout_generate", library="sky", cell="fingers")
    m("layout_route", library="sky", cell="fingers")
    lvs = m("verify_lvs", library="sky", cell="fingers")
    lines = [m("verify_extract", run=lvs["run"])["netlist"] if lvs.get("matched") else "", m("netlist", library="sky", cell="fingers", view="schematic")]
    val = lambda t: eval(t.strip("{}"))  # noqa: E731  (the kit's own arithmetic)
    sizes = [{re.search(r"nf=(\d)", x)[1]: {k: val(v) for k, v in re.findall(r" ([a-z]+)=(\{[^}]*\}|\S+)", x)} for x in t.splitlines() if "fet_01v8" in x} for t in lines]
    off = [(n, k, v, sizes[1][n][k]) for n in sizes[0] for k, v in sizes[0][n].items() if abs(v / sizes[1][n][k] - 1) > 0.03]
    check(set(sizes[0]) == set(sizes[1]) == {"3", "4"} and len(sizes[0]["3"]) >= 11 and not off, f"three and four fingers, as a schematic has them and as drawn: {sizes[0].get('4')} {off}")

    # every device at every section of the kit's library, a capacitor of 10 x 10 um among them
    names = re.findall(r"(?m)^\.lib (\w+)$", Path(lib_file).read_text())[1:]
    tb = dict(library="sky", cell="tb_corners")
    m("cell_create", **tb)
    m("view_create", **tb, view="schematic", type="schematic")
    place = lambda *a: m3_gate.place(m, "sky", "tb_corners", *a)  # noqa: E731
    for k, (dev, v) in enumerate((("nfet_01v8", "1.8"), ("nfet_01v8_lvt", "1.8"), ("pfet_01v8", "-1.8"), ("pfet_01v8_hvt", "-1.8"))):
        place(f"X{k}", "sky130", f"sky130_fd_pr__{dev}", 3000 * k, 0, {"D": f"d{k}", "G": f"d{k}", "S": "gnd!", "B": "gnd!"}, {"w": "2u", "l": "0.15u", "ng": "2"})
        place(f"V{k}", "analogLib", "vdc", 3000 * k, 1500, {"PLUS": f"d{k}", "MINUS": "gnd!"}, {"vdc": v})
    place("X9", "sky130", "sky130_fd_pr__cap_mim_m3_1", 0, 3000, {"PLUS": "c", "MINUS": "gnd!"}, {"w": "10u", "l": "10u"})
    place("V9", "analogLib", "vpulse", 1500, 3000, {"PLUS": "c", "MINUS": "gnd!"}, {"v1": "0", "v2": "1", "td": "0.1n", "tr": "1n", "tf": "1n", "pw": "5n", "per": "20n"})
    at = dict(library="sky", cell="tb_corners", view="maestro")
    m("view_create", **at, type="maestro")
    m("ade_setup_set", **at, setup={"tests": [{"name": "t", "design": "sky/tb_corners/schematic", "analyses": [{"type": "tran", "step": "10p", "stop": "1n"}]}], "temperature": "25",
                                    "corners": [{"name": n, "models": [{"file": lib_file, "section": n}]} for n in names[1:]],
                                    "outputs": [{"name": f"i{k}", "test": "t", "expression": f"1e6*value(IT(V{k}), 0)"} for k in range(4)] + [{"name": "c", "test": "t", "expression": "1e6*value(IT(V9), 0.6n)"}]})
    amps, ff = {}, {}
    for p in m("ade_run", **at)["points"]:
        got = {n: abs(o["value"]) for n, o in p["outputs"].items()}
        name = names[0] if p["corner"] not in names else p["corner"]
        amps[name], ff[name] = [got[f"i{k}"] for k in range(4)], got["c"]
    check(names == ["tt", "ff", "ss", "sf", "fs", "ll", "hh"] and all(amps["ss"][k] < amps["tt"][k] < amps["ff"][k] for k in range(4)) and amps["sf"][0] > amps["fs"][0] and amps["sf"][2] < amps["fs"][2] and amps["ll"] == amps["tt"]
          and abs(ff["tt"] - 207.6) < 1 and abs(ff["ll"] - 179) < 1 and abs(ff["hh"] - 237.1) < 1,
          f"its sections: uA of each device, on: {', '.join(f'{n} ' + '/'.join(f'{x:.0f}' for x in v) for n, v in amps.items())}; the capacitor {ff['ll']:.1f}, {ff['tt']:.1f}, {ff['hh']:.1f} fF")


def both_ways(m, work):
    """One layout on SG13G2, extracted from IHP's LVS and from the one made for a kit with no deck: the same wiring"""
    m("kit_create", kit="sg13-bare", extends="ihp-sg13g2")
    m("kit_set", kit="sg13-bare", path=["layout", "process"], value="sg13bare")
    r = m("kit_set", kit="sg13-bare", path=["checks", "lvs", "deck"], value="")
    for name, line in {"sg13_lv_nmos": "[|D] [|G] [|S] [|B]", "sg13_lv_pmos": "[|D] [|G] [|S] [|B]", "rhigh": "[|PLUS] [|MINUS]", "cap_cmim": "[|PLUS] [|MINUS]"}.items():
        r = m("kit_set", kit="sg13-bare", path=["devices", "cells", name, "netlist"], value={"prefix": "X", "template": f"{line} {name} w=[@w] l=[@l]"})
    check(r["ok"], f"SG13G2 as a kit with no LVS deck {r['problems']}")
    m("kit_install", kit="sg13-bare")
    mos = [("m1", "x", "inn", "tail", "vss", "n", "4u", 4), ("m2", "y", "inp", "tail", "vss", "n", "4u", 4), ("m3", "x", "x", "vdd", "vdd", "p", "8u", 4), ("m4", "y", "x", "vdd", "vdd", "p", "8u", 4),
           ("m5", "tail", "ib", "vss", "vss", "n", "8u", 4), ("m6", "ib", "ib", "vss", "vss", "n", "4u", 2)]
    (work / "two.sp").write_text(".subckt amp inp inn ib y vdd vss\n" + "".join(f"{n} {d} {g} {s} {b} sg13_lv_{k}mos w={w} l=0.5u ng={ng}\n" for n, d, g, s, b, k, w, ng in mos) +
                                 "xc y tail cap_cmim w=6u l=6u\nxr vdd ib rhigh w=0.5u l=8u\n.ends\n.subckt twice a b ib y vdd vss\nx1 a b ib z vdd vss amp\nx2 z b ib y vdd vss amp\n.ends\n")
    got = {}
    for tech in ("sg13g2", "sg13bare"):
        lib(m, "in_" + tech)
        m("layout_tech_set", library="in_" + tech, tech=tech)
        m("netlist_import", file=str(work / "two.sp"), library="in_" + tech)
        m("constraint_add", library="in_" + tech, cell="amp", view="schematic", type="matched_pair", instances=["m1", "m2"])
        m("constraint_add", library="in_" + tech, cell="amp", view="schematic", type="current_mirror", instances=["m6", "m5"])
        for cell in ("amp", "twice"):
            at = dict(library="in_" + tech, cell=cell)
            m("layout_generate", **at)
            clean = m("layout_route", **at)["clean"]
            lvs = m("verify_lvs", **at)
            got[tech, cell] = (clean, m("verify_extract", run=lvs["run"], to="cc", coupling=True), m("verify_extract", run=lvs["run"], to="rc", resistance=True)) if lvs.get("matched") else (clean, lvs, lvs)
    for cell in ("amp", "twice"):
        (clean, cc, rc), (bare_clean, bare_cc, bare_rc) = got["sg13g2", cell], got["sg13bare", cell]
        per = lambda x: {n["name"]: round(n["c_ff"], 9) for n in x.get("nets", [])}  # noqa: E731
        pairs = lambda x: {frozenset((c["a"], c["b"])): round(c["c_ff"], 9) for c in x.get("couplings", [])}  # noqa: E731
        check(clean and bare_clean and len(per(cc)) > 5 and per(cc) == per(bare_cc) and per(rc) == per(bare_rc) and len(pairs(cc)) > 5 and pairs(cc) == pairs(bare_cc),
              f"{cell}, {'its matched pair, mirror, resistor and capacitor' if cell == 'amp' else 'two of it'}: {rc.get('total_ff', 0):.2f} fF of wiring to ground, or {cc.get('coupling_ff', 0):.2f} of it between nets, the same "
              f"from IHP's LVS deck and from none, net by net {cc.get('error', '')} {bare_cc.get('error', '')}")


def lib(m, name):
    m("library_create", library=name, path=name + ".oalib")
    return name


def rect(m, library, cell, layer, x0, y0, x1, y1):
    m("layout_shape_add", library=library, cell=cell, layer=layer, kind="rect", points=[[round(x0 * UM), round(y0 * UM)], [round(x1 * UM), round(y1 * UM)]])


def via(cut=.4, low=.05, cap=.15, up=.1):
    """One cut in enough of both metals; low, cap and up are how far they go beyond it"""
    return [("Via1", 0, 0, cut, cut), ("Metal1", -cap, -low, 3, cut + .1), ("Metal2", -up, -up, 3, cut + .15)]


def flat(shapes):
    for s in shapes:
        yield from (s if isinstance(s, list) else [s])


def at(marker):
    return min(p[0] for p in marker["points"])  # microns


if __name__ == "__main__":
    sys.exit(main())
