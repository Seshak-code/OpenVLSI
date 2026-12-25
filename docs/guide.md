# OpenVLSI guide

One window takes a digital design from Verilog to GDS, signs it off and tests it, and an analog one from schematic to layout. The rail on the left holds the stages, in the order a chip goes through them; Ctrl+1 to Ctrl+6 show them (Cmd on a Mac), and Cmd+K finds any command.

Everything here is also a command: [api.md](api.md) lists them all, and the last section shows how to drive the app from a script.

## Menus and forms

The menu bar follows a Cadence tool's: **File** (new library, cell or view, Open Cellview, GDS import and export, the PDK's installs), the active tool's own menus, **Tools** (Library Manager, the command palette and window, DRC, LVS, a schematic as Verilog), **Options** (Appearance, EDA Tools, Keyboard Shortcuts), **Window** (the side panel, the stages) and **Help** (this guide, the command reference, About). Every item names the command it runs (`ui_actions`).

Every form is its command's parameters. Right-click a field for the values it can take (the workspace's libraries, a library's cells, a cell's views, runs, platforms, layers) or Browse… for a file or folder; typing completes from the same list. A yes/no field left blank takes the command's default.

## Watching jobs

**Tools > Jobs** (⇧⌘J), beside the command log below, lists every run in the workspace with its stage, time and result, whoever started it: the
window, a script or an agent. Choose one and its tools' output scrolls by as it is printed; double-click an implementation or a test for its own view.
**Stop Job** stops one this window started. The command log says when each job starts and ends. From a script, `jobs_list` and `job_log` (which takes the offset to go on from) do the same:

```tcl
foreach j [jobs_list -running true] { puts "[dict get $j kind] [dict get $j name]: [dict get $j stage]" }
```

## Characterizing a cell

**Tools > Characterize Cell…** (`lib_characterize`) makes a standard cell's Liberty file on TreeSPICE, as Liberate does: its function from a
truth table, then every timing arc's delay and output transition over input transitions and output loads, with inputs driven through a
predriver as characterization tools drive them, and each input's capacitance. The indices are the PDK's Liberty's for the cell at the
corner (`slow`, `typ`, `fast`), and every value is compared with it: the result lists each table's mean and worst difference.

```tcl
set r [lib_characterize -library sg13g2_stdcell -cell sg13g2_nand2_1 -corner typ]
dict get $r liberty
```

A cell's own netlist counts every transistor's diffusions whole, where a layout shares them. For the cell as drawn, run LVS and `verify_extract`
on it first and pass `-view extracted` (with `-wiring false` for its transistors alone, which is what IHP's gate tables hold):

```tcl
set lvs [verify_lvs -library sg13g2_stdcell -cell sg13g2_nand2_1]
verify_extract -run [dict get $lvs run]
lib_characterize -library sg13g2_stdcell -cell sg13g2_nand2_1 -view extracted -wiring false
```

Leakage per input state, each edge's energy (also of the edges that move no output) and the pins' capacitance come with it. A flip-flop, with scan or
without, or a latch (as its reference Liberty's `ff` or `latch` group says) also gets its setup, hold, recovery and removal: the closest offset at
which its output is at most 10 % slower; and the shortest pulse its clock, clear and preset work with. That takes from two minutes to ten.
A clock gate that rests low is characterized too, with a scan enable or without. While it holds the clock off it must let no glitch through, and for its hold time
the latch inside may move by 15 % of the supply at most: its output would say nothing until the latch had already flipped. Flip-flops with an enable are refused for now. Give `slews` and `loads` for other indices, `predriver ramp` for a linear input.

From the menu, a characterization runs in the background: **Jobs** shows its stages, and stops it. From a script, `-wait false` does the same, and
`lib_characterize_result` returns the result once it is done.

## Tcl and Python consoles

**Tools > Tcl Console** is a Tcl 9 interpreter inside the app, as in Innovus: every command is a Tcl command taking `-param value`, and
returns dicts and lists. `help` lists the commands, `help cell_list` describes one.

```tcl
foreach c [cell_list -library analog] { puts "$c: [view_list -library analog -cell $c]" }
set run [dict get [flow_run -design gcd -verilog [list /abs/gcd.v] -top gcd -platform sky130hd -clock_period_ns 5] run]
```

**Tools > Python Console** is your own `python3`, its `ov` this app (every command a method; `ov.commands()` lists them). Your
installed packages are there, and blocks continue on `...` as in python's own prompt.

```python
for c in ov.cell_list(library="analog"):
    print(c, ov.view_list(library="analog", cell=c))
```

Either way the windows follow each call, and Up recalls the last lines. `console_eval {language, code}` runs code in either from a script
or an agent. Set `OPENVLSI_PYTHON` for another interpreter.

A script can put its own items in the menus, as SKILL does in Virtuoso. In a menu that is there already, or a new one:

```tcl
menu_item_set -menu "My Tools" -text "Check and extract" -key Ctrl+Alt+1 -command console_eval \
  -arguments {language tcl code "verify_extract -run \[dict get \[verify_lvs -library {library} -cell {cell}\] run\]"}
menu_item_set -menu Tools -text "Characterize this cell…" -command lib_characterize -arguments {library {{library}} cell {{cell}}} -form true
```

(Tcl takes one pair of braces off a list's words: `{{cell}}` there arrives as `{cell}`.)

An item runs a command, or code in either console. `{library}`, `{cell}` and `{view}` are the open cellview's; when an argument the command needs is missing, or `form` is true, it opens the
command's form. The items are kept beside the workspace (`<workspace>.menus.json`), so a team's setup travels with it. `menu_items` lists them, and `menu_item_remove` takes one out.

## Before you start

```bash
scripts/setup_eda_tools.sh    # Yosys, OpenROAD, KLayout and the ORFS platforms, into ~/eda
open build/OpenVLSI.app
```

Implement, Verify and Test use those tools. **Keep the workspace in a path without spaces:** the flow's `make` cannot handle them, and refuses with that reason. The default, `~/OpenVLSI`, is fine.

What the app knows of a process is a **process kit**, a folder of plain files: three come with it, and File > New Process Kit… makes your own, from nothing or from one of those. [kits.md](kits.md) says what is in one.

For transistor-level work, install the device library once: File > Install PDK (`pdk_install`). To build from the PDK's own cells, then File > Install PDK Cells (`pdk_install_cells`): `stdcell` (84 standard cells), `io` (pads and their parts) or `sram` (the SRAM macros). Each cell has the PDK's layout, a symbol, its CDL for LVS and, for the standard cells, a netlist that simulates. Place them in a schematic and in a layout like your own cells; LVS compares against their CDL.

A whole chip by hand: in its top layout, Create > Pad Ring… (`layout_pad_ring`: the pads of each side, a die size), Seal Ring… (`layout_seal_ring`) and, once the core is placed and wired, Fill… (`layout_fill`, about a minute). Wire each pad's core pin (`p2c` of an input pad, `c2p` of an output pad, on Metal2 at its inner edge) to your blocks, and strap the core supplies to the ring's innermost rails (vdd on Metal3, vss on Metal4). Whole-chip DRC is `verify_drc` with `density` (after fill) and `recommended` off (IHP's own pads break two recommended rules); LVS compares the pads and SRAM macros by their pins.

To test a chip built by hand, write its top schematic as Verilog (`netlist_verilog`: it returns the file and the models it needs) and run your testbench on them with Test > Run (`test_run`, level rtl, `verilog` the file and models). `tools/rv32i` holds a worked RISC-V chip: its core, firmware, power grid and testbench.

A design the flow built becomes a block to place by hand: **Make Block** in its run's tab (`flow_make_macro`). It gets the run's layout (on the standard-cell library's cells, so a chip holds one copy of each), a symbol from its Verilog ports, its netlist for LVS and one for simulation. A cell with no schematic, as a block, is checked by LVS against its own netlist.

LVS on IHP's deck joins grounds through the substrate, but not supplies: each NWell is its own, so a cell's VDD must be wired to the supply it shares, or be a pin of its own.

## From Verilog to a tested chip

### 1. RTL

**New design** records your Verilog, top module, clock and platform. Double-click a file to open it. **Check** compiles the design and lists problems; click one to jump to its line.

### 2. Simulate the RTL

In the **Test** stage, **New test** takes a testbench of yours. It passes only if it:
- finishes by itself (a time limit stops one that hangs),
- prints its pass text (`PASS` by default),
- prints no line starting `FAIL`, `ERROR` or `FATAL`.

So a silent testbench does not pass. Every signal is recorded, and the run's tab shows the waveforms: click to place the cursor, scroll to zoom.

To see what your tests leave untried, tick **Coverage** in New test (`test_run` with `coverage`; it runs in Verilator), then press **Coverage** in the run's tab (`coverage_view`). The tab gives the share of lines, branches, conditions, signal bits and states that were exercised, by module. The source shows how often each line ran, red where it never did, and the list below names what never happened: `req_msg[15:9] never toggles`. Tick more tests on the left to add them up.

In SystemVerilog, `assert property` and `cover property` count too: a broken assertion fails the test and is named as the reason, and a `cover` that never happened is on the list.

Verilator is also much faster on a long test (`engine` verilator). It knows only 0 and 1, so use Icarus, the default, to see what is still unknown after reset.

### 3. Prove it

A testbench tries some inputs; a proof covers them all. Write what must hold in the RTL, under `` `ifdef FORMAL ``:

```verilog
`ifdef FORMAL
  always @(posedge clk) if (rst_n) begin
    never_over: assert (count <= 8);
    fills_up: cover (full);
  end
`endif
```

**Prove** in the source editor (or **Prove Properties…** in the Verify stage, `formal_prove`) decides each one from the state a reset leaves:
- an `assert` is **proven**, for every input and for ever; or it **fails**, and the tab shows the waveform of the shortest way found to break it, with **Show Source** at its line; or it is **vacuous**: its `if` never happens, so it says nothing;
- a `cover` is **reached**, with the waveform that gets there, or can never be;
- `assume` restricts the inputs. A property not settled within `timeout_s` (60 s) is undecided, which does not pass.

It reads Verilog's own assert, assume and cover, not SystemVerilog sequences, and one clock.

### 4. Implement

**Implement** in the editor, or **New run** in the Implement stage, runs synthesis, floorplan, placement, clock tree, routing, DRC and LVS. The tab shows:
- each stage's progress and metrics, with the log beneath;
- the verdict. "Finished" does not mean clean: **Clean** requires timing met, no DRC violations, LVS matched and no electrical rule violations, and otherwise every reason is listed;
- the layout at any stage: click a finished stage in the pipeline. **Open layout** shows the final GDS.

Settings beyond clock and utilization are any ORFS variable, as `PLACE_DENSITY=0.6` in the run's Settings field.

**To compare settings**, fill the **Explore** field of New run with lists of values, as `clock_period_ns=2.2,5 core_utilization=40,65` (`flow_explore`). Every
combination is built, several at once, as an ordinary run. The exploration's tab puts them side by side: top frequency against die area on a chart, with the best
trades joined, and a table of each one's slack, power, energy a cycle, DRC and LVS. The fastest, smallest and least-energy builds are named among those that pass.

More combinations than you can build? Set **Runs** to a number (`runs`): only that many are built. The first few are spread out, and each one after them is chosen by what the finished ones gave, towards the best trades of speed, area and energy. On made-up designs, 24 runs of 4,096 come three to four times as near to the best as 24 spread evenly.

### 5. Sign off

From a run's tab:
- **Timing:** WNS, TNS, each clock's minimum period and the worst paths step by step, at every corner of the platform. **Show on layout** draws a path over the design. **Setup…** takes more:
  - `modes`: other constraints for the same chip, as `[{"name": "func"}, {"name": "scan", "sdc": "/abs/scan.sdc"}]`. Every mode runs at every corner, and each path names its mode.
  - `rc`: what to multiply the extracted resistance and capacitance by at a corner, as `{"slow": {"r": 1.15, "c": 1.1}}`. The open PDKs extract one RC corner, so this is how the wires get corners; the factors are yours to choose.
  - `ocv`: on-chip variation, as `{"slow": {"early": 0.95, "late": 1.05}}`: how much faster and slower than nominal the two paths of a check may be.
  - `variation`: the same from what the process says instead of a factor: 3 holds every path to its mean delay and three of its standard deviations. Each cell's spread comes from the mismatch of its own transistors, and the
    spreads along a path add as squares, so a long path is not charged for every cell being slow at once. First run **Tools > Characterize Variation…** (`lib_variation`) with the run: about half a minute a gate and four
    a flip-flop, once per cell and corner. Clear and preset, and setup and hold themselves, have no spread in it. A path's spread is within about 15 % of random samples of its transistors, on the low side
    where edges are slow: OpenSTA takes a cell's delay and the edge it passes on for independent.
  - `crosstalk`: counts what neighbouring wires do. A wire is slower while its neighbours switch the other way, and quicker while they switch with it; only neighbours that can switch at the same time count. The summary says what they cost each corner. It also counts the quiet nets they may bump past `noise_limit` of the supply: a screen that reads high (by half, against the transistors), so a net it names is one to look at, not a failure, and it leaves the verdict alone.
  - **Analyze** runs the last setup again.
- **Check Equivalence** (`formal_equivalence`) proves that the routed netlist does what the RTL says, for every input. Registers are matched by name; a state machine that synthesis encoded
  anew is followed from reset; a memory must see the same inputs on both sides. When something differs, the tab names the outputs and registers. An RV32I core takes about two seconds.
  From the command it also takes a netlist changed by hand (`netlist`), or any RTL, netlist and Liberty.
- **IR drop** (`power_analyze`): the power, by kind of cell and the cells that take most; each rail's worst and average drop; and electromigration: every wire and via of the grid
  against the current the process allows its width or cuts. **Show on layout** draws the drop, red at the worst. The power is an estimate until **Setup…** names a gate-level test (`test`): then it is
  that test's activity, at the clock it ran.
  With `dynamic` too, it is also the drop from moment to moment: average current hides what thousands of cells switching together just after a clock edge do. Each cell draws its current when
  the test says it switched, what its Liberty says that event costs with its other pins as they are then, over the test's busiest clock cycle (or `cycle`); the row named dynamic is each cell's worst moment, and **Show on layout** draws it. The supply is taken as ideal where it
  enters the grid, unless `package` gives the way from the board, as `{"r_mohm": 50, "l_nh": 4}` for a few bond wires: that inductance often costs more than the grid (gcd: 41 mV becomes 75).
  Against the transistors on the same grid (`tools/drop_check.py`) it is on the safe side: about 1.3 times the real drop on average, 1.6 at the worst cell.
- **Floorplan** shows the die, the core and the memories to scale, each with the pins it is wired by. Drag a memory, or select it and use the arrow keys (Shift: 10 µm at a time); R turns it; give the die a size. It says how full the core will be, and what overlaps or sticks out. **Build with this floorplan** makes a new run of the same design. From a script: `flow_floorplan` reads it, and `flow_run` takes `die_um` and `macros`. Turn a memory so that its pins face the logic: with them against the die's edge the wires do not get through.
- **Power straps**, in the Floorplan tab and in New run (`flow_run`'s `power_grid`): the power grid's width and pitch by layer, as `TopMetal1=5/38`, where the platform's are too thin. The gcd's worst static drop goes from 4.7 mV to 2.0 with straps twice as wide and twice as close; the RISC-V core's worst drop over time, at a clock buffer, from 110 mV to 56.
- **Change…** alters the finished layout a little, as a new run (`flow_eco`): `swap` a cell for another size, put in a `buffer`, `connect` an input to another net, or repair timing to a margin
  (`setup_margin_ns`, `hold_margin_ns`). Cells stay where they are but for those that no longer fit; routing, fill, DRC and LVS run again, so it takes a part of a full run's time. In the **Timing** tab,
  right-click a cell of a path: it offers the sizes the cell could be. Then **Check Equivalence** proves that the chip still does what the RTL says. If you moved an input on purpose, it lists what is different now.
- **Show DRC markers** walks the violations, zooming to each.

### 6. Test the chip

A testbench on the **routed netlist** runs with the delays of its own layout. It shows the chip failing at a clock its timing cannot meet, where the RTL still passes.
- **Clock sweep** tries a testbench across periods and reports where it stops working. Write its clock as `` `PERIOD `` in the testbench.
- **Run at transistor level**, in a routed test's tab, is the closest thing to the chip: the layout's own netlist in TreeSPICE, with each net's wire resistance and capacitance from extraction (its RC network, a node per pin, and what couples it to its neighbours: on gcd that moves an output's edge by up to 5 ps, either way), driven by what the testbench recorded, every output compared at the end of each clock cycle. It is slow (about 4 minutes per 60 ns of a 5,000-transistor design at a 10 ns clock; a 1 ns clock takes ten times that). A recording the chip cannot keep up with fails, and says the first output and time that differ: run it on an RTL test's tab to see where the real chip parts from the RTL. The box beside the button picks a corner: **slow**, **typ** or **fast** run the transistors at the MOS models, supply and temperature of the timing corner of that name (on SG13G2: 1.08 V and 125 °C, 1.2 V and 25 °C, 1.32 V and −40 °C); **nominal** is the typical models at the platform's supply and 27 °C.
- **Firmware** on an implemented RISC-V core: `test_firmware`, for now only as a command.

### 7. Test every chip that is made

A working design still comes back from the factory with some chips broken. To find them, build with **Scan chains** set in New run (`flow_run`'s `scan_chains`): the registers become scan registers in
chains, so that a tester can load and read them all. Then **Test Patterns** on the run (`dft_patterns`):
- finds patterns that show its stuck-at faults (a net or a pin stuck at 0 or 1): random ones first, then a search and a SAT solver for the hard ones, so each fault is either shown or **proven** to be beyond
  any pattern. gcd: 98.7 % of all faults with 81 patterns, and none undecided;
- runs them on the routed netlist in Icarus: the good chip must pass, and must fail with each of a sample of faults forced on it;
- the same button makes patterns for nets that are **too slow** (`faults` transition): the scan loads a state, two clocks a period apart launch and capture, and the answer is shifted out. A chip that passes
  the stuck-at test at a tester's slow clock can still fail at its own; these show it. gcd: 89 % of all slow rises and falls with 135 patterns, the rest proven to be out of reach of two clocks;
- and for **neighbours shorted together** (`faults` bridge): the layout's own coupling says which nets run beside each other, and the closest 1,000 pairs (`pairs`) are tried, each net pulled to 0 and to 1 by the other. gcd: 67 patterns show 2,684 of
  3,002 such faults, the rest proven beyond any pattern. Not counted: a short that would feed a net back to itself, and those on the clock or the scan's own wires;
- gives a testbench and its vectors, and the same test as **STIL** (IEEE 1450), the file a tester reads: `patterns.stil`. `tools/stil_play.py` plays such a file on a netlist, knowing nothing else. No tester's own
  software has read ours yet. The tab shows how the coverage grows with the patterns, and each fault not shown, with why.

A memory hides what is around it, as the scan neither sets nor reads its contents: the report counts those faults apart.

## Less power: stopping the clock

Much of a chip's power goes into clocking registers that keep their value. Tick **Clock gating** in New run (`flow_run`'s `clock_gating`): registers that share an enable, four or more, then get their clock through a gate that the enable opens, instead of a multiplexer each. The run is checked as any other, the gate-level test shows the difference in **IR drop** (power with the test's activity), and **Check Equivalence** proves that every register still loads exactly when the RTL says. The RISC-V core with 32 clock gates runs its firmware on 1.07 mW where it took 1.82, with an eighth of the peak current and 2 ns more slack. It is on IHP's process so far. With **Scan chains** too, the scan enable holds every clock gate open while the chains shift, and the test patterns reach through the gates.

## A design of blocks

A large chip builds faster, and more surely, from blocks built on their own.

1. Build each block as a run with **Build as a block** (`flow_run` with `block`). Its wires stop at Metal4 and its power grid at Metal5, leaving the top metals to the chip. The run keeps its outline and its timing at every corner.
2. Build the design that uses them with their runs in **Blocks** (`blocks`: `uart/run.3 cpu/run.1`). Each is placed whole wherever the Verilog has an instance of its top module. Only clean runs are taken: around a block, DRC sees its shapes, but LVS sees only its pins.

Timing reads each block's own at every corner; a gate-level test simulates each block's gates with its own layout's delays; `formal_equivalence` compares what goes into every block. Power is the exception: a block's is in its own run. A block must be at least 80 um each way, or the power grid over it may miss a supply. So far on IHP SG13G2 only.

## An analog design

- **Schematic and symbol** (Design stage): the keys are Virtuoso's: I instance, W wire, L wire name, P pin, M move, Q properties, X check, Shift+E descend.
- **Cells and views:** right-click one in the navigator to copy it, beside itself or into another library, or to rename it. A rename carries its instances with it, and the configs and ADE setups that name it, in every library of the workspace.
- **Buses:** name a wire or a pin `d<3:0>` and it carries four nets, `d<3>` to `d<0>`; it is drawn thick. Name a wire drawn from it `d<2>` to take that one. `a,b<1:0>` bundles nets, and `<*4>a` is one
  net four times. An instance named `I0<3:0>` (Q, **Name**) is four of them: a wire as wide as all their pins together gives each its share in order, and one as wide as a single pin goes to every one. Anything of
  another width is an error of Check. A block made from a run, and an SRAM macro, show each bus as one pin: `uart_data[7:0]`. Netlists, LVS, extraction and Verilog (as vectors) take them bit by bit.
- **ADE** (Simulate stage): tests, corners, sweeps, Monte Carlo, specs; results open in the waveform viewer. A test's Acceleration column takes `threads=8` and `array=1`, which solves identical instances once. **Accuracy** (Variables tab) sets every test's tolerances: liberal, moderate or conservative. In the Monte Carlo tab, `lhs` under Sampling spreads the samples evenly over each parameter's distribution (Latin hypercube), so means and spreads settle with far fewer.
- **High Sigma** (ADE's toolbar, `ade_high_sigma`): how often an output misses its spec when that is one sample in a million or a billion, as a bit cell or an amplifier made by the million needs to know. Give the output a min or a max, fill in the Monte Carlo tab, select the output and press it. It finds the likeliest failing samples, runs a few thousand simulations about them, and counts each as often as it would come up by itself: the rate with its 95 % interval, the same as sigmas, and which device's variation does it. Do not stretch a normal curve instead: on the gate's op-amp 200 samples put a limit at five of their spreads, one in 3.5 million, and the output passes it once in 115,000. It assumes the random draws are normal variables, as the PDK's are; a failure whose every sign is hidden from samples spread three times as wide would be missed.
- **S-parameters:** place analogLib's `port` at each input and output (`num` 1, 2, …; `r` its impedance; `vdc` its open-circuit voltage: it stands behind `r` in every analysis) and give the test an `sp` analysis `{sweep, points, start, stop, noise: "1"}`. The calculator reads `SP(2, 1)` (out of port 2, into port 1), `YP`, `ZP`, and with noise, between two ports, `SPN(nf)`, `SPN(nfmin)`, `SPN(rn)` and `SPN(sopt)`. The noise figure's reference is 290 K. In the waveform viewer, **Smith Chart** shows the traces as reflections; a click reads the nearest point and its impedance over the port's.
- **A netlist you were given:** **File > Import Netlist…** (`netlist_import`) makes a schematic and a symbol of each `.SUBCKT` in a CDL or SPICE file, its devices the workspace's own cells of those names, its nets joined by their names. Rows of transistors, not a drawing by hand, but it simulates, checks against a layout, and can be tidied.
- **Behaviour in Verilog-A:** create a view of type `veriloga` on a cell and write a module there. **Save and Check** (⌘S) compiles it with OpenVAF and shows what the compiler says, with the line; **Make Symbol** gives the cell a symbol with the module's ports. A netlist uses it when the cell has nothing else; when it has a schematic too, a config chooses, cell by cell (Bind to). An instance's parameters are the module's. OpenVAF is found as `openvaf-r` on the PATH or in `~/eda/bin`, or by `OPENVAF`. It compiles analog modules only: no digital blocks, no `cross` events.
- **Matched pairs:** select two transistors of one size that share their source and body, with fingers in fours, and press Shift+M (**Edit > Match Pair**). `layout_generate` then draws the two as one cell: their fingers in the order A B B A, so a gradient along the row reaches both alike, with poly strips past the ends. **Edit > Match Pair in Two Rows** adds a second row, B A A B, below on the same sources, for a gradient up the page too: with 4 fingers it is the crossed-over quad, A B over B A, and each net's wiring is exactly as long as the other's. In a layout, **Create > Matched Pair…** places one of any size.
- **Current mirrors:** give the transistors one length and one finger width, and put the ratio in their fingers (`ng` 2 and 4 for 1 : 2). Select them and choose **Edit > Match Mirror**. `layout_generate` draws them as one cell with a common gate and source, their pairs of fingers about one centre: B A B for 1 : 2, B C A C B for 1 : 2 : 2. In a layout, **Create > Current Mirror…** places one.
- **Symmetry:** select two devices alike, of any kind, and choose **Edit > Make Symmetric**. `layout_generate` then draws the whole layout about one axis: each such two as mirror images on either side, and a device alone (a matched pair, a mirror, a tail) on the axis.
- **Verifier:** a `verifier` view holds requirements mapped to outputs; a requirement passes only on what was measured.
- **Layout:** attach a process (`layout_tech_set`). `layout_generate` draws a layout from the schematic: its transistors in two rows, its poly resistors (rsil, rppd, rhigh) and MIM capacitors (cap_cmim: Metal5 below, TopMetal1 above) beside the n-row, ties, pins and flight lines showing what remains to route. **Create > Transistor…**, **Resistor…** (Shift+R) and **Capacitor…** (Shift+C) generate one device of the size you type and put it on the cursor to place. The keys:
  An instance of another cell is placed by that cell's own layout, wherever its library is, and joined at its pins (labels on a metal's pin rectangle): lay out a block, then the cell that places it.
- **Routing:** **Route > All Nets** (Shift+W, `layout_route`) draws the wires and vias that are missing, clear of everything there by the process's rules; wires you drew first are kept and used, and one undo takes its own up again. **All Nets with…** takes certain nets only (`nets`),
  wider wires for some (`widths_um`, as `{"vdd": 0.8}`: that wide wherever there is room, with more cuts to a via), a highest metal (`top`) and a finer grid (`step`). It says which nets it found no way for, and draws nothing for those. Then run DRC and LVS: they decide. A two-stage op-amp takes half a
  second. In a layout drawn about an axis (**Make Symmetric**), two nets whose devices mirror each other's get wires that do too, and their pins sit across from each other; wires beside them that belong to neither still differ. A quiet net can have a shield (`shields`, as `{"vref": "vss"}`): it is routed first, with the ground's wires along both sides of it wherever there is room, and those joined to the ground. Extract with resistance afterwards and look at the supplies: one narrow wire shared by a whole row shifts a bias.

| Key | Does | Key | Does |
|---|---|---|---|
| R | Rectangle | M | Move |
| P | Path (Enter ends) | C | Copy |
| Shift+P | Polygon | S | Stretch an edge |
| O | Via, up from the current metal | Del | Delete |
| L | Label | U, Shift+U | Undo, redo |
| Ctrl+P | Pin | K, Shift+K | Ruler, clear |
| I, Shift+I | Instance, transistor | F | Fit |
| Esc | End the tool | Shift+F, Ctrl+F | All levels, top only |
| Shift+G | Guard ring around the selection | Shift+S | Chop: cut a window out of it |

**Create > Guard Ring…** (`layout_guard_ring`) draws a closed ring of ties around what is selected: `ptap` for n-devices, `ntap` (with its well) for p-devices, at the distance the implants need. Wire its Metal1 to the supply; other wires leave over Metal2.

Choose the layer to draw on in the panel. **Verify > Run DRC** and **Run LVS** check a view with the process's own decks; a DRC opens on its layout with its markers. An LVS that differs opens on its layout too: the Markers panel lists each net, device and pin that differs, named layout / schematic, and the Verify panel says what each joins on both sides. Right-click a net or a device there and choose **Show in Schematic** to select it in the schematic.

Every LVS also checks the electrical rules (ERC) on both netlists, because a mistake the schematic and the layout share passes LVS: a gate that nothing drives, a well with no tap, a bulk on the wrong supply, a net that joins one terminal, nodes with no path to a supply or a pin, a missing supply. The run's line says how many it found, the Verify panel lists them, and the Markers panel groups them under **ERC:** at the devices they name. In a schematic, **Check > Electrical Rules** runs the same rules before any layout exists. Supplies are nets named like vdd, vcc, vpwr and vss, gnd; `verify_erc` takes other names. An implementation run counts its chip's violations in its LVS stage, and is not clean with any.

A layout may place other cells, from any library; LVS then compares it with its schematic level by level (each schematic cell a subcircuit), and says which cell differs. A cell below the top takes its supplies through its pins, as its layout does: a global net (`vdd!`) is the top's alone.

**Extract > Capacitance**, with an LVS run that matched selected, writes the layout's own netlist as an `extracted` view of the cell (`verify_extract`): its transistors at the sizes and diffusion areas LVS measured, on the schematic's net names, and a capacitor to ground on every net for its wiring, from the process's own area and edge values per metal. To simulate the layout in place of the schematic, give the test bench a config view (right-click the cell, **Create view…**, type `config`) and open it: the **hierarchy editor**. It offers the cell's schematic as the top; set the view list to `extracted schematic spice` and **Apply**. The table lists every cell the hierarchy places with the view it gets; **Bind to** puts one cell on a view of its own ahead of the list, for all its instances; **Instances** binds one of them, by its path from the top (`I1=extracted I2/X3=schematic`): one op-amp from its layout, the other from its schematic; and **Netlist** shows what the config simulates. Run that view (`simulate`, or as an ADE test's design). An extracted view opens too, read only: each net's capacitance by metal, and its netlist. A hierarchy is extracted cell by cell: extract each cell from its own LVS run; a parent's view holds its own wiring and its subcells, each of which the config resolves to its own extraction if it has one.

**Extract > Capacitance and Resistance** (`-resistance true`) also gives the wires their resistance: 22 ohm for every contact of a transistor, the metals by their squares, and each via. A net then has several nodes: `out` at its pin, `out:1`, `out:2` along the wires,
with the net's capacitance spread between them. The contacts of poly resistors and capacitors are not added, as their models have them. A cell placed below keeps its own: extract it too. A hand-drawn cell takes a second; a block the size of gcd, mostly its power grid, a minute and a half. 

**Extract > Capacitance, Resistance and Coupling** (`-coupling true`) puts between two nets what is between them: wires beside each other on a metal, and one metal over another. The process files give no usable values for that, so they are solved for from the
wires' cross-section (heights and thicknesses from the tech LEF). To ground, a wire then has only what its neighbours leave it. `couplings` in the result lists the pairs: on a differential pair, look for the two outputs. It counts each edge with the nearest wire that
faces it, at the process's least width, so what little passes over a wire to the one behind it is left out, as are gates and diffusions under the wires.

## Driving it from outside

Everything above is a command, in three ways in:

```bash
# MCP: attaches to the app if it has this workspace open, so the window follows
openvlsi-mcp --workspace ~/OpenVLSI/openvlsi.libs
```

```python
# Python: every command is a method (PYTHONPATH=tools; OPENVLSI_MCP=build/openvlsi-mcp)
import openvlsi
ov = openvlsi.connect("~/OpenVLSI/openvlsi.libs")
run = ov.flow_run(design="gcd", verilog=["/abs/gcd.v"], top="gcd", platform="ihp-sg13g2", clock_period_ns=10)
print(ov.flow_report(run=run["run"])["clean"])
print(ov.timing_analyze(run=run["run"])["clocks"])
```

```text
# The command window (Ctrl+J), or OpenVLSI --run LINE
flow_list {}
```

`api_list` returns every command with its schema, and `ui_actions` says which command each control in the active tab is. A command that refuses says why.

### Testing the window itself

`tools/ui_test.py` clicks menus, draws and types, then checks the database and the pixels on screen:

```bash
python3 tools/ui_test.py --app build/OpenVLSI.app/Contents/MacOS/OpenVLSI --mcp build/openvlsi-mcp               # through Qt's window-system queue
python3 tools/ui_test.py --app build/OpenVLSI.app/Contents/MacOS/OpenVLSI --mcp build/openvlsi-mcp --backend os  # real macOS events; takes over the mouse
```

`tools/ui_rv32i_test.py` (same arguments as the next) builds the RISC-V chip of `tools/rv32i` in the window, from New run… to its firmware's test, in about 25 minutes. `tools/ui_build_test.py` (same arguments, plus `--pdk` and `--osdi`) builds a block and a top of two blocks with the mouse alone, through DRC and LVS. A run with `--backend os` shows on screen; leave the mouse and keyboard alone, and keep the screen unlocked (macOS does not deliver events to a locked screen).

`--backend os` needs Accessibility permission for your terminal: System Settings > Privacy & Security > Accessibility. `ui_locate` and `ui_input` are there for your own tests.

## What it does not do yet

See "What runs today, tool by tool" in [rebuild.md](rebuild.md): it lists, against each Cadence tool, what runs and what is missing.
