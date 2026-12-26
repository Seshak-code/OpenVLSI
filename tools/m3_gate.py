#!/usr/bin/env python3
"""The M3 gate (docs/rebuild.md): layout through openvlsi-mcp alone, against the PDK's own decks.

    python3 tools/m3_gate.py --mcp build/openvlsi-mcp --pdk <ihp-sg13g2> --osdi <psp103.osdi> [--platform ~/eda/orfs/flow/platforms/ihp-sg13g2] [--klayout ~/eda/bin/klayout] [--keep DIR]

Steps:
1. The transistor and tie generators over a sweep of sizes: clean under IHP's maximal DRC deck.
2. An inverter: schematic, layout generated from it, routed by commands; connectivity reports what remains until nothing does;
   the routed layout is clean under the DRC deck and matches its schematic under IHP's LVS deck.
3. A deliberate short and an open are seen: by the connectivity check and by LVS.
Density rules are off: they judge a whole chip with its fill, not one cell. Latch-up rules are on for the inverter.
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
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "m3_gate", "version": "1"}})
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

    def refused(self, tool, **args):
        try:
            self(tool, **args)
            return ""
        except RuntimeError as e:
            return str(e)


def run_drc(klayout, platform, gds, work, latch_up=True):
    report = os.path.join(work, os.path.basename(gds) + ".lyrdb")
    out = subprocess.run([klayout, "-b", "-rd", "in_gds=" + gds, "-rd", "report_file=" + report, "-rd", "densityRules=false", "-rd", "latchUpRules=" + ("true" if latch_up else "false"),
                          "-r", os.path.join(platform, "drc", "sg13g2_maximal.lydrc")], capture_output=True, text=True)
    log = out.stdout + out.stderr
    if "Number of DRC errors" not in log:
        raise RuntimeError("the DRC deck did not finish:\n" + log[-2000:])
    rules = {}
    for item in re.findall(r"<category>'?([^<']+)'?</category>", open(report).read()):
        rules[item] = rules.get(item, 0) + 1
    total = int(re.search(r"Number of DRC errors:\s*(\d+)", log).group(1))
    return total, rules, report


def run_lvs(klayout, platform, gds, cdl, top, work):
    deck_dir = os.path.join(platform, "lvs")
    deck = os.path.join(work, "lvs.lvs")
    text = open(os.path.join(deck_dir, "sg13g2.lvs")).read()
    text = text.replace("# %include rule_decks/", "# %include " + os.path.join(deck_dir, "rule_decks") + "/")
    open(deck, "w").write(text)
    out = subprocess.run([klayout, "-b", "-rd", "input=" + gds, "-rd", "schematic=" + cdl, "-rd", "topcell=" + top, "-rd", "report=" + os.path.join(work, top + ".lvsdb"),
                          "-rd", "target_netlist=" + os.path.join(work, top + "_extracted.cir"), "-rd", "run_mode=deep", "-r", deck], capture_output=True, text=True,
                         env=dict(os.environ, PATH=os.path.dirname(klayout) + os.pathsep + os.environ["PATH"]))  # the deck logs memory with pmap: a shim lies beside klayout
    log = out.stdout + out.stderr
    if "Netlists" not in log:
        raise RuntimeError("the LVS deck did not finish:\n" + log[-2000:])
    return "Netlists match" in log, log


SWEEP = [
    ("nmos", 300, 130, 1), ("nmos", 740, 130, 1), ("nmos", 1000, 130, 1), ("nmos", 1000, 500, 1), ("nmos", 5000, 1000, 1), ("nmos", 2000, 130, 2),
    ("nmos", 1320, 130, 3), ("nmos", 4000, 200, 4), ("nmos", 3000, 300, 5), ("pmos", 300, 130, 1), ("pmos", 1120, 130, 1), ("pmos", 2000, 130, 1),
    ("pmos", 2000, 130, 2), ("pmos", 6000, 350, 4), ("pmos", 3000, 300, 5),
]


PAIRS = [("nmos", 4000, 130, 4), ("nmos", 4000, 500, 4), ("pmos", 8000, 130, 4), ("pmos", 16000, 300, 8)]
QUADS = [("nmos", 4000, 500, 4), ("pmos", 4000, 500, 4), ("nmos", 8000, 130, 8), ("pmos", 10000, 1000, 8), ("nmos", 32000, 350, 16)]  # in two rows
MIRRORS = [("nmos", 300, 130, [2, 4]), ("nmos", 2000, 500, [2, 4, 4]), ("pmos", 1000, 130, [4, 4]), ("pmos", 1500, 2000, [2, 8, 4, 12])]
RESISTORS = [(kind, w, l) for kind in ("rsil", "rppd", "rhigh") for w, l in ((500, 500), (500, 2000), (845, 505), (1000, 1000), (2000, 10000))]


def step_sweep(m, a, work):
    print("Generators against the DRC deck", flush=True)
    m("library_create", library="sweep", path=os.path.join(work, "sweep.oalib"))
    m("layout_tech_set", library="sweep", tech="sg13g2")
    m("cell_create", library="sweep", cell="top")
    m("view_create", library="sweep", cell="top", view="layout", type="layout")
    x = 0
    for t in ("ptap", "ntap"):
        m("layout_instance_add", library="sweep", cell="top", master=m("layout_pcell_tap", library="sweep", type=t), at=[x, 0])
        x += 3000
    y = 0
    for k, (t, w, l, ng) in enumerate(SWEEP):
        name = m("layout_pcell_mos", library="sweep", type=t, w=w, l=l, ng=ng)
        m("layout_instance_add", library="sweep", cell="top", master=name, at=[(k % 5) * 12000, 3000 + (k // 5) * 12000])
    for k, (t, w, l) in enumerate(RESISTORS):
        name = m("layout_pcell_res", library="sweep", type=t, w=w, l=l)
        m("layout_instance_add", library="sweep", cell="top", master=name, at=[k * 5000, 45000])
    for k, (w, l) in enumerate(((1640, 1640), (2105, 1645), (7000, 7000), (10000, 3000))):
        m("layout_instance_add", library="sweep", cell="top", master=m("layout_pcell_cap", library="sweep", w=w, l=l), at=[k * 15000, 60000])
    # A guard ring around each kind of transistor, at its default distance
    for k, (tie, kind, size) in enumerate((("ptap", "nmos", dict(w=1000, l=130, ng=1)), ("ntap", "pmos", dict(w=2000, l=130, ng=2)), ("ptap", "nmos", dict(w=5000, l=1000, ng=1)))):
        i = m("layout_instance_add", library="sweep", cell="top", master=m("layout_pcell_mos", library="sweep", type=kind, **size), at=[k * 20000, 90000])
        m("layout_guard_ring", library="sweep", cell="top", type=tie, instances=[i])
    for k, (t, w, l, ng) in enumerate(PAIRS):
        m("layout_instance_add", library="sweep", cell="top", master=m("layout_pcell_pair", library="sweep", type=t, w=w, l=l, ng=ng), at=[k * 25000, 110000])
    for k, (t, w, l, ng) in enumerate(QUADS):
        m("layout_instance_add", library="sweep", cell="top", master=m("layout_pcell_pair", library="sweep", type=t, w=w, l=l, ng=ng, rows=2), at=[k * 25000, 155000])
    for k, (t, w, l, ng) in enumerate(MIRRORS):
        m("layout_instance_add", library="sweep", cell="top", master=m("layout_pcell_mirror", library="sweep", type=t, finger_w=w, l=l, ng=ng), at=[k * 25000, 130000])
    gds = os.path.join(work, "sweep.gds")
    m("layout_export_gds", library="sweep", cell="top", file=gds)
    total, rules, report = run_drc(a.klayout, a.platform, gds, work, latch_up=False)  # ties are placement's, in the inverter below
    check(total == 0, f"{len(SWEEP)} transistor sizes, {len(RESISTORS)} poly resistors, 4 MIM capacitors, both ties, 3 guarded transistors, {len(PAIRS)} matched pairs, {len(QUADS)} in two rows and {len(MIRRORS)} current mirrors: {total} DRC errors" + (f" ({rules}; {report})" if total else ""))
    check("below the process" in m.refused("layout_pcell_res", library="sweep", type="rsil", w=400, l=1000) and "rsil, rppd, rhigh" in m.refused("layout_pcell_res", library="sweep", type="rpoly", w=500, l=1000),
          "a resistor narrower than 500 nm, or of no such kind, is refused")
    check("below the process" in m.refused("layout_pcell_mos", library="sweep", type="nmos", w=1000, l=100), "a gate below 130 nm is refused")
    check("narrower" in m.refused("layout_pcell_mos", library="sweep", type="nmos", w=200, l=130), "a finger narrower than its contact is refused")
    check("fours" in m.refused("layout_pcell_pair", library="sweep", type="nmos", w=4000, l=130, ng=2) and "narrow" in m.refused("layout_pcell_pair", library="sweep", type="nmos", w=2000, l=130, ng=4),
          "a matched pair of two fingers each, or of fingers too narrow for its drains' rails, is refused")
    check("grid" in m.refused("layout_pcell_mos", library="sweep", type="nmos", w=1003, l=130), "an off-grid width is refused")


def connectivity(m, cell="inv", lib="design"):
    return m("layout_connectivity", library=lib, cell=cell)


def schematic(m):
    m("library_create", library="design", path="design.oalib")
    m("layout_tech_set", library="design", tech="sg13g2")
    m("cell_create", library="design", cell="inv")
    m("view_create", library="design", cell="inv", view="schematic", type="schematic")
    masters = {"MN": ("sg13_lv_nmos", 0, 0, {"w": "1u", "l": "0.13u"}), "MP": ("sg13_lv_pmos", 0, 500, {"w": "2u", "l": "0.13u"})}
    nets = {"MN": {"D": "out", "G": "in", "S": "vss", "B": "vss"}, "MP": {"D": "out", "G": "in", "S": "vdd", "B": "vdd"}}
    pins = {"D": (0, 100), "G": (-100, 0), "S": (0, -100), "B": (100, 0)}
    for name, (master, x, y, params) in masters.items():
        m("instance_add", library="design", cell="inv", view="schematic", master_library="sg13g2", master_cell=master, name=name, x=x, y=y, params=params)
        for pin, net in nets[name].items():
            m("label_add", library="design", cell="inv", view="schematic", name=net, x=x + pins[pin][0], y=y + pins[pin][1])
    for k, (pin, d) in enumerate([("in", "input"), ("out", "output"), ("vdd", "inputOutput"), ("vss", "inputOutput")]):
        m("pin_add", library="design", cell="inv", view="schematic", name=pin, direction=d, x=-2000, y=1000 - 300 * k)


def bounds(points):
    xs = [p[0] for p in points]
    ys = [p[1] for p in points]
    return min(xs), min(ys), max(xs), max(ys)


def route(m):
    """The inverter by hand, as a person would at the keyboard: gates on Metal1, the rest on Metal2 over vias."""
    lib = dict(library="design", cell="inv")
    objects = m("layout_objects_get", **lib)
    inst = {i["cell"]: i for i in objects["instances"]}
    term = lambda master: json.loads(m("prop_get", library="design", cell=master, view="layout", key="terminals")) if isinstance(m("prop_get", library="design", cell=master, view="layout", key="terminals"), str) else m("prop_get", library="design", cell=master, view="layout", key="terminals")
    nmos = next(i for c, i in inst.items() if c.startswith("nmos"))
    pmos = next(i for c, i in inst.items() if c.startswith("pmos"))
    ptap, ntap = inst["ptap"], inst["ntap"]

    def rect(i, name):
        r = term(i["cell"])[name][0]
        return r[1] + i["at"][0], r[2] + i["at"][1], r[3] + i["at"][0], r[4] + i["at"][1]

    def metal(layer, x0, y0, x1, y1):
        return m("layout_shape_add", **lib, layer=layer, kind="rect", points=[[x0, y0], [x1, y1]])

    def via(x, y):
        m("layout_via_add", **lib, **{"from": "Metal1"}, at=[x, y])

    def centre(r):
        return (r[0] + r[2]) // 2 // 5 * 5, (r[1] + r[3]) // 2 // 5 * 5

    # Each pin next to where its net arrives: move its three shapes together
    def move_pin(name, x, y):
        shapes = objects["shapes"]
        text = next(s for s in shapes if s["kind"] == "text" and s["text"] == name)
        tx, ty = text["points"][0]
        ids = [s["id"] for s in shapes if s["kind"] == "polygon" and bounds(s["points"])[0] <= tx <= bounds(s["points"])[2] and bounds(s["points"])[1] <= ty <= bounds(s["points"])[3]] + [text["id"]]
        m("layout_objects_move", **lib, shapes=ids, dx=x - tx, dy=y - ty)

    gn, gp, dn, dp, sn, sp = rect(nmos, "G"), rect(pmos, "G"), rect(nmos, "D"), rect(pmos, "D"), rect(nmos, "S"), rect(pmos, "S")
    tn, tp = rect(ptap, "B"), rect(ntap, "B")

    # in: both gates, left along their own rows on Metal1, then up a Metal1 column
    column = -600
    metal("Metal1", column - 130, gn[1], gn[0] + 10, gn[3])
    metal("Metal1", column - 130, gp[1], gp[0] + 10, gp[3])
    metal("Metal1", column - 130, gn[1], column + 130, gp[3])
    move_pin("in", column, centre(gn)[1])

    # out: the two drains on Metal2, then left to the pin on Metal2
    xd = centre(dn)[0]
    yn, yp = dn[3] - 145, dp[1] + 145
    via(xd, yn)
    via(xd, yp)
    metal("Metal2", xd - 100, yn - 145, xd + 100, yp + 145)
    ymid = (gn[3] + gp[1]) // 2 // 5 * 5
    metal("Metal2", -1300, ymid - 100, xd + 100, ymid + 100)
    move_pin("out", -1300, ymid)
    via(-1300, ymid)

    # vss and vdd: rails on Metal2 from source to tie, out to the left, on the far side of the drains' stub
    rail = sn[1] + 145
    via(centre(sn)[0], rail)
    metal("Metal2", -1300, rail - 100, tn[2] + 40, rail + 100)
    metal("Metal1", tn[0], rail - 130, tn[2], tn[1] + 40)  # the tie's Metal1 down to the rail
    via(centre(tn)[0], rail)
    move_pin("vss", -1300, rail)
    via(-1300, rail)

    rail = sp[3] - 145
    via(centre(sp)[0], rail)
    metal("Metal2", -1300, rail - 100, tp[2] + 40, rail + 100)
    metal("Metal1", tp[0], tp[3] - 40, tp[2], rail + 130)
    via(centre(tp)[0], rail)
    move_pin("vdd", -1300, rail)
    via(-1300, rail)


CDL = """.SUBCKT inv in out vdd vss
MN out in vss vss sg13_lv_nmos w=1u l=130n ng=1
MP out in vdd vdd sg13_lv_pmos w=2u l=130n ng=1
.ENDS
"""


def step_inverter(m, a, work):
    print("An inverter, from schematic to a layout that passes DRC and LVS", flush=True)
    schematic(m)
    gen = m("layout_generate", library="design", cell="inv")
    check(gen["devices"] == 2 and gen["pins"] == 4 and gen["instances"] == 4, "layout_generate: two devices, two ties, four pins")
    before = connectivity(m)
    open_nets = sorted(n["net"] for n in before["nets"] if n["groups"] > 1)
    check(open_nets == ["in", "out", "vdd", "vss"] and not before["shorts"], "before routing, every net is flight lines: " + ", ".join(open_nets))
    route(m)
    after = connectivity(m)
    still = [(n["net"], n["groups"]) for n in after["nets"] if n["groups"] > 1]
    check(after["clean"], f"routed: connectivity is clean (open {still}, shorts {after['shorts']})")

    gds = os.path.join(work, "inv.gds")
    cdl = os.path.join(work, "inv.cdl")
    open(cdl, "w").write(CDL)
    m("layout_export_gds", library="design", cell="inv", file=gds)
    total, rules, report = run_drc(a.klayout, a.platform, gds, work)
    check(total == 0, f"IHP's DRC deck: {total} errors" + (f" ({rules}; {report})" if total else ""))
    matched, log = run_lvs(a.klayout, a.platform, gds, cdl, "inv", work)
    check(matched, "IHP's LVS deck: the layout matches its schematic" + ("" if matched else "\n" + log[-1500:]))

    print("The same through the Verify stage's commands", flush=True)
    drc = m("verify_drc", library="design", cell="inv")
    check(drc.get("clean") is True and drc["violations"] == 0, f"verify_drc: clean ({drc.get('error', '')})")
    lvs = m("verify_lvs", library="design", cell="inv")
    matched_lvs = lvs
    check(lvs.get("matched") is True and lvs["devices_layout"] == lvs["devices_schematic"] == 2, f"verify_lvs: matched, two devices a side ({lvs.get('error', '')}, {lvs.get('devices_layout')}, {lvs.get('devices_schematic')})")
    # A Metal1 rectangle 100 nm from the left of the in pin's column, where the spacing rule says 180
    objects = m("layout_objects_get", library="design", cell="inv")
    text = next(s for s in objects["shapes"] if s["kind"] == "text" and s["text"] == "in")
    tx, ty = text["points"][0]
    m("layout_shape_add", library="design", cell="inv", layer="Metal1", kind="rect", points=[[tx - 130 - 100 - 400, ty - 200], [tx - 130 - 100, ty + 200]])
    bad = m("verify_drc", library="design", cell="inv")
    check(not bad["clean"] and bad["violations"] > 0, f"a Metal1 rectangle 100 nm from a wire is found: {bad.get('violations')} violations")
    markers = m("verify_markers", run=bad["run"])
    rules = [r["rule"] for r in markers["rules"]]
    check("M1.b" in rules, f"as M1.b, the spacing rule: {rules}")
    m1b = next(r for r in markers["rules"] if r["rule"] == "M1.b")
    xs = [p[0] for mk in m1b["markers"] for p in mk["points"]]
    ys = [p[1] for mk in m1b["markers"] for p in mk["points"]]
    gap_x = (tx - 130 - 100) / 1000
    check(any(abs(x - gap_x) < 0.15 for x in xs) and min(ys) <= (ty + 200) / 1000 and max(ys) >= (ty - 200) / 1000, f"and its marker is at the gap, x near {gap_x:.2f} um")
    worse = m("verify_lvs", library="design", cell="inv")
    check(worse.get("matched") is True, "that rectangle joins nothing, so LVS still matches")
    check(worse.get("erc_violations") == 0 and m("verify_erc", run=worse["run"])["clean"], f"and neither netlist breaks an electrical rule: {worse.get('erc_violations', worse.get('erc_error'))}")
    m("edit_undo", library="design")
    check(m("verify_drc", library="design", cell="inv")["clean"], "undo makes it clean again")

    print("A guard ring around it, and a chop", flush=True)
    lib = dict(library="design", cell="inv")
    objects = m("layout_objects_get", **lib)
    text = next(s for s in objects["shapes"] if s["kind"] == "text" and s["text"] == "vss")
    tx, ty = text["points"][0]
    guard = m("layout_guard_ring", **lib, type="ptap", net="vss", shapes=[s["id"] for s in objects["shapes"] if s["kind"] != "text"], instances=[i["id"] for i in objects["instances"]])
    open_ = [n["net"] for n in connectivity(m)["nets"] if n["groups"] > 1]
    check(open_ == ["vss"], f"a guard ring around the inverter is one more terminal of vss still to wire: {open_}")
    m("layout_shape_add", **lib, layer="Metal1", kind="rect", points=[[guard["box"][0] + 20, ty - 130], [tx, ty + 130]])
    ringed, lvs = m("verify_drc", **lib), m("verify_lvs", **lib)
    check(connectivity(m)["clean"] and ringed["clean"] and lvs["matched"] and lvs["erc_violations"] == 0,
          f"wired to vss on Metal1: connected, DRC clean ({ringed.get('violations')}), LVS matched ({lvs.get('error', '')}), no ERC finding")
    wire = m("layout_shape_add", **lib, layer="Metal3", kind="rect", points=[[0, 0], [10000, 400]])
    pieces = m("layout_chop", **lib, shapes=[wire], window=[4000, -100, 5000, 500])
    left = {s["id"]: bounds(s["points"]) for s in m("layout_objects_get", **lib)["shapes"]}
    check(sorted(left[p] for p in pieces) == [(0, 0, 4000, 400), (5000, 0, 10000, 400)] and wire not in left, "layout_chop cuts a wire in two")
    hole = m("layout_shape_add", **lib, layer="Metal3", kind="rect", points=[[0, 1000], [3000, 4000]])
    check(len(m("layout_chop", **lib, shapes=[hole], window=[1000, 2000, 2000, 3000])) == 4 and "does not touch" in m.refused("layout_chop", **lib, shapes=[pieces[0]], window=[90000, 0, 91000, 100]),
          "a window inside a rectangle leaves the four around it; one beside it is refused")
    for _ in range(6):
        m("edit_undo", library="design")
    check(m("layout_objects_get", **lib) == objects, "undone, the inverter is as it was")

    print("A short and an open are seen", flush=True)
    objects = m("layout_objects_get", library="design", cell="inv")
    outs = [s for s in objects["shapes"] if s["layer"] == 10 and s["datatype"] == 0]
    longest = max(outs, key=lambda s: bounds(s["points"])[2] - bounds(s["points"])[0] + bounds(s["points"])[3] - bounds(s["points"])[1])
    m("layout_objects_delete", library="design", cell="inv", shapes=[longest["id"]])
    broken = connectivity(m)
    opened = [n["net"] for n in broken["nets"] if n["groups"] > 1]
    check(len(opened) == 1, f"deleting a rail opens one net: {opened}")
    m("layout_export_gds", library="design", cell="inv", file=gds)
    matched, _ = run_lvs(a.klayout, a.platform, gds, cdl, "inv", work)
    check(not matched, "and LVS no longer matches")
    lvs = m("verify_lvs", library="design", cell="inv")
    check(lvs.get("matched") is False, "verify_lvs says so too")
    report = m("verify_lvs_report", run=lvs["run"])
    items = [it for c in report["circuits"] for it in c["items"]]
    vdd = next((it for it in items if it["kind"] == "net" and (it["schematic"] or "").lower() == "vdd"), None)
    check(vdd is not None and vdd["layout"] is None and sorted(c[1].split(".")[1] for c in vdd["connections"]) == ["B", "S"],
          f"verify_lvs_report: the schematic's vdd, at the PMOS's source and bulk, has no net in the layout: {vdd}")
    strays = [it for it in items if it["kind"] == "net" and it["schematic"] is None]
    joined = sorted(c[0].split(".")[1] for it in strays for c in it["connections"])
    check(joined == ["B", "S"] and all(len(it["connections"]) == 1 for it in strays),
          f"and in the layout the source and the bulk are each a net of their own: {[(it['layout'], it['connections']) for it in strays]}")
    pmos = next((it for it in items if it["kind"] == "device" and it["status"] != "match"), {})
    rail = bounds(longest["points"])
    check(pmos.get("class", "").endswith("pmos") and all(it["box"][1] * 1000 <= rail[3] and it["box"][3] * 1000 >= rail[1] for it in strays),
          f"the PMOS differs, and both stray nets reach the rail's height: {[it['box'] for it in strays]}, rail from y {rail[1] / 1000} to {rail[3] / 1000} um")
    markers = m("verify_markers", run=lvs["run"])
    groups = {r["rule"]: r for r in markers["rules"]}
    check({"nets only in the layout", "nets only in the schematic"} <= set(groups) and groups["nets only in the layout"]["count"] == 2,
          f"verify_markers groups LVS's differences: {sorted(groups)}")
    pmos_marker = groups.get("devices that differ", {}).get("markers", [{}])[0]
    check(pmos_marker.get("schematic_instance") == "MP" and len(pmos_marker.get("points", [])) == 2,
          f"the PMOS that differs is marked at its place in the layout and names its schematic instance, MP: {pmos_marker.get('schematic_instance')}")
    probe = next(mk for mk in groups["nets only in the schematic"]["markers"])
    check(probe["schematic_net"].lower() == "vdd" and probe["points"] == [], "its vdd marker names the schematic's net to cross-probe to, and has no place in the layout")
    erc = m("verify_erc", run=lvs["run"])
    found = {(v["rule"], v["side"]): v for r in erc["rules"] for v in r["violations"]}
    check(lvs.get("erc_violations") == 3 and set(found) == {("dangling", "layout"), ("floating_bulk", "layout"), ("supply_missing", "layout")},
          f"verify_erc: without the rail the layout has a source on nothing, a well with no tap and no power net; the schematic has nothing: {sorted(found)}")
    well = found.get(("floating_bulk", "layout"), {})
    check(well.get("boxes") == [pmos.get("box")], f"the well is marked at the PMOS: {well.get('boxes')} against {pmos.get('box')}")
    marked = groups.get("ERC: a well or substrate with no tap", {}).get("markers", [])
    check(len(marked) == 1 and len(marked[0]["points"]) == 2 and markers["total"] == sum(r["count"] for r in markers["rules"]),
          f"verify_markers lists the electrical rules after LVS's differences: {[g for g in groups if g.startswith('ERC')]}")
    m("edit_undo", library="design")
    check(connectivity(m)["clean"], "undo restores it")
    check(m("verify_erc", library="design", cell="inv") == {"clean": True, "total": 0, "rules": [], "sides": {"schematic": {"devices": 2, "nets": 4, "power": ["VDD"], "ground": ["VSS"]}}},
          "the schematic alone passes the electrical rules")
    # A schematic that LVS would pass against a layout drawn the same way: a gate on nothing, a bulk on the supply
    m("cell_create", library="design", cell="fg")
    m("view_create", library="design", cell="fg", view="schematic", type="schematic")
    m("instance_add", library="design", cell="fg", view="schematic", master_library="sg13g2", master_cell="sg13_lv_nmos", name="MN", x=0, y=0, params={"w": "1u", "l": "0.13u"})
    for pin, net, (x, y) in [("D", "out", (0, 100)), ("G", "nc", (-100, 0)), ("S", "vss", (0, -100)), ("B", "vdd", (100, 0))]:
        m("label_add", library="design", cell="fg", view="schematic", name=net, x=x, y=y)
    for k, pin in enumerate(["out", "vdd", "vss"]):
        m("pin_add", library="design", cell="fg", view="schematic", name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    erc = m("verify_erc", library="design", cell="fg")
    found = {v["rule"]: v for r in erc["rules"] for v in r["violations"]}
    check(set(found) == {"floating_gate", "bulk_supply"} and found["floating_gate"]["net"] == "NC" and found["floating_gate"]["devices"] == ["MN"] and found["bulk_supply"]["net"] == "VDD",
          f"a gate on a net nothing drives and an NMOS's bulk on vdd are found in a schematic: {[(v['rule'], v['net'], v['detail']) for v in found.values()]}")
    named = m("verify_erc", library="design", cell="fg", power=["out"], ground=["vdd", "vss"])
    check([r["rule"] for r in named["rules"]] == ["floating_gate"] and named["sides"]["schematic"]["ground"] == ["VDD", "VSS"], "with vdd named a ground, the bulk passes")
    check("give run, flow_run, or library and cell" in m.refused("verify_erc") and "no net name" in m.refused("verify_erc", library="design", cell="fg", power=["a,b"]),
          "verify_erc refuses a call that names nothing to check, and a supply that is no name")

    box = bounds(longest["points"])
    m("layout_shape_add", library="design", cell="inv", layer="Metal2", kind="rect", points=[[box[0], box[1] - 6000], [box[2], box[3] + 6000]])
    check(bool(connectivity(m)["shorts"]), "a Metal2 rectangle across the rails is reported as a short: " + str(connectivity(m)["shorts"]))
    m("edit_undo", library="design")
    return matched_lvs


def place(m, lib, cell, name, master_lib, master, x, y, nets, params=None):
    """An instance whose pins get their nets by labels on them (nets: pin -> net)."""
    m("instance_add", library=lib, cell=cell, view="schematic", master_library=master_lib, master_cell=master, name=name, x=x, y=y, params=params or {})
    for p in m("view_get", library=master_lib, cell=master, view="symbol")["pins"]:
        if p["name"] in nets:
            m("label_add", library=lib, cell=cell, view="schematic", name=nets[p["name"]], x=x + p["at"][0], y=y + p["at"][1])


def step_extract(m, a, work, lvs):
    """The layout's own netlist with its wiring's capacitance, simulated in place of the schematic."""
    print("Extraction, and the layout simulated", flush=True)
    ext = m("verify_extract", run=lvs["run"])
    nets = {n["name"]: n for n in ext["nets"]}
    check(ext["devices"] == 2 and sorted(nets) == ["in", "out", "vdd", "vss"] and all(n["c_ff"] > 0 for n in nets.values()),
          f"verify_extract: two transistors, and wiring capacitance on every net: {[(k, round(n['c_ff'], 3)) for k, n in sorted(nets.items())]} fF")
    check("XMN out in vss vss sg13_lv_nmos w=1u l=0.13u ng=1 m=1" in ext["netlist"] and " as=0.34p " in ext["netlist"] and "Cpar" in ext["netlist"],
          "its netlist: the transistors at their drawn sizes with their diffusion areas, and a capacitor a net")
    lef = open(os.path.join(a.platform, "lef", "sg13g2_tech.lef")).read()
    per = {}
    for name in ("Metal1", "Metal2"):
        block = lef[lef.index("LAYER " + name + "\n"):lef.index("END " + name)]
        per[name] = (float(re.search(r"CPERSQDIST\s+(\S+)", block).group(1)) * 1e3, float(re.search(r"EDGECAPACITANCE\s+(\S+)", block).group(1)) * 1e3)
    out = nets["out"]
    by_hand = sum(v["area_um2"] * per[k][0] + v["perimeter_um"] * per[k][1] for k, v in out["layers"].items())
    check(set(out["layers"]) == {"Metal1", "Metal2"} and abs(by_hand - out["c_ff"]) < 1e-9, f"out's {out['c_ff']:.4f} fF is its area and edge on Metal1 and Metal2 at the tech LEF's values")
    views = {v["view"]: v["type"] for v in m("view_list", library="design", cell="inv")}
    check(views.get("extracted") == "extracted", "it is a view of the cell")

    # A known piece of metal: a 10 x 1 um stub on out's label, and nothing else changes
    objects = m("layout_objects_get", library="design", cell="inv")
    text = next(s for s in objects["shapes"] if s["kind"] == "text" and s["text"] == "out")
    metal = {8: "Metal1", 10: "Metal2"}[text["layer"]]
    tx, ty = text["points"][0]
    added = m("layout_shape_add", library="design", cell="inv", layer=metal, kind="rect", points=[[tx - 10000, ty - 500], [tx, ty + 500]])
    stub_lvs = m("verify_lvs", library="design", cell="inv")
    check(stub_lvs.get("matched") is True, "with a stub on out, LVS still matches")
    stub = {n["name"]: n for n in m("verify_extract", run=stub_lvs["run"], to="extracted_stub")["nets"]}
    d_area = stub["out"]["layers"][metal]["area_um2"] - out["layers"][metal]["area_um2"]
    d_edge = stub["out"]["layers"][metal]["perimeter_um"] - out["layers"][metal]["perimeter_um"]
    d_c = stub["out"]["c_ff"] - out["c_ff"]
    check(9.0 < d_area <= 10.0 and abs(d_c - (d_area * per[metal][0] + d_edge * per[metal][1])) < 1e-9 and d_c > 0.3,
          f"a 10 x 1 um {metal} stub adds {d_area:.3f} um2 and {d_c:.4f} fF to out")
    check(all(abs(stub[k]["c_ff"] - nets[k]["c_ff"]) < 1e-9 for k in ("in", "vdd", "vss")), "and nothing to the other nets")

    # A test bench: the schematic, then the stubbed layout in its place through a config view
    m("symbol_generate", library="design", cell="inv")
    m("cell_create", library="design", cell="tb")
    m("view_create", library="design", cell="tb", view="schematic", type="schematic")
    place(m, "design", "tb", "X1", "design", "inv", 0, 0, {"in": "a", "out": "y", "vdd": "vdd", "vss": "gnd!"})
    place(m, "design", "tb", "VDD", "analogLib", "vdc", -1500, 0, {"PLUS": "vdd", "MINUS": "gnd!"}, {"vdc": "1.2"})
    place(m, "design", "tb", "VIN", "analogLib", "vpulse", -2500, 0, {"PLUS": "a", "MINUS": "gnd!"}, {"v1": "0", "v2": "1.2", "td": "100p", "tr": "20p", "tf": "20p", "pw": "400p", "per": "1n"})
    delays = {}
    for view, first in (("schematic", None), ("post", "extracted"), ("post_stub", "extracted_stub")):
        if first:
            m("view_create", library="design", cell="tb", view=view, type="config")
            m("prop_set", library="design", cell="tb", view=view, key="top", value="design/tb/schematic")
            m("prop_set", library="design", cell="tb", view=view, key="viewList", value=[first, "schematic", "spice"])
        run = m("simulate", library="design", cell="tb", view=view, cards=[".tran 1p 1n"])
        delays[view] = m("wave_eval", run=run["run"], expression="delay(VT(a), 0.6, VT(y), 0.6)") * 1e12
    text = m("netlist", library="design", cell="tb", view="post_stub")
    check(".subckt inv in out vdd vss" in text and "Cpar" in text and " as=0.34p " in text and "X1 a y vdd 0 inv" in text, "the config's netlist holds the extracted inverter as its subcircuit")
    check("Cpar" not in m("netlist", library="design", cell="tb", view="schematic"), "and the schematic's does not")
    print(f"    delay, in to out: schematic {delays['schematic']:.2f} ps, extracted {delays['post']:.2f} ps, with the stub {delays['post_stub']:.2f} ps", flush=True)
    check(delays["schematic"] < delays["post"] < delays["post_stub"] and delays["post_stub"] < 5 * delays["schematic"],
          "the layout is slower than its schematic, and slower again with the stub")
    # With its wires' resistance: the same capacitance, spread along them
    rc = m("verify_extract", run=lvs["run"], to="rc", resistance=True)
    held = sum(float(x.split()[3].rstrip("f")) for x in rc["netlist"].splitlines() if x.startswith("Cpar"))
    check(rc["resistors"] > 20 and abs(held - ext["total_ff"]) < 1e-6 and abs(rc["total_ff"] - ext["total_ff"]) < 1e-9, f"with resistance: {rc['resistors']} resistors, and the same {held:.4f} fF along the wires")
    m("config_set", library="design", cell="tb", view="post_rc", top="design/tb/schematic", viewList=["rc", "schematic", "spice"])
    run = m("simulate", library="design", cell="tb", view="post_rc", cards=[".tran 1p 1n"])
    slower = m("wave_eval", run=run["run"], expression="delay(VT(a), 0.6, VT(y), 0.6)") * 1e12
    check(delays["post"] < slower < 1.1 * delays["post"], f"and a little slower for it: {slower:.3f} ps against {delays['post']:.3f}")
    m("layout_objects_delete", library="design", cell="inv", shapes=[added["id"] if isinstance(added, dict) else added])
    check(connectivity(m)["clean"], "the stub removed, the layout is as it was")
    refusals = [m.refused("verify_extract", run=lvs["run"], to="schematic"), m.refused("verify_extract", run="design_inv/drc.1")]
    check("not replaced" in refusals[0] and "not an LVS run" in refusals[1], "verify_extract will not overwrite a schematic, nor read a DRC run")


def step_hierarchy(m, a, work):
    """Two inverters in a buffer, by hand: placed and joined in layout, checked as a hierarchy, extracted cell by cell, simulated."""
    print("Hierarchy: a buffer of two inverters, by hand", flush=True)
    lib = dict(library="design", cell="buf")
    m("cell_create", **lib)
    m("view_create", **lib, view="schematic", type="schematic")
    place(m, "design", "buf", "X1", "design", "inv", 0, 0, {"in": "a", "out": "m", "vdd": "vdd", "vss": "vss"})
    place(m, "design", "buf", "X2", "design", "inv", 2000, 0, {"in": "m", "out": "y", "vdd": "vdd", "vss": "vss"})
    for k, (pin, d) in enumerate([("a", "input"), ("y", "output"), ("vdd", "inputOutput"), ("vss", "inputOutput")]):
        m("pin_add", **lib, view="schematic", name=pin, direction=d, x=-2000, y=1000 - 300 * k)
    # The layout: the inverter's own layout twice, 6 um apart, joined on Metal3 over via stacks at its pins
    m("view_create", **lib, view="layout", type="layout")
    inv = m("layout_objects_get", library="design", cell="inv")
    pins = {s["text"]: tuple(s["points"][0]) for s in inv["shapes"] if s["kind"] == "text"}
    dx = 6000
    m("layout_instance_add", **lib, master="inv", at=[0, 0])
    m("layout_instance_add", **lib, master="inv", at=[dx, 0])

    def stack(x, y):
        m("layout_via_add", **lib, **{"from": "Metal1"}, at=[x, y])
        m("layout_via_add", **lib, **{"from": "Metal2"}, at=[x, y])
        m("layout_shape_add", **lib, layer="Metal2", kind="rect", points=[[x - 200, y - 200], [x + 200, y + 200]])  # M2.d: a stack's pad carries its own area

    def metal3(x0, y0, x1, y1):
        return m("layout_shape_add", **lib, layer="Metal3", kind="rect", points=[[min(x0, x1) - 150, min(y0, y1) - 150], [max(x0, x1) + 150, max(y0, y1) + 150]])

    out1, in2 = pins["out"], (pins["in"][0] + dx, pins["in"][1])
    stack(*out1)
    stack(*in2)
    joint = metal3(out1[0], out1[1], in2[0], out1[1])
    metal3(in2[0], in2[1], in2[0], out1[1])
    for n in ("vdd", "vss"):
        p, q = pins[n], (pins[n][0] + dx, pins[n][1])
        stack(*p)
        stack(*q)
        metal3(p[0], p[1], q[0], q[1])
    for name, (x, y), off in (("a", pins["in"], 0), ("y", pins["out"], dx), ("vdd", pins["vdd"], 0), ("vss", pins["vss"], 0)):
        m("layout_pin_add", **lib, name=name, metal="Metal1", box=[x + off - 130, y - 175, x + off + 130, y + 175])
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    check(drc.get("clean") is True, f"IHP's DRC deck over the hierarchy: clean {rules} {drc.get('error', '')}")
    lvs = m("verify_lvs", **lib)
    check(lvs.get("matched") is True and lvs.get("erc_violations") == 0, f"IHP's LVS deck: the buffer matches its two-level schematic {lvs.get('error', '')}")
    cdl = open(os.path.join(work, "verification", lvs["run"], "schematic.cdl")).read()
    check(".SUBCKT inv in out vdd vss" in cdl and "XX1 a m vdd vss inv" in cdl and cdl.index(".SUBCKT inv") < cdl.index(".SUBCKT buf"),
          "LVS's reference is hierarchical: inv a subcircuit, placed twice in buf")
    circuits = {c["schematic"]: c["status"] for c in m("verify_lvs_report", run=lvs["run"], all=True)["circuits"]}
    check(circuits.get("INV") == "match" and circuits.get("BUF") == "match", f"and LVS pairs each circuit: {circuits}")
    # An open between the two: the buffer differs, the inverter does not
    m("layout_objects_delete", **lib, shapes=[joint])
    opened = m("verify_lvs", **lib)
    circuits = {c["schematic"]: c["status"] for c in m("verify_lvs_report", run=opened["run"], all=True)["circuits"]}
    check(opened.get("matched") is False and circuits.get("BUF") != "match" and circuits.get("INV") == "match",
          f"with the joint between them deleted, LVS finds the buffer different and its inverters still right: {circuits}")
    m("edit_undo", library="design")
    # Extracted cell by cell: the buffer's own wiring, and its inverters through their own extraction
    ext = m("verify_extract", run=lvs["run"])
    nets = {n["name"]: n["c_ff"] for n in ext["nets"]}
    check("X1 a m vdd vss inv" in ext["netlist"] and "X2 m y vdd vss inv" in ext["netlist"] and nets.get("m", 0) > 0.5,
          f"verify_extract writes the buffer's two inverters as subcells, and its own wiring: m {nets.get('m', 0):.3f} fF")
    inv_own = m("prop_get", library="design", cell="inv", view="extracted", key="extraction")
    inv_out = next(n["c_ff"] for n in inv_own["nets"] if n["name"] == "out")
    check(nets.get("m", 0) < 3 * inv_out, f"the inverters' own metal is not counted again in the buffer's: m {nets.get('m'):.3f} fF, an inverter's out {inv_out:.3f} fF")
    m("symbol_generate", **lib)
    m("cell_create", library="design", cell="btb")
    m("view_create", library="design", cell="btb", view="schematic", type="schematic")
    place(m, "design", "btb", "X1", "design", "buf", 0, 0, {"a": "a", "y": "y", "vdd": "vdd", "vss": "gnd!"})
    place(m, "design", "btb", "VDD", "analogLib", "vdc", -1500, 0, {"PLUS": "vdd", "MINUS": "gnd!"}, {"vdc": "1.2"})
    place(m, "design", "btb", "VIN", "analogLib", "vpulse", -2500, 0, {"PLUS": "a", "MINUS": "gnd!"}, {"v1": "0", "v2": "1.2", "td": "100p", "tr": "20p", "tf": "20p", "pw": "400p", "per": "1n"})
    got = m("config_set", library="design", cell="btb", view="post", top="design/btb/schematic", viewList=["extracted", "schematic", "spice"])
    uses = {c["cell"]: c.get("uses") for c in got["cells"]}
    check(uses.get("buf") == "extracted" and uses.get("inv") == "extracted", f"a config reaches both levels' extractions: {uses}")
    delay = {}
    for view in ("schematic", "post"):
        run = m("simulate", library="design", cell="btb", view=view, cards=[".tran 1p 1n"])
        delay[view] = m("wave_eval", run=run["run"], expression="delay(VT(a), 0.6, VT(y), 0.6)") * 1e12
    print(f"    buffer delay: schematic {delay['schematic']:.2f} ps, extracted {delay['post']:.2f} ps", flush=True)
    check(delay["schematic"] < delay["post"] < 2 * delay["schematic"], "the extracted buffer is slower than its schematic, by its wiring")
    rc = m("verify_extract", run=lvs["run"], to="rc", resistance=True)
    m("config_set", library="design", cell="btb", view="post_rc", top="design/btb/schematic", viewList=["rc", "schematic", "spice"])
    run = m("simulate", library="design", cell="btb", view="post_rc", cards=[".tran 1p 1n"])
    slower = m("wave_eval", run=run["run"], expression="delay(VT(a), 0.6, VT(y), 0.6)") * 1e12
    check(rc["resistors"] > 5 and delay["post"] < slower < 1.1 * delay["post"], f"with resistance at both levels, {rc['resistors']} of its own in the buffer: {slower:.3f} ps against {delay['post']:.3f}")
    # Across libraries: a top in a library of its own places the buffer from design, and one GDS file holds them all
    m("library_create", library="top", path=os.path.join(work, "top.oalib"))
    m("layout_tech_set", library="top", tech="sg13g2")
    m("cell_create", library="top", cell="chip")
    m("view_create", library="top", cell="chip", view="layout", type="layout")
    m("layout_instance_add", library="top", cell="chip", master="buf", masterLibrary="design", at=[0, 0])
    gds = os.path.join(work, "chip.gds")
    written = m("layout_export_gds", library="top", cell="chip", file=gds)
    masters = {i["cell"] for i in m("layout_objects_get", library="design", cell="inv")["instances"]}
    check(written == 3 + len(masters), f"layout_export_gds follows a master into another library: chip, buf, inv and inv's {len(masters)} device masters in one file ({written})")
    m("cell_create", library="top", cell="inv")
    m("view_create", library="top", cell="inv", view="layout", type="layout")
    m("layout_instance_add", library="top", cell="chip", master="inv", at=[20000, 0])
    refused = m.refused("layout_export_gds", library="top", cell="chip", file=gds)
    check("one GDS file cannot hold both" in refused, f"and refuses two libraries' cells of one name: {refused}")


def step_pair(m, a, work):
    """A differential pair, matched by a constraint on its schematic: one cell, A B B A, checked by the decks and extracted."""
    print("A matched pair, from a constraint on the schematic", flush=True)
    lib = dict(library="design", cell="pair")
    sch = dict(**lib, view="schematic")
    m("cell_create", **lib)
    m("view_create", **sch, type="schematic")
    for k, (name, d, g, w) in enumerate((("M1", "outn", "inp", "4u"), ("M2", "outp", "inn", "4u"), ("M3", "outp", "inn", "2u"))):
        place(m, "design", "pair", name, "sg13g2", "sg13_lv_nmos", 1000 * k, 0, {"D": d, "G": g, "S": "tail", "B": "vss"}, {"w": w, "l": "0.5u", "ng": "4"})
    for k, pin in enumerate(["inp", "inn", "outn", "outp", "tail", "vss"]):
        m("pin_add", **sch, name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    check("differ in kind or size" in m.refused("constraint_add", **sch, type="matched_pair", instances=["M1", "M3"]) and "no instance M9" in m.refused("constraint_add", **sch, type="matched_pair", instances=["M1", "M9"]),
          "transistors of two sizes, or one that is not there, cannot be a matched pair")
    m("objects_delete", **sch, objects=[{"kind": "instance", "key": "M3"}] + [{"kind": "label", "key": x["id"]} for x in m("view_get", **sch)["labels"] if x["at"][0] >= 1800])
    m("constraint_add", **sch, type="matched_pair", instances=["M1", "M2"])
    check(m("constraint_list", **sch) == [{"type": "matched_pair", "instances": ["M1", "M2"]}] and "already" in m.refused("constraint_add", **sch, type="matched_pair", instances=["M2", "M1"]),
          "M1 and M2 are matched, once")
    made = m("layout_generate", **lib)
    objects = m("layout_objects_get", **lib)
    pair = next(i for i in objects["instances"] if i["cell"].startswith("pair_nmos"))
    tie = next(i for i in objects["instances"] if i["cell"] == "ptap")
    check(made["devices"] == 1 and len(objects["instances"]) == 2, f"layout_generate draws them as one cell, {pair['cell']}, and a tie")
    shapes = m("layout_objects_get", library="design", cell=pair["cell"])["shapes"]
    boxes = lambda layer: [bounds(s["points"]) for s in shapes if s["layer"] == layer]  # noqa: E731
    terms = lambda i: (lambda t: json.loads(t) if isinstance(t, str) else t)(m("prop_get", library="design", cell=i["cell"], view="layout", key="terminals"))  # noqa: E731
    centre = {n: [(v[0] + v[2]) / 2 for v in boxes(19) if r[0][1] <= v[0] <= r[0][3] and r[0][2] <= v[1] <= r[0][4]] for n, r in terms(pair).items() if n != "S"}
    active = boxes(1)[0]
    middle = (active[0] + active[2]) / 2
    check(all(len(x) == 2 and abs(sum(x) / 2 - middle) <= 5 for x in centre.values()) and centre["DA"] != centre["DB"], f"both drains and both gates have their middle at the diffusion's, {middle:.0f} nm: {centre}")

    m("layout_objects_delete", **lib, shapes=[s["id"] for s in objects["shapes"]])  # the generated pins, for pins on the terminals themselves
    def pin(name, inst, term):
        layer, x0, y0, x1, y1 = terms(inst)[term][0]
        x, y = inst["at"]
        return m("layout_pin_add", **lib, name=name, metal=f"Metal{layer + 1}", box=[x + x0, y + y0, x + x1, y + y1])
    pins = {name: pin(name, inst, term) for name, inst, term in (("outn", pair, "DA"), ("outp", pair, "DB"), ("inp", pair, "GA"), ("inn", pair, "GB"), ("tail", pair, "S"), ("vss", tie, "B"))}
    wired = connectivity(m, "pair")
    check(wired["clean"] and {n["net"] for n in wired["nets"]} == set(pins), f"with a pin on each terminal, connectivity is clean: {wired['shorts']}")
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    check(drc.get("clean") is True, f"IHP's DRC deck: clean {rules} {drc.get('error', '')}")
    lvs = m("verify_lvs", **lib)
    check(lvs.get("matched") is True and lvs["devices_layout"] == 2, f"IHP's LVS deck: matched, {lvs.get('devices_layout')} devices ({lvs.get('error', '')})")
    ext = m("verify_extract", run=lvs["run"])
    c = {n["name"]: n["c_ff"] for n in ext["nets"]}
    check(abs(c["outn"] / c["outp"] - 1) < 0.01 and abs(c["inp"] / c["inn"] - 1) < 0.15, f"extracted, the two drains' wiring is alike ({c['outn']:.3f}, {c['outp']:.3f} fF) and the gates' near it ({c['inp']:.3f}, {c['inn']:.3f})")
    m("layout_objects_delete", **lib, shapes=pins["inp"] + pins["inn"])
    pin("inn", pair, "GA")
    pin("inp", pair, "GB")
    check(m("verify_lvs", **lib).get("matched") is False, "with the gates' pins traded, LVS does not match")
    m("constraint_delete", **sch, instances=["M1"])
    check(m("constraint_list", **sch) == [], "the constraint can be taken away")


def step_quad(m, a, work):
    """The same pair in two rows, A B over B A: both drawn about one point, each net as long as the other's, by the constraint's rows"""
    print("A matched pair in two rows", flush=True)
    lib = dict(library="design", cell="quad")
    sch = dict(**lib, view="schematic")
    m("cell_create", **lib)
    m("view_create", **sch, type="schematic")
    for k, (name, d, g) in enumerate((("M1", "outn", "inp"), ("M2", "outp", "inn"))):
        place(m, "design", "quad", name, "sg13g2", "sg13_lv_pmos", 1000 * k, 0, {"D": d, "G": g, "S": "tail", "B": "vdd"}, {"w": "4u", "l": "0.5u", "ng": "4"})
    for k, pin in enumerate(["inp", "inn", "outn", "outp", "tail", "vdd"]):
        m("pin_add", **sch, name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    check("rows is 1 or 2" in m.refused("constraint_add", **sch, type="matched_pair", instances=["M1", "M2"], rows=3), "three rows are refused")
    m("constraint_add", **sch, type="matched_pair", instances=["M1", "M2"], rows=2)
    m("layout_generate", **lib)
    objects = m("layout_objects_get", **lib)
    quad = next(i for i in objects["instances"] if i["cell"].startswith("quad_pmos"))
    tie = next(i for i in objects["instances"] if i["cell"] == "ntap")
    shapes = m("layout_objects_get", library="design", cell=quad["cell"])["shapes"]
    terms = lambda i: (lambda t: json.loads(t) if isinstance(t, str) else t)(m("prop_get", library="design", cell=i["cell"], view="layout", key="terminals"))  # noqa: E731
    t = terms(quad)
    cuts = [bounds(s["points"]) for s in shapes if s["layer"] == 19]
    on = {n: [((v[0] + v[2]) / 2, (v[1] + v[3]) / 2) for v in cuts for r in t[n] if r[0] == 1 and r[1] <= v[0] and v[2] <= r[3] and r[2] <= v[1] and v[3] <= r[4]] for n in ("DA", "DB", "GA", "GB")}
    middle = {n: (sum(p[0] for p in v) / len(v), sum(p[1] for p in v) / len(v)) for n, v in on.items()}
    wire = {n: sum(r[3] - r[1] + r[4] - r[2] for r in t[n]) for n in on}
    drawn = sum((b[2] - b[0]) * (b[3] - b[1]) for b in (bounds(x["points"]) for x in shapes if x["layer"] == 1))
    check(drawn == 2 * 1000 * (4 * 880 + 300), f"two rows of diffusion are drawn: {drawn / 1e6:.2f} um2")
    check(all(len(v) == 2 for v in on.values()) and abs(middle["DA"][0] - middle["DB"][0]) <= 5 and abs(middle["GA"][0] - middle["GB"][0]) <= 5 and wire["DA"] == wire["DB"] and wire["GA"] == wire["GB"],
          f"crossed over: each drain at two corners, both about one point across ({middle['DA']}, {middle['DB']}), and wires as long for one as for the other: {wire}")
    m("layout_objects_delete", **lib, shapes=[s["id"] for s in objects["shapes"] if s["layer"] != 31])  # but the well that joins them to their tie
    def pin(name, inst, term):
        layer, x0, y0, x1, y1 = terms(inst)[term][0]
        x, y = inst["at"]
        return m("layout_pin_add", **lib, name=name, metal=f"Metal{layer + 1}", box=[x + x0, y + y0, x + x1, y + y1])
    pins = {name: pin(name, inst, term) for name, inst, term in (("outn", quad, "DA"), ("outp", quad, "DB"), ("inp", quad, "GA"), ("inn", quad, "GB"), ("tail", quad, "S"), ("vdd", tie, "B"))}
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    check(drc.get("clean") is True, f"IHP's DRC deck: clean {rules} {drc.get('error', '')}")
    lvs = m("verify_lvs", **lib)
    check(lvs.get("matched") is True and lvs["devices_layout"] == 2, f"IHP's LVS deck: matched, {lvs.get('devices_layout')} devices ({lvs.get('error', '')})")
    c = {n["name"]: n["c_ff"] for n in m("verify_extract", run=lvs["run"])["nets"]}
    check(abs(c["outn"] / c["outp"] - 1) < 0.01 and abs(c["inp"] / c["inn"] - 1) < 0.01, f"extracted, the drains' wiring is alike ({c['outn']:.3f}, {c['outp']:.3f} fF) and the gates' ({c['inp']:.3f}, {c['inn']:.3f})")
    m("layout_objects_delete", **lib, shapes=pins["inp"] + pins["inn"])
    pin("inn", quad, "GA")
    pin("inp", quad, "GB")
    check(m("verify_lvs", **lib).get("matched") is False, "with the gates' pins traded, LVS does not match")


def step_mirror(m, a, work):
    """A current mirror of 1 : 2 : 2, from a constraint on its schematic: one cell, each transistor's fingers about the same centre, checked by the decks."""
    print("A current mirror, from a constraint on the schematic", flush=True)
    lib = dict(library="design", cell="mirror")
    sch = dict(**lib, view="schematic")
    m("cell_create", **lib)
    m("view_create", **sch, type="schematic")
    for k, (name, d, w, ng) in enumerate((("M1", "iref", "2u", "2"), ("M2", "out1", "4u", "4"), ("M3", "out2", "4u", "4"), ("M4", "x", "1u", "1"), ("M5", "x", "2u", "2"))):
        place(m, "design", "mirror", name, "sg13g2", "sg13_lv_nmos", 1000 * k, 0, {"D": d, "G": "iref", "S": "vss", "B": "vss"}, {"w": w, "l": "1u", "ng": ng})
    refused = lambda *names: m.refused("constraint_add", **sch, type="current_mirror", instances=list(names))  # noqa: E731
    check("even number" in refused("M1", "M4") and "hold the middle" in refused("M1", "M5") and "more" in refused("M1") and "more" in refused("M1", "M1"),
          "a transistor of one finger, two that both need the middle, or one alone, is no mirror")
    for name, x in (("M4", 3000), ("M5", 4000)):
        m("objects_delete", **sch, objects=[{"kind": "instance", "key": name}] + [{"kind": "label", "key": v["id"]} for v in m("view_get", **sch)["labels"] if v["at"][0] >= x - 300])
    for k, pin in enumerate(["iref", "out1", "out2", "vss"]):
        m("pin_add", **sch, name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    m("constraint_add", **sch, type="current_mirror", instances=["M1", "M2", "M3"])
    check("already matched" in m.refused("constraint_add", **sch, type="symmetry", instances=["M2", "M3"]) and [i.get("matched") for i in m("view_get", **sch)["instances"]] == ["M2, M3", "M1, M3", "M1, M2"],
          "each says whom it is matched with, and is in one constraint only")
    made = m("layout_generate", **lib)
    objects = m("layout_objects_get", **lib)
    mirror = next(i for i in objects["instances"] if i["cell"].startswith("mirror_nmos"))
    tie = next(i for i in objects["instances"] if i["cell"] == "ptap")
    shapes = m("layout_objects_get", library="design", cell=mirror["cell"])["shapes"]
    boxes = lambda layer: [bounds(s["points"]) for s in shapes if s["layer"] == layer]  # noqa: E731
    terms = lambda i: (lambda t: json.loads(t) if isinstance(t, str) else t)(m("prop_get", library="design", cell=i["cell"], view="layout", key="terminals"))  # noqa: E731
    where = {n: sorted((v[0] + v[2]) / 2 for v in boxes(19) if r[0][2] <= v[1] <= r[0][4]) for n, r in terms(mirror).items() if n[0] == "D"}
    active = boxes(1)[0]
    middle = (active[0] + active[2]) / 2
    check(made["devices"] == 1 and [len(where[n]) for n in ("D1", "D2", "D3")] == [1, 2, 2] and all(abs(sum(x) / len(x) - middle) <= 5 for x in where.values()),
          f"drawn as one cell, {mirror['cell']}: the three drains, one pair of fingers and two of two, each have their middle at the diffusion's, {middle:.0f} nm: {where}")
    m("layout_objects_delete", **lib, shapes=[s["id"] for s in objects["shapes"]])
    def pin(name, inst, term):
        layer, x0, y0, x1, y1 = terms(inst)[term][0]
        x, y = inst["at"]
        m("layout_pin_add", **lib, name=name, metal=f"Metal{layer + 1}", box=[x + x0, y + y0, x + x1, y + y1])
        return [x + x0, y + y0, x + x1, y + y1]
    drain, gate = pin("iref", mirror, "D1"), terms(mirror)["G"][0]
    for name, inst, term in (("out1", mirror, "D2"), ("out2", mirror, "D3"), ("vss", mirror, "S")):
        pin(name, inst, term)
    # The diode: the reference's drain rail to the gates' just below it, at its left end; and the sources to the tie
    m("layout_shape_add", **lib, layer="Metal2", kind="polygon", points=[[drain[0], mirror["at"][1] + gate[2]], [drain[0] + 300, mirror["at"][1] + gate[2]], [drain[0] + 300, drain[3]], [drain[0], drain[3]]])
    s, b = terms(mirror)["S"][0], terms(tie)["B"][0]
    m("layout_shape_add", **lib, layer="Metal1", kind="polygon", points=[[x, y] for x, y in (
        (mirror["at"][0] + s[3] - 300, mirror["at"][1] + s[2]), (tie["at"][0] + b[3], mirror["at"][1] + s[2]), (tie["at"][0] + b[3], tie["at"][1] + b[4]), (tie["at"][0] + b[1], tie["at"][1] + b[4]),
        (tie["at"][0] + b[1], mirror["at"][1] + s[4]), (mirror["at"][0] + s[3] - 300, mirror["at"][1] + s[4]))])
    wired = connectivity(m, "mirror")
    check(wired["clean"], f"wired, connectivity is clean: {[n for n in wired['nets'] if n['groups'] > 1]} {wired['shorts']}")
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    lvs = m("verify_lvs", **lib)
    check(drc.get("clean") is True and lvs.get("matched") is True and lvs["devices_layout"] == 3, f"IHP's decks: DRC clean {rules}, LVS matched, {lvs.get('devices_layout')} devices ({lvs.get('error', '')})")


def step_symmetry(m, a, work):
    """An amplifier with resistor loads: the input pair and the tail on one axis, what comes in twos mirrored about it, by constraints on the schematic."""
    print("An amplifier drawn about one axis", flush=True)
    lib = dict(library="design", cell="amp")
    sch = dict(**lib, view="schematic")
    m("cell_create", **lib)
    m("view_create", **sch, type="schematic")
    n = {"w": "4u", "l": "0.5u", "ng": "4"}
    for k, (name, cell, nets, params) in enumerate((
            ("M1", "sg13_lv_nmos", {"D": "x", "G": "inp", "S": "tail", "B": "vss"}, n), ("M2", "sg13_lv_nmos", {"D": "y", "G": "inn", "S": "tail", "B": "vss"}, n),
            ("M3", "sg13_lv_pmos", {"D": "x", "G": "x", "S": "vdd", "B": "vdd"}, {"w": "3u", "l": "0.5u", "ng": "1"}), ("M4", "sg13_lv_pmos", {"D": "y", "G": "x", "S": "vdd", "B": "vdd"}, {"w": "3u", "l": "0.5u", "ng": "1"}),
            ("M6", "sg13_lv_pmos", {"D": "o1", "G": "x", "S": "vdd", "B": "vdd"}, {"w": "6u", "l": "0.5u", "ng": "2"}), ("M7", "sg13_lv_pmos", {"D": "o2", "G": "y", "S": "vdd", "B": "vdd"}, {"w": "6u", "l": "0.5u", "ng": "2"}),
            ("R1", "rppd", {"PLUS": "o1", "MINUS": "vss", "B": "vss"}, {"w": "0.5u", "l": "5u"}), ("R2", "rppd", {"PLUS": "o2", "MINUS": "vss", "B": "vss"}, {"w": "0.5u", "l": "5u"}))):
        place(m, "design", "amp", name, "sg13g2", cell, 1000 * k, 0, nets, params)
    check("differ in kind or size" in m.refused("constraint_add", **sch, type="symmetry", instances=["M3", "M6"]), "two devices of unlike size cannot be symmetric")
    m("constraint_add", **sch, type="matched_pair", instances=["M1", "M2"])
    for two in (["M3", "M4"], ["M6", "M7"], ["R1", "R2"]):
        m("constraint_add", **sch, type="symmetry", instances=two)
    m("layout_generate", **lib)
    objects = m("layout_objects_get", **lib)
    nets = m("prop_get", library="design", cell="amp", view="layout", key="connectivity")
    names = {k: v["instance"] for k, v in (json.loads(nets) if isinstance(nets, str) else nets)["instances"].items()}
    def middle(i):  # of its own shapes, as drawn
        xs = [p[0] for s in m("layout_objects_get", library="design", cell=i["cell"])["shapes"] for p in s["points"]]
        return i["at"][0] + (-1 if i.get("mirrorX") else 1) * (min(xs) + max(xs)) / 2
    at = {names[str(int(i["id"]))]: middle(i) for i in objects["instances"]}
    axis = at["M1 M2"]
    off = {f"{x}, {y}": (at[x] + at[y]) / 2 - axis for x, y in (("M3", "M4"), ("M6", "M7"), ("R1", "R2"))}
    flipped = sorted(names[str(int(i["id"]))] for i in objects["instances"] if i.get("mirrorX"))
    check(all(abs(v) <= 5 for v in off.values()) and flipped == ["M4", "M7", "R2"] and at["M6"] < at["M3"] < axis, f"the input pair at {axis:.0f} nm, and every two as far from it on either side: off by {off} nm, {flipped} mirrored")
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    check(set(rules) <= {"LU.a", "LU.b"}, f"IHP's DRC deck, before any wire: nothing but what a tie nearby will settle {rules} {drc.get('error', '')}")


def step_resistors(m, a, work):
    """Three poly resistors in a chain, one of each kind: generated, joined by hand, checked by the decks, extracted and simulated."""
    print("Poly resistors: a chain drawn, checked, extracted and simulated", flush=True)
    lib = dict(library="design", cell="chain")
    m("cell_create", **lib)
    m("view_create", **lib, view="schematic", type="schematic")
    for k, (name, master, plus, minus) in enumerate([("R1", "rsil", "a", "m"), ("R2", "rppd", "b", "m"), ("R3", "rhigh", "b", "c")]):
        place(m, "design", "chain", name, "sg13g2", master, 1000 * k, 0, {"PLUS": plus, "MINUS": minus, "B": "c"}, {"w": "0.5u", "l": "2u"})
    for k, pin in enumerate(["a", "c"]):
        m("pin_add", **lib, view="schematic", name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    made = m("layout_generate", **lib)
    check(made["devices"] == 3 and made["pins"] == 2, f"layout_generate draws the three resistors and two pins: {made}")
    objects = m("layout_objects_get", **lib)
    inst = {i["cell"].split("_")[0]: i for i in objects["instances"]}

    def terminal(kind, name):
        terms = m("prop_get", library="design", cell=inst[kind]["cell"], view="layout", key="terminals")
        terms = json.loads(terms) if isinstance(terms, str) else terms
        r = terms[name][0]
        return inst[kind]["at"][0] + r[1], inst[kind]["at"][1] + r[2], inst[kind]["at"][0] + r[3], inst[kind]["at"][1] + r[4]

    def join(p, q):  # one Metal1 slab over both ends
        m("layout_shape_add", **lib, layer="Metal1", kind="rect", points=[[min(p[0], q[0]), min(p[1], q[1])], [max(p[2], q[2]), max(p[3], q[3])]])

    def move_pin(name, to):
        text = next(s for s in objects["shapes"] if s["kind"] == "text" and s["text"] == name)
        tx, ty = text["points"][0]
        ids = [s["id"] for s in objects["shapes"] if s["kind"] == "polygon" and bounds(s["points"])[0] <= tx <= bounds(s["points"])[2] and bounds(s["points"])[1] <= ty <= bounds(s["points"])[3]] + [text["id"]]
        m("layout_objects_move", **lib, shapes=ids, dx=(to[0] + to[2]) // 2 // 5 * 5 - tx, dy=(to[1] + to[3]) // 2 // 5 * 5 - ty)

    unrouted = sorted(n["net"] for n in connectivity(m, "chain")["nets"] if n["groups"] > 1)
    check(unrouted == ["a", "b", "c", "m"], f"before joining, every net is flight lines: {unrouted}")
    join(terminal("rsil", "MINUS"), terminal("rppd", "MINUS"))
    join(terminal("rppd", "PLUS"), terminal("rhigh", "PLUS"))
    move_pin("a", terminal("rsil", "PLUS"))
    move_pin("c", terminal("rhigh", "MINUS"))
    wired = connectivity(m, "chain")
    check(wired["clean"], f"joined: connectivity is clean (open {[n['net'] for n in wired['nets'] if n['groups'] > 1]}, shorts {wired['shorts']})")
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    check(drc.get("clean") is True, f"IHP's DRC deck: clean {rules} {drc.get('error', '')}")
    lvs = m("verify_lvs", **lib)
    differ = [(it["kind"], it["layout"], it["schematic"], it.get("parameters")) for c in m("verify_lvs_report", run=lvs["run"])["circuits"] for it in c["items"]] if lvs.get("matched") is False else []
    check(lvs.get("matched") is True and lvs.get("devices_layout") == lvs.get("devices_schematic") == 3 and lvs.get("erc_violations") == 0,
          f"IHP's LVS deck: the chain matches its schematic, three devices a side, at the widths and lengths drawn {differ} {lvs.get('error', '')}")
    # The size is compared, not only the wiring: the schematic asking for a longer resistor than was drawn does not match
    m("instance_set_params", **lib, view="schematic", instance="R1", params={"l": "3u"})
    longer = m("verify_lvs", **lib)
    lengths = [it["parameters"].get("l") for c in m("verify_lvs_report", run=longer["run"])["circuits"] for it in c["items"] if it["kind"] == "device" and it.get("parameters")] if longer.get("matched") is False else []
    check(longer.get("matched") is False and any(v and abs(v[0] - 2.0) < 1e-6 and abs(v[1] - 3.0) < 1e-6 for v in lengths),
          f"a schematic asking for 3 um where 2 um is drawn does not match, and the report gives both lengths: {lengths}")
    m("instance_set_params", **lib, view="schematic", instance="R1", params={"l": "2u"})
    ext = m("verify_extract", run=lvs["run"])
    lines = [x for x in ext["netlist"].splitlines() if x.startswith("X")]
    check(ext["devices"] == 3 and len(lines) == 3 and all(" w=0.5u l=2u " in x for x in lines) and {x.split()[4] for x in lines} == {"rsil", "rppd", "rhigh"} and all(x.split()[3] == "c" for x in lines),
          f"verify_extract writes the three resistors at their drawn sizes, each body on the schematic's net: {lines}")
    m("symbol_generate", **lib)
    m("cell_create", library="design", cell="rtb")
    m("view_create", library="design", cell="rtb", view="schematic", type="schematic")
    place(m, "design", "rtb", "X1", "design", "chain", 0, 0, {"a": "top", "c": "gnd!"})
    place(m, "design", "rtb", "V1", "analogLib", "vdc", -1500, 0, {"PLUS": "top", "MINUS": "gnd!"}, {"vdc": "1.2"})
    got = m("config_set", library="design", cell="rtb", view="post", top="design/rtb/schematic", viewList=["extracted", "schematic", "spice"])
    check(next(c["uses"] for c in got["cells"] if c["cell"] == "chain") == "extracted", "a config puts the chain on its extraction")
    current = {}
    for view in ("schematic", "post"):
        run = m("simulate", library="design", cell="rtb", view=view, cards=[".op"])
        values = run["plots"][0]["values"]
        current[view] = abs(values["i(v1)"])
    print(f"    supply current through the chain: schematic {current['schematic'] * 1e6:.3f} uA, extracted {current['post'] * 1e6:.3f} uA", flush=True)
    check(current["schematic"] > 1e-7 and abs(current["post"] / current["schematic"] - 1) < 1e-6, "simulated, the extracted chain draws the schematic's current: the same three resistors")
    # Resistance by hand: c's pin moved to the end of 50 um of Metal1, a via and 30 um of Metal2
    lef = open(os.path.join(a.platform, "lef", "sg13g2_tech.lef")).read()
    ohms = {k: float(re.search(r"\n\s*RESISTANCE\s+(?:RPERSQ\s+)?(\S+)", lef[lef.index("LAYER " + k + "\n"):lef.index("END " + k)]).group(1)) for k in ("Metal1", "Via1", "Metal2")}
    end = terminal("rhigh", "MINUS")
    x0, x1, y = end[2], end[2] + 50000, (end[1] + end[3]) // 2 // 5 * 5
    m("layout_shape_add", **lib, layer="Metal1", kind="rect", points=[[x0 - 100, y - 80], [x1 + 80, y + 80]])
    m("layout_via_add", **lib, **{"from": "Metal1"}, at=[x1, y])
    m("layout_shape_add", **lib, layer="Metal2", kind="rect", points=[[x1 - 100, y - 100], [x1 + 100, y + 30000]])
    objects = m("layout_objects_get", **lib)
    text = next(s for s in objects["shapes"] if s["kind"] == "text" and s["text"] == "c")
    m("layout_objects_delete", **lib, shapes=[text["id"]])
    m("layout_pin_add", **lib, name="c", metal="Metal2", box=[x1 - 100, y + 29800, x1 + 100, y + 30000])
    long = m("verify_lvs", **lib)
    check(long.get("matched") is True, f"with c's pin at the end of a long wire, LVS still matches {long.get('error', '')}")
    seen = {}
    for view, resistance in (("extracted", False), ("rc", True)):
        got = m("verify_extract", run=long["run"], to=view, resistance=resistance)
        m("config_set", library="design", cell="rtb", view="long_" + view, top="design/rtb/schematic", viewList=[view, "schematic", "spice"])
        run = m("simulate", library="design", cell="rtb", view="long_" + view, cards=[".op"])
        seen[view] = 1.2 / abs(run["plots"][0]["values"]["i(v1)"])
    by_hand = 50000 / 160 * ohms["Metal1"] + ohms["Via1"] + 29900 / 200 * ohms["Metal2"]
    wire = seen["rc"] - seen["extracted"]
    check(abs(wire / by_hand - 1) < 0.05, f"extracted with resistance, 50 um of Metal1, a via and 30 um of Metal2 add {wire:.2f} ohm to the chain; by hand, {by_hand:.2f}")
    # Coupling: a's wire brought down beside c's Metal2, at the least spacing. OpenRCX's table for the process, from a field solver, has it per um
    at = terminal("rsil", "PLUS")
    ax, ay, top_y, bx = (at[0] + at[2]) // 2 // 5 * 5, (at[1] + at[3]) // 2 // 5 * 5, y + 32000, x1 + 100 + 210 + 100
    m("layout_shape_add", **lib, layer="Metal1", kind="rect", points=[[ax - 80, ay], [ax + 80, top_y + 80]])
    m("layout_shape_add", **lib, layer="Metal1", kind="rect", points=[[ax - 80, top_y - 80], [bx + 80, top_y + 80]])
    m("layout_via_add", **lib, **{"from": "Metal1"}, at=[bx, top_y])
    m("layout_shape_add", **lib, layer="Metal2", kind="rect", points=[[bx - 100, y + 1000], [bx + 100, top_y + 100]])
    beside = m("verify_lvs", **lib)
    check(beside.get("matched") is True, f"a second long wire beside it, LVS still matches {beside.get('error', '')}")
    table = open(os.path.join(a.platform, "IHP_rcx_patterns.rules")).read()
    row = next(l.split() for l in table[table.index("Metal 2 OVER 0\n"):].splitlines() if l.startswith("0.21 "))
    alone = m("verify_extract", run=beside["run"], to="extracted")
    got = m("verify_extract", run=beside["run"], to="cc", coupling=True)
    ac = next(c["c_ff"] for c in got["couplings"] if {c["a"], c["b"]} == {"a", "c"})
    hand = 29.0 * float(row[1]) * 1e3  # the facing length, um
    check(abs(ac / hand - 1) < 0.05 and got["total_ff"] < alone["total_ff"] and not alone["couplings"],
          f"extracted with coupling, 29 um side by side at 0.21 um: {ac:.3f} fF between a and c, {hand:.3f} by OpenRCX's table; to ground {got['total_ff']:.2f} fF, which was {alone['total_ff']:.2f} with all of it there")
    both = m("verify_extract", run=beside["run"], to="cc", coupling=True, resistance=True)
    m("config_set", library="design", cell="rtb", view="long_cc", top="design/rtb/schematic", viewList=["cc", "schematic", "spice"])
    run = m("simulate", library="design", cell="rtb", view="long_cc", cards=[".op"])
    check(abs(both["coupling_ff"] - got["coupling_ff"]) < 1e-9 and both["resistors"] >= 4 and abs(run["plots"][0]["values"]["i(v1)"]) > 1e-7, f"and with resistance too, {both['resistors']} resistors: the same coupling, along the wires; it simulates")


def step_route(m, a, work):
    """The router: schematics to checked layouts with no wire drawn by hand. A two-stage op-amp, simulated from its layout, and IHP's own cells laid out anew from their netlists."""
    print("Routing: from schematic to checked layout, no wire by hand", flush=True)
    amp = dict(library="design", cell="miller")
    m("cell_create", **amp)
    m("view_create", **amp, view="schematic", type="schematic")
    for k, (pin, way) in enumerate([("inp", "input"), ("inn", "input"), ("ibias", "input"), ("out", "output"), ("vdd", "inputOutput"), ("vss", "inputOutput")]):
        m("pin_add", **amp, view="schematic", name=pin, direction=way, x=-2000, y=1000 - 300 * k)
    mos = [("M1", "sg13_lv_nmos", "x", "inn", "tail", "vss", "4u", 4), ("M2", "sg13_lv_nmos", "y", "inp", "tail", "vss", "4u", 4), ("M3", "sg13_lv_pmos", "x", "x", "vdd", "vdd", "8u", 4), ("M4", "sg13_lv_pmos", "y", "x", "vdd", "vdd", "8u", 4),
           ("M5", "sg13_lv_nmos", "tail", "ibias", "vss", "vss", "8u", 4), ("M8", "sg13_lv_nmos", "ibias", "ibias", "vss", "vss", "4u", 2), ("M6", "sg13_lv_pmos", "out", "y", "vdd", "vdd", "32u", 8), ("M7", "sg13_lv_nmos", "out", "ibias", "vss", "vss", "16u", 8)]
    for k, (name, master, d, g, s, b, w, ng) in enumerate(mos):
        place(m, "design", "miller", name, "sg13g2", master, 600 * (k % 4), -600 * (k // 4), {"D": d, "G": g, "S": s, "B": b}, {"w": w, "l": "0.5u", "ng": str(ng)})
    place(m, "design", "miller", "CC", "sg13g2", "cap_cmim", 2600, 0, {"PLUS": "y", "MINUS": "out"}, {"w": "18u", "l": "18u"})
    m("constraint_add", **amp, view="schematic", type="matched_pair", instances=["M1", "M2"])
    m("layout_generate", **amp)
    r = m("layout_route", **amp, widths_um={"vdd": 0.8, "vss": 0.8})
    drc, lvs = m("verify_drc", **amp), m("verify_lvs", **amp)
    check(r["clean"] and not r["failed"] and drc.get("clean") is True and lvs.get("matched") is True and lvs.get("erc_violations") == 0,
          f"a two-stage op-amp with its compensation capacitor: {len(r['routed'])} nets, {sum(n['length_um'] for n in r['routed']):.0f} um of wire and {sum(n['vias'] for n in r['routed'])} vias; IHP's DRC deck clean, LVS matched {r['failed']} {drc.get('error', '')} {lvs.get('error', '')}")
    m("edit_undo", library="design")
    check(not m("layout_connectivity", **amp)["clean"], "one undo takes the wires up")
    m("edit_redo", library="design")
    refused = m.refused("layout_route", **amp, nets=["nowhere"])
    check("no net nowhere" in refused and m("layout_route", **amp)["routed"] == [], f"a net it does not have is refused, and what is joined is left alone: {refused}")
    post = m("verify_extract", run=lvs["run"], to="post", resistance=True, coupling=True)["netlist"].splitlines()
    plate, gate = next(x.split()[1] for x in post if "cap_cmim" in x), next(x.split()[2] for x in post if x.startswith("XM6 "))
    check(plate != gate and any(x.startswith("Rpar") and plate in x.split()[1:3] for x in post), f"extracted, its capacitor's plate {plate} and the gate {gate} it drives have wire between them")
    m("symbol_generate", **amp)
    tb = dict(library="design", cell="millertb")
    m("cell_create", **tb)
    m("view_create", **tb, view="schematic", type="schematic")
    place(m, "design", "millertb", "I0", "design", "miller", 0, 0, {"inp": "inp", "inn": "inn", "ibias": "nb", "out": "out", "vdd": "vdd", "vss": "gnd!"})
    for name, master, x, y, nets, params in [("VDD", "vdc", -1500, 0, {"PLUS": "vdd", "MINUS": "gnd!"}, {"vdc": "1.2"}), ("IB", "idc", -2000, 0, {"PLUS": "vdd", "MINUS": "nb"}, {"idc": "10u"}), ("VIN", "vsin", -2600, 0, {"PLUS": "inp", "MINUS": "gnd!"}, {"vdc": "0.6", "acm": "1"}),
                                             ("CL", "cap", 1500, 0, {"PLUS": "out", "MINUS": "gnd!"}, {"c": "1p"}), ("RF", "res", 1500, -900, {"PLUS": "out", "MINUS": "inn"}, {"r": "1G"}), ("CF", "cap", 2300, -900, {"PLUS": "inn", "MINUS": "gnd!"}, {"c": "1"})]:
        place(m, "design", "millertb", name, "analogLib", master, x, y, nets, params)
    m("config_set", **tb, view="laidout", top="design/millertb/schematic", viewList=["post", "schematic", "spice"])
    seen = {}
    for view in ("schematic", "laidout"):
        run = m("simulate", **tb, view=view, cards=[".ac dec 20 1 10G"])["run"]
        seen[view] = [m("wave_eval", run=run, expression=e) for e in ("dB20(value(VF(out), 10))", "ugf(VF(out))/1e6", "phaseMargin(VF(out))")]
    (g0, u0, p0), (g1, u1, p1) = seen["schematic"], seen["laidout"]
    check(g0 > 40 and abs(g1 - g0) < 3 and 0.85 < u1 / u0 < 1 and p0 - 10 < p1 < p0, f"as laid out it still amplifies: {g1:.1f} dB, {u1:.1f} MHz and {p1:.0f} degrees of margin, where the schematic has {g0:.1f}, {u0:.1f} and {p0:.0f}")

    # Its bias line between grounded wires: the output beside it is then out of its sight
    far = {}
    for view, more in (("bare", {}), ("shielded", {"shields": {"ibias": "vss"}})):
        v = dict(**amp, view=view)
        m("layout_generate", **v)
        r = m("layout_route", **v, **more)
        drc, lvs = m("verify_drc", **v), m("verify_lvs", **v)
        x = m("verify_extract", run=lvs["run"], to="seen", coupling=True) if lvs.get("matched") else {"couplings": []}
        far[view] = (r["clean"] and drc.get("clean") is True and lvs.get("matched") is True, next((n.get("shielded_um", 0) for n in r["routed"] if n["net"] == "ibias"), 0),
                     sum(q["c_ff"] for q in x["couplings"] if {q["a"], q["b"]} == {"ibias", "out"}))
    check(far["bare"][0] and far["shielded"][0] and far["shielded"][1] > 15 and far["shielded"][2] < 0.35 * far["bare"][2],
          f"its bias line with a ground beside {far['shielded'][1]:.0f} um of its sides: the output couples {far['shielded'][2]:.2f} fF into it, {far['bare'][2]:.2f} without; DRC clean, LVS matched")

    # A cell of cells: the op-amp twice, one after the other, and their bias resistors
    top = dict(library="design", cell="cascade")
    m("cell_create", **top)
    m("view_create", **top, view="schematic", type="schematic")
    for k, pin in enumerate(("vin", "vout", "vdd", "vss")):
        m("pin_add", **top, view="schematic", name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    for k, (first, last) in enumerate((("vin", "mid"), ("mid", "vout"))):
        place(m, "design", "cascade", f"I{k + 1}", "design", "miller", 2000 * k, 0, {"inp": first, "inn": last, "ibias": f"b{k + 1}", "out": last, "vdd": "vdd", "vss": "vss"})
        place(m, "design", "cascade", f"R{k + 1}", "sg13g2", "rhigh", 1000 * k, -1500, {"PLUS": "vdd", "MINUS": f"b{k + 1}", "B": "vss"}, {"w": "0.5u", "l": "20u"})
    made = m("layout_generate", **top)
    r = m("layout_route", **top, widths_um={"vdd": 1, "vss": 1})
    drc, lvs = m("verify_drc", **top), m("verify_lvs", **top)
    check(made["cells"] == 2 and made["devices"] == 2 and r["clean"] and drc.get("clean") is True and lvs.get("matched") is True,
          f"two of that op-amp and their bias, placed by their layouts and joined at their pins: DRC clean, LVS matched level by level {r['failed']} {drc.get('error', '')} {lvs.get('error', '')}")

    # A differential amplifier about one axis: its two inputs' wires mirror each other's, and its two outputs', pins and all
    two = dict(library="design", cell="diffamp")
    m("cell_create", **two)
    m("view_create", **two, view="schematic", type="schematic")
    for k, pin in enumerate(("inp", "inn", "vb", "ib", "op", "on", "vdd", "vss")):
        m("pin_add", **two, view="schematic", name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    for k, (name, master, d, g, s, b, w) in enumerate([("M1", "sg13_lv_nmos", "on", "inp", "tail", "vss", "4u"), ("M2", "sg13_lv_nmos", "op", "inn", "tail", "vss", "4u"), ("M3", "sg13_lv_pmos", "on", "vb", "vdd", "vdd", "8u"),
                                                       ("M4", "sg13_lv_pmos", "op", "vb", "vdd", "vdd", "8u"), ("M5", "sg13_lv_nmos", "tail", "ib", "vss", "vss", "8u")]):
        place(m, "design", "diffamp", name, "sg13g2", master, 900 * k, 0, {"D": d, "G": g, "S": s, "B": b}, {"w": w, "l": "0.5u", "ng": "4"})
    for k, (name, net) in enumerate((("R1", "on"), ("R2", "op"))):
        place(m, "design", "diffamp", name, "sg13g2", "rhigh", 900 * k, -900, {"PLUS": net, "MINUS": "cm", "B": "vss"}, {"w": "0.5u", "l": "8u"})
    for pair in (["M1", "M2"], ["M3", "M4"], ["R1", "R2"]):
        m("constraint_add", **two, view="schematic", type="symmetry", instances=pair)
    m("layout_generate", **two)
    r = m("layout_route", **two)
    drc, lvs = m("verify_drc", **two), m("verify_lvs", **two)
    n = {x["net"]: x for x in r["routed"]}
    alike = all(n[x].get("mirrors") == y and (n[x]["length_um"], n[x]["vias"]) == (n[y]["length_um"], n[y]["vias"]) for x, y in (("inp", "inn"), ("inn", "inp"), ("on", "op"), ("op", "on")))
    check(r["clean"] and alike and drc.get("clean") is True and lvs.get("matched") is True,
          f"a differential amplifier: inp and inn each {n['inp']['length_um']:.2f} um, on and op each {n['on']['length_um']:.2f} um with {n['on']['vias']:.0f} vias, one the mirror image of the other; DRC clean, LVS matched {drc.get('error', '')} {lvs.get('error', '')}")
    ext = m("verify_extract", run=lvs["run"], resistance=True, coupling=True)
    check(ext["unmeasured_um2"] > 1 and ext["resistors"] > 50, f"it is extracted, its two resistors in series as the one device LVS takes them for: the {ext['unmeasured_um2']:.1f} um2 of wire between them are named as not measured")

    # IHP's cells from their netlists alone. (All 79 made of transistors alone pass; these are a sample, a scan flip-flop with a set and a reset among them)
    m("library_create", library="anew", path=os.path.join(work, "anew.oalib"))
    m("layout_tech_set", library="anew", tech="sg13g2")
    cells = ["sg13g2_" + c for c in ("inv_1", "nand2_1", "a22oi_1", "xor2_1", "mux4_1", "or4_2", "ebufn_2", "dlhrq_1", "dfrbpq_1", "slgcp_1", "sdfbbp_1")]
    m("netlist_import", library="anew", file=os.path.join(a.platform, "cdl", "sg13g2_stdcell.cdl"), cells=cells)
    good, seconds = [], 0
    for cell in cells:
        one = dict(library="anew", cell=cell)
        m("layout_generate", **one)
        t = time.time()
        r = m("layout_route", **one)
        seconds += time.time() - t
        drc, lvs = m("verify_drc", **one), m("verify_lvs", **one)
        if r["clean"] and drc.get("clean") is True and lvs.get("matched") is True:
            good.append(cell)
    check(good == cells, f"{len(good)} of {len(cells)} of IHP's cells, drawn anew from their netlists and routed in {seconds:.0f} s, are clean and match, {[c for c in cells if c not in good]} not")


def step_capacitor(m, a, work):
    """A MIM capacitor: generated from a schematic, pinned on its two plates, checked by the decks, extracted and simulated."""
    print("A MIM capacitor: drawn, checked, extracted and simulated", flush=True)
    lib = dict(library="design", cell="cap")
    m("cell_create", **lib)
    m("view_create", **lib, view="schematic", type="schematic")
    place(m, "design", "cap", "C1", "sg13g2", "cap_cmim", 0, 0, {"PLUS": "p", "MINUS": "n"}, {"w": "10u", "l": "8u"})
    for k, pin in enumerate(["p", "n"]):
        m("pin_add", **lib, view="schematic", name=pin, direction="inputOutput", x=-2000, y=1000 - 300 * k)
    made = m("layout_generate", **lib)
    check(made["devices"] == 1, f"layout_generate draws it: {made}")
    objects = m("layout_objects_get", **lib)
    inst = objects["instances"][0]
    terms = m("prop_get", library="design", cell=inst["cell"], view="layout", key="terminals")
    terms = json.loads(terms) if isinstance(terms, str) else terms
    # Its pins on the plates themselves: p on the TopMetal1 top, n on the Metal5 rim left of the MIM
    m("layout_objects_delete", **lib, shapes=[s["id"] for s in objects["shapes"]])
    x, y = inst["at"]
    top, bottom = terms["PLUS"][0], terms["MINUS"][0]
    m("layout_pin_add", **lib, name="p", metal="TopMetal1", box=[x + top[1] + 2000, y + top[2] + 2000, x + top[1] + 4000, y + top[2] + 4000])
    m("layout_pin_add", **lib, name="n", metal="Metal5", box=[x + bottom[1] + 100, y + bottom[2] + 2000, x + bottom[1] + 500, y + bottom[2] + 4000])
    wired = connectivity(m, "cap")
    check(wired["clean"], f"pinned: connectivity is clean (open {[n['net'] for n in wired['nets'] if n['groups'] > 1]}, shorts {wired['shorts']})")
    drc = m("verify_drc", **lib)
    rules = [r["rule"] for r in m("verify_markers", run=drc["run"])["rules"]] if not drc.get("clean") else []
    check(drc.get("clean") is True, f"IHP's DRC deck: clean {rules} {drc.get('error', '')}")
    lvs = m("verify_lvs", **lib)
    differ = [(it["kind"], it["layout"], it["schematic"], it.get("parameters")) for c in m("verify_lvs_report", run=lvs["run"])["circuits"] for it in c["items"]] if lvs.get("matched") is False else []
    check(lvs.get("matched") is True and lvs.get("devices_layout") == lvs.get("devices_schematic") == 1 and lvs.get("erc_violations") == 0,
          f"IHP's LVS deck: it matches its schematic at 10 x 8 um, and breaks no electrical rule {differ} {lvs.get('error', '')} {lvs.get('erc_violations')}")
    m("instance_set_params", **lib, view="schematic", instance="C1", params={"w": "12u"})
    wider = m("verify_lvs", **lib)
    check(wider.get("matched") is False, "a schematic asking for 12 um where 10 um is drawn does not match")
    m("instance_set_params", **lib, view="schematic", instance="C1", params={"w": "10u"})
    ext = m("verify_extract", run=lvs["run"])
    line = next((x for x in ext["netlist"].splitlines() if x.startswith("XC1")), "")
    check(line.startswith("XC1 p n cap_cmim w=10u l=8u"), f"verify_extract writes the capacitor at its drawn size, on its plates' nets: {line}")
    # In a test bench: an RC through an ideal 10 kOhm; the extraction adds only its pins' wiring to the schematic's
    m("symbol_generate", **lib)
    m("cell_create", library="design", cell="ctb")
    m("view_create", library="design", cell="ctb", view="schematic", type="schematic")
    place(m, "design", "ctb", "X1", "design", "cap", 0, 0, {"p": "o", "n": "gnd!"})
    place(m, "design", "ctb", "R1", "analogLib", "res", -1000, 0, {"PLUS": "i", "MINUS": "o"}, {"r": "10k"})
    place(m, "design", "ctb", "V1", "analogLib", "vpulse", -2500, 0, {"PLUS": "i", "MINUS": "gnd!"}, {"v1": "0", "v2": "1", "td": "10p", "tr": "1p", "tf": "1p", "pw": "10u", "per": "20u"})
    m("config_set", library="design", cell="ctb", view="post", top="design/ctb/schematic", viewList=["extracted", "schematic", "spice"])
    tau = {}
    for view in ("schematic", "post"):
        run = m("simulate", library="design", cell="ctb", view=view, cards=[".tran 10p 10n"])
        tau[view] = m("wave_eval", run=run["run"], expression="cross(VT(o), 0.6321)") - 10e-12
    farads = tau["schematic"] / 10e3
    print(f"    time constant: schematic {tau['schematic'] * 1e12:.2f} ps ({farads * 1e15:.1f} fF for 80 um2), extracted {tau['post'] * 1e12:.2f} ps", flush=True)
    check(60e-15 < farads < 240e-15, f"the PDK's model gives a capacitance of the right order for 80 um2: {farads * 1e15:.1f} fF")
    check(0 <= tau["post"] - tau["schematic"] < 0.05 * tau["schematic"], "the extracted one is the same capacitor, slower only by its pins' wiring")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--mcp", required=True)
    p.add_argument("--pdk", required=True)
    p.add_argument("--osdi", required=True)
    p.add_argument("--platform", default=os.path.expanduser("~/eda/orfs/flow/platforms/ihp-sg13g2"))
    p.add_argument("--klayout", default=os.path.expanduser("~/eda/bin/klayout"))
    p.add_argument("--keep")
    a = p.parse_args()
    a.mcp = os.path.abspath(a.mcp)
    if not os.path.exists(os.path.join(a.platform, "drc", "sg13g2_maximal.lydrc")) or not os.path.exists(a.klayout):
        print("SKIP: no IHP platform or KLayout (scripts/setup_eda_tools.sh)")
        return 0
    work = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp(prefix="m3 gate ")
    if a.keep:
        shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work, exist_ok=True)
    os.chdir(work)
    m = Mcp(a.mcp, os.path.join(work, "openvlsi.libs"))
    m("pdk_install", pdk="ihp-sg13g2", root=os.path.abspath(a.pdk), osdi=os.path.abspath(a.osdi))
    step_sweep(m, a, work)
    lvs = step_inverter(m, a, work)
    step_extract(m, a, work, lvs)
    step_hierarchy(m, a, work)
    step_pair(m, a, work)
    step_quad(m, a, work)
    step_mirror(m, a, work)
    step_symmetry(m, a, work)
    step_resistors(m, a, work)
    step_capacitor(m, a, work)
    step_route(m, a, work)
    m.p.stdin.close()
    m.p.wait()
    print(("PASSED" if not G_FAIL else "FAILED") + f": {G_PASS} of {G_PASS + len(G_FAIL)} checks")
    return 1 if G_FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
