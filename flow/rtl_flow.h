#pragma once
// RTL -> GDS on a real PDK (Roadmap Phase 6): OpenROAD-flow-scripts (Yosys, OpenROAD) for
// synthesis through routing and fill, then the platform's own KLayout decks for DRC and LVS.
// The flow is ORFS's maintained, taped-out recipe; this file only writes the design config,
// runs it and reads its reports into the result structs the commands show.
#include "yosys_log_parser.h"        // SynthesisResult
#include "openroad_report_parser.h"  // PnRResult
#include "klayout_report_parser.h"   // DRCResult, LVSResult

#include "kit/kit.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace flow {

// A corner for simulating the chip's transistors: the device library's MOS model section, the supply and the temperature,
// as the timing corner of the same name characterises its cells
struct SpiceCorner {
    std::string name, mosSection;
    double volts, celsius;
};

// What the flow and the decks need of one process, from its kit (kit/kit.h, docs/kits.md). Files are the kit's own, else relative to ORFS's platform of its name
// (platforms/<name>), or to $HOME with ~/.
struct Platform {
    std::string name;
    std::string timeUnit;     // its Liberty's ("1ns"): SDC periods and ORFS's slacks are in it
    double nsPerTimeUnit = 1;
    std::string drcDeck;
    std::vector<std::string> drcDefines;  // -rd name=value the deck needs
    std::string lvsDeck;      // "": none, and noLvs says why (a run with no LVS is never clean)
    std::string noLvs;
    std::string cdl;          // the cells' netlists LVS compares against
    std::string lvsFlatten;   // cells flattened on both sides before LVS aligns the netlists
    std::vector<std::string> liberty;      // the corner ORFS runs by default
    std::string setRC;
    std::vector<std::string> orfsConfig;   // extra config.mk lines
    std::vector<std::string> cellVerilog;  // gate-level models, the patched file first (runFirmware)
    bool gateSim = false;             // runFirmware's patching of cellVerilog has been checked on this platform
    std::string layerProperties;  // KLayout .lyp: names and colours of its layers
    std::string tech;         // the layout process (layout/tech.h) a run's layout attaches; "" none
    double supplyVolts = 0;       // its core supply
    std::vector<std::string> cellGds;  // the standard cells' layouts, to stream any stage
    // Timing corners, slowest first: each a name and its Liberty files. `liberty` above is the one the flow closes timing at.
    std::vector<std::pair<std::string, std::vector<std::string>>> corners;
    std::string techLef;      // its routing layers' area and edge capacitance, for extracting hand-drawn layout; "" none
    std::vector<SpiceCorner> spiceCorners;  // test_spice's corners; none: the device library's typical models at supplyVolts
    // text replaced in a copy of the DRC deck, for switches it sets in its text rather than reading from -rd
    std::vector<std::pair<std::string, std::string>> drcEdits;
    std::vector<std::pair<std::string, std::string>> lvsEdits;  // the LVS deck's, as the DRC deck's: text to replace, and with what
    // Hierarchy: a run built as a block keeps its wires at or below blockTop and its power grid and fill off the chip's own top metals (chipMetals),
    // so that another run can cross it with its grid. blockTop "": no recipe for this platform yet
    std::string blockTop, blockGrid;          // ORFS's MAX_ROUTING_LAYER, and the block's power grid (Tcl)
    std::string gridOverBlocks, seatBlocks;   // the parent's: what connects its grid to BLOCKS' (their cells), and what cuts its rows around them (Tcl)
    std::vector<std::string> chipMetals;
    // What a cell puts between its supplies, fF a um2 of its transistors' gates: an ordinary cell, and one made for it (decap). 0: not known
    double cellCapacitance = 0, decapCapacitance = 0;
    double blockLeast = 0;                    // the narrowest block (um) the parent's grid is sure to cross with both supplies
    std::string clockGate;                    // its clock gate and its ports, as Yosys's clockgate takes them: cell enable:clock:gated; "" none known
    bool digital = true;                     // false: a kit with no digital part, for its checks only
    std::vector<std::string> kitFolders;     // where its own files are, nearest first
    std::string scanClockGate;                // the one for a design with scan chains, with the pin that holds it open while they shift: cell enable:clock:gated test
};

std::vector<const Platform*> platforms();               // the kits with a digital part
const Platform* findPlatform(const std::string& name);  // of those; nullptr: unknown
const Platform* processPlatform(const std::string& tech);  // the kit whose layout process this is, digital or not; nullptr: none
Platform platformFrom(const kit::Kit& k, std::vector<std::string>* problems);  // a kit's checks and digital part, and all that is wrong with them
// A corner's Liberty files; "" is the flow's own. An unknown corner throws, naming the ones there are.
const std::vector<std::string>& libertyFor(const Platform& p, const std::string& corner);
std::string knownPlatforms();                           // their names, comma separated
std::string platformDir(const Platform& p, const std::string& flowDir);  // the flow's own folder of it (a config.mk): a kit's, or that of the kit it extends
std::string platformFile(const Platform& p, const std::string& flowDir, const std::string& file);
// The DRC deck to run: the platform's, or a copy in dir with its drcEdits made (throws when one no longer matches)
std::string drcDeck(const Platform& p, const std::string& flowDir, const std::string& dir);
// An LVS deck's text with the top cell's pins held to the schematic's by name, before it compares. The PDKs' decks compare shape alone, so a
// differential pair with its two inputs traded matches them. A label on two separate layout nets is left to the deck. Throws when the deck has no compare.
std::string lvsDeckText(const Platform& p, const std::string& file);  // its LVS deck with those made; throws when one no longer matches
std::string pinsByName(std::string deck);
std::vector<std::string> loosePins(const std::string& log);  // what such a deck said of pins on metal that reaches nothing: they do not match, whatever the deck concludes
std::vector<std::string> missingFiles(const Platform& p, const std::string& flowDir);  // what a flow run needs and is not there

// A finished run built as a block, as another run places it: its top module and its results directory, which holds its outline
// (<cell>.lef), its timing at each corner (<cell>_<corner>.lib), its layout, its netlists
struct Block { std::string cell, results; };
// What a finished run placed besides standard cells, from the list the flow left in its results
struct Macros {
    std::vector<Block> blocks;
    std::vector<std::string> liberty;  // each macro's, at the corner asked for ("": the flow's own); its file for that corner where there is one
};
Macros macrosOf(const Platform& p, const std::string& results, const std::string& corner = {});

// The straps of a power grid on one layer, um; 0: as the grid has them
struct Straps { double width = 0, pitch = 0, offset = 0; };
// A power grid's Tcl (OpenROAD's pdn) with the straps of some layers changed; throws naming the layers that have straps when one has none
std::string withStraps(const std::string& grid, const std::map<std::string, Straps>& by);

}  // namespace flow

namespace acutesim::compute::orchestration {

struct RtlFlowTools {
    std::string flowDir;   // ORFS flow/ (holds Makefile and platforms/)
    std::string make, yosys, openroad, klayout;
    std::string binDir;    // prepended to PATH (the klayout wrapper, a pmap shim for IHP's LVS deck)
    std::string verilator;  // compiles a testbench and its RTL to a program: fast, two-valued, counts coverage
    std::string iverilog, vvp;  // firmware simulation (Icarus: it annotates SDF, Verilator does not)

    // ORFS_FLOW_HOME / OPENROAD_EXE / KLAYOUT_CMD / YOSYS_EXE / MAKE_EXE override, and one naming nothing leaves the tool
    // missing; else ~/eda (where the source builds live: their build tools break on paths with spaces), else PATH
    static RtlFlowTools detect();
    std::vector<std::pair<std::string, std::string>> flowTools() const;  // a flow run's tools: name, path ("" not found)
    std::string missing() const;  // names of the tools not found, empty when all are there
    std::string simMissing(const std::string& platform = "ihp-sg13g2") const;  // the same for runFirmware
};

// Small changes to a finished run's layout (an engineering change order), made on its placement as timing repair left it; only routing and what follows runs again.
// Instances, nets and pins by their names in the routed netlist, without escapes.
struct Eco {
    std::string from;                                         // the finished run's workDir
    struct Swap { std::string instance, cell; };              // the same pins, another size or threshold
    struct Buffer { std::string cell, net, pin; };            // after a net's driver, or before one pin of it: instance/A
    struct Connect { std::string pin, net; };                 // an input to another net: a change of function
    std::vector<Swap> swaps;
    std::vector<Buffer> buffers;
    std::vector<Connect> connects;
    bool repair = false;                                      // and let OpenROAD resize and buffer until these margins are met, ns
    double setupMargin = 0, holdMargin = 0;
};

// Where a macro goes: its instance as the routed netlist names it, its lower left corner in um, and R0, R180, MX or MY
struct MacroPlace { std::string instance; double x = 0, y = 0; std::string orient = "R0"; };

struct RtlFlowConfig {
    std::string design = "design";   // ORFS nickname: the result folder name
    std::string top;                 // top module
    std::vector<std::string> verilog;
    std::string clockPort = "clk";
    double clockPeriodNs = 10.0;
    double coreUtilization = 40.0;   // percent; leaves room for fill and routing
    std::string platform = "ihp-sg13g2";
    std::string workDir;             // ORFS WORK_HOME; must not contain spaces (make)
    bool block = false;              // to be placed inside another run: Platform::blockTop
    std::vector<flow::Block> blocks;  // the finished runs it places
    bool clockGating = false;        // registers that share an enable get a gated clock instead of a multiplexer each
    int scanChains = 0;              // above 0: its registers become scan registers, in this many chains, for test patterns
    int threads = 0;                 // for its tools; 0: all but two of the machine's
    std::vector<MacroPlace> macros;  // placed by hand; the flow places the others
    double dieWidth = 0, dieHeight = 0, coreMargin = 20;  // um; 0: by the utilization
    std::map<std::string, flow::Straps> powerGrid;  // by layer: the platform's grid with these straps changed
    std::optional<Eco> eco;          // changes to a finished run of the same design, not a run from the Verilog
    std::map<std::string, std::string> settings;  // more ORFS variables: PLACE_DENSITY, CORE_ASPECT_RATIO, ...
};

struct RtlFlowResult {
    bool success = false;            // flow ran, timing met, DRC clean, LVS matched
    std::string error;
    SynthesisResult synth;
    PnRResult pnr;
    DRCResult drc;
    LVSResult lvs;
    std::string gds, reportDir;
    double seconds = 0.0;
};

// What is wrong with a run of cfg before anything starts; "" when it can go. Names reach make and Tcl, so they are checked.
std::string rtlFlowConfigError(const RtlFlowConfig& cfg, const RtlFlowTools& tools);

// The DRC deck's report (KLayout's .lyrdb) and LVS's cross-reference (.lvsdb), both read from the files the decks write
// so a finished run can be read again. A missing or incomplete file is !success with its reason in errors.
DRCResult readDrcReport(const std::string& lyrdb);
LVSResult readLvsReport(const std::string& lvsdb);

using FlowLog = std::function<void(const std::string& line, bool isError)>;
using FlowStage = std::function<void(const std::string& stage, double progress)>;  // progress 0..1

RtlFlowResult runRtlToGds(const RtlFlowConfig& cfg, const RtlFlowTools& tools, FlowLog log = nullptr,
                          FlowStage stage = nullptr, const std::atomic<bool>* cancel = nullptr);

// Firmware on the core itself (Roadmap Phase 7): Icarus runs `top` from its RTL sources, or from
// the routed netlist with the SDF OpenROAD writes from the layout, inside a testbench holding the
// memory map of soc/ (ROM 0x0, SRAM 0x1000_0000, UART 0x2000_0000; one word per access,
// reads after memReadDelayNs). It stops when the core raises `suspend` (ECALL) or at maxCycles.
// The core's ports are those of ORFS riscv32i (clk reset instr readdata pc aluout writedata
// memwrite memread suspend).
struct FirmwareSimConfig {
    std::string top = "riscv";
    std::vector<std::string> rtl;   // RTL sources: functional run; empty: the routed netlist
    std::string results;            // ORFS results dir of the routed design (6_final.v/.odb/.sdc)
    std::string platform = "ihp-sg13g2";
    std::vector<uint32_t> rom;      // firmware, word 0 at address 0
    double clockPeriodNs = 10.0;
    double memReadDelayNs = 0.0;    // ROM and SRAM read time (soc/: the SPICE-characterised SRAM)
    long maxCycles = 100000;
    std::string workDir;
};

struct FirmwareSimResult {
    bool ok = false;      // ran and halted on ECALL
    std::string error;
    std::string uart;     // bytes written to 0x2000_0000
    long cycles = 0;      // clock cycles from reset release to the ECALL
    bool timedOut = false;
    double seconds = 0.0;
};

// The routed design's shortest clock period by STA (OpenROAD, global-route parasitics): every
// input and output budgeted ioDelayNs of the period at its far side. < 0 with `error` on failure.
double staMinPeriodNs(const std::string& results, const std::string& platform, const RtlFlowTools& tools,
                      double ioDelayNs, std::string& error);

FirmwareSimResult runFirmware(const FirmwareSimConfig& cfg, const RtlFlowTools& tools, FlowLog log = nullptr,
                              const std::atomic<bool>* cancel = nullptr);

// A testbench of the designer's on the RTL, or on the routed netlist with the delays of its layout. Icarus runs it with every
// signal recorded. It passes only when it finishes by itself, prints passPattern, and reports no line starting FAIL, ERROR
// or FATAL. ponytail: Icarus does not run timing checks, so a setup violation shows up only as a wrong value downstream.
struct TestbenchConfig {
    std::string top;                     // the testbench's module
    std::vector<std::string> testbench;  // its files
    std::vector<std::string> rtl;        // the design's RTL: functional run; empty: the routed netlist in `results`
    std::string results;                 // ORFS results dir of the routed design
    std::string platform;
    std::string dut;                     // gate level: the design's instance, as tb.dut, for the delays
    std::string corner;                  // gate level: whose delays; "" the flow's own
    std::vector<std::string> defines;    // NAME or NAME=VALUE
    std::string passPattern = "PASS";
    double timeLimitNs = 1e6;
    std::vector<std::string> atRest;     // gate level: inputs the netlist has and the RTL has not (the scan's), held at 0 where the testbench leaves them open
    bool verilator = false;              // the RTL in Verilator, not Icarus
    bool coverage = false;               // and its coverage counted: coverage.dat in workDir
    std::string workDir;
};
struct TestbenchResult {
    bool ran = false, passed = false;
    std::string error;                   // why it did not pass; "" when it did
    std::string output, vcd;
    double seconds = 0.0;
};
// IHP's cell models clock their flops on delayed_* copies of their pins, which only timing checks drive (Icarus runs none): the models
// with those copies assigned from the pins, for a functional run
std::string functionalCellModels(const std::string& cells);
// OpenSTA's SDF as Icarus reads it: names without their escapes (Icarus splits those on '.'; the netlist gets the same), min::max as min:max:max (it ignores the
// first), and a bus's paths as one with the longest
// delay of its bits' rises and falls (its vvp aborts when a bus's differ): at the first "(IOPATH A D[0]" it stops reading, and all cells after it would run with none.
// The timing checks are left out: Icarus runs none, and stops at a memory's conditions too.
std::string sdfForIcarus(const std::string& sdf);

TestbenchResult runTestbench(const TestbenchConfig& cfg, const RtlFlowTools& tools, FlowLog log = nullptr,
                             const std::atomic<bool>* cancel = nullptr);

}  // namespace acutesim::compute::orchestration
