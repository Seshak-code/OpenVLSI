# Active Context

**Last session: Claude Code (dev), 2026-12-26 — SkyWater's transistors simulate, on `rebuild/kit-models` (on top of #76: open its PR once that and TreeSPICE #41 are merged; then the engine pointer goes to #41's merge commit)**

- **Done:** `$MODELS/` and `$OSDI/` in a kit's models, `kit_install {models, osdi}`; `kits/sky130hd/models/sky130.lib` (tt, ff, ss, sf, fs, ll, hh). The models: `datasets/pdk/sky130_fd_pr` (70 files, 23.8 MB, SkyWater's
  commit f62031a, downloaded with the owner's permission; git-ignored). The owner has not been asked for `cells/cap_mim_m3`: the kit has the capacitor's area and edge values itself.
- **Engine (TreeSPICE #41):** `$` comments; `.options wnflag=1` (a bin by width a finger: by the total width `pfet_01v8` at ss gets a negative mobility).
- **Extraction:** `sa`, `sb`, `sd` measured in the drawing (without them SkyWater's n-devices are 15 % strong and its p-devices 17 % weak); a transistor's fingers found in the drawing when a deck's own joining loses them
  (SkyWater's does); source and drain areas by the net each diffusion is on (KLayout adds them up without looking: even finger counts came out half and half, on SG13G2 too).
- **Not there:** Monte Carlo on SkyWater (its published files draw no random numbers; Spectre's statistics blocks do); a schematic assumes the diffusions our generator draws.
- **Checks:** `kit_gate` 70 (delays against SkyWater's Liberty: the laid-out inverter within 3 %, NAND within 6 %).
- **Next:** SkyWater's and any process's standard cells, pads, seal ring and fill from the kit; a kit editor in the window.

---

**Before that: Claude Code (dev), 2026-12-25 — extraction on any process, on `rebuild/kit-extract` (PR #76)**

- **Done:** `verify_extract` by the kit: a metal's `height_um`, `thickness_um`, `ohm_sq` (or `area_ff_um2`, `edge_ff_um`), `layout.permittivity`, a via's `ohm`, `planar.contact_ohm`, a device's `extracted`; without a deck
  each net's metal is traced in the drawing from the terminals LVS paired (`terminals.json` of the run). A kit that extends a flow platform finds its files and runs the flow (`flow::platformDir`).
- **Checks:** `kit_gate` (63, 65 with OpenVAF), IHP's 79 cells and two older workspaces extracted by the old program and the new: the same but for KLayout's own scatter in counting squares; 132 SkyWater cells, three ways.
- **Known:** one insulator between wires (SkyWater's li1 32 % low beside a neighbour, met5 19 %, by OpenRCX's table).
- **Also done:** a kit's `devices.models` may be `.va` files (`sim::compileVerilogAFile`); `kit_gate` tests it where OPENVAF is set.
- **Next:** SkyWater's SPICE models (ask first: a download); then cells, pads, seal ring, fill, a kit editor in the window.

**Before that: Claude Code (dev), 2026-12-25 — LVS on any process, on `rebuild/kit-lvs` (on top of #74: open its PR once that is merged)**

- **Done:** devices' `lvs`, `pins`, `params`, `netlist` and `models` in a kit; `kit_install`; `verify_lvs` on a process with no deck (`layout::boxesDeck`: generated devices as boxes on their terminals);
  `checks.lvs.edits` (SkyWater's substrate); p-devices of two bodies get two wells (one had shorted them). `schematicDevices` (`cmd/devices`) is what layout_generate and LVS both take a schematic for.
- **Two holes in LVS itself, closed, every process:** `readLvsReport` skipped a status with a message beside it (`X(a A S B('... could not be compared'))`): a circuit KLayout had given up on read as a match.
  None of 1,505 reports kept here had hidden one. And a pin on metal that reaches nothing matched, as decks drop floating nets (`flow::loosePins`).
- **Checked:** `kit_gate` puts four faults into a cell of each kind (a wire gone, a short, pins traded, another size); each is caught. 132 of 132 SkyWater cells clean and matched.
- **Lesson:** test a check by what it must refuse. All of this matched at first.
- **Next:** extraction by the kit.

---

**Last session: Claude Code (dev), 2026-12-25 — devices from the kit, on `rebuild/kit-devices` (after #73, merged)**

- **Done:** a kit's `devices` (docs/kits.md): the recipes of `layout/pcell` know no process any more; `make: script` runs the kit's own Python (`cmd/devices`); `layout_devices`, `layout_device`, Create > Device…
  (Shift+D). Metals and cuts are full layers (SkyWater's are on datatypes 20 and 44). `layout_generate` places by the kit's `placement`. sky130hd has a layout and devices.
- **Checked:** 4,052 generator calls and 79 routed cells of SG13G2 the same, shape for shape, as before; 132 of SkyWater's own cells (those of 40 transistors or fewer, none narrower than 0.42 um) laid out,
  routed and clean under its deck. `tools/kit_gate.py` steps 5 and 6.
- **Learned:** SkyWater's CDL writes sizes both as `1.0` and `1000000u`. It wants no contacts at a guard ring's corners, and a two-row pair needs the gate spacing asked for: SG13G2 had it by luck.
- **Next:** what LVS, extraction and the device library know of devices, from the kit (docs/rebuild.md, "Any process, and anyone", 1.3).

---

**Last session: Claude Code (dev), 2026-12-25 — process kits as files, on `rebuild/process-kits` (after #72, merged)**

- **Owner (2026-12-25):** anyone learns, builds and ships open chips here; a small company brings its own process, any material, everything open to change. Order: docs/rebuild.md, "Any process, and anyone".
  One pull request a piece of work now.
- **Done:** `kit/` (kits from the workspace, the user's folder, the app; `extends` merges row by row; every problem with its place), `kits/` (the three processes, written out from the old tables and shown
  equal to them), `layout/tech` and `flow::platforms()` read them, `layout/drc` (a KLayout check from a kit's metals, vias and rules), `kit_list/get/check/create/set`, File > New, Change, Check Process Kit.
  A library keeps its process's database unit; layouts of two units do not mix. The router's distances come from the process (SG13G2's 79 cells route exactly as before).
- **Learned:** KLayout's `two_opposite_sides_allowed` judges a side piece by piece: a cut half over a wider pad fails. `json["key"]` on a QJsonObject that is not const puts the key there: `.value()`.
  A file's time in milliseconds and its size do not tell two quick edits apart. `tools/ui_build_test.py` misplaces clicks on a busy machine: run it alone.
- **Next:** the device generators from the kit.

---

**Last session: Claude Code (dev), 2026-12-25 — the suite, continued, on `rebuild/suite2`: OpenVLSI #71 and TreeSPICE #40, both merged by the owner 2026-12-25; the engine pointer is #40's merge commit**

- **Done, each with its check:**
  - Gate-level tests read all of their delays: Icarus stops at an SDF's first bus bit and at a memory's conditional checks, so every cell after a memory had run with none
    (`sdfForIcarus`; a run whose delays were not all read fails). The PDK's macro models come with the test, their delayed pins driven. `tools/rv32i/tb_core.v` in m7_gate.
  - Coverage: `test_run {coverage, engine}` in Verilator, `test_coverage`, `coverage_view` (a tab). `flow/coverage`.
  - The voltage drop over time held to the transistors (`tools/drop_check.py`, about 20 minutes, by hand): it was 2.7 times too high. Events priced by Liberty in the recording's state
    (`readEnergies`), pulses 2.5 slews long, a register's after its edge. Now 1.32 on average, 1.06 to 1.66 for nine cells in ten.
  - TreeSPICE: `.options minbreak`, the energy check no longer walks every capacitor per source (RV32I's grid: 568 s to 50), an unknown `.save` name refused before the run.
  - `flow_eco` (swap, buffer, connect, repair margins, on the finished placement), `flow_cell_alternatives`, the timing tab's right click. m5_gate step_eco.
  - `constraint_add {type: current_mirror}`, `layout_pcell_mirror` (`commonCentroid`); m3_gate step_mirror. ADE accuracy presets.
  - `flow_run {clock_gating}`: RV32I 1.82 mW to 1.07, peak current 186 mA to 23, proven (`withoutClockGates`); m5_gate `--gating`; with scan chains too (`scanClockGate`, `dft::Circuit::clockGates`). `flow_explore {runs}`: a Gaussian process chooses
    (`flow/search.h`). `constraint_add {type: symmetry}`. Monte Carlo by Latin hypercube (`sampling: lhs`; TreeSPICE's `.options lhs= sample=`). Assertions, cover statements, states.
  - `flow_floorplan`, `flow_run {die_um, macros}`, a run's Floorplan tab (`floorplan_view`, `floorplan_view_change`). `power_analyze {package}`: the bond wires' R and L.
  - Gates on the final code: m5_gate `--pdk --osdi --blocks --scan` 98/98 (its transistor runs side by side now: the first time it ran to the end), m3_gate 100/100, m2_gate 40/40, m7_gate's
    characterization step (its scan-enable check restated).
  - Clock gates in `lib_characterize` and `lib_variation` (timed as a flip-flop of their enables whose output follows the clock); m7_gate's characterization step. Hold is judged at the latch's own node (15 % of the
    supply), as IHP's is: by the output alone it sat a picosecond from failing. Not explained: IHP's energy of an enable's edge is twice ours; its leakage is 11 % higher.
  - `verify_extract {resistance}` (the Verify panel's Extract menu): each net as a network by KLayout's `RNetExtractor`, contacts per transistor finger, a placed cell's pin one node. LVS names the shapes of a joined
    device's first finger only: the others come from its `each_combined_abstract`. Poly resistors' and MIMs' models have their contacts (IHP's `postsim` takes them out for an extraction that has them). m3_gate.
  - `verify_extract {coupling}`: `layout/field` (method of moments, two dimensions, milliseconds a case) prices edges that face each other and metal over metal. The LEF's edge capacitances already hold usual neighbours (they do not fall
    with height), so with coupling the ground part is solved for too. IHP's RCX table has zero coupling for Metal1: unusable. KLayout's `separation_check` finds nothing if the other region holds the first one's own shape, and its
    `shielded` does not clip edges partly hidden.
  - `test_spice {coupling}` (default true): the SPEF's coupling between nets, one capacitor a pair. gcd: 1,144, the same speed, edges move by up to 5 ps.
  - `dft_patterns {faults: bridge}` (`dft::bridges`): shorts between the nets with the most coupling in the SPEF, as stuck-at faults of a rewritten circuit, in rounds where sites together would loop. test_dft by brute force.
  - `layout_route` (`layout/route`, Route > All Nets): a maze router on a 50 nm grid, all metals, rip-up and reroute, then its own shapes mended (gaps filled, small pieces lengthened), then wires widened where there is room.
    Judged on IHP's cells imported by `netlist_import`: 79 of 79 DRC clean and LVS matched; that sweep (all cells, not only m3_gate's eleven) is the way to check a change to it. `layout_generate` puts ties along a long row (LU.a, LU.b).
    `layout_connectivity` counts the metal inside placed cells now. Nets that mirror each other about `connectivity.twice_axis` are routed once and imaged. `shields`: pieces of the ground beside a quiet net, optional one by one (`Router::needed`). LVS joins devices alike in series and drops the net between them: an
    extraction says so (`unmeasured_um2`).
  - `layout_generate` places a schematic's other cells by their own layouts (their pins are the terminals), so a hierarchy is laid out block by block: two op-amps and a bias, IHP's standard cells into a ring.
  - Config views bind one instance by its path (`config_set {instances}`, the hierarchy editor's Instances field): a cell that differs somewhere gets a subcircuit of its own, named by where it is.
  - Gates, 2026-12-25: m7_gate whole 77/77 and m1_gate whole (with `OPENVAF`) 29/29, both on `8b8337b`; m3_gate 124/124 on `8a85f85`; m5_gate `--blocks --scan --gating` with transistors 111/111 on `a353ad3`.
  - The run list says "not clean" (kept in `run.json` as `clean` when a run ends). `ui_grab` takes the open dialog. m5_gate `--blocks --scan --gating` with transistors 109/109 (before those two).
  - Buses in schematics: `sch::bits`, `sch::instances`, `sch::pins` (all users of a schematic read those, never the library's own); `instance_rename`; m7_gate step_bus. A made block's symbol and an SRAM's have a pin a bus (`portSymbol`); symbols made before keep a pin a bit.
  - `flow_run {power_grid}`: straps by layer (`flow::withStraps` edits whichever pdn.tcl the run uses), in New run and the Floorplan tab.
  - `netlist_import` (CDL, SPICE); m7_gate step_import.
  - `veriloga` views (`sim/veriloga`, `veriloga_set`, `veriloga_get`; the netlist view edits them). Needs OpenVAF: on this Mac it is `Coding Projects/tools/OpenVAF/target/release/openvaf-r`, not on the PATH: set
    `OPENVAF`, or link it into `~/eda/bin` (the owner's to do). A tab with unsaved text asks before it closes, and so does quitting.
  - Matched pairs in two rows (`constraint_add {rows: 2}`, `layout_pcell_pair {rows}`); m3_gate step_quad.
  - `cell_copy`, `view_copy`; `cell_rename` carries the instances, configs and ADE setups that name the cell, in every library.
  - `lib_variation` and `timing_analyze {variation: 3}`: POCV from the PDK's mismatch, by one-sigma moves of each named draw (no random samples). m7_gate step_variation. `pdk_install` writes the slow and fast
    mismatch sections (a workspace made before has only typ's: install the PDK again). verify_drc and LVS may take four hours, not ten minutes: a chip's DRC had been killed at 600 s, as "exit -1".
  - `ade_high_sigma` (`sim/high_sigma`, ADE's High Sigma): importance sampling. TreeSPICE's `.options draws=FILE` (each draw a normal variable's value) and `treespice --draws` (their names). A small PDK run is 2.4 times
    faster (OSDI parameters by a map, words split without streams); ADE writes a history a few times a second, not at every point.
  - `patterns.stil` (`dft::stil`), played on the netlist by `tools/stil_play.py` in m5_gate. m7_gate cells, chip, rv32i 32/32.
  - `dft_patterns {faults: transition}` (`dft::atSpeed`: the circuit unrolled, a slow net as a stuck-at fault); scan chains ordered by place (`kScanOrder`).
- **Learned:**
  - Scaled-sigma sampling (fit failure rates at widened spreads) is off by a decade at 5,000 runs; do not go back to it. A normal tail stretched from 200 samples was 10 times too hopeful on the op-amp.
  - A generator's DRC says nothing when its shapes have no area: a layout's rectangles are closed five-point outlines, and two corners alone draw nothing. LVS caught it.
  - OpenROAD bfac054 with `sta_pocv_mode`: `report_wns` and `report_worst_slack` add the spread instead of taking it away, and the JSON paths' slacks are means; `report_checks -format end` is right. Its Liberty
    reader wants `ocv_sigma_*_constraiint` (sic). `o["a"] = o["b"]` on one QJsonObject may copy another key's value: take the value out first.
  - A gate piped into `tail` or `grep` returns their exit code: judge it by its summary line.
  - `i(x1.vm)` is `i(v.x1.vm)`, in TreeSPICE as in ngspice. MOS level 1's gate charge is not conserved: a ring's period moves with the tolerances in both simulators; PSP's does not.
  - OpenSTA's average power is 65 % over what a gate-level test's events cost on gcd: it takes a flip-flop's data and what it holds for unrelated.
  - ORFS's step hooks (`PRE_GLOBAL_ROUTE_TCL`, ...) run inside a proc: their variables are not global. Copied stages of one age make `make finish` start where a stage is missing.
  - Verilator cannot build under a path with a space; an `if` / `else if` chain is `line` coverage to it, an `if` / `else` `branch`.
  - A scan enable's limits are the worst over what it chooses between: longer than IHP's, on purpose.
  - Never copy over a program that is running (macOS kills it, and the copy after it): each frozen copy of openvlsi-mcp in a directory of its own.
- **Open:** a run on screen with the real mouse (the screen was locked); the RISC-V core lost 161 mV for a moment at a clock buffer by the model; 110 with clock gates, 56 with straps 5 um wide every 37.8 too (clean, its firmware runs). Whether that is enough is the owner's.
- **Next:** docs/rebuild.md, "Order"; m5_gate with `--scan` on the final code (its bridge step ran alone).

---

**Last session: Claude Code (dev), 2026-12-24 — the suite, continued, on `rebuild/suite` (after #68, #69, merged): one PR, #70, kept growing**

- **Owner (2026-12-24):** away; loop until the credits run out, everything in one PR for them to merge.
- **Done, each with its check:**
  - Characterization runs are jobs (`wait: false`, `lib_characterize_result`, `job_stop`, Stop Job); scan flip-flops, latches, minimum pulse widths, sequential leakage,
    energy of edges that move no output (IHP's agree within 1-2 % per state).
  - `flow_explore` / `_report` / `_list` (Cerebrus): a grid of settings, several runs at once, the best and the front of the trades; New run's Explore field; a tab with a chart.
  - Formal, on the Yosys and ABC already here: `formal_equivalence` (RV32I in 2 s), `formal_prove`; `tests/test_formal`. Source editor's Prove, a run's Check Equivalence.
  - `power_analyze`: a gate-level test's activity at its own clock, power by kind and cell, electromigration against the tech LEF's limits; `timing_analyze`'s `ocv`.
  - DFT: `flow_run`'s `scan_chains`, `dft_patterns` (dft/atpg), `tests/test_dft` (exhaustive truth on 90 circuits); a run's Test Patterns.
  - Layout: `layout_guard_ring` (Shift+G), `layout_chop` (Shift+S).
  - S-parameters: TreeSPICE `.sp` (its PR from `mac/sp`: merge it first), analogLib's `port`, ADE's `sp`, the calculator's `SP`/`YP`/`ZP`/`SPN`, a Smith chart;
    m2_gate step 9 (SG13G2 against ngspice to 1.4e-7), 40/40. `waveform_cursor`; the viewer's commands had never found a viewer once it was a tab (fixed).
  - Matched pairs: `constraint_add` (Shift+M), drawn A B B A by `layout_generate` (`layout_pcell_pair`); m3_gate 92/92.
  - LVS holds the top's pins to the schematic's by name (`flow::pinsByName`): the decks compare shape alone, so a pair with its inputs traded had matched.
  - Hierarchy: `flow_run {block}` and `{blocks}`; a run's `6_macros.txt` (`flow::macrosOf`) says what else its timing, proof and gate-level test must read. m5_gate `--blocks` 8/8.
  - `timing_analyze`: `crosstalk` (`flow/crosstalk`, checked on transistors by `tools/crosstalk_check.py` in m5_gate); reads a macro's Liberty at each corner;
    each corner's slack is its worst path's (it was the first OpenSTA listed: the reset group's); half-cycle paths in the minimum period (OpenSTA leaves them out).
  - `power_analyze {dynamic}` (`flow/dynamic`): the drop over time. `menu_item_set`: menu items from a script.
- **Open, the session stopped at its usage limit:**
  - The dynamic drop (87 mV on gcd at 5 ns, against 3.5 static) is NOT compared with the transistors: put write_pg_spice's grids inside test_spice's deck, each cell's VDD/VSS on its
    own sink node, and compare the same `cycle`. Its new checks in m5_gate have not run.
  - On the RV32I core (339,000 resistors) TreeSPICE died after 3.5 minutes (exit -1, no message); and that core's gate-level test at block level failed (its bench adapted from tb_chip.v): neither looked into.
  - m5_gate with `--pdk --osdi` was stopped in its transistor steps (62 passed, none failed); m7_gate's liberate step needs a rerun (its latch and scan check was fixed, not run).
  - Next: toggle coverage from the tests' recordings; clock gates in characterization.
- **Learned:**
  - openvlsi-mcp attaches to an app open on that workspace: an old app answers with old code.
  - Yosys: `equiv_simple` is hopeless on a CPU; cut matched registers (`expose -shared -dff -evert-dff`) and sweep in ABC. `connect -set` drops the net's readers without `-nounset`.
    An uninitialized register is not a don't-care: `formalff -ff2anyinit` before `xprop`.
  - OpenROAD bfac054 crashes in timing-driven placement on a netlist with scan chains (`GPL_TIMING_DRIVEN=0`).
  - A flip-flop's leakage falls like 1/t: 100 ns reads double; it settles by 10 us.
  - ngspice steps `.sp` and `.noise` by exact decades but refits `.ac`'s: compare by frequency, not by index. Its noise figure's reference is the
    circuit's temperature (ours is 290 K, the definition): they agree at 16.85 C.
  - OpenSTA: `get_property ... arrival_*` crashes before a timing update; `drive_resistance` is in the library's unit (kohm). A cell holding still has 0.32-0.5 of it.
  - ORFS's IHP config sets FILL_CONFIG after a design's: only make's `override` stands. A block must not fill the top metals its parent fills.
  - IHP's NW.d reports a row end on a supply rail beside a macro by 0.14 nm: seat the macro so the cut ends on ground rails.
- **Not run with real mouse events yet:** the new tabs and buttons (offscreen tests only).
- **Next:** docs/rebuild.md, "Order".

---

**Last session: Claude Code (dev), 2026-12-24 — power, layout and flip-flops in characterization, on `rebuild/liberate-seq` (after #67, merged)**

- **Owed checks, all passed:** ctest 25/25 (`ctest -j4`: 79 s against 13 minutes), m7_gate `liberate` (November's five had really failed its path
  check: 0.2873 ns, 3.6 % off), and `ui_test.py --backend os` 68/68 on screen, menus and both consoles included.
- **Done:** `verify_extract` on a PDK cell against its CDL; `lib_characterize {view, wiring}`, every state of the other inputs (`when` groups, a slowest
  default), leakage, edge energy, capacitance ranges; flip-flops (clock to output, clear/preset, setup, hold, recovery, removal). m7_gate step 13/13.
- **Learned, about IHP's Liberty:** its gate tables are the laid-out cells' (shared diffusions: 9 % at 1 fF) without wiring, its flip-flops' with it;
  energy is the mean of both rails' charge less CV^2/2, held inputs on the cell's own rails; pin capacitance is the charge to 50 % at the lightest load
  over the slews, and OpenSTA loads a gate with the top of its *range*; setup and hold are at a 10 % longer clock to output. Its two-output flip-flops' energies
  hold the other output's load (CV^2/2), which a power tool counts again: ours do not.
- **Also:** 128 weights wired into logic (a neural layer) through the flow: IHP 0.25 mm2, clean, gate-level test passed; asap7 0.0016 mm2, 131 DRC
  violations, 9 ps short at 1 GHz. Its IHP DRC took 15 minutes. 8 billion weights that way: 220 wafers, or 1.4 at 7 nm.
- **Rebuilding under a running app:** replace its executable by a copy first (`cp f f.new && mv f.new f`), so the linker does not write into it.
- **Next:** scan flip-flops, latches, pulse widths; menus added by a script; formal and equivalence (a download to ask for).

---

**Last session: Claude Code (dev), 2026-11-21 — Liberate on TreeSPICE, on `rebuild/liberate` (after #66, merged)**

- **Done:** `lib_characterize` (`cmd/char_commands.cpp`; Tools > Characterize Cell…): a combinational cell's function from a DC truth table,
  every arc (an XOR gets both senses, with `when`), one transient per arc holding a copy of the cell per (slew, load, edge); inputs from
  a predriver (two of the library's inv_4, the second's load calibrated per transition to 0.2 %) through an ideal buffer; pin capacitance
  as the charge between 20 and 80 %; NLDM Liberty written, compared with the PDK's Liberty at its own indices. m7_gate step `liberate`.
- **Against IHP's typ Liberty:** tables within 0.4–1.6 % on average; worst points 4–10 %, all at the 1 fF column; inverter pin capacitance
  within 0.1 %, multi-input pins 3–13 % low. OpenSTA times inv → nand2 → xor2 at 0.2896 ns against IHP's 0.2981 ns.
- **Learned:** a linear ramp is 10–20 % off along the table's diagonal: IHP's tables are a predriver's. A PWL copy of a waveform per copy
  puts thousands of breakpoints in a run; buffer one predriver per edge instead. This Mac on battery sleeps mid-run (keep awake), and with
  the machine loaded TreeSPICE's threads halve a small deck's speed: run arcs in parallel, one thread each.
- **Next:** sequential cells and power in characterization; menus added by a script.

---

**Last session: Claude Code (dev), 2026-11-21 — Tcl and Python consoles, on `rebuild/consoles` (after #64, #65, merged)**

- **Done:** `app/console`: Tools > Tcl Console (Tcl 9.1 embedded from Homebrew's tcl-tk, its script library zipped inside libtcl; every
  command a Tcl command `name -param value`, converted by its schema; results as dicts and lists; `help`; puts to the console) and
  Tools > Python Console (the user's python3, `ov` = `openvlsi.Client(endpoint=...)` on the app's socket; the client is a Qt resource
  copied to $TMPDIR/openvlsi-client). `console_open`, `console_eval` (REPL-like: the last expression's value; an error is the command's
  error). Up/Down history. `ui_locate` field returns a console's output. ui_test "Script consoles" 66/66 offscreen; ctest 25/25.
- **Learned:** CMake on macOS finds the SDK's Tcl.framework (8.5) headers first: look in Homebrew's first. A bundle run headless with
  Homebrew's QT_PLUGIN_PATH loads two Qt copies: not a test of the bundle.
- **Next:** Liberate on TreeSPICE (a cell's Liberty from its netlist, against the PDK's own); menus added by a script.

---

**Last session: Claude Code (dev), 2026-11-21 — SkyWater 130, on `rebuild/sky130` (menus are PR #64, open)**

- **Done:** platform `sky130hd` (ORFS's, fetched with the owner's permission: 20 MB sparse checkout, plus sky130hs's rcx_patterns.rules its
  link points to). gcd at 5 ns: slack +1.08 ns, DRC 0 with the deck's FEOL rules on (ORFS's copy turns them off: `Platform::drcEdits`,
  `flow::drcDeck`, also used by verify_drc), LVS matched (426 devices), ERC 0. LVS passes both decks' -rd names; a .lylvs deck's inserted
  Ruby is XML-escaped. ERC: a net named "VNB,VSS" (several labels) is a supply if any part is. m7_gate step `sky130`.
- **Plan:** docs/rebuild.md "Against the whole Cadence suite" maps the owner's blueprint (2026-11-21) to what is here, with an order.
- **Not yet:** sky130 transistor level (its SPICE models: the owner chose the platform only), layout tech for hand-drawn sky130, gate-level
  firmware runs (no cell Verilog in the platform).
- **Next:** Tcl and Python consoles; Liberate on TreeSPICE.

---

**Last session: Claude Code (dev), 2026-11-15 — the RISC-V chip built in the window, on `rebuild/rv32i-screen` (after #62, merged)**

- **Done:** `tools/ui_rv32i_test.py`: the RV32I chip by mouse and keyboard from New run… to its firmware test, 12/12 on screen with real
  macOS events (the owner watched). New: `layout_route_chip` (Route > Pads and Supplies); New run… path field and quoted settings; New test…
  runs a chip from its schematic (`test_run` takes library and cell); forms' yes/no fields are blank/true/false; dialogs ignore Return;
  `library_views` (the navigator read 1,300 cells one call each after every edit); ui_input pending counts only its own events, an open
  dialog takes the keys, `ui_locate` returns a field's text.
- **Learned:** a test harness that waits on Qt's window-system queue waits forever when any window keeps an event queued; offscreen,
  focus stays on the main window after a list closes.
- **Next:** Tcl and Python consoles in the app; then `test_spice` for any cell and mixed RTL/transistor runs (M7 slice 5).

---

**Last session: Claude Code (dev), 2026-11-15 — M7 slices 4 and 5 and the RISC-V chip, on `rebuild/pad-ring` (after #61, merged)**

- **Done:**
  - `layout_pad_ring` (sg13g2_io corners, pads, fillers, bond pads, a pin per bond pad), `layout_seal_ring` (IHP's seal ring for any die,
    XOR-identical at 1050 um but its Metal1 filler cut to 5 um), `layout_fill` (IHP's filler scripts inside the seal ring; one fill cell
    LVS leaves out). Create > Pad Ring…, Seal Ring…, Fill….
  - Top-level LVS with IO cells and SRAM macros as black boxes: their LEF pins as abstracts (named as their CDL), joined by name, no
    substrate pin, blanked before align, pins kept through simplification; dead taps dropped; blocks with antenna cells flat in the chip.
  - `verify_drc {recommended}`; ERC keeps black boxes' pins; via arrays past 3 x 3 use V*.b1.
  - `netlist_verilog` (a schematic hierarchy as structural Verilog; cell property `verilog` set by pdk_install_cells and Make Block).
  - Flow: settings may hold paths; ADDITIONAL_CDL; a run's macros black-boxed in its LVS; DIE_AREA/CORE_AREA replace the utilization.
    Make Block places SRAM and IO cells from their libraries and makes no SPICE netlist when a macro has none.
  - `tools/rv32i` + `m7_gate` step 5: an RV32I core with firmware ROM and IHP's 64x64 SRAM through the flow, a block in 16 pads by hand,
    DRC clean but Seal.m (IHP's own seal ring gets it too), LVS matched, ERC 0, "Hello, world!" at the pads.
- **Learned:** IHP's pdn.tcl does not connect SRAM macros (VDD!/VDDARRAY!/VSS!): the block needs its own grid script. IHP's deck reads
  Activ/GatPoly fill as transistors, puts antenna diodes at the chip's top, and reports Seal.m on its own seal ring.
- **Owner's decision pending:** download IHP-Open-PDK's `RM_IHPSG13_1P_core_behavioral_bm_bist.v` (3,951 bytes) to `~/eda/ihp-verilog`
  so the RISC-V test uses IHP's SRAM model rather than ours.
- **Next:** the RISC-V chip built on screen by mouse (ui test); then Tcl and Python consoles in the app.

---

**Last session: Claude Code (dev), 2026-11-15 — building by hand with the mouse, on `rebuild/gui-build` (after #60, merged)**

- **Done:**
  - `tools/ui_build_test.py`: a library, Attach Process…, an AND2 schematic (I dialog, wires, labels, pins), its symbol, its layout
    (Instance… across libraries, a via, a Metal2 jog, pins), DRC and LVS from the Verify stage, then a top of two AND2 blocks: by mouse
    and keyboard alone. 22/22 with real macOS events on screen (watched by the owner) and 22/22 offscreen.
  - Layout editor: Instance… is a dialog (library and cell boxes); placement abuts a neighbour within 8 px; drawn edges snap to a
    same-layer edge within 6 px. Library menu: Attach Process…; `layout_tech_set`'s `tech` is an enum.
  - `ui_locate`: `tree_item` exact match first and `a > b` paths; options scrolled to the centre; clicks after a dialog closes find the
    visible window. Forms' fields carry their parameter names.
  - **Rendering fix:** on the real screen the QRhiWidget canvases showed only their text (the GPU texture was not composited; `grab()`
    saw it, so pixel checks passed). `QT_WIDGETS_RHI=1` before QApplication: the owner confirmed geometry now shows.
- **Note:** `ui_test.py --backend os` failed after the screen locked mid-session (10:10): a locked screen takes no events.
  Rerun it unlocked.
- **Next:** the GUI test grows into an RV32I SoC by hand (RTL → Implement → Make Block → top with SRAM, IO, analog → DRC/LVS →
  firmware test); then Tcl and Python consoles in the app; M7 slices 4 and 5.

---

**Last session: Claude Code (dev), 2026-11-15 — M7 slice 3, a flow run as a hard macro, on `rebuild/hard-macro`**

- **Done:**
  - `flow_make_macro {run, library?, cell?}` (Implement tab: Make Block): layout from 6_final.gds with standard cells placed from
    `sg13g2_stdcell`, own via/fill cells renamed `<cell>__<name>`; symbol from 6_final.v ports; `cdl` (6_lvs.cdl, top renamed); `spice` on
    `<cell>.sp` (top only) plus the cell library's models.
  - `verify_lvs` of a cell with no schematic and a `cdl`: against that netlist (record `schematic: cdl`).
  - `schematicCdl`: each included .SUBCKT once (two copies must agree, compared word by word); `.SUBCKT` lines stripped of `[ ] $ \ /`
    as IHP's reader strips element lines (else bus ports are dropped and a block below the top cannot pair its pins).
  - The netlister's spice templates take bus pins (`[|req_msg[3]]`).
- **Learned:** IHP's deck joins grounds through the substrate but not supplies (NWell): a cell not wired to VDD is on its own supply.
- **Gate:** M7 23/23: gcd → block (1,402 standard cells, 56 pins), LVS alone (248 devices), a top in library `chip` with the block and
  a standard cell LVS matched across three libraries, the block at transistor level out of reset (req_rdy rises 0.44 ns after the first
  edge, 74 s). M3 76/76, ctest 25/25. Make Block pressed in the real window.
- **Next:** M7 slice 4, top-level assembly: a pad ring, supplies, whole-chip DRC and LVS.

---

**Last session: Claude Code (dev), 2026-11-15 — M7 slice 2, the PDK's cells as libraries, on `rebuild/pdk-cells`**

- **Done:**
  - `pdk_install_cells {set}`: `sg13g2_stdcell`, `sg13g2_io`, `sg13g2_sram` from ORFS's ihp-sg13g2 platform (cdl/, gds/). Per cell: layout
    (GDS import; a set's files that share via cells skip them, `importGds(..., keepExisting)`), symbol from CDL ports and `*.PININFO`,
    `cdl` property (its .SUBCKT and those it places), `spice` (template on its ports, models: `<set>.sp` the cells' netlist with M as X
    through the device library, ties through ptap1/ntap1, antenna and ESD diodes dropped; plus the MOS and resistor models).
  - Extraction takes a PDK cell's port order from its CDL; the netlister loads a placed cell's models when it resolves to its own netlist.
  - File > Install PDK Cells…
- **Gate:** `tools/m7_gate.py` (new) 14/14: 84/84 standard cells simulate, 33 of 45 IO, ten SRAM macros; an AND2 by hand from
  `sg13g2_nand2_1` and `sg13g2_inv_1`, abutted, one Metal2 jog: DRC clean, LVS matched (not without the jog), extracted, truth table
  0 0 0 1 from schematic and extraction (b to y 59.1 / 60.8 ps).
- **Next:** M7 slice 3, a flow run as a hard macro.

---

**Last session: Claude Code (dev), 2026-11-15 — M7 (a SoC by hand) planned; slice 1, hierarchy through verification, on `rebuild/hier-lvs`**

- **Owner (2026-11-15):** the suite must work for building a SoC by hand from cells and libraries, through testing. Plan: `docs/rebuild.md`,
  Milestone 7 (hierarchy; the PDK's stdcells, IO and SRAM as libraries; a flow run as a hard macro; top-level assembly; testing).
- **Done (slice 1):**
  - `exportGds` follows masters into other libraries (one GDS namespace: two libraries' cells of one name are refused).
  - `schematicCdl` is hierarchical: a `.SUBCKT` per schematic cell, children first; a cell with a `cdl` cell property is included as
    that netlist (for the PDK's cells, slice 2). A global net below the top is refused (give the cell a pin).
  - `verify_extract` on a hierarchy: a cell's own wiring only (its subcells' metal subtracted), a line per subcell on the schematic's
    nets, `places` recorded; the netlister and `config_get` resolve those subcells through the config.
- **Gate:** M3 76/76: a buffer of two inverters by hand, joined on Metal3: DRC clean, LVS matched level by level (the joint deleted: BUF
  nomatch, INV match), extracted (m 1.07 fF), simulated 35.86 ps schematic, 43.83 ps extracted; a top in another library exports.
- **Next:** M7 slice 2, the PDK's standard cells, IO cells and SRAM macros as libraries.

---

**Last session: Claude Code (dev), 2026-11-15 — LVS cross-probe of devices, on `rebuild/xprobe-devices` (after #56, merged)**

- **Done:** LVS's device markers carry `schematic_instance` (a schematic-side ERC finding names its first device too). New app command
  `editor_select_instance` (any case, as LVS names devices). The markers panel's Show in Schematic selects a device's instance, or a net.
- **Checked:** `test_waveforms` (the command offscreen), M3 65/65 (the broken inverter's PMOS marker names MP), and the real window with macOS
  events: lvs.3 opened, devices that differ, right-click $1 / MP, Show in Schematic: MP selected.
- **Next:** serpentine resistors; FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; cross-probe of a flow run's LVS to its Verilog.

---

**Last session: Claude Code (dev), 2026-11-15 — corners at transistor level, on `rebuild/spice-corners` (after #55, merged)**

- **Done:**
  - `flow::SpiceCorner` / `Platform::spiceCorners`: ihp-sg13g2 slow (mos_ss, 1.08 V, 125 C), typ (mos_tt, 1.2 V, 25 C), fast (mos_ff, 1.32 V,
    -40 C), as its Liberty corners. `test_spice {corner}` swaps the MOS section, the supply and adds `.temp`; the record keeps them.
  - Test tab: a corner box beside Run at transistor level. `wave_eval`/`results_get` also read a test run's directory under testing/.
- **gcd, 30 ns:** passes at all three. Clock to req_rdy (first edge after reset): slow 779 ps, typ 502 ps, fast 338 ps; ratios 1.55 and 0.67
  against STA's 1.58 and 0.66. (The first output edges before reset differ by power-up state: not a delay.)
- **Gates:** M5 59/59 with `--pdk --osdi` (three corner runs, about 4 minutes).
- **Next:** serpentine resistors; FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices and flow runs.

---

**Last session: Claude Code (dev), 2026-11-15 — MIM capacitors, on `rebuild/mim` (after #54, merged)**

- **Done:**
  - `layout::capCell` / `layout_pcell_cap {w, l}`: the MIM w x l, TopMetal1 over it (PLUS), Metal5 0.6 um around it (MINUS), a Vmim array
    between (Vmim, not TopVia1: over a MIM the deck does not count TopVia1 as joining the plates, and neither does our connectivity).
    1.64 um to 5625 um2. The process table gained TopMetal1 and TopVia1 (a sixth metal), the palette MIM and Vmim.
  - `layout_generate`, LVS's CDL reference (`C... PLUS MINUS cap_cmim w= l= m=1`), `verify_extract` (mim_top/mim_btm to PLUS/MINUS), ERC
    (MIM plates are plates). Create > Capacitor… (Shift+C).
- **Gate:** M3 64/64: four sizes DRC-clean; a 10 x 8 um capacitor pinned on its plates, DRC clean, LVS matched (not at 12 um), extracted,
  and simulated: 121.5 fF (1.52 fF/um2), extracted 1.9 % slower from its pins' wiring.
- **Next:** serpentine resistors; FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices and flow runs;
  corners at transistor level.

---

**Last session: Claude Code (dev), 2026-11-14 — poly resistors, on `rebuild/pcells` (after #53, merged)**

- **Done:**
  - `layout::resCell` / `layout_pcell_res {type: rsil|rppd|rhigh, w, l}`: one straight strip, PLUS/MINUS on Metal1 at its ends, the PolyRes
    marker exactly the body so IHP's deck measures w and l as drawn. 15 sizes DRC-clean. Layer palette gained nSD, SalBlock, RES, PolyRes, EXTBlock.
  - `layout_generate` places resistors; LVS's CDL reference writes them (`R... PLUS MINUS rsil w= l= m= b=0 ps=0`); `verify_extract` writes
    them back with the schematic's body net. ERC treats a terminal it does not know as conducting.
  - `pdk_install` adds `r3_cmc.osdi` (beside the transistors' OSDI) to the resistors' models: without it they did not simulate.
  - Layout editor: Create > Resistor… (Shift+R).
- **Gate:** M3 56/56: a three-resistor chain generated, joined, DRC clean, LVS matched (and not when the schematic asks 3 um for a 2 um strip),
  extracted, and simulated: 161.128 uA either way.
- **Machine note:** this Mac idles to sleep with the screen locked; gate steps then took 8 to 20 minutes or a deck died with exit -1. Keep it
  awake for long runs (the app's keep-awake). With the screen locked, `ui_test.py --backend os` cannot click; the qt backend can.
- **Next:** MIM capacitors and serpentine resistors; FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices and
  flow runs; corners at transistor level.

---

**Last session: Claude Code (dev), 2026-11-14 — the hierarchy editor, on `rebuild/hierarchy` (after #52, merged)**

- **Done:**
  - `config_get`: a config (or a schematic under the default list) as a netlist resolves it: top, view list, bindings, and every cell placed with the
    views a netlist could use, the one it gets, and the reason when none (`sim::configInfo`, which shares the config's reading with `deck()`).
  - `config_set`: top, view list, bindings (the whole map) in one undo step; makes the view when the cell has none.
  - `app/netlist_view`: a config view opens as the hierarchy editor (Top, View list, Apply, Netlist; a row per cell with **Bind to**);
    an extracted view opens read only (nets by metal, the netlist). `editor_open` and the palette take both types.
  - `ui_locate` kinds `field` (an input by its accessible name) and `option` (an entry of the open selection list), for real clicks on forms and
    drop-downs.
- **Gates:** `test_shell` (the editor offscreen), `test_simulation` (the commands), `ui_test.py` 55/55 offscreen and 57/57 with real macOS input.
- **Next:** device generators, FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices and flow runs; corners at
  transistor level; wire resistance and coupling for hand-drawn layout.

---

**Last session: Claude Code (dev), 2026-11-14 — extraction of hand-drawn layout, on `rebuild/extract` (after #51, merged)**

- **Done:**
  - `verify_extract {run}`: from an LVS run that matched, an `extracted` view of the cell. Its netlist: the transistors through their own `spice`
    templates at the W, L and diffusion areas LVS measured (fingers and multiples joined into `ng`), on the schematic's net names; a capacitor to
    ground per net from the tech LEF's `CPERSQDIST` and `EDGECAPACITANCE` per metal (`flow::Platform::techLef`).
  - LVS's deck does not name its layers: the script finds each metal's by its shapes being the drawn metal's (`layout.gds` of the run).
  - The netlister takes an `extracted` view where it took a schematic: a config's `viewList` or a binding picks it. `sim::primitiveLine` is the
    template expansion for a netlist built outside a schematic.
  - Verify panel: **Extract** on the selected LVS run.
- **Inverter (SG13G2, 1u/2u):** in 0.54 fF, out 0.79 fF; delay 13.54 ps as a schematic, 15.08 ps extracted, 16.96 ps with a 10 x 1 um Metal1 stub
  (which adds 9.951 um2 and 1.011 fF).
- **Limits:** capacitance to ground only (no R, no coupling, no shielding); a flat layout; MOS only; no global nets in the cell; no GUI yet for
  config views (they are made with `view_create` and `prop_set`) nor a viewer for an extracted view.
- **Gates:** M3 46/46, `test_simulation` (the netlister's part, no tools needed). Extract pressed with real clicks.
- **Next:** a hierarchy editor (config views in the window); device generators, FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations;
  LVS cross-probe of devices and flow runs; corners at transistor level.

---

**Last session: Claude Code (dev), 2026-11-14 — wire resistance in the transistor-level test, on `rebuild/spice-rc` (after #50, merged)**

- **Done:**
  - `test_spice` builds each net's RC network from the SPEF: a node per instance pin, the SPEF's resistors between them, its capacitors at their nodes
    (`sim/chip_deck.cpp`). `wire_resistance: false` keeps the old lumped capacitor. The record adds `wire_resistors` and `lumped_nets`.
  - A net keeps one capacitor when its network does not fit the netlist (its pins differ, or its resistors leave a node apart): never a net cut in two.
  - Coupling capacitors are grounded at their own net; the SPEF names either side first.
- **gcd, 60 ns at 10 ns:** 2,034 resistors on 533 nets, none lumped; passes, 229 s against 177 s lumped. `req_rdy`'s edge arrives 10 ps later with the resistance.
- **A failing run:** the RTL's 1 ns recording replayed on the transistors fails, 436 of 1,046 samples in 60 ns, first `req_rdy` at 15.5 ns.
  It is slow: a 1 ns clock takes about 390 steps per ns against 48 at 10 ns (39 minutes for 60 ns). The gate replays 18 ns of it.
- **Gates:** `test_chip_test` (the deck by hand), M5 with `--pdk --osdi`.
- **Next:** extraction of hand-drawn layout; device generators, FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices
  and flow runs; corners at transistor level.

---

**Last session: Claude Code (dev), 2026-11-13 — timing modes and RC derates, on `rebuild/mmmc` (after #49, merged)**

- **Done:**
  - `timing_analyze` takes `modes` (`[{name, sdc}]`; none given is one mode, `func`, the run's own constraints) and `rc` (per corner, factors on the
    extracted R and C). Every mode runs at every corner; the report's `corners` has an entry per mode and corner, and each path names its mode.
  - A derate is a copy of the run's SPEF with its `*R_UNIT`/`*C_UNIT` lines scaled (OpenSTA honours them). The open PDKs ship one extraction corner.
  - The report keeps `analysis` (what was asked). The Timing window's **Analyze** runs it again; **Setup…** is a form on `timing_analyze`.
    Forms now prefill array and object parameters.
- **gcd:** slow 3.67 ns as extracted, 3.82 ns with R and C up 20 %; fast 1.54 to 1.48 ns with both down 20 %.
- **Not done:** the chip tests' SDF (`test_run`, `test_shmoo`) is still written with the parasitics as extracted.
- **Gates:** M5 50/50 (reusing a gcd run). The Setup form was filled and Analyze pressed with real clicks.
- **Next:** RC in the transistor-level test and a real failing `test_spice`; extraction of hand-drawn layout; device generators, FinFET Pcells,
  an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices and flow runs.

---

**Last session: Claude Code (dev), 2026-11-13 — ERC, on `rebuild/erc` (after #48, merged)**

- **Done:**
  - `verify_erc`: electrical rules over an LVS report's two netlists, each flat (`run` or `flow_run`), or over a schematic alone (`library`, `cell`).
    Rules: floating gate, well with no tap, bulk on the wrong supply, net on one terminal, nodes with no path to a supply or pin, missing supply.
    A KLayout script the command writes beside the report (cached). Supplies by name (vdd/vcc/vpwr, vss/gnd), or `power`/`ground`.
  - `verify_lvs` records `erc_violations`; `flow_report`'s LVS stage too, and a run with any is not clean.
  - `verify_markers` of an LVS lists them after LVS's differences, as groups named `ERC: ...`, at the devices they name.
  - Window: the Verify panel's LVS line and details; schematic editor **Check > Electrical Rules** (Shift+X); the Implement tab's button is now
    **Show LVS and ERC findings**.
- **Known limits:** device roles come from terminal names and KLayout's classes, polarity from the class name (nmos/pmos/nfet/pfet);
  the schematic-alone check reads what LVS's reference can (SG13G2 LV MOS). No rules from the PDK's deck yet (soft connections, antenna, voltage classes).
- **Gates:** M3 34/34, M5 37/37 (reusing a gcd run: 5,134 transistors a side, clean; supplies swapped flags all 10,268 bulks). Window checked with real clicks.
- **Next:** RC per corner and multi-mode; RC in the transistor-level test and a real failing `test_spice`; extraction of hand-drawn layout;
  device generators, FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations; LVS cross-probe of devices and flow runs.

---

**Last session: Claude Code (dev), 2026-11-14 — the LVS mismatch browser, on `rebuild/lvs-debug` (after #47, merged)**

- **Done:**
  - `verify_lvs_report`: LVS's cross-reference, read from the `.lvsdb` by KLayout's own API (a script the command writes beside the report; cached).
    Each net, device, pin and subcircuit on both sides with its status, what a net joins on each side, and where it lies in the layout.
  - `verify_markers` and `layout_view_markers` take an LVS run, or `flow_run` with `check: lvs`. Markers are grouped by kind of difference.
  - The Verify panel opens an LVS that differs on its layout and says what differs. Markers panel: right-click a net, **Show in Schematic**.
  - An implementation run whose LVS differs shows **Show LVS differences**.
- **Fixed on the way:** `m3_gate.py`'s own KLayout call had no `pmap` shim on its PATH, so IHP's LVS deck crashed there.
- **Gates:** M3 26/26. The window was checked with real clicks (`os_input`): group expanded, VDD right-clicked, schematic's vdd selected.
- **Next:** ERC; RC per corner and multi-mode; RC in the transistor-level test and a real failing `test_spice`; extraction of hand-drawn layout;
  device generators, FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations.

---

**Last session: Claude Code (dev), 2026-11-13 — timing at every corner; real macOS input, on `rebuild/corners`**

- **Done:**
  - `timing_analyze` runs every corner of the platform in parallel (ihp-sg13g2 slow/typ/fast Liberty; asap7 SS/TT/FF).
  - Each path names its corner, and the report is worst-first across corners. `corners` picks some. `test_shmoo`/`test_run` take `corner`.
  - The Timing window has a Corner column.
- **gcd:** minimum period slow 3.67 ns, typ 2.32 ns, fast 1.54 ns. In simulation, slow passes from 3.54 ns and fast from 1.82 ns.
- **Real input:** `ui_test.py --backend os` passes 50/50 with Accessibility granted. It found a bug: on macOS a mouse wheel carries a pixel delta,
  so the layout and schematic canvases panned instead of zooming. Now only a scroll phase (a trackpad) pans. The Qt backend's wheel now
  sends the same as macOS, so offscreen runs catch it.
- **Gates:** M5 36/36, `ui_test.py` 50/50 (os, real window).
- **Next:** RC per corner and multi-mode; RC in the transistor-level test and a real failing `test_spice`; LVS mismatch browser and ERC;
  extraction of hand-drawn layout; device generators, FinFET Pcells, an ASAP7 LVS deck, ASAP7's DRC violations.

---

**Last session: Claude Code (dev), 2026-11-05 (cont.) — one app for RTL to GDS, then testing the chip, on `rebuild/singleapp` (OpenVLSI PR #46, open)**

- **In PR #46:**
  - RTL, Implement, Verify and Test stages; timing and power-grid sign-off, drawn on the layout.
  - Per-stage layouts; ORFS settings through `flow_run`.
  - `test_spice`: the routed chip at transistor level on TreeSPICE.
  - `test_shmoo`, `test_firmware`; a test's threads and array mode in ADE.
- **API rule (owner):** every control has a command, and `tests/test_api` enforces it. The running app serves the API; `openvlsi-mcp` attaches. `tools/openvlsi.py` is the client.
- **Real input:** `tools/ui_test.py`. `--backend os` has not run: it needs the owner to grant Accessibility permission.
- **Final tree:** ctest 25/25, M1 28/28 with the bundle, M2 35/35, M3 20/20, M5 26/26, `ui_test.py` 50/50 on a real window.
- **gcd:** STA minimum period 2.32 ns; the routed netlist passes simulation at 2.32 ns and fails at 1.39 ns; 300 ns at transistor level, 5,134 PSP transistors, 506 samples, none different, 30 minutes.
- **Not parity:** see "What runs today, tool by tool" in `docs/rebuild.md`.
- **Next, by what a designer feels first:**
  - MMMC in timing; RC in the transistor-level test; a real failing run of `test_spice`.
  - LVS mismatch browser and ERC; extraction of hand-drawn layout.
  - More device generators; FinFET Pcells and an ASAP7 LVS deck; ASAP7's 52 DRC violations.

---

**Last session: Claude Code (dev), 2026-11-05 (cont.) — build-out to the single app, on `rebuild/buildout` (OpenVLSI PR #45)**

- **Done (docs/rebuild.md, "Build-out"):** slices 1 (shell), 2 (flow commands), 4 (layout data and viewer), 5 (layout editing,
  `tools/m3_gate.py` 13 of 13 against IHP's DRC and LVS decks), 9 (ADE Verifier).
- **Next:** slice 3 (Implement stage in the GUI, on `flow_run`/`flow_status`/`flow_report`), 6 (Verify stage), 7, 8, 10, 11.
- **Open PRs for the owner:** TreeSPICE #38 (OSDI bypass; bump the pointer after it merges), OpenVLSI #45.
- **Not clean:** asap7 gcd finishes with 52 KLayout DRC violations (stock ORFS gives 34) and has no open LVS deck.
- **Not done:** the layout tools are tested through their click handlers offscreen, not real mouse events; the Verifier window
  has had no visual check.

---

**Last session: Claude Code (dev), 2026-11-05 — engine at TreeSPICE 6ef512b: MOS1 limiting and the flat transient's scale**

- **Engine (TreeSPICE #33-#37, all merged):**
  - #33: ngspice's MOS limiting; KCL at every gmin step. MOS1 chain `.op`: 9000-9500 and 10500-20000 stages converge;
    9800, 10000 and 50000 still fail at the critical gmin, where ngspice passes.
  - #34-#37: chunked worker claims, OSDI stamped as one run, kept J for bypassed devices, per-thread solver buffers;
    the matching's tie order (quadratic on supply rails); DC assembly's kept slots; Newton refines only above 1e-12.
  - BSIM4 chain at 10 threads: 2e4 transistors 12.3 -> about 7.5 s; 2e5 179 -> about 83 s.
- **OpenVLSI:** pointer only. ctest 15/15, M1 gate 24/24, M2 gate 35/35.
- **Next (owner's choice):** the MOS1 lengths that still fail; OSDI per-instance memory layout; M2 slice 7 (Spectre X).

---

**Last session: Claude Code (dev), 2026-10-30 — M2 slice 6: HB; TreeSPICE refcheck and Gear merged**

- **PRs, merge in order:** TreeSPICE `mac/hb`, then OpenVLSI `rebuild/m2-s6` (it pins the engine at `mac/hb`'s
  head; afterwards, move the pointer to its merge commit). TreeSPICE #31 (refcheck, variable-step Gear) is merged.
- **Engine:** `.hb f1 [f2 ...]` with Xyce's `.options hbint numfreq=... [selectharms=diamond intmodmax=n]`. Newton
  on the harmonics with PAC's conversion matrix as the Jacobian; several tones by the frequency map.
  - Checks: 12 Xyce HB golds (2.3e-5); a rectifier against its PSS; two tones against one at their GCD.
  - Refused: Meyer MOS (levels 1-3), BJT excess phase, transmission lines, XSPICE.
  - Also fixed: ngspice's `sin 0 1 1meg AC 1` now parses.
- **OpenVLSI:** ADE analysis `hb {tones, harms [, intmodmax]}`; the calculator's `VHB`/`IHB` and `VHBT`/`IHBT`;
  `tools/m2_gate.py` step 8 (HB against PSS and PAC on SG13G2), 35 of 35.
- **Matrix:** run_diff 1270 PASS / 0 FAIL; Xyce 208 PASS / 0 FAIL; refcheck 39/39; ctest 15/15.
- **Note:** neither build has `TREESPICE_GPU` on, and no Dawn exists here: run_diff's "gpu" mode is the CPU fallback.
- **Next:** M2 slice 7 (Spectre X); the GPU and billion-transistor assessment.

---

**Last session: Claude Code (dev), 2026-10-26 — M2 slice 5: FinFET devices (ASAP7, ASAP5)**

- **PRs, merge in order:** TreeSPICE `mac/finfet`, then OpenVLSI `rebuild/m2-s5`. The latter pins the engine at
  `mac/finfet`'s head; afterwards, move the pointer to its merge commit.
- **Owner's choice:** the PDKs' BSIM-CMG 107 cards run on a BSIM-CMG 107 OSDI, not 111.
  - It is built from Xyce's copy of the 107.0.0 Verilog-A (downloaded with permission; `BSIMCMG107_DIR` in
    `tests/build_osdi.sh`).
  - `bsimcmg107.osdi` is in `datasets/osdi` (git-ignored).
- **Engine:** LEVEL 72 routes by VERSION (107 and 111; else an error). NFIN must be whole; a CDL W must equal
  NFIN × FPITCH. The harness hands ngspice the cards as OSDI models.
- **OpenVLSI:**
  - `pdk_install asap7|asap5`: corner sections in `<pdk>.lib`; `analogLib` shared across PDKs.
  - `tools/m2_gate.py` step 7: 32 of 32.
- **Open:** Xyce's 107 inverter transient differs by 4.3 ns in its switching time; not understood.
- **Next:** M2 slice 6, HB, on the conversion matrix.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — M2 slice 4: PAC and PNoise**

- **PRs, merge in order:**
  1. TreeSPICE **#28** (`mac/pss`; still open);
  2. TreeSPICE `mac/pac` (it builds on #28; its PR opens once #28 merges, no stacking);
  3. OpenVLSI `rebuild/m2-s4` (it pins the engine at `mac/pac`'s head).
- **Engine:**
  - `.pac dec n f1 f2 maxsideband` and `.pnoise v(out[,ref]) dec n f1 f2 maxsideband [relharm]`, about the deck's
    `.pss`, by the conversion matrix.
  - PSS fixes:
    - the Jacobian runs only columns that hold state (charge or flux);
    - replays keep the base run's steps;
    - a mode beyond what one period resolves is refused;
    - the cold start stamps sources at its true time.
- **OpenVLSI:**
  - ADE analyses `pac` and `pnoise`;
  - the calculator's `VPAC(net, m)` and `VPN(out)`;
  - `tools/m2_gate.py` passes 24 of 24 checks.
  - CMake: `treespice` beside each executable is now copied on every build. As a POST_BUILD step it went stale on
    engine-only changes.
- **Next:** M2 slice 5, FinFET devices (ASAP7, ASAP5; PR #40's renumbering), then slice 6, HB, on the same conversion
  matrix. A brute-force phase-noise reference needs TRNOISE.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — M2 slice 3: PSS**

- **PRs, merge in order:** TreeSPICE **#28** (`mac/pss`), then OpenVLSI `rebuild/m2-s3`. The latter pins the engine at
  #28's head; afterwards, move the pointer to #28's merge commit.
- **Engine:** `.pss fund tstab oscnob points harms [sciter]`, by shooting Newton.
  - `oscnob` 0: a driven circuit. A node: an oscillator, its period an unknown.
  - Writes "Periodic Steady State" and "PSS Harmonics" raw plots.
  - `advanceTo` no longer leaves sliver steps before a stop.
- **OpenVLSI:**
  - ADE analysis `pss`;
  - the calculator's `VPSS`/`IPSS`, `VH`/`IH`, `harmonic`, `thd`, `fundamental`;
  - Plot Net on a PSS run uses `VPSS` (or `VH`);
  - `tools/m2_gate.py` passes 14 of 14 checks, with its PDK paths made absolute.
- **Lesson:** ngspice's own `.pss` is no reference. It treats every circuit as an oscillator and converges at a wrong
  frequency, so long transients are the reference.
- **Also seen:** on the GHz VCO, ngspice's transient swing is first order in its step (0.95 mV high at 1 ps).
- **Next:** M2 slice 4, PAC and PNoise about the PSS.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — M2 slice 2: stb**

- **PRs, merge in order:** TreeSPICE **#27** (`mac/stb`), then OpenVLSI `rebuild/m2-s2` (it pins the engine at #27's
  head; afterwards move the pointer to the merge commit).
- **Engine:** `.stb dec n f1 f2 Vprobe`, by Middlebrook's double injection. It writes a "Stability Analysis" raw plot
  and logs the margins.
- **OpenVLSI:**
  - ADE analysis `stb`;
  - `STB(loopgain)` in the calculator;
  - an `iprobe` cell in analogLib;
  - `tools/m2_gate.py`: 6 of 6 checks.
- **Lesson:** a loop broken at the non-inverting input is another path (through the mirror's pole), so break where
  the loop closes.
- **Next:** M2 slice 3, PSS (shooting Newton), checked against a long transient's last period and ngspice's `.pss`.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — M2 begins: ADE Assembler (M2 slice 1)**

- **M2 plan:** in `docs/rebuild.md` (owner's order: Assembler, then RF in TreeSPICE, then Spectre X).
  - Slices: stb → PSS → PAC/PNoise → HB → Spectre X.
  - Gate: an LC VCO and a mixer on SG13G2; op-amp stb; Assembler yields; a measured Spectre X speedup.
- **M1 step 5:** stands on the automated bundle check. The owner has no clean account or Developer ID, so the bundle is
  signed ad hoc.
- **`rebuild/m2-s1`:**
  - New commands: `ade_summary` (worst point and margin with its derivation; yields), `ade_compare`, `ade_run_plan`
    (a plan that fails to prepare marks its prepared runs stopped).
  - Variables per test.
  - ADE Explorer: Summary and Compare tabs, Run Plan.
- **Next:** M2 slice 2, stb in TreeSPICE (Middlebrook/Tian loop gain at a probe), checked against the M1 op-amp's
  loop broken by hand.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — the M1 gate passes whole**

- **`rebuild/bundle`:** `tools/deploy_macos.sh` closes the bundle's dependencies that `macdeployqt` misses with
  Homebrew's Qt: `@rpath` ones such as QtDBus and libbrotlicommon, and absolute Homebrew ones such as libpng. It strips
  rpaths that leave the bundle and signs ad hoc.
- **The gate's bundle step** now also runs the bundled treespice and verifies the signature.
- **Result:** `tools/m1_gate.py --bundle` passes 28 of 28 checks.
- **The owner's part:** run the bundle on a clean account; Developer ID signing and notarization.
- **This Mac:** Homebrew's Qt plugin links were repaired with `brew unlink qt && brew link qt`.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — rebuild M1 slice 8: the M1 gate runs**

- **PRs, merge in order:** TreeSPICE **#26** (`mac/mc`), then OpenVLSI **#33** (`rebuild/m1-s8`). #33 pins the engine at
  b3719cf; after #26 merges, move the pointer to its merge commit.
  - #26: seeded `agauss`/`gauss`/`unif`/`aunif` drawn per instance, and `.tran tmax` (it was dropped).
  - #33:
    - output derivations (equation, parameters, steps);
    - `pdk_install` (analogLib, sg13g2);
    - ADE temperature sweeps and Monte Carlo;
    - `tools/m1_gate.py`;
    - the `bundle` target.
- **The gate:** 24 of 24 checks pass, 46 s, through MCP only, against ngspice.
  - 30 corner and temperature points; the worst output disagreement is 0.02 of its tolerance.
  - A 200-sample Monte Carlo compared by a KS test, D ≤ 0.135 against 0.163.
- **Gate step 5 is open:** the bundle doesn't start on this Mac. Homebrew's `share/qt/plugins` lacks its `platforms`
  link; `brew link --overwrite qt` is the owner's call. The clean-account run is the owner's.
- **Next, after M1:** M2 (ADE Assembler, Spectre RF in TreeSPICE, ...) or the remaining M1 polish: buses,
  edit-in-place, inherited nets, CDF callbacks, Library Manager copy and locks.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — rebuild M1 slice 7**

- **PR #32** (`rebuild/m1-s7`): the waveform viewer.
  - `app/plot` and `app/waveform_viewer` draw the traces, with cursors and a calculator line.
  - `wave_eval` is the calculator as a command.
  - Cross-probing works both ways: `waveform_probe` (Plot Net) and `editor_select_net`.
  - ADE results open in the viewer on a double-click.
- **Next:** slice 8.
  - SG13G2 primitives: `spice` templates on the IHP models.
  - Monte Carlo: process and mismatch from the PDK.
  - The M1 gate: a two-stage Miller op-amp (op/ac/tran/noise over 5 corners plus a temperature sweep, and a
    200-sample Monte Carlo) matched against ngspice, driven once through MCP alone; the bundle on a clean account.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — rebuild M1 slice 6**

- **PR #31** (`rebuild/m1-s6`): ADE Explorer.
  - `sim/calc`: the Cadence-style calculator.
  - `sim/ade`: the setup, its points, prepare/execute, and the `Jobs` that run in the background.
  - New commands: `ade_setup_get/set`, `ade_run` (`wait: false` runs it in the background), `ade_stop`,
    `ade_history_list/get`.
  - `app/ade_explorer`: the window, reached by `editor_open` on a maestro view.
  - Each run is a history on disk: `simulation/<lib>/<cell>/<view>/Interactive.N`.
- **Changed:** simulations run `--cpu` (double precision). `Subprocess` is fork-safe for parallel runs.
- **Next:**
  - slice 7, the waveform viewer (plots, cursors, the calculator UI, cross-probing);
  - then slice 8: SG13G2 primitives, Monte Carlo, and the M1 gate (a two-stage Miller op-amp, matched against
    ngspice, driven once through MCP).

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — rebuild M1 slice 5**

- **PR #30** (`rebuild/m1-s5`): the netlister (`sim/netlist`) and simulation (`sim/run`).
  - Primitives are netlisted through a `spice` cell property (prefix + template) with `params` defaults.
  - A config view sets `top`, `viewList` and `bindings`.
  - New commands: `netlist`, `simulate` and `results_get`.
  - `simulate` runs the `treespice` copied beside each executable, and keeps each run in its own `simulation/.../runN` directory.
- **Fixed in `flow/subprocess`:** an EINTR in `waitpid` read as exit 0, so a failing run looked like a success under lldb.
- **Next slice:** ADE Explorer.
  - Its state is a `maestro`-like view: tests, analyses, variables, corners and outputs.
  - Runs happen in the background, with a results history.
  - Waveforms follow.
- **PDK:** the IHP SG13G2 primitives (with their `spice` templates) are still needed for the M1 gate.

---

**Last session: Claude Code (dev), 2026-10-25 (cont.) — rebuild M1 slice 4**

- **PR #29** (`rebuild/m1-s4`, off main after #27/#28 merged): the schematic and symbol editors.
  - `app/scene` builds the drawn items from `view_get`; `app/canvas` is a QRhiWidget (Metal) with a QPainter text
    layer; `app/view_editor` holds the tools on Virtuoso's bindkeys.
  - New commands `objects_move` and `objects_delete` (the latter replaces `object_delete`), plus the GUI-only
    `editor_open`.
  - oadb schema 3 (label justification); v2 libraries upgrade in place on open.
- **Render check:** the canvas test skips under offscreen QPA (no RHI). Run it natively to really check it:
  `QT_PLUGIN_PATH=/opt/homebrew/opt/qt/share/qt/plugins build/test_view_editor`. `OPENVLSI_GRAB=<png>` saves the
  window.
- **Next slice:** the netlister (schematic → SPICE through a config view) and simulation through TreeSPICE.
  After that: ADE Explorer, waveforms, Python scripting, the M1 gate.
- **Still to do:** buses, edit-in-place, inherited nets, CDF callbacks, stretch; Library Manager copy and locks.

---

**Last session: Claude Code (dev), 2026-10-25 — OpenVLSI rebuild M1 (docs/rebuild.md), slice 3**

- **PRs:** slice 1 #24 and the tests fix #25 are merged. Slice 2 #26 merged into `fix/missing-tests` by mistake, so
  **#27** lands it on main. **#28** (`rebuild/m1-s3`) is the Qt app shell: `OpenVLSI.app`, the CIW and the Library
  Manager. Merge #27 first. Don't stack PRs.
- **Slice 3 changes:**
  - `Command::readOnly`: windows refresh only after writes, and MCP reports `readOnlyHint`.
  - Workspace paths may contain spaces.
  - The AGL link workaround for Qt 6.9.0 on the macOS 26 SDK.
- **This machine:** `/opt/homebrew/share/qt/plugins` is stale (it has no `platforms/`). Run the app from the build
  dir with `QT_PLUGIN_PATH=/opt/homebrew/opt/qt/share/qt/plugins`. The ctest sets this itself.
- **Next slices:**
  - the schematic and symbol editors (RHI canvas);
  - the netlister and TreeSPICE simulation;
  - ADE Explorer and waveforms;
  - Python scripting with a venv per tool;
  - the M1 gate.
- **Also still to do:** Library Manager copy and locks.

---

**Last session: Claude Code (dev), 2026-10-24 — TreeSPICE parity finished at the device level; scale track S1**

**TreeSPICE PRs, merge in order (merge commits):** #19 `mac/parity` → main, then #20 `mac/parity3` (retarget to
main), then #21 `mac/scale`. Each branch's tip passed the full matrix.

**#20 `mac/parity3` (parity 3):**
- **Diode:** VP, RSW, self-heating (THERMAL, RTH0/CTH0), LEVEL 3.
- **Also:** LTRA; BJT IBE/IBC and quasi-saturation; E/G FREQ (as an xfer); XSPICE digital, analog and xtradev
  models; commas in A ports.
- **Deliberate divergences** (where ngspice disagrees with its own DC slope or transient), each checked in
  test_engine_fixes:
  - RSW: transient sidewall charge; bottom-characteristic AC.
  - Self-heating AC: CTH0, charge-current power, IKF.
  - LEVEL 3: M applied once; XOM in Angstrom.
- **Parity left (explicit errors):** CPL/TXL, BSIM1/2, HiSIM, BSIM3 < 3.2, exact BSIM4v5–v7, MESA. The owner
  chose the scale track over these.

**#21 `mac/scale` (S1, memory per device; `bench/scale_probe`):**
- **Changes:**
  - OSDI setup sharing; `.options bypass=0` memory mode (owner: keep compact bypass as the default, the switch
    for memory).
  - Contraction singles.
  - CSR binary search.
  - Flat OSDI caches.
  - `.save` narrows storage; `treespice -r` streams a full `.tran`.
- **Results:** BSIM4 ~13 → 3.5 KB/device at the transient peak; MOS1 1.5 KB/device. Scale ladder 1e4 stages
  28 → 13 s.
- **Next:** slot-indexed stamps, then S3: a hierarchical plan per cell type, shared factors, and
  class-compressed state.

**Codebase review (2026-10-24):** TreeSPICE PR #25 (`mac/review`) and OpenVLSI PR #22 (`review/cleanup`, pins the
engine at #25's head: merge #25 first, then move the pointer to its merge commit). Fixes: lost edits on save-on-close,
fake New Project, ORFS sign-off reading missing reports as clean, corners/temperature silently dropped, singular
solves returned as zeros, WorkerManager thread race. About 9,000 dead lines deleted across both repos. Open
(decisions): AI actions bypass `AiActionEnvelope`; `ai_api` includes `gui/`; `parseSiValue` M = mega.

**Results** (full matrix on every commit): run_diff 1234 PASS / 0 FAIL; Xyce 193 PASS (two LTRA cases time out,
ngspice is as slow); cli_check 29 PASS; ctest 4/4.

**OpenVLSI `openvlsi/ci-weekly`:**
- Windows fixes: `_environ` for `GetEnvironmentStringsA` (afdf2ee); no designated initializers in
  test_eda_drivers (de3548f).
- Linux CI found a hang in the parallel batch barrier: a lost wakeup and a cancel use-after-return (fixed in
  66fb210).
- All three platforms green (run 40104573881). **OpenVLSI PR #21** (`openvlsi/ci-weekly` → main) is open for the
  owner to merge. It also moves the engine to TreeSPICE edfa9b7.

**ngspice-47 source** (the parity reference): `~/eda/ngspice-src/ngspice-47`.

---

**Last session: Claude Code (dev), 2026-10-19 (cont.) — TreeSPICE ngspice parity on `mac/parity3` (PR #19 open: mac/parity -> main)**

**TreeSPICE `mac/parity3` (pushed to `treespice`; open its PR to main after #19 merges):**
- **XSPICE digital:** complete except d_tristate inertial.
  - Flip-flops and latches: jk/t/sr flip-flops, d/sr latches.
  - open_c/e, fdiv, lut, source (vector file), osc, pwm, state (state table), ram.
- **XSPICE analog:** ota, ilimit, oneshot, multi_input_pwl, filesource, pwlts, xfer (AC/DC; transient is an error).
- **XSPICE xtradev:** zener, potentiometer, capacitoric, inductoric, sidiode, pswitch, memristor, core, lcouple.
- **XSPICE input convergence limiting:** ngspice's mifload default, max(0.25 |last|, 0.1) per Newton iteration.
- **Engine-wide fixes:**
  - Transient used `h > 1e-15` as its "is transient?" test, so femtosecond steps stamped DC sources. The test is now h > 0.
  - Corners closer than 5e-5·maxStep merge, as ngspice's CKTminBreak.
- **BJT:** IBE/IBC; Kull quasi-saturation (RCO..QCO, an 8th junction terminal, kJT).
- **Small items:** switch negative hysteresis; SFFM's full form with TSTOP defaults; diode TREF and SOA limits.
- **Deliberate divergences** (each checked analytically in test_engine_fixes, with ngspice's number in the comment):
  - inductoric AC (ngspice gives jωL).
  - lcouple AC sign.
  - pswitch AC (−1/r).
  - BJT BC IS times AREA² by default.
  - Quasi-saturation AC uses a wrong Irci partial.
- **Results** (last full matrix): run_diff 1190 PASS / 0 FAIL; Xyce 193; cli 0; ctest 4/4.
- **Parity left:**
  - **XSPICE:** delay, astate and seegen are step-dependent in ngspice (they are left unsupported on purpose). Also cmeter, lmeter, the real/int event nodes, ota/gain noise, xfer Touchstone.
  - **LTRA**, CPL/TXL.
  - **Diode:** RSW (sidewall node; ngspice drives the sidewall current from the bottom vd when NS is not given), VP (soft recovery), RTH0/CTH0, LEVEL 3.
  - **BJT:** RTH0; quasi-saturation with AREA/M.
  - **Other models:** BSIM1/2, B3SOI (bsim3soi_*), BSIM3 v3.0/3.1, BSIM4 v4.5–4.7 (separate ngspice models), MESA, HiSIM, E/G FREQ (ngspice translates it to xfer).

**OpenVLSI `openvlsi/ci-weekly`:**
- Linux and macOS are green.
- Windows got past Configure (stderr macro clash in yosys_log_parser fixed, 6be5772). Run 39297868166 is pending.
- Open the OpenVLSI PR once it's green.

---

**Last session: Claude Code (dev), 2026-10-19 — TreeSPICE ngspice parity (PR #17 open, PR #18 stacked on it); OpenVLSI CI fixes**

**Owner's order (2026-10-18):**
1. TreeSPICE macOS feature-complete: ngspice parity.
2. Scale track S1/S3: about 1–2 KB/device; isomorphic sharing so 1e9 SRAM-like arrays fit.
3. Spectre-class analyses: PSS, HB, stb, MC mismatch, Spectre syntax.
4. S2/S4: partitioning, multirate, GPU device evaluation.

CI/CD is secondary.

**TreeSPICE, `mac/parity2` (PR #18, base `mac/parity` = PR #17):**
- **Devices:**
  - BJT: PTF; the TLEV/TLEVC temperature set.
  - IC= (D/Q/J/MOS) and MOS OFF.
  - MOS6 and MOS9.
  - VDMOS through OSDI (`tests/models/vdmos_ng.va`, built by `build_osdi.sh`).
  - MESFET (Z) on the JFET path.
  - The rest of the diode card.
- **Fixes:**
  - The OSDI AC/noise Jacobian came from a bypassed cache.
  - JFET M.
  - Flicker noise M·KF·(I/M)^AF.
- **Also:**
  - XSPICE: inertial delay, ~ outputs, A devices in subckts, and 8 stateless analog code models.
  - URC.
  - `-r` for .noise/.tf/.sens.
- **Results:** run_diff 1108 PASS / 0 FAIL; Xyce 193; cli_check clean; ctest 4/4.
- **After #17 merges:** retarget #18 to main, then rebuild OSDI (`tests/build_osdi.sh`).

**Parity left (explicit errors today):**
- **XSPICE:**
  - Stateful analog code models: int, d_dt, s_xfer, slew, hyst, oneshot, sine/square/triangle, delay, and xtradev devices. XSPICE integration is BE (cm_static_integrate). They need per-instance history at the accepted step.
  - Digital models: jkff, tff, srff, dlatch, srlatch, open_c/e, osc, source, state, ram, lut.
  - d_tristate inertial.
- **LTRA:** convolution over the full time history, about 4,300 lines in ngspice. Also CPL/TXL.
- **BJT:** quasi-saturation (RCO/VO/GAMMA/QCO; needs an 8th junction terminal), RTH0, IBE/IBC.
- **Diode:** RSW, VP, LEVEL 3.
- **Legacy and other models:** MESA (Z levels 2–4), BSIM1/2, BSIM3 < 3.2, NQSMOD, HiSIM.

**OpenVLSI, `openvlsi/ci-weekly`:**
- Linux is green (QT_QPA_PLATFORM=offscreen; NOMINMAX / _USE_MATH_DEFINES on WIN32).
- Windows: Win32 Subprocess (CreateProcess + job object) and a portable rtl_flow tool search. Run 39256298282 is pending.
- Open the OpenVLSI PR once Windows is green.

---

**Last session: Claude Code (dev), 2026-10-18 — CI/CD phase (OpenVLSI `openvlsi/ci-weekly`), TreeSPICE #15/#16 merged**

**CI/CD (owner's choice: weekly, Mondays, plus manual dispatch; Vercel deploy disabled):**
- **TreeSPICE:** green on linux-x86_64, windows-x86_64 and macos-arm64. 06:00 UTC. The oracle on Windows is MSYS2's `ngspice_con.exe`.
- **OpenVLSI:** 07:00 UTC.
  - Linux and Windows get libraries from `vcpkg.json` through the toolchain. Tcl is vcpkg's 9.0 on Windows and apt's `tcl-dev` on Linux.
  - Dawn is built without GLFW. macOS uses brew.
  - Run `ctest -LE gpu`.
- **TreeSPICE #16:** B4SOI overlap charges are now counted once, via a patch in `tests/build_osdi.sh` (Gemini's diagnosis). B4SOI now supports `.tran/.ac/.noise/.pz`.
  - Rebuild OSDI after pulling.
  - Xyce LEVEL 10 cards (BSIMSOI 3.x) are classified XYCE-DIALECT.
- **Open:**
  - `.sens` device parameters and AC sensitivity: decide true derivatives vs ngspice's zeros.
  - Carry Gemini's df7bc00 findings into main.
  - GUI process-corner no-op; parasiticResistors never stamped.
- **Next:** Phase 8, the real-time loop (incremental re-flow, a GDB stub).

---

**Last session: Claude Code (dev), 2026-10-16 — Phase 7 gate met (OpenVLSI `phase7/fw-on-silicon`, TreeSPICE PR #11)**

**Phase 7 (firmware on your own silicon):**
- **Firmware sim:** `runFirmware` (`compute/orchestration/drivers/rtl_flow`) runs the hello firmware on the RV32I core's RTL and on its routed netlist with layout SDF, in Icarus.
- **Gate:** `tests/test_firmware_on_silicon`. Correct at 7 ns, wrong at 2.5 ns, fastest correct 5.03 ns, against STA's 5.36 ns floor.
- **Lockstep:** TreeSPICE PR #11 adds `TransientHandle` (`setSource`, `advanceTo`, `voltage`). `soc::cosimLockstep` runs a UART loopback through the SPICE line (in `test_soc_hello`).
- **GUI:** Simulation → Run Firmware on Routed Core.
- **Agents:** Sonnet/Haiku did the investigations, the engine API and the loopback; Opus reviewed.
- **Next:** Phase 8, the real-time loop (incremental re-flow, a GDB stub).

---

**Earlier: Claude Code (dev), 2026-10-16 — Phase 6 gate met (OpenVLSI `phase6/rtl2gds`), Phase 4 QA round 3 fixed (TreeSPICE PR #10)**

**Phase 6 (RTL → GDS on IHP SG13G2):**
- **Flow:** `compute/orchestration/drivers/rtl_flow.{h,cpp}` runs OpenROAD-flow-scripts, then IHP's KLayout DRC and LVS decks. It sits behind WorkerManager::submitRtlToGds and the RTL pipeline panel.
- **Tools:** in `~/eda`, set up by `scripts/setup_eda_tools.sh`. Their build tools break on paths with spaces.
- **Check:** `tests/test_rtl_flow`.
  - gcd: 108 s, all checks pass.
  - RV32I at 7 ns: 963 s, timing met, DRC clean (maximal deck), LVS match.
- **Removed:** the FreePDK45 TCL generators and `ToolDriver`, about 1,750 lines.
- **Pre-existing, not chased:** `test_eda_drivers` aborts in klayout_lvs_match on `main` too.
- **Next:** Phase 7, firmware on the post-layout netlist: Verilator, SDF from OpenSTA, lockstep co-simulation.

**Phase 4 QA round 3 (Gemini):**
- BUG-5 VERIFIED.
- BUG-6 fixed again in TreeSPICE PR #10: PIVTOL on the final DC factorization.
- BUG-7 matches ngspice (its transient OP is unsettled too). Its real defect, the KCL audit missing the transient OP's gmin, is fixed.
- Next: Gemini retests PR #10. Then a Sonnet 5.5 session takes the Phase 5 entry.

---

**Earlier: Claude Code (dev), 2026-10-16 — Phase 4 done (TreeSPICE PR #9), Phase 5 gate met (OpenVLSI `phase5/soc`)**

**QA hand-off (owner, 2026-10-15/16):**
- **Phase 4 task split (owner request 2026-10-16):**
  - **Claude Code**: Benchmarks, solver scale ladder (`scale_ladder.py`), KLU ordering validation (`klu_bench`), numerical stability of delayed-pivot cap on stiff/near-singular circuits, and thread scaling/determinism.
  - **Cline / Gemini**: Adversarial SPICE testing (device bypass sensitivity on high-gain blocks, PWL source matrix, dense corner stepping, Sky130 PDK bin edges).
- **A Sonnet 5.5 session** takes the Phase 5 entry once Phase 4 is closed.
- QA does not edit engine or GUI source.

PRs:
- **TreeSPICE #8 and OpenVLSI #12:** merged.
- **OpenVLSI #13:** docs, the QA hand-off.
- **TreeSPICE #9 (`phase4/gpu`, ready for review):** Phase 4.
  - The ordering closes the KLU gap: within 1.1–3× on the small matrices, faster on the large ones.
  - Parallel device evaluation and bypass: a BSIM4 chain transient runs 3.8× faster.
  - 1e5-stage circuits now run (they died at 133 GB).
  - PWL sources.
- **OpenVLSI `phase5/soc`:** the reference SoC.
  - An RV32I model, an SRAM characterised by TreeSPICE, and the UART line co-simulated in SPICE.
  - Simulation → Run Reference SoC (Hello World).
  - The engine submodule is bumped to `6b40c10`. Merge #9 first.

Open after Phases 4 and 5:
- Device evaluation on the GPU (OSDI models are host code).
- Isomorphism reuse beyond bypass, and multirate integration.
- Lockstep, bidirectional co-simulation.
- The Yosys/OpenROAD design-flow UI (needs the tools installed).

**This file is the live cross-agent state. Claude Code auto-imports it at every
session start (`@memory-bank/activeContext.md` in CLAUDE.md). Update it at
every session end and stamp your agent.**

## Where things stand

- **Branch:** `main` — **PR #1 merged 2026-10-12 by Cline** (merge commit `43003d5`;
  `engine/spice-correctness` deleted after merge, local + remote). New work starts
  on `main` or a fresh branch off it. Stale leftover: `engine/tensor-mna`
  (8 months old, superseded). Tree clean.
- Done today: legacy TN/MPO/Schur/sparse-LU stack deleted (~40k lines); Phase 2
  analysis parity (real AC/noise, `.dc` sweeps, transient ICs/uic, PULSE/SIN
  corner stepping); fail-closed parser; GUI Verilog-A transport round-trips
  PULSE/SIN/AC; IBM power-grid datasets in `datasets/` + harnesses
  `acutesim_engine/tests/ibmpg_diff.py`, `acutesim_engine/tests/xyce_diff.py`.

## Next, in order (from `acutesim_engine/ENGINE_HANDOFF.md` §0)

1. **Golden datasets into the harness** — wire `acutesim_engine/tests/ibmpg_diff.py` and
   `acutesim_engine/tests/xyce_diff.py` into regular verification; IBM power-grid for solver
   scale, Xyce regression subset for devices.
2. **Roadmap Phase 3.**

(The two queued GUI issues were already fixed — Verilog-A transport in `c7faeb0`,
the two GUI tests in `b1d9fd2`; both verified passing 2026-10-12, offscreen Qt env.)

## Work around (known, do not chase)

- ctest pre-existing failures: `test_gpu_parity`, `test_kernel_dispatch`,
  `test_numerical_intelligence`, `test_grpc_orchestrator` (identical at
  baseline; `test_kernel_dispatch` = stale diode-clamp expectation).
- `mcSeed` never applied (every Monte Carlo run identical); temperature: Vt
  fixed at 25.85 mV vs `ambient_temp_K` default 300.15 K; MOSFET level-1 gaps
  (no Vds<0 swap, no body effect); `.include/.lib` are explicit "not supported yet"
  errors (only output cards `.options/.print/.plot/.save/.probe/.meas/.four` are ignored).
  Full backlog: `acutesim_engine/ENGINE_HANDOFF.md` §6.

## Agent coordination

Both Claude Code and Cline work this repo. Session start: sweep
(`.clinerules/00-authoritative-source.md`). Session end: update this file +
`acutesim_engine/ENGINE_HANDOFF.md` §0, stamp, commit, push (`.clinerules/01-collab-handoff.md`).
Never assume another agent's "isolated" background task was actually isolated —
check `git status` first.
