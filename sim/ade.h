#pragma once
// ADE Explorer's model (docs/rebuild.md, M1): a setup (a maestro view's `setup` property) expands into points (each
// enabled test × the nominal corner and each enabled corner × each combination of swept variables), each netlisted,
// run on TreeSPICE, and its outputs evaluated by the calculator against their specs. A run is a history
// (Interactive.N) on disk: history.json and a directory per point.
//
// The setup:
//   tests        [{name, design: "lib/cell/view" (a schematic or config), enabled (true), analyses: [{type, ...}],
//                  models: [{file, section ("": .include)}], options: {reltol: "1e-4", ...}, variables: {...}}]
//                  (a test's variables win over the setup's, sweeps included)
//     analyses   op; dc {source, start, stop, step}; ac {sweep (dec|oct|lin), points, start, stop};
//                tran {step, stop [, start, maxstep]}; noise {output, source, sweep, points, start, stop};
//                tf {output, source}; sens {output}; pz {in1, in2, out1, out2, transfer (vol|cur), kind (pol|zer|pz)};
//                stb {sweep, points, start, stop, probe}: the loop gain at probe, a 0 V source in the loop (+ toward the
//                loop's input; analogLib's iprobe), its element name
//                sp {sweep, points, start, stop [, noise]}: S, Y and Z between the design's ports (analogLib's port), noise 1 with
//                the noise figure of two
//                pss {fund, tstab, oscnode, points, harms [, maxiter]}: the periodic steady state by shooting Newton;
//                oscnode "0" for a circuit its sources drive at fund (the period from the first multiple of 1/fund at
//                or after tstab), else an oscillator's node (fund its guess, tstab its start-up); points per period
//                pac {sweep, points, start, stop, sidebands}: the sources' AC as a small signal about the test's pss;
//                pnoise {output, sweep, points, start, stop, sidebands [, relharm]}: noise about it, relharm 1 sweeping
//                the offset from the carrier (an oscillator's phase noise)
//                hb {tones, harms [, intmodmax]}: harmonic balance; tones "100meg 110meg", harms "10" or one per tone
//                ("10 5"); intmodmax caps the mixes' order sum |k_t| (a diamond, else the box |k_t| <= harms_t)
//   variables    {name: "1k"}; a space-separated list ("1k 2k 5k") is a parametric sweep. They are .params, so an
//                instance parameter "{name}" uses one.
//   temperature  "27" (the nominal corner's); a space-separated list ("-40 27 125") sweeps it, a corner's too
//   accuracy     "liberal", "moderate" (default: the simulator's own tolerances) or "conservative": every test's reltol,
//                trtol and, conservative, vntol and abstol; a test's own options win
//   nominal      true: run the nominal corner too
//   corners      [{name, enabled (true), temperature, variables: {name: "value"}, models: [{file, section}]}]: a
//                corner's model file replaces the test's of the same file
//   outputs      [{name, test, expression (sim/calc.h), min, max}]: a spec passes when min <= value <= max
//   montecarlo   {samples, seed (1), sampling, temperature, variables, models}: sampling "random" (default), or "lhs": each statistical draw's
//                distribution in as many equal parts as samples, a sample in each, so means and spreads settle with fewer. A Monte Carlo run's corner, run once per sample
//                with .options seed = seed + sample - 1 (the PDK's statistical sections in models; its mismatch switch in
//                variables, as mc_mismatch = 1). A run is in corners mode (the corners and sweeps) or montecarlo.
//
// Parameters: the design's primitives bring their model files and .param defaults (sim/netlist.h); a test's or a
// corner's model of the same file replaces the section, the variables override the defaults.
//
// history.json: {name, mode, status (running, done, stopped), points: [...], statistics (montecarlo: per output n,
// mean, sd, min, max, and pass / fail against its spec)}. A point records every parameter it ran with
// (test, design, corner, variables, the primitives' defaults, temperature, models, options, analyses, a Monte Carlo
// sample and seed; its deck is dir/input.cir), its status
// (pending, running, done, error, stopped) and error, and its outputs: {name: {value | error, equation, steps, pass,
// spec}}. An output's value is a number, {re, im}, or {wave: points}; its equation is the expression = the value, its
// steps the calculator's derivation (sim/calc.h), its spec the comparison that passed or failed.
#include "oadb/oadb.h"

#include <QJsonObject>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sim {

struct HighSigmaOptions;

void validateSetup(const QJsonObject& setup);  // throws, naming what is wrong

struct Point {
    QJsonObject info;     // index, test, corner, variables, temperature, dir (as history.json lists it)
    std::string netlist;  // the complete deck
};

struct Job {
    std::string dir;  // the history's directory
    QString name;     // Interactive.N
    QString mode;     // corners or montecarlo
    QJsonObject setup;
    std::vector<Point> points;
};

// Netlists every point of lib/cell/view's setup (this reads the database: call it on the database's thread) into a
// new history under root, and writes history.json (status running, every point pending)
Job prepare(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view, const std::string& root,
            const std::string& mode = "corners");

// Runs the points, several at once (no database: any thread), evaluates their outputs, and rewrites history.json as
// each finishes. A set `cancel` kills the runs in flight; what did not finish is "stopped". Returns the history.
QJsonObject execute(const Job& job, const std::string& simulator, std::chrono::seconds timeout, const std::atomic<bool>* cancel);

// How often one output misses its spec under the setup's montecarlo section, when that is too rarely to wait for (sim/high_sigma.h). prepare (the database's thread)
// netlists its test for one sample, in dir; run (any thread) returns {probability, low, high, sigma, distance, runs, failures, errors, nominal, worst: [{draw, sigmas}],
// worst_value, worst_dir}: the draws of the likeliest failing sample, the largest first, and that sample's run, kept. say hears what it is doing
Job prepareHighSigma(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view, const std::string& output);
QJsonObject runHighSigma(const Job& job, const std::string& dir, const std::string& simulator, std::chrono::seconds timeout, const HighSigmaOptions& options);

QJsonObject readHistory(const std::string& dir);
void abandon(const Job& job, const std::string& why);  // a prepared run that will not run: its history says stopped, and why

// ADE Assembler's views of histories.
// summary: per output of each test, over the points that ran: n, min, max, its spec's pass and fail counts, and the
// worst point (the furthest past its spec, else the nearest to it; with no spec, the min and max points), each with
// its parameters and the margin; per test, the points that passed every spec; for a Monte Carlo history the yields,
// per spec and overall (a sample passes when every spec of its test does), across tests by sample.
QJsonObject summary(const QJsonObject& history);
// compare: two histories point by point (a point is its test, corner, temperature, variables and sample): each output
// in both, the change, and a spec that passed in one and failed in the other; the points only one of them has.
QJsonObject compare(const QJsonObject& a, const QJsonObject& b);

// Background runs, one thread each, by history directory; destroying it stops every run and waits for it
class Jobs {
public:
    ~Jobs();
    void start(const std::string& id, std::function<void(const std::atomic<bool>& cancel)> work);
    bool cancel(const std::string& id);  // false: no such run (finished runs ignore it)

private:
    struct Run {
        std::atomic<bool> cancel{false};
        std::thread thread;
    };
    std::mutex m_;
    std::map<std::string, std::unique_ptr<Run>> runs_;
};

}  // namespace sim
