#pragma once
// Crosstalk, from a routed design's extracted parasitics (SPEF, its coupling capacitors kept) and each net's switching times (OpenSTA's). A neighbour that
// switches the other way while a wire switches makes the wire see more capacitance; one that switches with it, less; and one that switches beside a quiet
// wire bumps it. OpenSTA grounds the coupling: here each net's capacitance is scaled by what its neighbours can do to it, once for the latest arrivals and
// once for the earliest, for OpenSTA to time again. Qt-free.
#include <iosfwd>
#include <map>
#include <string>
#include <vector>

namespace flow {

struct Switching {  // of a net's driver, in ns: the earliest and latest its output crosses half the supply, each way, and the fastest and slowest it goes
    double rise[2], fall[2];          // min, max
    double riseSlew[2], fallSlew[2];  // 20 to 80 % (the library's thresholds)
    double low = 0, high = 0;         // ohm: the driver's resistance as it pulls down, and up, from its library; 0 unknown
    double pins = 0;                  // pF: of the inputs it drives
    bool switches = false;            // false: a constant
    bool anytime = false;             // no known window (an input port): it may switch whenever it hurts
};

struct CoupledNet {
    std::string name;
    double ground = 0, resistance = 0;              // pF, ohm: of its wires
    std::vector<std::pair<int, double>> coupling;   // the other net (an index), pF
    double total() const;
};

struct Spef {
    std::vector<CoupledNet> nets;
    std::string text;                                   // as read
    std::vector<std::pair<size_t, size_t>> sections;    // each net's *D_NET .. *END in it
};
Spef readSpef(const std::string& file);  // throws when it has no units, or a net it cannot read
// The file with each net's capacitances multiplied by its factor
void writeSpef(const Spef& spef, const std::vector<double>& factors, std::ostream& out);

// What each net's wire capacitance is multiplied by: `late` when the neighbours switch against it, `early` when with it. windows false: every neighbour may
// line up; true: only those whose windows meet in a clock of this period (0: no clock, none is ruled out).
// The factor on a coupling capacitor is 1 + 2d late and 1 - 2d early, d the part of the supply the neighbour covers while the net gets half way (1 at most):
// 2 and 0 for equal ramps, 3 and -1 beside a much faster one (Kahng, Muddu and Sarto, DAC 2000).
struct Factors { std::vector<double> late, early; };
Factors factors(const Spef& spef, const std::map<std::string, Switching>& at, double period, bool windows);

// The bump on a net held still, as a part of the supply: each neighbour's ramp through the coupling into the driver's resistance and half the wire's, those that
// can switch together added. A driver holding still is stiffer than one switching: 0.4 of its library's resistance low and 0.5 high (SG13G2's cells, simulated: 0.32 to 0.47
// and 0.43 to 0.5). Against its transistors, 16 nets of an RV32I core come out 30 to 70 % high: a screen, on the safe side
struct Bump { int net; double peak; std::vector<int> from; };  // from: the neighbours, the strongest first
std::vector<Bump> bumps(const Spef& spef, const std::map<std::string, Switching>& at, double period);  // the largest first

}  // namespace flow
