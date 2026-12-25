#!/usr/bin/env python3
"""The window under real input: menus clicked, shapes drawn with the mouse, keys pressed, each checked against the database and,
with a GPU, against the pixels on screen. Everything is located through ui_locate, so it clicks what a person would see.

    python3 tools/ui_test.py --app build/OpenVLSI.app/Contents/MacOS/OpenVLSI --mcp build/openvlsi-mcp [--backend qt|os] [--os-input build/os_input] [--keep DIR]

--backend qt: input enters Qt's window-system queue, where the platform's own events enter. Needs no permission; runs offscreen in CI.
--backend os: real macOS events from outside the app (tools/os_input), which take over the mouse while it runs: do not touch it. macOS asks
for Accessibility permission for the terminal; without it this reports that and exits 3. A real window and GPU, so the pixels are checked too.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import openvlsi  # noqa: E402

FAILS = []
PASSES = 0

# macOS virtual key codes
KEYCODES = {"a": 0, "s": 1, "d": 2, "f": 3, "h": 4, "g": 5, "z": 6, "x": 7, "c": 8, "v": 9, "b": 11, "q": 12, "w": 13, "e": 14, "r": 15, "y": 16, "t": 17, "o": 31, "u": 32, "i": 34, "p": 35,
            "l": 37, "j": 38, "k": 40, "n": 45, "m": 46, "1": 18, "2": 19, "3": 20, "4": 21, "5": 23, "6": 22, "7": 26, "8": 28, "9": 25, "0": 29,
            "-": 27, ".": 47, "/": 44, " ": 49, "[": 33, "]": 30, "=": 24, "'": 39, ";": 41, ",": 43, "\\": 42,
            "Return": 36, "Esc": 53, "Backspace": 51, "Tab": 48, "Down": 125, "Up": 126}
SHIFTED = {"_": "-", "+": "=", '"': "'", ":": ";", "{": "[", "}": "]", "|": "\\", "(": "9", ")": "0", "$": "4"}  # a US keyboard's shifted characters


def check(ok, what):
    global PASSES
    print(f"  [{'PASS' if ok else 'FAIL'}] {what}", flush=True)
    if ok:
        PASSES += 1
    else:
        FAILS.append(what)


class Hands:
    """One way to act on the window, whichever backend delivers it."""

    def __init__(self, ov, backend, os_input):
        self.ov, self.backend, self.os_input = ov, backend, os_input

    def settle(self):
        for _ in range(200):
            if self.ov.ui_input_pending() == 0:
                break
            time.sleep(0.01)
        time.sleep(0.15 if self.backend == "os" else 0.03)
        for _ in range(100):  # what the events started
            if self.ov.ui_input_pending() == 0:
                return
            time.sleep(0.01)

    def _os(self, *args):
        subprocess.run([self.os_input, *[str(a) for a in args]], check=True)

    def click(self, x, y, modifiers=()):
        if self.backend == "os":
            if modifiers:
                raise RuntimeError("os_input clicks without modifiers")
            self._os("click", x, y)
        else:
            self.ov.ui_input(action="click", x=x, y=y, modifiers=list(modifiers))
        self.settle()

    def double(self, x, y):
        if self.backend == "os":
            self._os("double", x, y)
        else:
            self.ov.ui_input(action="double_click", x=x, y=y)
        self.settle()

    def drag(self, x0, y0, x1, y1):
        if self.backend == "os":
            self._os("drag", x0, y0, x1, y1)
        else:
            self.ov.ui_input(action="drag", x=x0, y=y0, x2=x1, y2=y1)
        self.settle()

    def wheel(self, x, y, delta):
        if self.backend == "os":
            self._os("wheel", x, y, delta)
        else:
            self.ov.ui_input(action="wheel", x=x, y=y, delta=delta)
        self.settle()

    def key(self, name):
        if self.backend == "os":
            parts = name.split("+")
            mods = [{"Shift": "shift", "Ctrl": "cmd", "Meta": "ctrl", "Alt": "alt"}[p] for p in parts[:-1]]  # Qt's Ctrl is macOS's Command
            self._os("key", KEYCODES[parts[-1].lower() if len(parts[-1]) == 1 else parts[-1]], *mods)
        else:
            self.ov.ui_input(action="key", key=name)
        self.settle()

    def type(self, text):
        """Text into what has the keyboard: each character as its keys (Shift for capitals and a US keyboard's shifted signs)."""
        if self.backend != "os":
            self.ov.ui_input(action="type", text=text)
            self.settle()
            return
        for ch in text:
            shift = ch.isupper() or ch in SHIFTED
            code = KEYCODES[SHIFTED.get(ch, ch.lower())]
            self._os("key", code, *(["shift"] if shift else []))
        self.settle()

    def at(self, kind, **where):
        r = self.ov.ui_locate(kind=kind, **where)
        return r["cx"], r["cy"]

    def press(self, kind, **where):
        self.click(*self.at(kind, **where))

    def menu(self, title, *items):
        self.press("menu", text=title)
        for item in items:
            self.press("menu_item", text=item)


def run(ov, hands, gpu, work):
    print("Menus and the layout tools", flush=True)
    ov.library_create(library="d", path="d.oalib")
    ov.layout_tech_set(library="d", tech="sg13g2")
    ov.cell_create(library="d", cell="c")
    ov.view_create(library="d", cell="c", view="layout", type="layout")
    w = dict(library="d", cell="c", view="layout")
    ov.editor_open(**w)
    ov.ui_console(visible=False)
    ov.layout_view_window(**w, x0=0, y0=0, x1=10, y1=10)  # microns: a known scale
    state = lambda: ov.layout_view_state(**w)  # noqa: E731
    shapes = lambda: ov.layout_objects_get(**w)["shapes"]  # noqa: E731
    box = lambda s: (min(p[0] for p in s["points"]), min(p[1] for p in s["points"]), max(p[0] for p in s["points"]), max(p[1] for p in s["points"]))  # noqa: E731
    tol = 2 / state()["scale"] + 5  # two pixels, and the grid

    hands.press("tree_item", text="Metal2")
    check(state()["current_layer"] == "10/0", f"a click in the layer panel chooses Metal2: {state().get('current_layer')}")

    hands.press("menu", text="Create")
    check(ov.ui_state()["popup"] == "QMenu", "a click on Create opens its menu")
    hands.press("menu_item", text="Rectangle")
    check(ov.ui_state()["popup"] == "" and state()["tool"] == "rect", "a click on Rectangle starts the tool and closes the menu")

    hands.click(*hands.at("layout_point", x=2000, y=2000))
    check(len(shapes()) == 0, "one click draws nothing yet")
    hands.click(*hands.at("layout_point", x=6000, y=5000))
    made = shapes()
    check(len(made) == 1 and made[0]["layer"] == 10, "the second click draws it, on Metal2")
    if made:
        b = box(made[0])
        check(all(abs(a - e) <= tol for a, e in zip(b, (2000, 2000, 6000, 5000))), f"where the mouse went: {b}")
        check(all(v % 5 == 0 for v in b), "on the manufacturing grid")
    if gpu:
        inside = ov.ui_pixel(x=hands.at("layout_point", x=4000, y=3500)[0], y=hands.at("layout_point", x=4000, y=3500)[1])
        outside = ov.ui_pixel(x=hands.at("layout_point", x=8500, y=8500)[0], y=hands.at("layout_point", x=8500, y=8500)[1])
        check(inside != outside, f"the screen shows it: {inside} inside, {outside} outside")
    hands.key("Esc")
    check(state()["tool"] == "select", "Esc ends the tool")

    hands.click(*hands.at("layout_point", x=4000, y=3500))
    check(state()["selection"] == [made[0]["id"]], f"a click on it selects it: {state()['selection']}, wanted {made[0]['id']}; {state()['status']}, tool {state()['tool']}")
    hands.click(*hands.at("layout_point", x=9000, y=9000))
    check(state()["selection"] == [], "a click on nothing clears the selection")
    hands.click(*hands.at("layout_point", x=4000, y=3500))

    hands.key("m")
    check(state()["tool"] == "move", "M starts Move")
    hands.click(*hands.at("layout_point", x=4000, y=3500))
    hands.click(*hands.at("layout_point", x=5000, y=4500))
    moved = box(shapes()[0])
    check(abs(moved[0] - 3000) <= 2 * tol and abs(moved[1] - 3000) <= 2 * tol, f"two clicks move it by their distance: {moved}")

    before = state()["window"]
    x0, y0 = hands.at("layout_point", x=8500, y=1000)
    hands.drag(x0, y0, x0 + 60, y0 - 40)
    after = state()["window"]
    check(after != before and len(shapes()) == 1, "a drag on the canvas pans, drawing nothing")
    scale = state()["scale"]
    hands.wheel(*hands.at("layout_point", x=5000, y=5000), 480)
    check(state()["scale"] != scale, f"the wheel zooms: scale {scale:.4f} to {state()['scale']:.4f}")
    ov.layout_view_window(**w, x0=0, y0=0, x1=10, y1=10)

    hands.click(*hands.at("layout_point", x=5000, y=4500))
    hands.menu("Edit", "Delete")
    check(shapes() == [], "Edit > Delete deletes the selection")
    hands.key("u")
    check(len(shapes()) == 1, "U undoes it")
    hands.key("Shift+U")
    check(shapes() == [], "Shift+U redoes it")
    hands.key("u")

    hands.key("p")
    check(state()["tool"] == "path", "P starts Path")
    for x, y in ((1000, 7000), (4000, 7000), (4000, 9000)):
        hands.click(*hands.at("layout_point", x=x, y=y))
    hands.key("Return")
    path = [s for s in shapes() if s["kind"] == "path"]
    check(len(path) == 1 and len(path[0]["points"]) == 3 and path[0]["width"] == 200, "three clicks and Return make a path at the metal's width")

    hands.key("Esc")
    hands.click(*hands.at("layout_point", x=1000, y=7000))
    selected = state()["selection"]
    hands.key("Backspace")
    check(selected and not [s for s in shapes() if s["kind"] == "path"], "Backspace deletes too")
    hands.key("u")

    hands.key("Shift+P")
    for x, y in ((7000, 7000), (9000, 7000)):
        hands.click(*hands.at("layout_point", x=x, y=y))
    hands.double(*hands.at("layout_point", x=9000, y=9000))
    polygons = [s for s in shapes() if s["kind"] == "polygon" and s["points"][0][1] > 6000]
    check(len(polygons) == 1, f"a double click closes a polygon: {[(x['kind'], x['points'][:4]) for x in shapes()]}, tool {state()['tool']}: {state()['status']}")
    hands.key("Esc")

    hands.key("k")
    hands.click(*hands.at("layout_point", x=1000, y=1000))
    hands.click(*hands.at("layout_point", x=4000, y=1000))
    rulers = state()["rulers"]
    check(len(rulers) == 1 and abs(abs(rulers[0][2] - rulers[0][0]) - 3000) <= 2 * tol, f"K and two clicks measure 3 um: {rulers}")
    hands.key("Shift+K")
    check(state()["rulers"] == [], "Shift+K clears it")

    print("The shell", flush=True)
    for stage in ("rtl", "verify", "implement", "test", "simulate", "design"):
        hands.press("rail", text=stage)
        check(ov.ui_state()["stage"] == stage, f"a click on the rail shows {stage}")
    hands.key("Ctrl+3")
    check(ov.ui_state()["stage"] == "simulate", "Ctrl+3 shows the third stage")
    hands.key("Ctrl+1")
    check(ov.ui_state()["stage"] == "design", "Ctrl+1 the first")
    hands.press("console")
    check(ov.ui_state()["console"] is True, "the rail's button opens the command window")
    hands.press("console")
    hands.menu("Options", "Appearance", "Light")
    check(ov.ui_state()["appearance"] == "light", "Options > Appearance > Light, through a submenu")
    if gpu:
        canvas_light = ov.ui_pixel(x=hands.at("layout_point", x=9500, y=500)[0], y=hands.at("layout_point", x=9500, y=500)[1])
    hands.menu("Options", "Appearance", "Dark")
    check(ov.ui_state()["appearance"] == "dark", "and back to Dark")
    if gpu:
        canvas_dark = ov.ui_pixel(x=hands.at("layout_point", x=9500, y=500)[0], y=hands.at("layout_point", x=9500, y=500)[1])
        check(canvas_light != canvas_dark, f"the canvas really changes: {canvas_light}, {canvas_dark}")

    hands.press("rail", text="implement")
    hands.press("button", text="New run…")
    check(ov.ui_state()["modal"] == "New implementation run", f"New run opens its dialog: {ov.ui_state()['modal']!r}")
    hands.press("button", text="Run")
    check(ov.ui_state()["modal"] == "New implementation run", "Run with nothing filled in keeps the dialog open, with why")
    hands.press("button", text="Cancel")
    check(ov.ui_state()["modal"] == "", "Cancel closes it")
    check(ov.flow_list() == [], "and started nothing")

    print("Verilog, by hand", flush=True)
    src = os.path.join(work, "blink.v")
    with open(src, "w") as f:
        f.write("module blink(input clk, output reg q);\n  always @(posedge clk) q <= ~q;\nendmodule\n")
    ov.rtl_design_set(design="blink", verilog=[src], top="blink")
    hands.press("rail", text="rtl")
    hands.press("tree_item", text="blink.v")
    hands.double(*hands.at("tree_item", text="blink.v"))
    check(ov.ui_state()["active_title"] == "blink.v", f"a double click on a file opens it: {ov.ui_state()['active_title']}")
    hands.press("button", text="Check")
    check(ov.rtl_view_state(file=src)["status"] == "No errors", f"Check says so: {ov.rtl_view_state(file=src)['status']}")
    ov.rtl_view_text(file=src, text="module blink(input clk, output reg q);\n  always @(posedge clk) q <= ~r;\nendmodule\n")
    check(ov.rtl_view_state(file=src)["modified"] is True, "an edit is unsaved")
    hands.press("button", text="Check")
    st = ov.rtl_view_state(file=src)
    check(st["modified"] is False and st["problems"] >= 1 and "error" in st["status"], f"Check saves it and lists the mistake: {st}")
    hands.key("Ctrl+S")
    ov.ui_tab_close(title="blink.v")
    hands.press("tab", text="c layout")

    print("A schematic, by hand", flush=True)
    ov.view_create(library="d", cell="c", view="schematic", type="schematic")
    sch = dict(library="d", cell="c", view="schematic")
    ov.editor_open(**sch)
    ov.editor_fit(**sch)
    hands.key("w")
    check(ov.editor_state(**sch)["prompt"].startswith("Wire"), f"W starts a wire, the tab having the keyboard as soon as it opens: {ov.editor_state(**sch)['prompt']!r}, focus {ov.ui_state()['focus']}")
    for x, y in ((-200, 100), (200, 100)):
        hands.click(*hands.at("editor_point", x=x, y=y))
    hands.double(*hands.at("editor_point", x=200, y=-100))
    wires = ov.view_get(**sch)["wires"]
    check(len(wires) == 1 and wires[0]["points"] == [[-200, 100], [200, 100], [200, -100]], f"clicks and a double click draw it, snapped: {wires}")
    hands.key("Esc")
    hands.press("tab", text="c layout")
    check(ov.ui_state()["active_title"] == "c layout", "a click on a tab switches to it")
    hands.press("tab_close", text="c schematic")
    check("c schematic" not in ov.ui_state()["tabs"], "its close button closes it")

    print("The hierarchy editor", flush=True)
    part = lambda cell, view="schematic": dict(library="d", cell=cell, view=view)  # noqa: E731
    ov.cell_create(library="d", cell="r")
    ov.view_create(**part("r", "symbol"), type="symbol")
    for pin, y in (("P", 100), ("N", -100)):
        ov.pin_add(**part("r", "symbol"), name=pin, direction="inputOutput", x=0, y=y)
    ov.cell_prop_set(library="d", cell="r", key="spice", value={"prefix": "R", "template": "[|P] [|N] 1k"})
    ov.cell_create(library="d", cell="div")
    ov.view_create(**part("div"), type="schematic")
    for name, y, top, bottom in (("R1", 300, "a", "m"), ("R2", -300, "m", "b")):
        ov.instance_add(**part("div"), master_library="d", master_cell="r", name=name, x=0, y=y)
        ov.label_add(**part("div"), name=top, x=0, y=y + 100)
        ov.label_add(**part("div"), name=bottom, x=0, y=y - 100)
    for pin, y in (("a", 600), ("b", -600)):
        ov.pin_add(**part("div"), name=pin, direction="inputOutput", x=-500, y=y)
    ov.symbol_generate(library="d", cell="div")
    ov.view_create(**part("div", "extracted"), type="extracted")
    ov.prop_set(**part("div", "extracted"), key="ports", value=["a", "b"])
    ov.prop_set(**part("div", "extracted"), key="netlist", value="Rlayout a b 2.2k\n")
    ov.cell_create(library="d", cell="bench")
    ov.view_create(**part("bench"), type="schematic")
    ov.instance_add(**part("bench"), master_library="d", master_cell="div", name="X1", x=0, y=0)
    for pin in ov.view_get(**part("div", "symbol"))["pins"]:
        ov.label_add(**part("bench"), name="n_" + pin["name"], x=pin["at"][0], y=pin["at"][1])
    ov.view_create(**part("bench", "config"), type="config")
    cfg = part("bench", "config")
    uses = lambda cell: next((c.get("uses", "none") for c in ov.config_get(**cfg)["cells"] if c["cell"] == cell), None)  # noqa: E731
    ov.editor_open(**cfg)
    check(ov.ui_state()["active_title"] == "bench config" and ov.config_get(**cfg)["top"] == "", "a config view opens as a tab, with no top yet")
    hands.press("button", text="Apply")
    check(ov.config_get(**cfg)["top"] == "d/bench/schematic" and uses("div") == "schematic" and uses("r") == "spice",
          f"Apply writes the top it offered, and the cells resolve: {ov.config_get(**cfg)}")
    hands.press("field", text="Bind div")
    check(ov.ui_state()["popup"] != "", f"a click on a cell's Bind to opens its list: {ov.ui_state()['popup']!r}")
    hands.press("option", text="extracted")
    check(ov.ui_state()["popup"] == "" and ov.config_get(**cfg)["bindings"] == {"d/div": "extracted"} and uses("div") == "extracted" and uses("r") is None,
          f"a click on extracted binds the cell: {ov.config_get(**cfg)['bindings']}")
    check("Rlayout a b 2.2k" in ov.netlist(**cfg), "and the netlist is the extraction's")
    hands.press("field", text="Bind div")
    hands.press("option", text="(view list)")
    check(ov.config_get(**cfg)["bindings"] == {} and uses("div") == "schematic", "choosing (view list) unbinds it")
    hands.press("field", text="View list")
    hands.key("Ctrl+A")
    ov.ui_input(action="type", text="extracted schematic spice")
    hands.settle()
    hands.key("Return")
    check(ov.config_get(**cfg)["viewList"] == ["extracted", "schematic", "spice"] and uses("div") == "extracted", f"a view list typed and entered is written: {ov.config_get(**cfg)['viewList']}")
    hands.press("tab_close", text="bench config")
    unbound = [x["text"] for x in ov.ui_actions() if not x["command"]]
    check(unbound == [], f"and every control there names its command {unbound}")

    print("Menus and a form's choices", flush=True)
    hands.press("tab", text="Start")
    hands.menu("File", "New View…")
    check(ov.ui_state()["modal"] == "view_create", f"File > New View… opens its form: {ov.ui_state()['modal']!r}")

    def right(field):
        x, y = hands.at("field", text=field)
        if hands.backend == "os":
            hands._os("click", x, y, "right")
        else:
            ov.ui_input(action="click", x=x, y=y, button="right")
        hands.settle()
    right("library")
    hands.press("menu_item", text="d")
    check(ov.ui_locate(kind="field", text="library").get("text") == "d", "a right click on a field offers the workspace's libraries; one chosen fills it")
    right("cell")
    hands.press("menu_item", text="c")
    check(ov.ui_locate(kind="field", text="cell").get("text") == "c", "and the cell field then offers that library's cells")
    hands.press("button", text="Cancel")
    for menu, item, title in (("Help", "Command Reference", "Command Reference"), ("Help", "User Guide", "User Guide"), ("Options", "Keyboard Shortcuts…", "Keyboard Shortcuts")):
        hands.menu(menu, item)
        check(ov.ui_state()["active_title"] == title, f"{menu} > {item} shows it in a tab: {ov.ui_state()['active_title']!r}")
        hands.press("tab_close", text=title)
    check(ov.ui_input_dropped() == 0, f"no input went nowhere: {ov.ui_input_dropped()} dropped")

    print("A process kit, by hand", flush=True)

    def choose(field, value):  # one entry of a form's list
        hands.press("field", text=field)
        hands.press("option", text=value)
    hands.menu("File", "New Process Kit…")
    hands.press("field", text="kit")
    hands.type("hand")
    choose("extends", "ihp-sg13g2")
    hands.press("button", text="Run")
    check([k["extends"] for k in ov.kit_list() if k["name"] == "hand" and k["ok"]] == ["ihp-sg13g2"], "New Process Kit… makes one that extends SG13G2, chosen from the list")
    hands.menu("File", "Change Process Kit…")
    choose("kit", "hand")
    hands.press("field", text="path")
    hands.type('["layout", "metals", "Metal2", "min_width_um"]')
    hands.press("field", text="value")
    hands.type("0.4")
    hands.press("button", text="Run")
    widths = {x["layer"]: x["min_width_um"] for x in ov.kit_get(kit="hand")["layout"]["metals"]}
    check(widths["Metal2"] == 0.4 and widths["Metal3"] == 0.2, f"Change Process Kit… changes one number of it: {widths}")
    check("hand" in ov.layout_tech_get(), "and its process is there to attach")

    print("Script consoles", flush=True)
    hands.menu("Tools", "Tcl Console")
    check(ov.ui_state()["active_title"] == "Tcl", f"Tools > Tcl Console opens a tab: {ov.ui_state()['active_title']!r}")
    hands.press("field", text="Tcl input")
    cells = len(ov.cell_list(library="d"))
    hands.type("set n [llength [cell_list -library d]]")
    hands.key("Return")
    hands.type("cell_create -library d -cell from_tcl")
    hands.key("Return")
    log = ov.ui_locate(kind="field", text="Tcl output").get("text", "")
    check("from_tcl" in ov.cell_list(library="d") and f"\n{cells}\n" in log, f"typed Tcl runs the app's commands and shows their results: {log[-120:]!r}")
    hands.key("Up")
    check(ov.ui_locate(kind="field", text="Tcl input")["text"] == "cell_create -library d -cell from_tcl", "Up brings back the last line")
    hands.menu("Tools", "Python Console")
    for _ in range(100):  # python3 starts and connects first
        if ov.ui_state()["active_title"] == "Python":
            break
        time.sleep(0.1)
    check(ov.ui_state()["active_title"] == "Python", f"Tools > Python Console opens a tab: {ov.ui_state()['active_title']!r}")
    hands.press("field", text="Python input")
    hands.type('for c in ov.cell_list(library="d"):')
    hands.key("Return")
    hands.type('    print("cell", c)')
    hands.key("Return")
    hands.key("Return")  # the block ends on an empty line, as in python's own prompt
    for _ in range(50):  # python answers on its own time
        log = ov.ui_locate(kind="field", text="Python output").get("text", "")
        if "cell from_tcl" in log:
            break
        time.sleep(0.1)
    check("cell c" in log and "cell from_tcl" in log, f"a typed Python block runs against the app: {log[-120:]!r}")
    for title in ("Python", "Tcl"):
        hands.press("tab_close", text=title)

    print("S parameters on a Smith chart", flush=True)
    for name, spice in (("prt", {"prefix": "V", "template": "[|P] [|N] portnum 1"}), ("load", {"prefix": "R", "template": "[|P] [|N] 50"})):
        ov.cell_create(library="d", cell=name)
        ov.view_create(**part(name, "symbol"), type="symbol")
        for pin, y in (("P", 100), ("N", -100)):
            ov.pin_add(**part(name, "symbol"), name=pin, direction="inputOutput", x=0, y=y)
        ov.cell_prop_set(library="d", cell=name, key="spice", value=spice)
    ov.cell_create(library="d", cell="match")
    ov.view_create(**part("match"), type="schematic")
    for name, master, x in (("P1", "prt", 0), ("R1", "load", 500)):
        ov.instance_add(**part("match"), master_library="d", master_cell=master, name=name, x=x, y=0)
        for net, y in (("in", 100), ("gnd!", -100)):
            ov.label_add(**part("match"), name=net, x=x, y=y)
    srun = ov.simulate(**part("match"), cards=[".sp dec 5 1meg 1g"])["run"]
    ov.waveform_add(run=srun, expression="SP(1, 1)")
    hands.press("button", text="Smith Chart")
    check(ov.waveform_state(run=srun)["smith"], "Smith Chart, pressed on the viewer's toolbar, turns the plot into one")
    hands.press("plot")
    row = ov.waveform_state(run=srun)["readout"][1]
    check(row[0] == "SP(1, 1)" and row[1].endswith("z = 1"), f"a click at its centre reads a matched load: {row}")
    hands.press("button", text="Smith Chart")
    ov.waveform_cursor(run=srun, cursor="B", x=1e8)
    now = ov.waveform_state(run=srun)
    check(not now["smith"] and now["readout"][0][2] == "100M", f"pressed again, back to its frequency; waveform_cursor places B: {now['readout'][0]}")
    hands.press("tab_close", text=ov.ui_state()["active_title"])

    print("Menu items of one's own", flush=True)
    ov.menu_item_set(menu="My Tools", text="Describe this cell", command="console_eval", arguments={"language": "tcl", "code": "puts {cell {cell} of {library}}"})
    ov.menu_item_set(menu="My Tools", text="New cell here", command="cell_create", arguments={"library": "{library}"}, key="Ctrl+Alt+9")
    check("My Tools" in ov.ui_state()["menus"] and os.path.isfile(os.path.join(work, "openvlsi.menus.json")), f"a script adds a menu, kept beside the workspace: {ov.ui_state()['menus']}")
    ov.editor_open(**part("div"))
    hands.menu("My Tools", "Describe this cell")
    hands.settle()
    check("cell div of d" in ov.ui_locate(kind="field", text="Tcl output").get("text", ""), f"its item, clicked, runs its script on the open cellview: {ov.ui_locate(kind='field', text='Tcl output').get('text', '')[-60:]!r}")
    hands.press("tab", text="div schematic")
    hands.menu("My Tools", "New cell here")
    check(ov.ui_state()["modal"] == "cell_create", f"one whose command needs more opens its form: {ov.ui_state()['modal']!r}")
    hands.press("field", text="cell")
    hands.type("fromMenu")
    hands.press("button", text="Run")
    check("fromMenu" in ov.cell_list(library="d"), "filled and run, it does it")
    for item, why in (({"command": "no_such"}, "no command"), ({"command": "cell_create", "arguments": {"colour": 1}}, "takes no 'colour'"), ({"command": "cell_create", "key": "Ctrl+Alt+9"}, "New cell here's")):
        try:
            ov.menu_item_set(menu="My Tools", text="Bad", **item)
            said = ""
        except Exception as e:  # noqa: BLE001
            said = str(e)
        check(why in said, f"an item that could not work is refused: {said!r}")
    ov.menu_item_remove(menu="My Tools", text="New cell here")
    ov.menu_item_remove(menu="My Tools", text="Describe this cell")
    check("My Tools" not in ov.ui_state()["menus"] and ov.menu_items() == [], "taken out, the menu goes with the last of them")
    for title in [t for t in ov.ui_state()["tabs"] if t in ("Tcl", "div schematic")]:
        hands.press("tab_close", text=title)

    print("A matched pair, by hand", flush=True)
    ov.library_create(library="sg13g2", path="fakepdk.oalib")  # the PDK's transistor by name: enough to say two are matched
    ov.cell_create(library="sg13g2", cell="sg13_lv_nmos")
    ov.view_create(library="sg13g2", cell="sg13_lv_nmos", view="symbol", type="symbol")
    ov.shape_add(library="sg13g2", cell="sg13_lv_nmos", view="symbol", kind="rect", layer="device", points=[[-50, -50], [50, 50]])
    ov.cell_create(library="d", cell="dp")
    dp = part("dp")
    ov.view_create(**dp, type="schematic")
    for name, x in (("M1", 0), ("M2", 400)):
        ov.instance_add(**dp, master_library="sg13g2", master_cell="sg13_lv_nmos", name=name, x=x, y=0)
    ov.editor_open(**dp)
    ov.editor_fit(**dp)
    hands.click(*hands.at("editor_point", x=0, y=0))
    hands.click(*hands.at("editor_point", x=400, y=0), modifiers=["shift"])
    hands.key("Shift+M")
    check([c["instances"] for c in ov.constraint_list(**dp)] == [["M1", "M2"]], f"two transistors clicked, Shift+M matches them: {ov.constraint_list(**dp)}, {ov.editor_state(**dp)}")
    hands.menu("Edit", "Unmatch")
    check(ov.constraint_list(**dp) == [], "Edit > Unmatch takes it back")
    hands.press("tab_close", text="dp schematic")

    print("A guard ring, a chop, and a proof, by hand", flush=True)
    ov.cell_create(library="d", cell="ringed")
    r = dict(library="d", cell="ringed", view="layout")
    ov.view_create(**r, type="layout")
    ov.layout_shape_add(**r, layer="Metal2", kind="rect", points=[[2000, 4000], [8000, 5000]])
    ov.editor_open(**r)
    ov.layout_view_window(**r, x0=0, y0=0, x1=10, y1=10)
    objects = lambda: ov.layout_objects_get(**r)  # noqa: E731
    hands.key("Shift+G")
    check(ov.ui_state()["modal"] == "" and "select" in ov.layout_view_state(**r)["status"], f"Shift+G with nothing chosen says what to do: {ov.layout_view_state(**r)['status']!r}")
    hands.click(*hands.at("layout_point", x=5000, y=4500))
    hands.key("Shift+S")
    check(ov.ui_state()["modal"] == "layout_chop", f"Shift+S with a rectangle chosen opens Chop's form: {ov.ui_state()['modal']!r}")
    hands.press("field", text="window")
    hands.type("[4000, 3000, 5000, 6000]")
    hands.press("button", text="Run")
    left = sorted(box(s) for s in objects()["shapes"])
    check(left == [(2000, 4000, 4000, 5000), (5000, 4000, 8000, 5000)], f"its window typed and Run pressed, the rectangle is in two: {left}")
    hands.click(*hands.at("layout_point", x=3000, y=4500))
    hands.menu("Create", "Guard Ring…")
    check(ov.ui_state()["modal"] == "layout_guard_ring", f"Create > Guard Ring… opens its form: {ov.ui_state()['modal']!r}")
    hands.press("button", text="Run")
    rings = [i["cell"] for i in objects()["instances"]]
    check(ov.ui_state()["modal"] == "" and len(rings) == 1 and rings[0].startswith("guard_ptap_"), f"Run draws the ring around it: {rings}")
    hands.key("u")
    check(objects()["instances"] == [], "U takes it away")
    hands.key("Shift+D")
    check(ov.ui_state()["modal"] == "layout_device", f"Shift+D opens Device's form: {ov.ui_state()['modal']!r}")
    choose("device", "rppd")
    hands.press("field", text="params")
    hands.type('{"w": "0.5u", "l": "2u"}')
    hands.press("button", text="Run")
    hands.click(*hands.at("layout_point", x=9000, y=9000))
    hands.key("Esc")
    check([i["cell"] for i in objects()["instances"]] == ["rppd_w500_l2000"], f"a device of the kit, chosen from its list, drawn and placed where clicked: {objects()['instances']}")

    if any(x["name"] == "yosys" and x["found"] for x in ov.flow_tools()):
        proof = os.path.join(work, "proof.v")
        with open(proof, "w") as f:
            f.write("module proof(input clk, input rst, output reg [3:0] n);\n  always @(posedge clk) if (rst) n <= 0; else if (n < 9) n <= n + 1;\n`ifdef FORMAL\n  always @(posedge clk) begin\n"
                    "    holds: assert (n < 10);\n    breaks: assert (n < 7);\n  end\n`endif\nendmodule\n")
        ov.rtl_design_set(design="proof", verilog=[proof], top="proof")
        hands.press("rail", text="rtl")
        hands.double(*hands.at("tree_item", text="proof.v"))
        hands.press("button", text="Prove")
        for _ in range(200):
            done = [x for x in ov.formal_list() if x["design"] == "proof" and x["state"] != "running"]
            if done:
                break
            time.sleep(0.1)
        time.sleep(1.5)  # the tab looks once a second
        verdict = ov.formal_view(run="proof/properties.1")
        check(ov.ui_state()["active_title"] == "proof properties.1" and verdict == "1 of 2 hold", f"Prove, pressed in the source's tab, opens the proof: {ov.ui_state()['active_title']!r}, {verdict!r}")
        hands.press("button", text="Show Source")
        check(ov.ui_state()["active_title"] == "proof.v" and ov.rtl_view_state(file=proof)["line"] == 6, f"and Show Source goes to the assertion that breaks: line {ov.rtl_view_state(file=proof)['line']}")
        hands.press("rail", text="verify")
        hands.press("button", text="Prove Properties…")
        check(ov.ui_state()["modal"] == "formal_prove", f"the Verify stage has a form for it too: {ov.ui_state()['modal']!r}")
        hands.press("button", text="Cancel")
        hands.press("rail", text="implement")
        hands.press("button", text="New run…")
        for name, text in (("Design", "x1"), ("Top module", "proof"), ("Source path", proof)):
            hands.press("field", text=name)
            hands.key("Ctrl+A")
            hands.type(text)
        hands.key("Return")
        hands.press("field", text="Explore")
        hands.type("PLACE_DENSITY")
        hands.press("button", text="Run")
        check("Explore is NAME=value" in ov.ui_locate(kind="field", text="Error").get("text", "") and ov.flow_explore_list() == [], "New run's Explore field says how to write a sweep, and starts nothing it cannot read")
        hands.press("field", text="Explore")
        hands.key("Ctrl+A")
        hands.key("Backspace")
        hands.press("field", text="Blocks")
        hands.type("x1/run.9")
        hands.press("button", text="Run")
        check("no implementation run 'x1/run.9'" in ov.ui_locate(kind="field", text="Error").get("text", "") and ov.flow_list() == [], f"and its Blocks field refuses a run that is not there: {ov.ui_locate(kind='field', text='Error').get('text', '')!r}")
        hands.press("button", text="Cancel")
        for title in ("proof properties.1", "proof.v"):
            hands.press("tab_close", text=title)

    print("Jobs", flush=True)
    # a job of another process (this one), as a script's or an agent's is: its directory, its record, its growing log
    job = os.path.join(work, "testing", "watched", "run.1")
    os.makedirs(job)
    def record(**more):
        with open(job + ".tmp", "w") as f:
            json.dump({"run": "watched/run.1", "name": "watched", "kind": "testbench", "state": "running", "pid": os.getpid(), "started": time.time(), **more}, f)
        os.replace(job + ".tmp", os.path.join(job, "run.json"))
    def until(what):
        for _ in range(100):
            if what():
                return True
            time.sleep(0.1)
        return False
    field = lambda name: ov.ui_locate(kind="field", text=name).get("text", "")
    hands.menu("Tools", "Jobs")
    log = open(os.path.join(job, "sim.log"), "w")
    print("compiling", file=log, flush=True)
    record()
    def there():
        try:
            return hands.at("tree_item", text="Test")
        except openvlsi.OpenVlsiError:
            return None
    check(until(there), "a job another process started appears in Jobs by itself")
    hands.press("tree_item", text="Test")
    check(until(lambda: "compiling" in field("Job log")), f"chosen, it shows what it has printed: {field('Job log')!r}")
    print("vector 63 passed", file=log, flush=True)
    check(until(lambda: "vector 63 passed" in field("Job log")) and field("Job log").count("compiling") == 1, f"and what it prints next, as it comes: {field('Job log')!r}")
    record(state="done", passed=True, finished=time.time() + 5)
    listed = lambda: [j for j in ov.jobs_list() if j["job"] == "testing/watched/run.1"][0]
    check(until(lambda: listed().get("result") == "passed"), f"its end is in the list: {listed()}")
    hands.press("tab", text="Commands")
    check(until(lambda: "Test watched (testing/watched/run.1) passed" in field("Command log")), f"and in the command log: {field('Command log')[-160:]!r}")
    log.close()
    ov.ui_console(visible=False)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--app", required=True)
    p.add_argument("--mcp", required=True)
    p.add_argument("--backend", default="qt", choices=["qt", "os"])
    p.add_argument("--os-input", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "os_input"))
    p.add_argument("--keep")
    a = p.parse_args()
    a.app, a.mcp, a.os_input = (os.path.abspath(x) for x in (a.app, a.mcp, a.os_input))  # before the chdir below
    if a.backend == "os":
        if not os.path.exists(a.os_input):
            print("os_input is not built: it is macOS only")
            return 3
        if subprocess.run([a.os_input, "trusted"], capture_output=True, text=True).stdout.strip() != "yes":
            print("macOS has not given this terminal Accessibility permission, so its events would not arrive.\n"
                  "Add it in System Settings > Privacy & Security > Accessibility, then run this again.")
            return 3
    work = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp(prefix="uitest")
    if a.keep:
        shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work, exist_ok=True)
    os.chdir(work)
    libs = os.path.join(work, "openvlsi.libs")
    env = dict(os.environ, HOME=work)
    gpu = env.get("QT_QPA_PLATFORM") != "offscreen"
    app = subprocess.Popen([a.app, "--window-menus", libs], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        ov = None
        for _ in range(100):
            time.sleep(0.2)
            ov = openvlsi.connect(libs, mcp=a.mcp)
            if any(t["name"] == "ui_input" for t in ov.commands()):
                break
            ov.close()
            ov = None
        if ov is None:
            print("FAILED: the app did not answer")
            return 1
        ov.ui_raise()
        time.sleep(0.5)
        run(ov, Hands(ov, a.backend, a.os_input), gpu, work)
        ov.ui_quit()
        ov.close()
        app.wait(timeout=20)
    finally:
        if app.poll() is None:
            app.kill()
        if not a.keep:
            shutil.rmtree(work, ignore_errors=True)
    print(("PASSED" if not FAILS else "FAILED") + f": {PASSES} of {PASSES + len(FAILS)} checks ({a.backend}, {'a real window' if gpu else 'offscreen'})")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
