#pragma once
// Dynamic voltage drop: the power grid of a routed design as a circuit, each cell drawing its current when a gate-level test says that it switched, over the busiest
// clock cycle. OpenROAD writes the grid's resistors (write_pg_spice), OpenSTA says what energy each cell spends, TreeSPICE solves it. Qt-free.
#include "flow/vcd.h"

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace flow {

// What a kind of cell spends inside as one of its pins switches, from its Liberty's internal_power: by the pin, the edge, the other pins (when) and which input did it
struct CellEnergy {
    struct Table {
        std::vector<double> slews, loads, values;  // ns, F, J: values by slew, then load
        double at(double slew, double load) const;
    };
    struct Arc { std::string related, when; Table fall, rise; };
    std::map<std::string, std::vector<Arc>> pins;  // a bus's under its own name
};
// Of the kinds asked for, those the files describe
std::map<std::string, std::shared_ptr<const CellEnergy>> readEnergies(const std::vector<std::string>& liberty, const std::set<std::string>& kinds);

// A pulse of current end to end, over the 20 to 80 % slew of what makes it: SG13G2's buffer, gates and flip-flop on their transistors
constexpr double kPulse = 2.5;

struct DynamicPin { std::string name, net; bool output = false; double slew = 0; };  // ns

struct DynamicCell {
    std::string name;
    std::vector<std::string> outputs;             // the nets it drives
    std::string clock;                            // the net on its clock pin; "" none
    double ramp = 0.05;                           // ns: how long a pulse of its current is, end to end
    double internal = 0, switching = 0, leakage = 0;  // W, on average over the recording
    double capacitance = 0;                       // F, its own between the supplies
    std::vector<DynamicPin> pins;                 // with energy: each event is priced by it, in the state the recording has then. Without, `internal` is spread
    std::shared_ptr<const CellEnergy> energy;     // evenly over the events of its outputs and clock
};

struct DynamicConfig {
    std::string vddGrid, vssGrid;  // write_pg_spice's files
    std::vector<DynamicCell> cells;
    std::string scope;             // the design's instance in the recording, as tb.dut
    std::string clock;             // its clock net
    double supply = 1.2;
    double stepSeconds = 10e-12;
    double packageOhm = 0, packageHenry = 0;  // of each supply's way from the board to the die, all its wires together; 0: ideal where it enters the grid
    long cycle = -1;               // which clock cycle of the recording; -1: the one that draws most
    double windowSeconds = 4e-9;   // how much of it, where it draws most: a slow clock's cycle is quiet for most of its length
};

struct DynamicDeck {
    std::string text;                                // up to and with .end
    struct Place { std::string cell, vdd, vss; double x, y; };  // the nodes a cell stands on (a macro has several), x and y in database units
    std::vector<Place> places;
    double start = 0, stop = 0;      // s, in the recording: the part of the cycle simulated; the deck's time 0 is start
    long cycle = 0, cycles = 0;      // which, of how many
    double cycleCharge = 0, averageCharge = 0;  // C drawn in it, and in a cycle on average
    double power = 0;                // W: what all the recording's events spend, over its length; leakage aside
    double peakCurrent = 0;          // A, of all cells together in one step
    double capacitance = 0;          // F, of all cells
    long events = 0;                 // that draw current in the window
    long nodes = 0, resistors = 0, nodesRead = 0;  // of the two grids, as simulated and as OpenROAD wrote them
};
// Every cell's average power times the recording's length is the energy its events share: switching energy by its outputs' transitions (drawn from VDD as one rises,
// into VSS as it falls), leakage all along; internal energy as its Liberty prices each event, for a flip-flop's clock edge costs a third with its data still. Throws with what is missing: a grid, a clock, a cell the grid does not feed.
DynamicDeck dynamicDeck(const DynamicConfig& c, const Vcd& recording);

}  // namespace flow
