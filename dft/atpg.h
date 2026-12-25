#pragma once
// Test patterns for a scan chip (Modus's job): the gate-level netlist as a combinational circuit between its registers, which the scan chain
// loads and reads; its stuck-at faults; and the patterns that show them. Random patterns first, simulated 64 at a time against every fault
// left; then, fault by fault, PODEM, which finds a pattern or proves there is none.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

class QJsonObject;

namespace dft {

// A cell output's function of its inputs, compiled from its truth table to two-way choices
struct Function {
    int inputs = 0;
    std::vector<bool> table;                      // by the inputs' bits, input 0 the lowest
    struct Choice { int input, low, high; };      // low, high: a choice's index, or -1 for 0 and -2 for 1
    std::vector<Choice> program;                  // the last is the output; empty: a constant, table[0]
};
Function compile(int inputs, const std::function<bool(unsigned)>& value);

struct Gate {
    std::string instance, cell, pin;  // the output pin; a register's data side is its own gate, pin "next"
    const Function* function = nullptr;
    std::vector<int> in;              // nets
    std::vector<std::string> pins;    // and the input pins they reach
    int out = -1, level = 0;
};
struct Register {
    std::string instance;
    int q = -1, next = -1;        // nets: what it holds, what it takes at the clock
    int scanIn = -1;              // the net at its scan input
    bool clockRises = true;
    int resetsTo = -1;            // what its reset (an input in held) leaves; -1: it has none
};
struct Circuit {
    std::vector<std::string> nets;
    std::vector<Gate> gates;               // in order: a gate after those that drive it
    std::vector<int> driver;               // net -> gate, -1 none
    std::vector<std::vector<int>> readers;  // net -> gates
    std::vector<int> inputs, outputs;      // ports' nets
    std::map<int, std::string> inputName, outputName;
    std::vector<Register> registers;
    std::map<int, bool> held;              // inputs held through every capture: scan enable, resets
    std::vector<int> unknown;              // nets no pattern sets: a memory's outputs
    std::vector<int> swallowed;            // and nets a memory reads: what goes in is not seen
    // The chains: registers from scan input to scan output; inverted[k]: whether register k holds the inverse of what was shifted in, counted
    // along the chain
    struct Chain { int in = -1, out = -1; std::vector<int> registers; std::vector<bool> inverted; bool outInverted = false; };
    std::vector<Chain> chains;
    // The kinds of clock gate it has. A register behind one keeps its value while the gate is off: its data side reads the gate's "clock on", which is a gate of the
    // circuit's own (enable or test), not a pin of the chip's
    struct ClockGate { std::string cell, clock, enable, test, out; };  // its pins; test "": none
    std::vector<ClockGate> clockGates;
    std::set<int> internal;                // nets of this circuit that are none of the netlist's: a constant, a register's data side, a clock gate's "on"
    int clock = -1, scanEnable = -1;
    bool scanEnableHigh = true;
    std::vector<bool> shiftPath;           // gate -> it only carries the clock, the scan enable or the scan data: the chain test covers it
};
// From Yosys's JSON of the netlist and the Liberty files of its cells; throws on what is not a full-scan, one-clock design
Circuit readCircuit(const QJsonObject& yosysJson, const std::string& top, const std::vector<std::string>& liberty, const std::string& clock, const std::string& scanEnable);

struct Fault {
    int net = -1;               // the net at the site
    int gate = -1, input = -1;  // a branch: this gate's input alone; -1 the whole net
    bool stuck = false;
    enum State : uint8_t { open, detected, chain, untestable, aborted } state = open;
    int pattern = -1;           // the first pattern that shows it
    int other = -1;             // a bridge's: the net that pulls this one to stuck whenever it is there itself
};
std::vector<Fault> faultsOf(const Circuit& c);
std::string nameOf(const Circuit& c, const Fault& f);
bool behindMemory(const Circuit& c, const Fault& f);  // a memory's output, which no pattern knows, bears on it, or it ends in a memory's input

// A net too slow for the clock, as a stuck-at fault: the circuit unrolled over the two clocks of an at-speed test (launch, then capture), the inputs held, only what the
// registers capture seen. At each site of the second clock a gate of its own passes the net's value, but with its fault the value from before the launch where that is the
// slower one: old AND new for a slow rise, old OR new for a slow fall. A pattern's state is what the scan loads, its capture what is there after both clocks.
struct AtSpeed {
    Circuit circuit;
    std::vector<Fault> faults;  // of it: what generate is given in Options::faults
    std::vector<Fault> sites;   // the same faults' places in the circuit given: stuck at the value the net is slow to leave; a branch with its gate and input
};
AtSpeed atSpeed(const Circuit& c);

// Two nets shorted together, each pulled to 0 or to 1 by the other (four faults a pair), as stuck-at faults: behind a net in a pair, a gate for each partner passes the
// net's value, but with its fault the net's AND the partner's, or its OR. A net the partner itself depends on is no such fault: the short would be a loop.
struct Bridged {
    Circuit circuit;
    std::vector<Fault> faults;  // of it: what generate is given in Options::faults
    std::vector<Fault> sites;   // the same faults' places in the circuit given
    int loops = 0;              // faults left out: the short feeds the net back to itself
    int carriers = 0;           // or a net carries the clock, a reset, the scan enable or scan data alone: the chain test's
    std::vector<std::pair<int, int>> later;  // (net, partner): a loop would come of these sites together, though not of this one: for another circuit
};
Bridged bridges(const Circuit& c, const std::vector<std::pair<int, int>>& pairs);     // each net of a pair pulled by the other, the first pairs first
Bridged bridgesOneWay(const Circuit& c, const std::vector<std::pair<int, int>>& pulls);  // (net, partner): the net pulled alone

struct Pattern {
    std::vector<int8_t> inputs, state;     // applied: per input port, per register (0, 1)
    std::vector<int8_t> outputs, capture;  // expected: per output port, per register; -1 unknown
};
struct Options {
    int randomBlocks = 32;     // of 64 patterns; it stops early once a block shows little that is new
    int backtracks = 200;      // of the search for one fault, before it is given to solve
    // The faults the search gives up on, as binary AIGER files with one output, true where a pattern shows the fault: an answer for each, with the
    // values of its inputs when there is a pattern. Without it they stay undecided.
    struct Answer { enum { yes, no, open } state = open; std::vector<bool> inputs; };
    std::function<std::vector<Answer>(const std::vector<std::string>& problems)> solve;
    unsigned seed = 1;
    std::vector<Fault> faults;  // to look for, when not every stuck-at fault
    const std::atomic<bool>* cancel = nullptr;
    std::function<void(const std::string&)> say;
};
struct Result {
    std::vector<Pattern> patterns;
    std::vector<Fault> faults;
};
Result generate(const Circuit& c, const Options& o);

// The faults of a circuit that these patterns show, each with its first pattern: what generate's own claims are checked by
void simulate(const Circuit& c, const std::vector<Pattern>& patterns, std::vector<Fault>& faults, const std::atomic<bool>* cancel = nullptr);
void expect(const Circuit& c, Pattern& p);  // fills in outputs and capture

// A testbench for the netlist itself, on another simulator: it shifts a pattern of its own through the chains, tests the resets, then shifts every
// pattern in and its capture out and checks each output. It prints PASS, or FAIL with the number of mismatches after the first ten.
// Given fault (a whole net's), that net is forced to its stuck value throughout (a bridge's: once a pattern is in, where its partner is at that value): then it should fail. With periodNs, each pattern gets two clocks that far apart, as
// atSpeed's patterns want (cut to this circuit's inputs), and the fault, one of its sites, holds the net at its old value over the second.
struct Bench {
    std::string verilog, patterns;  // patterns: for $readmemb, as patterns.mem
};
Bench testbench(const Circuit& c, const std::vector<Pattern>& patterns, const std::string& top, const Fault* fault = nullptr, double periodNs = 0);
// The same test, chains and resets first, as testers read it: STIL (IEEE 1450). The scan runs at 10 MHz; with periodNs, launch and capture are that far apart
std::string stil(const Circuit& c, const std::vector<Pattern>& patterns, const std::string& top, double periodNs = 0);

}  // namespace dft
