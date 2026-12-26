# OpenVLSI rebuild: a macOS-first design suite (design, for review)

Status: proposal, 2026-10-24. No code yet. The owner's decisions so far are recorded at the end.

## Goal

Rebuild OpenVLSI as a desktop chip-design suite whose tools match Cadence's, block for block. Build order:

1. macOS desktop.
2. Other desktops.
3. Web.

Only the core application and the engine are priorities now. Technologies are chosen so they carry to the web later
(Qt for WebAssembly, gRPC, and Dawn/WebGPU for the engine's GPU compute), but nothing is built for the web yet.

The current app tried to be cross-platform, web and AI-driven at once. This rebuild drops that breadth. Its first
milestone is one complete analog loop: library, then schematic, then simulation setup, then results. That loop
should be as usable as Virtuoso + ADE Explorer + Spectre for the same circuit.

## Principles

- **Every action is a command.** Each menu item, tool and dialog calls a typed command: a name, JSON-schema
  parameters and a result.
  - Commands are undoable, logged and replayable.
  - The same registry is served to scripts and to agents through an MCP server. This replaces `ai_api/`.
  - Extensibility means "every GUI part is reachable through the API"; it is not a built-in AI layer. A RAG over a
    circuit dataset (Masala-CHAI or similar) can sit on top of the API later.
- **One design database.** Every tool reads and writes the same library/cell/view data (the OpenAccess role).
  Exchange formats are imports and exports, never a tool's private state.
- **TreeSPICE is the simulator for everything; the open tools stay.** Every simulation (analog, mixed-signal,
  post-layout, arrays) runs on TreeSPICE.
  - Yosys, OpenROAD, KLayout, Netgen, OpenRCX and OpenSTA are the implementation and sign-off backends, used as
    they are, not reworked.
  - OpenVLSI is the frontend that ties them together: one database, one command layer, Cadence-style tools over
    them.
- **Fail closed.** An unsupported option, a missing report or a parse problem is an explicit error, never a silent
  default (the review of 2026-10-24 found many of these in the current app).
- **Measured, not assumed.** Each milestone has a gate that is run, and each Cadence-parity claim names the test that
  shows it.

## Architecture

```
┌──────────────────────────── OpenVLSI.app (Qt 6, C++) ────────────────────────────┐
│  Tools: Library Manager · Schematic · Symbol · ADE Explorer · Waveforms · ...    │
│  (Qt Widgets chrome; canvases on QRhi → Metal)                                   │
├──────────────────────────────────────────────────────────────────────────────────┤
│  Command layer: registry · undo/redo · command log · scripting console           │
│        └── MCP server (stdio / local socket): the registry, for agents and scripts│
├──────────────────────────────────────────────────────────────────────────────────┤
│  Design database (oadb): libraries · cells · views · config · versions · PDKs    │
│        └── import/export: SPICE/CDL, Verilog, GDS/OASIS, LEF/DEF, Liberty        │
├───────────────────────────────┬──────────────────────────────────────────────────┤
│  Simulation: TreeSPICE        │  Flow tools (worker processes): Yosys, OpenROAD, │
│  (in a worker process; gRPC)  │  KLayout, Netgen, OpenRCX, OpenSTA               │
└───────────────────────────────┴──────────────────────────────────────────────────┘
```

- **Process model:**
  - Simulations and flow tools run in worker processes. A crash or a hung run never takes the GUI down.
  - Workers talk gRPC. The local worker server exists today, and a remote worker later is a different address,
    not a different design.
- **Rendering:**
  - Qt Widgets for docks, forms and tables.
  - Schematic and layout canvases on Qt's RHI, which is Metal on macOS. In Qt for WebAssembly, RHI runs on
    WebGL, which is the web phase's path.
  - Dawn stays where it is today: the engine's GPU compute. One GPU stack per job, no second one for drawing.
- **Engine boundary:** the app uses TreeSPICE's public API only (`engine_api/`, `netlist/circuit.h`,
  `netlist/spice_parser.h`). New needs grow that API inside TreeSPICE, never an include of its internals.

## Cadence block → OpenVLSI tool

| Cadence | OpenVLSI tool | Underneath | Milestone |
|---|---|---|---|
| OpenAccess | `oadb` design database | ours | M1 |
| Library Manager | Library Manager | oadb | M1 |
| Virtuoso Schematic Editor | Schematic editor: symbols, hierarchy, inherited nets, CDF-style parameters | oadb | M1 |
| Virtuoso Symbol editor | Symbol editor, symbol generation from a schematic | oadb | M1 |
| Hierarchy Editor (config view) | Config editor: view binding per cell | oadb | M1 |
| ADE Explorer | Test setup: analyses, outputs/expressions, sweeps, corners | TreeSPICE | M1 |
| ViVA | Waveform viewer and calculator | TreeSPICE results | M1 |
| Spectre core | TreeSPICE: DC/AC/tran/noise/sens/tf/pz, MC, `.options hier` arrays | TreeSPICE | M1 (exists) |
| ADE Assembler | Multi-testbench, Monte Carlo/yield, specs and pass/fail | TreeSPICE | M2 |
| Spectre RF | PSS, PAC, PNoise, HB, in TreeSPICE | ours | M2 |
| Spectre X / FX | Multithreaded solve; FastSPICE memory (S3 quotient arrays) | ours | M2 |
| PDKs | IHP SG13G2 (M1); FinFET and GAA: ASAP7, ASAP5 (devices M2, layout and LVS M3, digital flow M5) | the PDKs' BSIM-CMG cards; ORFS's asap7 platform | M1–M5 |
| Virtuoso Layout L/XL/GXL | Layout editor: connectivity-driven, Pcells, pins, guard rings; MPT later | oadb, KLayout | M3 |
| Pegasus DRC/LVS/ERC | Sign-off views | KLayout, Netgen | M3 |
| Quantus | Extraction to a post-layout netlist / SPEF | OpenRCX, KLayout | M3 |
| ADE Verifier | Requirements traced to Assembler results | ours | M4 |
| Genus | Synthesis views (physical-aware later, MCMM) | Yosys, OpenROAD | M5 |
| Innovus | Floorplan, power grid, place, CTS, route views | OpenROAD (ORFS) | M5 |
| Tempus | STA views | OpenSTA | M5 |
| Voltus | IR drop / EM views | OpenROAD PDN/PSM | M6 |

## Milestone 1: the analog loop

**Scope:**
- **Library Manager:** libraries (user and PDK), cells, views; create, copy, rename, delete; locks.
- **oadb views:** schematic, symbol, config, and an ADE state view (`maestro`-like: tests, analyses, variables,
  corners, outputs, results history). On-disk format: see the decisions below.
- **Schematic editor:**
  - Place instances from PDK or user symbols; wire with auto-junction; net labels and buses; pins.
  - Hierarchy: descend/ascend, edit in place. Inherited nets (net expressions); CDF-style parameter forms with
    callbacks evaluated in a sandbox.
  - Check and save (connectivity, ERC); netlist to SPICE through the config view.
- **Symbol editor:** shapes, pins and labels; generate from the schematic's pins.
- **ADE Explorer:**
  - Tests with analyses (op, dc, ac, tran, noise, sens, tf, pz).
  - Design variables, parametric sweeps, corners (PDK sections plus temperature and supply), and Monte Carlo
    (process and mismatch from the PDK).
  - Outputs as expressions, specs.
  - Run on the worker; results history.
- **Waveforms:** multi-trace plots, cursors, a calculator (dB, phase, bandwidth, slew, settling, …) and
  cross-probing back to the schematic.
- **PDK:** IHP SG13G2 first (open, already used by the RTL flow), then sky130.
- **Commands and MCP:** every M1 operation above, exposed and covered by command-level tests.
- **macOS app:** a signed, notarized `.app` bundle that ships its own Qt plugins and engine; no Homebrew paths.

**Gate (run, not claimed):** `tools/m1_gate.py --bundle` (2026-10-25: 28 of 28 checks pass). Step 5 stands on the
automated check: the bundle links nothing outside itself and the system, and the app and its simulator run in an empty
environment. The owner has no clean account or Apple Developer ID, so the bundle is signed ad hoc: it runs here, and on
another Mac it needs right-click → Open until a Developer ID signature and notarization are possible.
1. From an empty workspace, build a two-stage Miller op-amp on SG13G2: schematic, symbol, and a testbench using
   the symbol.
2. In ADE, run op, ac, tran (step response) and noise, over 5 corners and a temperature sweep, plus a 200-sample
   Monte Carlo.
3. Every result matches ngspice on the same exported netlist within run_diff's tolerances. The Monte Carlo is compared
   by distribution (a two-sample Kolmogorov–Smirnov test per output): the simulators' random generators differ, so
   their samples do.
4. All of steps 1–3 is driven once more through the MCP server alone, by a script, with the same results.
5. The bundle runs on a clean macOS user account (`cmake --build build --target bundle`; the gate's `--bundle` checks it
   is self-contained and starts in an empty environment, and the owner runs it once on a clean account).

## Milestone 2: assembler and RF

Owner's order (2026-10-25): ADE Assembler first, then the RF analyses in TreeSPICE, then Spectre X.

**Slices:**
1. **ADE Assembler** (the app, on M1's ADE):
   - a summary across a history: per output its range, its spec's pass count, and the worst point with its
     parameters and margin;
   - yield: per spec and overall, a sample passing only when every spec does;
   - comparing two histories point by point;
   - variables per test;
   - a run plan of several runs.
2. **stb** (TreeSPICE): loop gain and stability margins at a probe, without breaking the loop (Middlebrook/Tian, as
   Spectre's stb). Checked against breaking the loop by hand (the M1 gate's 1 GΩ/1 F trick) and analytic loops.
   Done (2026-10-25): `tools/m2_gate.py` step 2. On the op-amp over 15 points, stb equals Middlebrook's two injections
   done by hand to 8.6e-15. Its margins match the loop broken at the same node to 0.165°, and to 0.014° once the
   output's gate load is buffered away. A loop broken at the other input (M1's `tb_ol`) is another path, through the
   mirror's pole, about 0.5° away.
3. **PSS** (TreeSPICE): periodic steady state by shooting Newton, driven and autonomous (oscillators). Checked
   against a long transient's last period (TreeSPICE's and ngspice's).
   Done (2026-10-25): `tools/m2_gate.py` steps 3 and 4.
   - The op-amp follower driven by a 0.3 V, 1 MHz sine over 15 points (THD 1.0 to 6.8 %): harmonics 0 to 5 match both
     transients' last period to 4e-6 of the first.
   - A cross-coupled LC VCO on SG13G2, tuned 3.42 to 4.69 GHz over three corners: frequency to 5e-5 of both
     transients, swing to 4e-5 of TreeSPICE's. ngspice's swing is first order in its step (0.95 mV high at 1 ps,
     0.27 mV at 0.25 ps).
   - ngspice's own `.pss` is no reference. It treats every circuit as an oscillator, so a driven RC came out at
     600 kHz instead of 1 MHz. On an LC oscillator it reported convergence at 4.03 MHz; the oscillator runs at 5.03 MHz.
4. **PAC and PNoise** (TreeSPICE): small signal and noise about the periodic steady state (conversion gain, phase
   noise). Checked against analytic LPTV circuits and a transient with a small tone.
   Done (2026-10-25): the conversion matrix. G(t) and C(t) at the PSS's ticks become harmonics; the sideband system
   is Y_ml = G_(m-l) + j(w + m w0) C_(m-l). It is also HB's Jacobian. `tools/m2_gate.py` steps 5 and 6.
   - **Analytic and LTI checks:**
     - an ideal multiplier converts by exactly ±j/2;
     - with nothing periodic, PAC equals .ac and PNoise equals .noise;
     - a switched RC's noise integrates to kT/C (0.9985 extrapolated);
     - an LC oscillator's phase noise matches linear theory to 0.9 %.
   - **On SG13G2:**
     - an NMOS passive mixer's sidebands −1, 0 and +1 match TreeSPICE's and ngspice's transients with a 1 mV tone
       to 2e-5;
     - the op-amp's PNoise with nothing periodic equals .noise to 8.5e-6;
     - the VCO reads −120.3 dBc/Hz at 1 MHz, 20.06 dB/decade, converged in its sidebands to 0.11 dB.
   - **Limits:**
     - hard switching converges in sidebands as 1/K;
     - near an oscillator's carrier the cut-off sidebands move the carrier: use 40 or more;
     - a mode far slower than the period (a 1 GΩ / 1 F feedback) is refused.
   - **Open:** a brute-force phase-noise reference needs transient noise sources (TRNOISE) in TreeSPICE.
5. **FinFET devices** (TreeSPICE and the app), for the predictive FinFET and GAA PDKs OpenROAD supports. Both use
   BSIM-CMG (their HSPICE cards are `level = 72`, version 107). ASAP7 has fins (`geomod = 1`), ASAP5 nanowires
   (`geomod = 3`).
   - TreeSPICE routes a `level = 72` card to its BSIM-CMG (OSDI, CMC 111.0), as it routes BSIM4 to its OSDI model.
     Each v107 parameter the 111 model does not know is an error, not a drop. The instance takes `nfin`, `nrs` and
     `nrd`; a CDL `w` (ASAP7: `w=81n nfin=3`) only when it equals nfin times the fin pitch.
   - Checked against ngspice running the same cards through OSDI: inverters, a ring oscillator and the 6T SRAM cell
     of each PDK, over its corners; the cases join the parity matrix.
   - `pdk_install asap7` and `pdk_install asap5`: `nmos`/`pmos` × `slvt`/`lvt`/`rvt`/`sram` cells. `nfin` is a whole
     number of at least 1, `l` the PDK's drawn length (ASAP7's CDL: 20 nm; ASAP5's to be read from its cells). The
     TT/SS/FF model files (ASAP5 also FS, SF) are ADE corners.
   - ASAP5 is analog only: it ships no LEF or Liberty and four standard cells, its Calibre decks are unreleased, and
     ORFS has no asap5 platform.
   - PDKs: `datasets/pdk/asap7/asap7_pdk_r1p7` and `datasets/pdk/asap5/asap5` (blobless clones of
     The-OpenROAD-Project's repositories, BSD-3).
   Done (2026-10-26), with one change from the plan, by the owner's choice: the cards run on **BSIM-CMG 107** (their
   own version), not 111.
   - **Why 107:** 111 lacks five of the cards' parameters (CAPMOD, COREMOD, NSEG; ASAP5's K1SI, LRSD). On one card
     the two versions differ by up to 12 % (Xyce's 107 and 111 gold outputs).
   - **The 107 model:** compiled from the BSIM team's 107.0.0 Verilog-A as Xyce carries it (`tests/build_osdi.sh`,
     `BSIMCMG107_DIR`; the attribute syntax made standard). It matches Xyce's native 107 to 3e-9 in DC current and
     2.5e-4 in AC.
   - **Routing:** VERSION 107 runs on it and 111 on `bsimcmg.osdi`; another VERSION, or none, is an error.
   - **Card fixes, both explicit:**
     - ASAP5's `LRSD = 0` goes only where nothing reads it (RGEOMOD 0, CGEOMOD != 2);
     - 107's EOTACC bound is written as the 1e-10 the cards give (`0.1n` was a hair above it in floating point).
   - **Checks:**
     - parity: 12 new cases (inverters at every corner, ring oscillators, the SRAM read inverter) match ngspice on
       the same cards through OSDI to 1e-3; matrix 629 PASS;
     - `tools/m2_gate.py` step 7, in ADE: chain delay to print precision, ring frequency to 1.6e-4 (ASAP7
       27–36 GHz, ASAP5 52–76 GHz).
   - **ASAP5's L:** its cards' 14 nm (its cells are Cadence views).
   - **Open:** Xyce's 107 inverter-chain transient switches up to 4.3 ns (of a 1 µs period) from ours, while
     111's matches to µV. Not understood yet.
6. **HB** (TreeSPICE): harmonic balance, for strongly nonlinear circuits with many tones. Checked against PSS on the
   same circuits, and the Xyce gold outputs (datasets/xyce) that have HB.
   Done (2026-10-30): Xyce's cards, `.hb f1 [f2 ...]` with `.options hbint numfreq=k1[,k2 ...] [selectharms=diamond
   intmodmax=n]`; ADE analysis `hb {tones, harms [, intmodmax]}`, the calculator's `VHB`/`IHB` (spectrum) and
   `VHBT`/`IHBT` (one tone's period).
   - **Method:** Newton on the harmonics, its Jacobian PAC's conversion matrix (`lptv`), so HB and PAC share one
     linearisation. Several tones fold into one artificial period by the frequency map (box truncation, or a diamond).
     Residual from each tick's static stamp (sources off) and charges q(x); the sources' spectra (one tone: any
     waveform repeating at 1/f1, sampled; several: DC and SIN).
   - **Checks:** 12 Xyce HB golds pass to 2.3e-5 of each column's peak (BJT amplifiers, a PULSE-driven RTL inverter,
     diode clippers, the RC exactly); a rectifier's harmonics converge to its PSS (1.2e-4 V at 40 harmonics, 4.5e-7 at
     80); two tones 10k + 11k converge to one tone at their 1 kHz GCD (1e-9 V at 13 harmonics each).
   - **M2 gate step 8 (SG13G2, PSP; nominal, ss, ff):** the follower's harmonics 0..5 at 16 harmonics match its PSS
     to 1.0e-6 of the first; the passive mixer's LO (100 MHz, 20 harmonics) and a 1 mV RF (110 MHz) as two tones give
     a 10 MHz IF matching PAC's conversion to 2.1e-4 (-10.9 .. -10.4 dB). Gate: 35 of 35.
   - **Refused (explicit):** MOS levels 1–3 with Meyer capacitances (no charge function: Xyce's invert_hb), BJT
     excess phase (gilbert_cell_hb), transmission lines, XSPICE, time-dependent B sources, switch hysteresis.
   - **Limits:** dense DFTs and a direct solve of the conversion matrix: two tones of 13 harmonics on 8 unknowns take
     11 s. Oscillator HB (an unknown frequency) is not done; PSS covers oscillators.
7. **Spectre X**: the multithreaded solve and the S3 quotient arrays, reachable from ADE.

Each RF analysis gets an ADE analysis type, calculator access (harmonics, loop gain, conversion gain, phase noise) and
a waveform view.

**Gate (to be run):** through MCP alone, on SG13G2:
1. An LC VCO and a mixer:
   - PSS gives the frequency and harmonics, matching a long transient;
   - PAC gives the conversion gain and PNoise the phase noise, matching their brute-force references;
   - HB agrees with PSS.
2. The M1 op-amp: stb's phase margin matches the loop broken by hand.
3. Assembler: the yield over corners and a Monte Carlo, with the worst point named for every spec.
4. Spectre X: a large array runs, and its speedup is measured and reported.
5. FinFET: on ASAP7 and ASAP5, an inverter chain and a ring oscillator over the PDKs' corners in ADE match ngspice
   (the same BSIM-CMG cards through OSDI).

**FinFET after M2:**
- **M3 (layout):**
  - snapping to the fin and gate-pitch grids;
  - the ASAP7 layer technology (ORFS's `asap7.lyt`);
  - a FinFET PCell (fins, gate, active, contacts), from the public design-rule manual;
  - DRC through ORFS's KLayout deck (`asap7.lydrc`).
  - **LVS:** no open ASAP7 deck exists (ORFS, the PDK and `lambdapdk` have none; the PDK's own is Calibre). M3 writes
    a KLayout LVS deck that recognises FinFETs and counts their fins. It is the one piece of new groundwork here.
- **M5 (digital):** `rtl_flow` reads a platform description instead of IHP's paths (DRC and LVS decks, Liberty, cell
  models, `setRC`). ASAP7 runs ORFS from synthesis to GDS, with KLayout DRC and OpenRCX extraction. Until M3's deck
  lands, its LVS step reports that no open deck exists, rather than passing. ORFS's `gt2n` (2 nm nanosheets) follows
  the same path once its models are checked.

## Build-out to the single app (owner, 2026-11-05)

The owner asked for a polished single app that modernizes the Cadence suite and works with OpenROAD and the tools it
depends on. This is the order, and what "complete" means. Each slice is commands first (MCP reaches it), then the GUI,
with a check that runs. Nothing is shown as working before it is: a stage appears in the rail once it does something.

1. **Shell:** one window: stages rail, navigators, tools in tabs, command window; light and dark themes from tokens;
   drawn icons; Cmd+K palette over every command, with forms from each command's schema; start page. `tests/test_shell`.
   Done (2026-11-05).
2. **Flow commands:** `flow/` reached from the command layer. A platform description instead of IHP's hard-coded paths
   (ihp-sg13g2, asap7). `flow_tools` (what is installed, where, its version), `flow_run` in the background with stage
   progress, `flow_status`, `flow_stop`, `flow_report` (each stage's metrics; a missing report is an error).
   `tests/test_flow_commands`. Done (2026-11-05).
3. **Implement stage in the GUI (done):** the flow as a pipeline of stages with live logs, metrics per stage and history, for
   a design from Verilog to GDS; a run's GDS opens in the layout viewer (`flow_import_layout`).
4. **Layout data and viewer (done, GDS):** a layout view in oadb (layers, shapes, instances), GDS import and export, a
   layer palette from the PDK's `.lyp` and a fast canvas on QRhi that opens what the flow produced. Checked on the routed
   RV32I against KLayout, layer by layer. DEF and LEF import wait until something needs them.
5. **Layout editing (Virtuoso Layout's role, done for SG13G2 low-voltage MOS):** create and stretch shapes, vias, pins,
   rulers; hierarchy; a transistor Pcell; GDS export; connectivity from the schematic (M3). `tools/m3_gate.py`: generators
   and a routed inverter against IHP's DRC and LVS decks. Poly resistors (rsil, rppd, rhigh) and MIM capacitors,
   DRC-clean, matched by LVS at their drawn size, extracted and simulated. Still to come for M3: FinFET Pcells, edit-in-place,
   serpentine resistors, device abutment.
6. **Verify stage:** DRC and LVS (KLayout decks) as commands and views: a marker browser over the layout canvas, LVS's differences among its markers (`verify_lvs_report`), the electrical rules with every LVS (`verify_erc`); ASAP7 as
   in M2 slice 5's notes. Extraction (OpenRCX) to a post-layout netlist simulated on TreeSPICE, from ADE (M3).
7. **Timing views (done):** OpenSTA through OpenROAD with the run's SPEF: slack summary, path reports, cross-probe to the layout (M5). Every corner of the platform at once (slow, typ, fast), each path naming its corner; modes (an SDC each) and per-corner RC derates (`timing_analyze`'s `modes` and `rc`); `test_shmoo` sweeps the chip at a corner.
8. **IR and EM (done):** OpenROAD PSM: IR-drop maps over the layout canvas, the largest grid currents (M6). Static analysis; EM limits against the process's are still to come.
9. **ADE Verifier (done):** requirements traced to Assembler results (M4). `sim/verifier`, `tests/test_verifier`.
10. **Spectre X in ADE (done):** a test's `acceleration`: its thread count, and `.options hier` arrays; `tools/spectre_x_gate.py` measures them on 8192 identical
    transistors (M2 slice 7).
11. **Finish (partly):** gates through MCP alone (`m3_gate`, `m5_gate`; M4 is `test_verifier`, M6 is in `m5_gate`), accessibility names and stage keys enforced by `test_api`,
    `docs/guide.md`, `docs/api.md`. The bundle finds the tools in `~/eda` rather than carrying them, and the M3 FinFET items are still to come.

**The owner's end state (2026-11-05):** one app for the whole of RTL to GDS that takes in the other apps, then testing the
simulated chip afterwards, with feature parity or better. So a **Test** stage follows sign-off: testbenches and firmware on the
RTL and on the routed netlist with its layout's delays, with waveforms. "Parity" is tracked below, tool by tool, as what really
runs and what does not yet.

## Milestone 7: a SoC by hand (owner, 2026-11-15)

The owner's next end state: the suite works for building a SoC **by hand from cells and libraries**, through to testing it.
A designer composes the chip themselves: standard cells, IO pads and SRAM macros from the PDK, analog blocks they draw, and
digital blocks the flow built, placed and wired in a top layout, verified as a whole, and simulated. Each slice is commands
first, then the GUI, with a check that runs.

1. **Hierarchy through verification (done).** GDS export of a layout that places cells of other libraries. LVS against a
   hierarchical schematic: each schematic cell a `.SUBCKT`, a cell with a netlist of its own (a `cdl` cell property, as a
   standard cell will have) taken as it is. Extraction cell by cell: a parent's view holds its own wiring and a line per
   cell it places, which the netlist resolves through its config. `m3_gate`: a buffer of two inverters by hand.
2. **The PDK's cells as libraries (done).** `pdk_install_cells {set: stdcell | io | sram}` makes `sg13g2_stdcell` (84
   cells), `sg13g2_io` (45) and `sg13g2_sram` (the ten macros and their subcells): each cell's layout from the PDK's GDS, a
   symbol from its CDL's ports and `*.PININFO` directions, its CDL for LVS, and a netlist for simulation when its devices are
   the device library's (every standard cell, 33 IO cells; not the pads' poly-resistor clamps, nor the SRAM macros, which
   want a behavioural model). `m7_gate`: an AND2 by hand from a NAND2 and an inverter.
3. **A flow run as a hard macro (done, but its timing).** `flow_make_macro {run}` (the Implement tab's **Make Block**): its
   layout from the run's GDS placing `sg13g2_stdcell`'s cells, its own via and fill cells named `<cell>__<name>`; a symbol
   from its Verilog ports; its CDL for LVS; a netlist on the standard cells' for simulation. LVS's reference writes each
   .SUBCKT once (a block's CDL and the cell library's both hold the standard cells) and strips what IHP's reader strips from
   element lines (`[ ] $ \ /`) from its .SUBCKT lines, so a bus port meets its net. `m7_gate`: gcd as a block, LVS'd alone and
   under a top in a third library, simulated out of reset. Still to come: its timing as a Liberty abstract.
4. **Top-level assembly (done).** `layout_pad_ring` places sg13g2_io's corners, pads, fillers and bond pads around a die as
   ORFS's pad.tcl does; `layout_seal_ring` draws IHP's seal ring for any die (XOR-identical to IHP's cell at 1050 um, its Metal1
   filler cut to 5 um pieces); `layout_fill` runs IHP's filler inside it. Top-level LVS compares the IO cells and SRAM macros as
   black boxes: IHP's deck does not extract the pads' ESD structures as their CDL says, and their labels name the pad metal
   iovss, so a black box the schematic places is written as its LEF abstract (pins joined by name, no substrate pin) and blanked
   on both sides; taps that tie nothing (the ring's corners and fillers, with the pads abstracted) are dropped. `verify_drc`
   takes `recommended`: IHP's own pad and bond pad cells break two recommended rules. Layout editor: Create > Pad Ring…,
   Seal Ring…, Fill…. `m7_gate`: the AND2 in a 1.4 mm pad ring, wired by hand: DRC clean with density and latch-up but for Seal.m,
   which this deck also reports on IHP's own seal ring cell alone; LVS matched, not when a wire is cut or two pads' core nets trade
   places.
5. **Testing the hand-built chip (begun).** `netlist_verilog` writes a schematic's hierarchy as structural Verilog: PDK cells and
   flow-built blocks by their models (cell property `verilog`: the standard cells' with their `delayed_*` pins assigned, the IO
   cells', an SRAM macro's wrapper; a block's routed netlist), only the ports a model declares, bus pins as vectors; `test_run`
   at level rtl runs it. Still to come: `test_spice` for any cell (schematic, extraction or layout netlist) and mixed RTL and
   transistor-level runs.

**The RISC-V chip (`m7_gate`, step 5; `tools/rv32i`).** An RV32I core (ORFS's riscv32i) with its firmware in a two-port ROM and its
data in IHP's 64 x 64 SRAM macro on the falling clock edge, through the flow at 40 ns (its own power grid, as IHP's does not reach
the macro's `VDD!`/`VDDARRAY!`/`VSS!` pins; its pins on the sides that face their pads); made a block; 16 pads on a 1.6 x 1.4 mm die,
each wired by hand on Metal2 and Metal3, vdd strapped from the ring's Metal3 rail and vss over TopMetal2 onto the block's inner ring;
seal ring and fill. DRC clean with density (but Seal.m), LVS matched with no ERC finding (the block flat in the chip: IHP's deck
extracts its antenna diodes at the chip's top), and its firmware prints "Hello, world!" at the pads. The SRAM core's behavioural
model is IHP's when it is in `~/eda/ihp-verilog`, else `tools/rv32i/sram_core_model.v`.
**By hand in the window (`tools/ui_rv32i_test.py`):** the same chip with the mouse and keyboard alone, 12/12 with real macOS events on
screen: Implement's New run… (sources typed as paths, the macro's settings), Make Block, the top's schematic (16 pads and the block by
I, their nets by L, the chip's pins by P, zoomed in to click each pin), Create > Pad Ring…, the block placed by Instance…, Route > Pads
and Supplies (`layout_route_chip`: each pad to the block pin its schematic names, one track a net, the supplies onto the block's rings),
Seal Ring…, Fill…, Run DRC… and Run LVS… from Verify, and New test… on the chip's schematic: "Hello, world!".
Fixed on the way: flow settings may hold paths; DIE_AREA/CORE_AREA replace the utilization; a run's macros (ADDITIONAL_LEFS) are
black boxes in its LVS (ADDITIONAL_CDL their netlists); ERC keeps black boxes' pins; vias past 3 x 3 cuts take V*.b1's spacing.

**By hand in the window (`tools/ui_build_test.py`):** the same steps with the mouse and keyboard alone (real macOS events with
`--backend os`): a library with the process attached, an AND2's schematic from the cell library's NAND2 and inverter (I, wires,
labels, pins), its symbol, its layout (Instance… from `sg13g2_stdcell`, abutted, a via and Metal2 jog, pins), DRC and LVS from the
Verify stage; then a top of two AND2 blocks, schematic and layout, DRC clean and LVS matched level by level. Placement snaps
an instance to a neighbour's boundary within 8 pixels (abutment) and a drawn edge to a same-layer edge within 6.

**Gate (`tools/m7_gate.py`):** a small SoC built by hand through MCP alone: a standard-cell counter, an analog block, an SRAM
macro and a flow-built block under a pad ring; DRC and LVS clean; a test that runs the chip.

## Against the whole Cadence suite (owner's blueprint, 2026-11-21)

The owner's map of the suite, domain by domain: what is here, what is not, and the order to close it. "Here" means a command with a gate.

| Domain (Cadence) | Here | Missing |
|---|---|---|
| Schematic, config views, ERC (Virtuoso) | Editors, buses, bundles, taps and arrays of instances (`sch::bits`; `m7_gate` step_bus: DRC, LVS, extraction, transistors, Verilog), hierarchy editor (a cell's view, or one instance's), behaviour in Verilog-A (a `veriloga` view: text, OpenVAF's errors, a symbol of its ports, chosen in a config), ERC, CDL and Verilog netlists; schematics from CDL and SPICE (`netlist_import`; `m7_gate`: IHP's cells, matched to IHP's layouts) | CDF callbacks, EDIF, drawn schematics from a netlist |
| ADE, Spectre X/FX | DC, AC, tran, noise, sens, tf, pz, stb, PSS, PAC, PNoise, HB, sp (S, Y, Z and noise figures, a Smith chart); corners, temperature, accuracy presets, Monte Carlo (random or Latin hypercube), yield, high sigma (`ade_high_sigma`: importance sampling about the likeliest failures, held to exact answers down to 1e-9 in `test_high_sigma` and to line sampling on SG13G2 in `m1_gate`), Assembler, Verifier | Aging (HCI, BTI), EM |
| AMS Designer | Firmware and digital co-simulation with SPICE (lockstep) | Verilog-AMS, connect modules, `wreal` |
| Layout (Virtuoso XL/GXL) | Editing, Pcells (MOS, matched pairs, current mirrors, resistors, MIM), layout from schematic (matched pairs in one row or two, mirrors and symmetry by a constraint on it), flight lines, a router (`layout_route`: an op-amp, and all 79 of IHP's cells made of transistors alone, from their netlists to DRC clean and LVS matched with no wire by hand; cells of cells, placed by their layouts), pad and seal rings, guard rings, chop, fill | Length-matched routing, multi-patterning, in-layout RC/EM |
| Liberate | `lib_characterize` on TreeSPICE: gates (function, every arc in every state, `when` groups) flip-flops, scan too, and latches (clock to output, through an open latch, clear and preset, setup, hold, recovery, removal, minimum pulse widths) and clock gates (delays within 1.5 % of IHP's on average, hold within 10 ps), with leakage, edge energy (also where no output moves) and pin capacitance ranges, from the cell as laid out; compared point by point with the PDK's own. IHP's gates within 2 % on average (5.3 % worst), a register-to-register path at 0.4617 ns against 0.4614 ; `lib_variation`: each delay's and transition's spread by the cell's own mismatch, a TreeSPICE run a random draw, put into the platform's Liberty as `ocv_sigma` tables | Flip-flops with an enable, clock gates that rest high, CCS; spreads of setup and hold |
| Xcelium | Icarus with SDF; Verilator for the RTL, with line, branch, condition, signal-bit and state coverage added up over tests (`test_coverage`) | UVM, covergroups in a report, X-propagation, UPF power-aware simulation |
| Jasper, Conformal | `formal_prove`: assert and cover statements proven by reachability (ABC's PDR) or broken with a waveform, vacuous ones told apart; `formal_equivalence`: a routed netlist against its RTL, registers matched and cut, recoded state machines followed from reset, macros by their pins (RV32I, 1,104 points, 2 s) | SystemVerilog sequences, several clocks, CDC/RDC |
| Verisium, SimVision | Waveforms, cross-probe | Driver/load tracing, schematic from RTL |
| Palladium, Protium | — | Out of scope: emulation hardware |
| Genus, Joules | Yosys through ORFS, any ORFS setting; clock gating (`clock_gating`), proven against the RTL; power at every stage, and a routed design's with a gate-level test's activity at its clock (`power_analyze`) | Retiming knobs |
| Innovus | OpenROAD through ORFS, every stage's layout, MMMC modes and corners in timing, hard macros, pad ring; floorplan by hand (die, memories dragged and turned, built again with them); power straps by layer (`power_grid`); hierarchy (a run built as a block, placed whole by others, through timing, LVS, proof and simulation); ECO (`flow_eco`: cells swapped, buffers, an input moved, timing repaired to a margin, on the finished placement; routed and signed off again, and proven) | Power switches, several supplies; an ECO that keeps the wires it does not touch |
| Modus | Scan chains (`flow_run`'s `scan_chains`: OpenROAD's, then ordered by where the registers are placed); stuck-at patterns (`dft_patterns`): random, PODEM, then SAT, every fault shown or proven untestable; chain and reset tests; checked on the routed netlist in Icarus, faults forced (gcd 98.7 %, 81 patterns; RV32I 20,534 faults in 5 s); transition faults, launched on capture at the chip's own clock, checked the same way (gcd 88.6 %, 135 patterns); shorts between the nets that couple most in the layout (`faults: bridge`; gcd 89.4 %, 67 patterns, the rest proven untestable); STIL, played back on the netlist by a reader of its own | Compression, memory BIST; shorts that feed themselves; STIL in a tester's own software |
| Tempus | OpenSTA at every corner and mode, RC derates, on-chip variation (`ocv`: early and late, the shared clock path counted once); crosstalk (`crosstalk`: delays with the neighbours that can switch together, within 4 % of the transistors' on extracted wires; bumps on quiet nets, a screen on the high side); paths through macros and of half a cycle ; statistical timing (`variation`: a path at its mean and so many sigmas, from `lib_variation`; its spread held to 400 transistor samples in `m7_gate`) | Path-based analysis, timing ECO, the correlation of a cell's delay and output edge |
| Voltus | Static IR; electromigration of the grid against the process's limits, wire by width and via by cuts; the drop over time (`power_analyze` with `dynamic`): each cell drawing its current as a gate-level test says it switched, over the busiest cycle, both rails and the cells' own capacitance in TreeSPICE | Signal nets' electromigration, a package's model pad by pad, on-chip inductance |
| Quantus | OpenRCX SPEF; extraction of hand-drawn layout (C to ground; `resistance`: contacts, wires and vias as a network, on KLayout's extractor: 79.0 ohm for a wire of 77.6 by hand and its joints' 1.4; `coupling`: between nets, from a two-dimensional field solution of the process's cross-section, within 1 % of OpenRCX's table where that has a value) | Three-dimensional field solution, resistance of gates, diffusions and wells |
| Pegasus | KLayout DRC, LVS, ERC, antenna and density; IHP, SkyWater 130 | DFM: litho hotspots, CMP, critical area |
| Integrity 3D-IC, Clarity, Celsius, Sigrity | — | Out of scope for now: multi-die, field solvers, thermal |
| Cerebrus | `flow_explore`: a run at every combination of settings, several at once; frequency, die area, energy, DRC and LVS side by side, the front of the best trades; with a budget (`runs`), a Gaussian process chooses each run from the last ones | Learning from one design to the next |
| Platform | One database, every control a command, MCP, Python client; Tcl and Python consoles (every command in each), menu items of one's own from a script; every job's live output in one place (`jobs_list`, `job_log`, the Jobs tab); GDS, LEF/DEF, Liberty, SDC, SPEF, SPICE/CDL, Verilog, Verilog-A (OSDI) | OASIS, DSPF, UPF, Spectre syntax; job farms (LSF, Slurm) |
| PDKs | IHP SG13G2 (cells, IO, SRAM), ASAP7, ASAP5, SkyWater 130 (sky130hd) | Foundry PDKs (licensed; encrypted models cannot be read) |

**Order** (what a designer meets first, and what TreeSPICE makes ours):
1. SkyWater 130 through testing (its transistors simulate, from the models SkyWater publishes; its cells as a library come next).
2. Tcl and Python consoles (done 2026-11-21); menu items added by a script (`menu_item_set`, done 2026-12-24).
3. Liberate on TreeSPICE: a cell's Liberty from its netlist, checked against the PDK's own (gates 2026-11-21; power, layout and flip-flops 2026-12-24).
4. Formal and equivalence, on the Yosys and ABC already here: no download (done 2026-12-24).
5. Flow exploration: `flow_run` settings swept in parallel, PPA side by side (done 2026-12-24).
6. `sp` in TreeSPICE (done 2026-12-24); accuracy presets (done 2026-12-25).
7. Layout: guard rings, chop and matched pairs (done 2026-12-24); mirrors and symmetry (done 2026-12-25).
8. DFT: scan insertion (OpenROAD) and ATPG (done 2026-12-24).
9. Sign-off depth: OCV derates, electromigration, power from activity, crosstalk, dynamic IR (done 2026-12-24).

## Any process, and anyone (owner, 2026-12-25)

The goal: whoever wants to learn, build and ship an open chip finds every menu, detail and step here; and a small company brings its own process, in whatever material, without Cadence's learning curve.
Foundries' closed PDKs are out of scope. One pull request a piece:

1. **Process kits as files** ([kits.md](kits.md)). Nothing about a process lives in the program.
   1. Done: layers, metals, vias, design rules, checks and the digital flow (`kit/`, `kits/`), a check made from a kit's rules where it has no deck (`layout/drc`), the router's distances from the
      process, `kit_*` commands. `tools/kit_gate.py` (a ctest) takes a process that exists nowhere from nothing to a routed, checked layout.
   2. Done: devices from the kit (`devices`): transistors, pairs, mirrors, resistors, capacitors, ties and rings by its numbers, anything else by its own script (`cmd/devices`). SkyWater 130 is the
      proof: its kit gained numbers, the program nothing, and its deck finds the result clean.
   3. Done: LVS on any process: by its deck, told by the kit how to write each device, or without one by a comparison made here; `kit_install`, the devices as symbols. 132 of SkyWater's cells match.
   4. Done: extraction on any process: wires from the heights and insulator the kit gives (or its LEF), devices as its LVS deck measured them or, with no deck, as drawn. One SG13G2 layout extracted with
      IHP's deck and without gives the same wiring, net by net; a nanotube inverter is simulated from its layout. A kit that extends a platform of the flow runs the flow.
      Verilog-A models in a kit, compiled as it is installed (PSP103 whole, in 4 s).
      One insulator is assumed between wires, which leaves SkyWater's li1 32 % low beside a neighbour.
      Models the foundry publishes stay where they are (`kit_install {models, osdi}`): SkyWater's transistors at five corners, its inverter and NAND laid out here within 6 % of its own Liberty.
   5. Cells, pads, seal ring, fill; an editor for a kit in the window.
2. Learning inside the app: example projects, lessons, explanations where they are needed.
3. "Ship it": a checklist to a shuttle run.
4. A material that is not silicon, end to end, as the proof.
5. Installing it: a signed Mac app, then Linux and Windows.

## What runs today, tool by tool (2026-11-05)

Honest parity: each row is what a designer gets now, checked by the gate named, and what the Cadence tool has that this does not.

| Stage | Cadence | Here, and how it is checked | Missing against it |
|---|---|---|---|
| Source | Text editors, HAL | RTL stage: Verilog editing, Icarus lint with jump to line (`tools/ui_test.py`) | Deep lint rules, SystemVerilog beyond Icarus, language-aware navigation |
| Simulate RTL | Xcelium | Test stage on the RTL in Icarus or Verilator, waveforms, coverage (`tools/m5_gate.py`) | UVM; Icarus does not run timing checks |
| Synthesis | Genus | Yosys through ORFS, cells and area per stage | Physical-aware synthesis, MCMM, power optimization, a logic-equivalence check (Conformal) |
| Place and route | Innovus | OpenROAD through ORFS: pipeline, metrics, any ORFS setting (`settings`), the layout at each stage (`m5_gate`) | Power switches, several supplies |
| Timing | Tempus | OpenSTA with SPEF at every corner in parallel: WNS, TNS, paths worst-first across modes and corners, cross-probe (`m5_gate`: each corner agrees with its own simulation); modes (an SDC each) and a per-corner derate of the extracted R and C | An RC corner per extraction rule file (the open PDKs ship one), derates in the chip tests' SDF, SI, OCV/AOCV/POCV |
| Power grid | Voltus | PSM static IR and grid currents, map on layout (`m5_gate`) | Signal nets' electromigration |
| Physical verification | Pegasus | KLayout's DRC and LVS decks (IHP; SkyWater 130 with its front-end rules on), marker browser; LVS differences by kind, named on both sides, marked on the layout, cross-probed to the schematic (`m3_gate`, flow); ERC with every LVS, on both netlists flat, and on a schematic alone (`verify_erc`: floating gates and wells, wrong-supply bulks, dangling terminals, unpowered islands) | ERC from the PDK's own rules (soft connections, antenna, voltage classes), LVS cross-probe of flow runs to their Verilog, ASAP7 LVS (no open deck) |
| Extraction | Quantus | OpenRCX's SPEF in timing; each net's RC network in the transistor-level test, a node per pin (gcd: 2,034 wire resistors on 533 nets, 1,144 capacitors between nets) and of hand-drawn layout an `extracted` view: LVS's devices as drawn and each net's wiring capacitance from the tech LEF, simulated through a config view (`verify_extract`; `m3_gate`: inverter 13.5 ps as a schematic, 15.1 ps extracted; a buffer of two 35.9, 43.8, and 46.4 with resistance) | Resistance of gates, diffusions and wells |
| Custom layout | Virtuoso Layout | Viewer, editing tools, transistor, poly resistor and MIM capacitor generators, layout from schematic, flight lines, a maze router (`m3_gate`, `ui_test`) | Serpentine resistors, MOM and RF MIM capacitors, FinFET cells, abutment, edit-in-place, constraint-driven routing, guard rings |
| Schematic, ADE, RF | Virtuoso, ADE, Spectre, Spectre RF | Editors, ADE L/XL/Verifier, the hierarchy editor on config views (view list, a binding per cell, its netlist; `test_shell`, `ui_test`), TreeSPICE with PSS, PAC, PNoise, HB (`m1_gate`, `m2_gate`, `test_verifier`) | Inherited nets, CDF callbacks, Library Manager locks; bindings per instance in a config |
| The chip under test | (Xcelium, Spectre, Palladium) | Testbenches at gate level with layout's delays, clock sweep, firmware, and the routed chip at transistor level on TreeSPICE with its wires' resistance and capacitance, which fails on a recording the chip cannot keep up with, at each timing corner's models, supply and temperature (`m5_gate`: clock to output follows STA's corners) | Derated RC at transistor level, emulation speed |

## Salvage and retirement

**Carried over:**
- The TreeSPICE submodule.
- From `compute/orchestration/`: the gRPC worker server and client, the subprocess runner, the ORFS/OpenROAD/
  KLayout/Yosys report parsers, `rtl_flow` and DEF parsing (for M5).
- `compute/soc/` (the RV32I SoC and firmware co-simulation) for the digital milestones.
- PDK discovery (`gui/orchestration/pdk_manager`), reworked onto oadb.
- Small Qt widgets that fit: the command palette, the breadcrumb.

**Retired:** the current GUI shell, the schematic editor and simulation workspace (rebuilt on oadb and commands),
`ai_api/` (replaced by the command layer and MCP), the Verilog-A netlist transport (`veriloga_parser`: the new
netlister writes SPICE for TreeSPICE), and the WASM/web-specific code (stubs, storage manager, wasm worker
client) until the web phase.

## Decisions (owner)

2026-10-24:
- A new app that salvages working parts, built on a branch of OpenVLSI that starts by deleting the old app, so
  history and CI carry over.
- Qt 6 + C++.
- Our own OA-style database, stored as one SQLite file per library, with a text export for diffs and review.
- Milestone 1 is the analog loop.
- **Scripting:** embedded Python over the command API. Each app (tool) can bring its own venv, so a tool's Python
  dependencies never collide with another's or with the system's.
- **TreeSPICE is the simulation tool for everything:** analog, RF, mixed-signal, post-layout and large-array
  simulation. Simulation work in TreeSPICE is not limited to what M1 needs.
- **The other tools are not reworked.** OpenROAD, Yosys, KLayout, Netgen, OpenRCX and OpenSTA stay the backends for
  synthesis, place and route, extraction, timing and physical verification. OpenVLSI is a convenient frontend that
  ties everything together.

2026-10-25:
- The Cadence suite is a comparison target, not a replication list. Open-source groundwork is reused, and OpenVLSI
  builds the seams between tools.
- FinFET PDKs, as OpenROAD supports them: ASAP7 and ASAP5 (M2 slice 5, then M3 and M5).
