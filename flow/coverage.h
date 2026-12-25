#pragma once
// Code coverage of a testbench's run: what Verilator counted (its coverage.dat), merged over runs. Qt-free.
#include <map>
#include <string>
#include <vector>

namespace flow {

struct CoverPoint {
    std::string kind;    // line, branch, toggle, expr, fsm_state, fsm_arc...: Verilator's word
    std::string file, module;
    int line = 0, column = 0;
    std::string what;    // a toggle's bit and direction (sum[3]:0->1), a branch's side
    std::string lines;   // the source lines it stands for, as 192-194,222
    double hits = 0;
};

// The counts of every run added up, a module's instances together. Throws on a file that is not one.
std::vector<CoverPoint> readCoverage(const std::vector<std::string>& files);

struct CoverMiss { std::string kind, file, module, what; int line = 0; };
// The points never hit, a signal's bits and directions in one: "sum[31:4] never toggles", "carry never falls"
std::vector<CoverMiss> coverMisses(const std::vector<CoverPoint>& points);

struct LineHits { double least = 0, most = 0; };  // of the points a source line has: one of them 0, and part of it never ran
std::map<int, LineHits> coverLines(const std::vector<CoverPoint>& points, const std::string& file);

}  // namespace flow
