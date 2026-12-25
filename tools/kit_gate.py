#!/usr/bin/env python3
"""A process that exists nowhere, from nothing to a checked layout, through openvlsi-mcp alone (docs/kits.md).

    python3 tools/kit_gate.py --mcp build/openvlsi-mcp [--keep DIR]

1. A kit made and filled in value by value: what kit_check says on the way, and what a kit built in refuses.
2. Every kind of design rule: a shape that just keeps it and one that just breaks it, side by side under the check made from the kit.
3. A block drawn by hand, three of it generated into a cell and routed: joined, and clean under those rules.
4. A kit that extends SG13G2 with one rule changed.
KLayout does the checking; without it the gate is skipped (exit code 77).
"""
import argparse
import json
import os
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
    check(differ == ["Metal2"] and whole["layout"]["layers"] == base["layout"]["layers"] and whole["digital"] == base["digital"], "all else is SG13G2's")
    check("sg13-ours" in m("layout_tech_get") and "sg13g2" in m("layout_tech_get"), "both are there to attach")
    (work / "kits/sg13-ours/kit.json").write_text('{"extends": "ihp-sg13g2",\n "layout": {,}}')
    r = m("kit_check", kit="sg13-ours")
    check(not r["ok"] and "line 2" in r["problems"][0], f"a file that is not JSON says where: {r['problems']}")

    print(f"\nPASSED: {m3_gate.G_PASS} of {m3_gate.G_PASS + len(m3_gate.G_FAIL)}")
    return 1 if m3_gate.G_FAIL else 0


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
