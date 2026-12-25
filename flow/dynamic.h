#pragma once
// Dynamic voltage drop: the power grid of a routed design as a circuit, each cell drawing its current when a gate-level test says that it switched, over the busiest
// clock cycle. OpenROAD writes the grid's resistors (write_pg_spice), OpenSTA says what energy each cell spends, TreeSPICE solves it. Qt-free.
#include "flow/vcd.h"

#include <map>
#include <string>
#include <vector>

namespace flow {

struct DynamicCell {
    std::string name;
    std::vector<std::string> outputs;             // the nets it drives
    std::string clock;                            // the net on its clock pin; "" none
    double ramp = 0.05;                           // ns: how long its output takes, end to end
    double internal = 0, switching = 0, leakage = 0;  // W, on average over the recording
    double capacitance = 0;                       // F, its own between the supplies
};

struct DynamicConfig {
    std::string vddGrid, vssGrid;  // write_pg_spice's files
    std::vector<DynamicCell> cells;
    std::string scope;             // the design's instance in the recording, as tb.dut
    std::string clock;             // its clock net
    double supply = 1.2;
    double stepSeconds = 10e-12;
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
    double peakCurrent = 0;          // A, of all cells together in one step
    double capacitance = 0;          // F, of all cells
    long events = 0;                 // that draw current in the window
    long nodes = 0, resistors = 0, nodesRead = 0;  // of the two grids, as simulated and as OpenROAD wrote them
};
// Every cell's average power times the recording's length is the energy its events share: switching energy by its outputs' transitions (drawn from VDD as one rises,
// into VSS as it falls), internal energy by those and its clock's edges, leakage all along. Throws with what is missing: a grid, a clock, a cell the grid does not feed.
DynamicDeck dynamicDeck(const DynamicConfig& c, const Vcd& recording);

}  // namespace flow
