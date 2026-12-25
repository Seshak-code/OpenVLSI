// Library characterization (Liberate's job) on TreeSPICE: a standard cell's NLDM Liberty from its transistor netlist.
//
// The function comes from a DC truth table (every input combination, one copy of the cell each, one .op). Each timing arc
// (an output, an input that toggles it with the others held at a sensitizing state) is one transient: a copy of the cell per
// (input transition, output load) point, its input ramped up then down, so one run fills cell_rise, cell_fall, rise_transition
// and fall_transition. Thresholds are the common ones: delay at 50 %, transitions from 20 % to 80 % (derate 1). Inputs are driven
// through a predriver (two of the library's inverters, the second's load tuned to each transition), as characterization tools do.
// Input capacitance is the charge into the pin up to the delay threshold, a mean over the transitions and the other inputs' states.
//
// The indices come from a reference Liberty (the platform's, at the corner, by default) when it has the cell, and every value
// is compared with its own.
//
// Power: each input state's leakage from the supply, and per arc the energy an edge dissipates in the cell, the load's own taken out.
//
// A flip-flop (by the reference's ff group) stores a known value with a fast clock pulse, then has its arcs from the clock, clear and preset
// measured the same way, and its setup, hold, recovery and removal searched for: the closest offset at which clock to output is 10 % longer.
//
// The data pins are those the ff group's next_state names (a scan flip-flop's three), each with the others held where it decides. A latch is
// timed from its enable and through its data, and its limits held against its closing edge.
//
// An arc's energy is all the cell takes in that edge. (IHP's latches have the clock pin's own energy taken out of theirs, its flip-flops do not:
// a tool that adds pin and arc counts it twice there.)
//
// A clock gate (a latch open while the clock is low, and its output that value AND the clock) is a flip-flop here, of its enables, whose output
// follows the clock both ways: a gate held off must give no glitch (a tenth of the supply), and a high pulse must come out whole. Its output says
// nothing of a hold time until the latch has flipped, a picosecond from working to not, so the latch's own node (the Liberty names it) must stay
// within 15 % of the supply of its value: IHP's hold times are that, within some 6 ps.
//
// ponytail: gates, flip-flops, latches and clock gates that rest low; no flip-flop with an enable (next_state naming its state), no clear-to-preset
// limits; NLDM only (no CCS, no LVF); a function written as a sum of minterms (correct, not minimal).
#include "cmd/registry.h"
#include "cmd/run_record.h"
#include "flow/liberty.h"
#include "flow/rtl_flow.h"
#include "sim/ade.h"
#include "sim/netlist.h"
#include "sim/run.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <thread>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <regex>
#include <set>
#include <numeric>
#include <optional>
#include <sstream>
#include <tuple>

namespace cmd {

namespace {

namespace fs = std::filesystem;
using acutesim::compute::orchestration::RtlFlowTools;
using flow::LibGroup;
using flow::LibReader;
using flow::libertyCell;
using flow::logic;
using flow::numbers;

std::string s(const QJsonObject& a, const char* k) { return a[k].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }
std::string num(double v) {
    std::ostringstream o;
    o.precision(6);
    o << v;
    return o.str();
}

// ── Simulation results ──────────────────────────────────────────────────────────────────────────────────────────────────
struct Wave {
    const std::vector<std::complex<double>>* t;
    const std::vector<std::complex<double>>* v;
    // the first time from `from` on that v crosses level going up (or down); NaN when it does not
    double cross(double level, bool up, double from) const {
        for (size_t k = 1; k < t->size(); ++k) {
            const double t0 = (*t)[k - 1].real(), t1 = (*t)[k].real();
            if (t1 < from) continue;
            const double a = (*v)[k - 1].real(), b = (*v)[k].real();
            if (up ? (a < level && b >= level) : (a > level && b <= level)) return t0 + (level - a) / (b - a) * (t1 - t0);
        }
        return std::nan("");
    }
    double at(double time) const {
        const auto it = std::lower_bound(t->begin(), t->end(), time, [](const std::complex<double>& x, double y) { return x.real() < y; });
        if (it == t->end()) return v->back().real();
        return (*v)[size_t(it - t->begin())].real();
    }
};

const sim::Plot& plotNamed(const sim::Run& r, const char* part) {
    for (const auto& p : r.plots)
        if (p.name.find(part) != std::string::npos) return p;
    throw std::runtime_error(std::string("the simulation wrote no ") + part + " results");
}
const std::vector<std::complex<double>>& vec(const sim::Plot& p, const std::string& name) {
    for (size_t k = 0; k < p.vectors.size(); ++k)
        if (p.vectors[k] == name) return p.data[k];
    throw std::runtime_error("the simulation wrote no " + name);
}

std::string lower(std::string v) {
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char ch) { return std::tolower(ch); });
    return v;
}

// Whether a `when` holds in a state; one that names something outside it does not
bool holds(const std::string& when, const std::map<std::string, bool>& state) {
    try {
        return logic(when, state);
    } catch (const std::out_of_range&) {
        return false;
    }
}

using Table = std::vector<std::vector<double>>;  // [index_1][index_2]
using Tables = std::map<std::string, Table>;     // by its Liberty name

QJsonObject jsonOf(const Tables& all) {
    QJsonObject out;
    for (const auto& [name, t] : all) {
        QJsonArray rows;
        for (const auto& row : t) {
            QJsonArray r;
            for (double v : row) r.append(v);
            rows.append(r);
        }
        out[q(name)] = rows;
    }
    return out;
}

// Tables against the reference's own in a group of its (null: it has none), point by point. A relative error means little for a value that
// crosses zero (a setup time): those callers read the absolute one. No xs: the tables are one row, over ys, their index_1.
QJsonObject compared(const LibGroup* match, const Tables& all, const std::vector<double>& xs, const std::vector<double>& ys, const char* unit, double* worstOf) {
    QJsonObject compare;
    for (const auto& [name, t] : all) {
        const LibGroup* theirs = nullptr;
        if (match)
            for (const auto& g : match->groups)
                if (g.type == name) theirs = &g;
        if (!theirs || !theirs->complex.count("values") || !theirs->complex.count("index_1") || !theirs->complex.count("index_2") != xs.empty()) {
            compare[q(name)] = "the reference has no " + q(name) + " table for this arc";
            continue;
        }
        if (xs.empty() ? numbers(theirs->complex.at("index_1")) != ys : numbers(theirs->complex.at("index_1")) != xs || numbers(theirs->complex.at("index_2")) != ys) {
            compare[q(name)] = "the reference's indices differ: not compared";
            continue;
        }
        const std::vector<double> values = numbers(theirs->complex.at("values"));
        const size_t rows = std::max<size_t>(1, xs.size());
        if (values.size() != rows * ys.size()) throw std::runtime_error("the reference's " + name + " has " + std::to_string(values.size()) + " values");
        double maxRel = 0, maxAbs = 0, sumRel = 0, sumAbs = 0;
        QJsonObject at;
        for (size_t i = 0; i < rows; ++i)
            for (size_t j = 0; j < ys.size(); ++j) {
                const double ours = t[i][j], other = values[i * ys.size() + j], rel = std::abs(ours - other) / std::abs(other);
                sumRel += rel;
                sumAbs += std::abs(ours - other);
                maxAbs = std::max(maxAbs, std::abs(ours - other));
                if (rel > maxRel) {
                    maxRel = rel;
                    at = xs.empty() ? QJsonObject{{"index_1", ys[j]}} : QJsonObject{{"index_1", xs[i]}, {"index_2", ys[j]}};
                    at[QString("ours_") + unit] = ours;
                    at[QString("reference_") + unit] = other;
                }
            }
        if (worstOf) *worstOf = std::max(*worstOf, maxRel);
        const double n = double(rows * ys.size());
        compare[q(name)] = QJsonObject{{"max_relative", maxRel}, {"mean_relative", sumRel / n}, {QString("max_absolute_") + unit, maxAbs}, {QString("mean_absolute_") + unit, sumAbs / n}, {"worst", at}};
    }
    return compare;
}

struct Arc {
    std::string output, input, sense;       // sense: positive_unate or negative_unate
    std::map<std::string, bool> side;       // the other inputs while this one toggles
    Tables tables;  // cell_rise, cell_fall, rise_transition, fall_transition [slew][load], ns
    Tables energy;  // rise_power, fall_power [slew][load], pJ
};

// A cell's characterization, in the record's directory; throws why not
QJsonObject characterize(Context& c, const QJsonObject& a, RunRecord& job) {
    const auto started = std::chrono::steady_clock::now();
    const std::string lib = s(a, "library"), cell = s(a, "cell");
    oadb::Library& l = c.workspace.library(lib);
    const auto spiceText = l.cellProp(cell, "spice");
    if (!spiceText) throw std::invalid_argument(lib + "/" + cell + " has no spice property: nothing to simulate");
    const QJsonObject spice = QJsonDocument::fromJson(QByteArray::fromStdString("[" + *spiceText + "]")).array()[0].toObject();
    const flow::Platform& pdk = platformOf(l);

    // The corner: its MOS section, supply and temperature
    const std::string cornerName = a.contains("corner") ? s(a, "corner") : "typ";
    const flow::SpiceCorner* corner = nullptr;
    std::string known;
    for (const auto& k : pdk.spiceCorners) {
        known += (known.empty() ? "" : ", ") + k.name;
        if (k.name == cornerName) corner = &k;
    }
    if (!corner) throw std::invalid_argument(pdk.name + " has no transistor-level corner '" + cornerName + "' (it has " + (known.empty() ? "none" : known) + ")");
    const double vdd = corner->volts;
    std::string cards;
    QJsonObject globals = spice["globals"].toObject();
    QJsonArray models = spice["models"].toArray();
    // The cell as laid out: its extracted view's netlist as a subcircuit beside its own (which the predriver may still be)
    std::string extracted;
    std::vector<std::string> extractedPorts;
    if (a.contains("view")) {
        const std::string view = s(a, "view");
        const auto views = l.views(cell);
        if (std::none_of(views.begin(), views.end(), [&](const auto& v) { return v.name == view && v.type == "extracted"; }))
            throw std::invalid_argument(cell + " has no extracted view " + view + ": run verify_lvs, then verify_extract on it");
        const auto prop = [&](const char* k) -> QJsonValue { return QJsonDocument::fromJson(QByteArray::fromStdString("[" + l.prop(cell, view, k).value_or("null") + "]")).array().at(0); };
        if (!prop("places").toArray().isEmpty()) throw std::invalid_argument(cell + "'s " + view + " places other cells: only a flat cell is characterized");
        for (const auto& p : prop("ports").toArray()) extractedPorts.push_back(p.toString().toStdString());
        for (const auto& m : prop("models").toArray())
            if (!models.contains(m)) models.append(m);
        const QJsonObject more = prop("globals").toObject();
        for (auto it = more.begin(); it != more.end(); ++it) globals[it.key()] = it.value();
        extracted = cell + "_laid_out";
        cards += ".subckt " + extracted;
        for (const auto& p : extractedPorts) cards += " " + p;
        std::istringstream body(prop("netlist").toString().toStdString());
        cards += "\n";
        for (std::string line; std::getline(body, line);)
            if (a["wiring"].toBool(true) || line.rfind("Cpar", 0) != 0) cards += line + "\n";
        cards += ".ends\n";
    }
    for (auto it = globals.begin(); it != globals.end(); ++it) cards += ".param " + it.key().toStdString() + "=" + it.value().toVariant().toString().toStdString() + "\n";
    for (const auto& m : models) {
        std::string section = m.toObject()["section"].toString().toStdString();
        if (section.rfind("mos_", 0) == 0) section = corner->mosSection;
        cards += sim::modelCard({m.toObject()["file"].toString().toStdString(), section}) + "\n";
    }
    cards += ".temp " + num(corner->celsius) + "\n";

    // Its pins: inputs, outputs and the supplies, by the symbol
    std::vector<std::string> inputs, outputs;
    std::string power, ground;
    static const std::regex powerName("^(vdd|vpwr|vcc)", std::regex::icase), groundName("^(vss|vgnd|gnd)", std::regex::icase);
    for (const auto& p : l.pins(cell, "symbol")) {
        if (p.direction == "input") inputs.push_back(p.name);
        else if (p.direction == "output") outputs.push_back(p.name);
        else if (std::regex_search(p.name, powerName)) power = p.name;
        else if (std::regex_search(p.name, groundName)) ground = p.name;
        else throw std::invalid_argument(cell + "'s pin " + p.name + " is " + p.direction + ": only inputs, outputs and supplies are characterized");
    }
    if (inputs.empty() || outputs.empty() || power.empty() || ground.empty())
        throw std::invalid_argument(cell + " needs inputs, outputs and a power and ground pin (by name: vdd/vpwr, vss/vgnd)");
    if (inputs.size() > 8) throw std::invalid_argument(cell + " has " + std::to_string(inputs.size()) + " inputs: at most 8");
    // a copy of the cell, its rails each through a 0 V source (vd<id>, vg<id>) whose current is that copy's own
    const auto instance = [&](const std::string& id, const std::map<std::string, std::string>& nets) {
        const std::string name = "XC" + id, rails = "VD" + id + " vdd vd" + id + " 0\nVG" + id + " vs" + id + " 0 0\n";
        if (!extracted.empty()) {
            std::string line = name;
            for (const auto& p : extractedPorts) line += " " + (p == power ? "vd" + id : p == ground ? "vs" + id : nets.at(p));
            return rails + line + " " + extracted + "\n";
        }
        oadb::Instance i;
        i.name = name;
        i.lib = lib;
        i.cell = cell;
        i.view = "symbol";
        std::map<std::string, std::string> all = nets;
        all[power] = "vd" + id;
        all[ground] = "vs" + id;
        return rails + sim::primitiveLine(c.workspace, i, all) + "\n";
    };

    // The predriver: an inverter of the same library (default its *inv_4), or "ramp"
    std::string predriver = a.contains("predriver") ? s(a, "predriver") : "";
    if (!a.contains("predriver"))
        for (const auto& name : l.cells())
            if (std::regex_search(name, std::regex("inv_4$"))) predriver = name;
    if (predriver.empty()) throw std::invalid_argument(lib + " has no cell named *inv_4 to drive inputs: give predriver (an inverter of " + lib + ", or ramp)");
    if (predriver == "ramp") predriver.clear();
    std::string predriverIn, predriverOut, predriverPower, predriverGround;
    if (!predriver.empty()) {
        for (const auto& p : l.pins(predriver, "symbol")) {
            if (p.direction == "input") predriverIn = p.name;
            else if (p.direction == "output") predriverOut = p.name;
            else if (std::regex_search(p.name, powerName)) predriverPower = p.name;
            else if (std::regex_search(p.name, groundName)) predriverGround = p.name;
        }
        if (predriverIn.empty() || predriverOut.empty() || predriverPower.empty() || predriverGround.empty() || !l.cellProp(predriver, "spice"))
            throw std::invalid_argument("the predriver " + predriver + " is not an inverter of " + lib + " with a spice property");
    }

    // The reference: indices, and values to compare with
    std::string reference;
    if (a.contains("reference")) {
        reference = s(a, "reference");
    } else {
        const RtlFlowTools tools = RtlFlowTools::detect();
        const auto& files = flow::libertyFor(pdk, cornerName);
        if (!tools.flowDir.empty() && !files.empty()) reference = flow::platformFile(pdk, tools.flowDir, files.front());
    }
    std::optional<LibGroup> ref;
    if (!reference.empty()) ref = libertyCell(reference, cell);
    const LibGroup* flop = nullptr;
    LibGroup gating;  // a clock gate, as the flip-flop it is timed as
    if (ref && ref->attrs.count("clock_gating_integrated_cell")) {
        const std::string kind = ref->attrs.at("clock_gating_integrated_cell");
        if (kind != "latch_posedge" && kind != "latch_posedge_precontrol") throw std::invalid_argument(cell + " is a clock gate of the kind " + kind + ": latch_posedge ones are characterized (with a test pin before the latch too)");
        const auto marked = [&](const char* mark) {
            for (const auto& g : ref->groups)
                if (g.type == "pin" && g.attrs.count(mark) && g.attrs.at(mark) == "true") return g.arg;
            return std::string();
        };
        const std::string clk = marked("clock_gate_clock_pin"), enable = marked("clock_gate_enable_pin"), test = marked("clock_gate_test_pin");
        if (clk.empty() || enable.empty() || outputs.size() != 1 || marked("clock_gate_out_pin") != outputs.front()) throw std::invalid_argument(cell + "'s Liberty does not say which pins are its clock gate's clock, enable and output");
        gating.type = "ff";
        gating.attrs = {{"clocked_on", clk}, {"next_state", test.empty() ? enable : enable + "|" + test}};
        flop = &gating;
    }
    const bool gate = flop;
    if (ref && !gate)
        for (const auto& g : ref->groups) {
            if (g.type == "ff" || g.type == "latch") flop = &g;
            if (g.type == "statetable") throw std::invalid_argument(cell + " has a statetable in its Liberty: gates, flip-flops, latches and clock gates are characterized");
        }
    std::vector<double> slews, loads;
    for (const auto& v : a["slews"].toArray()) slews.push_back(v.toDouble());
    for (const auto& v : a["loads"].toArray()) loads.push_back(v.toDouble());
    if (slews.empty() != loads.empty()) throw std::invalid_argument("give both slews and loads, or neither");
    if (slews.empty() && ref)
        for (const auto& pin : ref->groups)
            for (const auto& t : pin.groups)
                if (t.type == "timing" && slews.empty())
                    for (const auto& tab : t.groups)
                        if (tab.type == "cell_rise" && tab.complex.count("index_1") && tab.complex.count("index_2")) {
                            slews = numbers(tab.complex.at("index_1"));
                            loads = numbers(tab.complex.at("index_2"));
                        }
    if (slews.empty())
        throw std::invalid_argument("no indices: " + (reference.empty() ? std::string("no reference Liberty") : reference + " has no timing table for " + cell) +
                                    "; give slews and loads");
    if (a["variation"].toBool()) {  // spreads change slowly over the tables: their ends and what lies between, three transitions by four loads
        const auto few = [](std::vector<double>& v, size_t n) {
            if (v.size() <= n) return;
            std::vector<double> some;
            for (size_t k = 0; k < n; ++k) some.push_back(v[k * (v.size() - 1) / (n - 1)]);
            v = some;
        };
        few(slews, 3), few(loads, 4);
    }
    for (double v : slews)
        if (!(v > 0)) throw std::invalid_argument("slews must be > 0 ns");
    for (double v : loads)
        if (!(v >= 0)) throw std::invalid_argument("loads must be >= 0 pF");
    // A flip-flop's setup and hold are over the data's and the clock's transitions: the reference's indices, else the first, middle and last slew
    std::vector<double> constraintSlews;
    if (flop) {
        for (const auto& pin : ref->groups)
            for (const auto& t : pin.groups)
                for (const auto& tab : t.groups)
                    if (constraintSlews.empty() && t.attrs.count("timing_type") && t.attrs.at("timing_type").rfind("setup_", 0) == 0 && tab.complex.count("index_1") && tab.complex.count("index_2") &&
                        numbers(tab.complex.at("index_1")) == numbers(tab.complex.at("index_2")))
                        constraintSlews = numbers(tab.complex.at("index_1"));
        if (constraintSlews.empty() || a.contains("slews")) constraintSlews = {slews.front(), slews[slews.size() / 2], slews.back()};
    }

    const fs::path& dir = job.dir;
    const auto timeout = std::chrono::seconds(a["timeout_s"].toInt(600));

    // 1. The input edges, one per (transition, direction): a predriver's output (two of the library's inverters, the second loaded to give
    // the transition asked for), as characterization tools drive inputs. A linear ramp's sharp end moves delays by up to a fifth where the
    // input is as slow as the output (IHP's tables are a predriver's). Each arc's deck holds the predrivers, and every copy of the cell
    // takes its edge through an ideal buffer (a PWL of the edge instead puts thousands of breakpoints in the run). "ramp": linear.
    const double maxSlew = *std::max_element(slews.begin(), slews.end()), minSlew = *std::min_element(slews.begin(), slews.end());
    const auto tran = [](double until, double fastest) {  // steps of at most a tenth of the fastest edge's ramp
        return "\n.tran 1p " + num(until) + "n 0 " + num(std::max(0.5, std::min(10.0, fastest / 0.6 * 100))) + "p\n.end\n";
    };
    const double t1 = 0.1;  // ns: when each edge starts
    // the transitions to make: the tables' and, for a flip-flop, its constraints'
    std::vector<double> edges = slews;
    for (double v : constraintSlews)
        if (std::find(edges.begin(), edges.end(), v) == edges.end()) edges.push_back(v);
    std::map<std::pair<size_t, bool>, double> lagOf;  // (slew, up) -> from an edge's start to its 50 %, ns
    const std::string lo = "0", hi = num(vdd);
    std::map<std::pair<size_t, bool>, double> loadOf;  // (slew, up) -> the predriver's load, pF
    int simulations = 0;
    const auto inv = [&](const std::string& name, const std::string& in, const std::string& out) {
        oadb::Instance i;
        i.name = name;
        i.lib = lib;
        i.cell = predriver;
        i.view = "symbol";
        return sim::primitiveLine(c.workspace, i, {{predriverIn, in}, {predriverOut, out}, {predriverPower, "vdd"}, {predriverGround, "0"}}) + "\n";
    };
    // an edge at node p<id>: the predriver's, or a ramp
    const auto source = [&](const std::string& id, size_t si, bool up, double cp, double start) {
        if (predriver.empty())
            return "VS" + id + " p" + id + " 0 PWL(0 " + (up ? lo : hi) + " " + num(start) + "n " + (up ? lo : hi) + " " + num(start + edges[si] / 0.6) + "n " + (up ? hi : lo) + ")\n";
        return "VS" + id + " s" + id + " 0 PWL(0 " + (up ? lo : hi) + " " + num(start) + "n " + (up ? lo : hi) + " " + num(start + 0.01) + "n " + (up ? hi : lo) + ")\n" +
               inv("XPA" + id, "s" + id, "m" + id) + inv("XPB" + id, "m" + id, "p" + id) + "CP" + id + " p" + id + " 0 " + num(cp) + "p\n";
    };
    if (predriver.empty())
        for (size_t si = 0; si < edges.size(); ++si) lagOf[{si, true}] = lagOf[{si, false}] = 0.5 * edges[si] / 0.6;
    if (!predriver.empty()) {
        struct Cal {
            size_t si;
            bool up;
            double cp;  // the predriver's load, pF
            std::string id;
        };
        job.stage("the predriver's edges");
        const double calStop = t1 + 4 * maxSlew / 0.6 + 1.0;
        const auto calDeck = [&](const std::vector<Cal>& cs) {
            std::string d = "* " + cell + ": the predriver's edges\nVVDD vdd 0 " + num(vdd) + "\n" + cards, save = ".save";
            for (const Cal& k : cs) {
                d += source(k.id, k.si, k.up, k.cp, t1);
                save += " v(p" + k.id + ")";
            }
            return d + save + tran(calStop, minSlew);
        };
        const auto slewOf = [&](const Wave& w, bool up) {
            return (w.cross((up ? 0.8 : 0.2) * vdd, up, t1 * 1e-9) - w.cross((up ? 0.2 : 0.8) * vdd, up, t1 * 1e-9)) * 1e9;
        };
        const auto calRun = [&](const std::vector<Cal>& cs, const std::string& name) {
            const fs::path d = dir / name;
            fs::create_directories(d);
            ++simulations;
            return sim::simulate(c.simulator, d.string(), calDeck(cs), timeout, job.cancel, 1);
        };
        // its transition against its load: two points of a line, rising and falling, which each edge then corrects
        const double c1 = 0.2;
        std::map<bool, std::pair<double, double>> line;  // up -> (transition at no load, ns per pF)
        {
            const sim::Run run = calRun({{0, true, 0, "0r"}, {0, true, c1, "1r"}, {0, false, 0, "0f"}, {0, false, c1, "1f"}}, "predriver");
            const sim::Plot& tr = plotNamed(run, "Transient");
            const auto& time = vec(tr, "time");
            for (const bool up : {true, false}) {
                const std::string e = up ? "r" : "f";
                const double s0 = slewOf({&time, &vec(tr, "v(p0" + e + ")")}, up), s1 = slewOf({&time, &vec(tr, "v(p1" + e + ")")}, up);
                if (!(s0 > 0) || !(s1 > s0)) throw std::runtime_error("the predriver " + predriver + " gave no usable edge (" + run.dir + ")");
                if (minSlew < s0 * 1.01)
                    throw std::invalid_argument("the predriver " + predriver + " cannot make an edge of " + num(minSlew) + " ns (its fastest is " + num(s0) + " ns): choose a stronger one");
                line[up] = {s0, (s1 - s0) / c1};
            }
        }
        std::vector<Cal> cs;
        for (size_t si = 0; si < edges.size(); ++si)
            for (const bool up : {true, false})
                cs.push_back({si, up, (edges[si] - line[up].first) / line[up].second, std::string(up ? "r" : "f") + std::to_string(si)});
        for (int pass = 0;; ++pass) {  // each edge's load moved until its transition is the index's within 0.2 %
            const sim::Run run = calRun(cs, "predriver." + std::to_string(pass + 1));
            const sim::Plot& tr = plotNamed(run, "Transient");
            const auto& time = vec(tr, "time");
            bool off = false;
            for (Cal& k : cs) {
                const Wave w{&time, &vec(tr, "v(p" + k.id + ")")};
                const double got = slewOf(w, k.up), target = edges[k.si];
                if (std::abs(got / target - 1) > 0.002) {
                    off = true;
                    const double s0 = line[k.up].first, slope = k.cp > 0 && got > s0 ? (got - s0) / k.cp : line[k.up].second;
                    k.cp = std::max(0.0, k.cp + (target - got) / slope);
                }
                loadOf[{k.si, k.up}] = k.cp;
                lagOf[{k.si, k.up}] = w.cross(vdd / 2, k.up, t1 * 1e-9) * 1e9 - t1;
            }
            if (!off) break;
            if (pass == 5) throw std::runtime_error(cell + ": the predriver's edges did not come within 0.2 % of the transitions asked for (" + run.dir + ")");
        }
    }
    // Decks in parallel, all but two cores' worth at a time, each on one thread: a few hundred transistors gain nothing from more, and
    // on a busy machine lose half
    const auto runAll = [&](const std::string& what, const std::vector<std::pair<std::string, std::string>>& decks) {
        job.stage(what + ": " + std::to_string(decks.size()) + (decks.size() == 1 ? " simulation" : " simulations"));
        std::vector<std::packaged_task<sim::Run()>> tasks;
        std::vector<std::future<sim::Run>> pending;
        for (const auto& [name, text] : decks) {
            const fs::path d = dir / name;
            fs::create_directories(d);
            tasks.emplace_back([simulator = c.simulator, d = d.string(), text = text, timeout, cancel = job.cancel] { return sim::simulate(simulator, d, text, timeout, cancel, 1); });
            pending.push_back(tasks.back().get_future());
            ++simulations;
        }
        std::atomic<size_t> next{0};
        std::vector<std::future<void>> workers;  // async's futures wait on the way out, whatever is thrown
        for (size_t k = 0; k < std::min(tasks.size(), size_t(std::max(1, int(std::thread::hardware_concurrency()) - 2))); ++k)
            workers.push_back(std::async(std::launch::async, [&] { for (size_t t; (t = next++) < tasks.size();) tasks[t](); }));
        std::vector<sim::Run> runs;
        for (auto& r : pending) runs.push_back(r.get());
        return runs;
    };

    // On-chip variation (lib_variation): each value's standard deviation from the mismatch of the cell's own transistors. Every random number the models draw for a copy of the
    // cell (four a transistor) moves by one sigma in a run of its own, in all of the deck's copies at once, the predrivers' none; the values' moves add as squares.
    // ponytail: the linear part, which holds while a sigma of mismatch moves a delay by a few percent; at very low supplies a delay's distribution leans, and wants its skew too
    struct Varied {
        std::string name, deck;
        std::function<std::vector<double>(const sim::Run&)> values;
        size_t like;  // the deck of the same arc whose draws say which count: all are tried there, and here those alone that made up a five-thousandth of some value's variance
    };
    const auto spreads = [&](const std::vector<Varied>& decks) {  // per deck: its values, then their standard deviations
        struct Shift {
            size_t deck;
            int draw;  // which of a copy's draws moves; -1 none
        };
        std::vector<std::vector<std::pair<bool, int>>> draws;  // per deck, each draw: a copy's own, and which of that copy's
        std::vector<std::string> texts;
        std::vector<Shift> shifts;
        for (size_t k = 0; k < decks.size(); ++k) {
            std::string text = decks[k].deck;
            const auto change = [&](const std::string& from, const std::string& to) {
                size_t n = 0;
                for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size(), ++n) text.replace(at, from.size(), to);
                if (!n) throw std::runtime_error("the cell's models have no mismatch to turn on (" + from + ")");
            };
            change(" " + corner->mosSection + "\n", " " + corner->mosSection + "_mismatch\n");
            change(".param mc_mismatch=0\n", ".param mc_mismatch=1\n");
            fs::create_directories(dir / decks[k].name);
            std::map<std::string, int> seen;
            draws.emplace_back();
            int most = 0;
            for (const auto& name : sim::drawNames(c.simulator, (dir / decks[k].name).string(), text)) {
                const std::string copy = name.substr(0, name.find('.'));
                const bool own = copy.rfind("XC", 0) == 0;
                draws.back().push_back({own, own ? seen[copy]++ : -1});
                if (own) most = std::max(most, seen[copy]);
            }
            if (!most) throw std::runtime_error(cell + "'s models draw no mismatch");
            for (int r = -1; r < most; ++r) shifts.push_back({k, r});
            texts.push_back(text.substr(0, text.rfind(".end\n")) + ".options draws=draws.txt\n.end\n");
        }
        std::vector<std::vector<double>> found(shifts.size());
        const auto one = [&](size_t n) {
            if (job.stopped()) throw std::runtime_error("stopped");
            const Shift& x = shifts[n];
            const fs::path at = dir / decks[x.deck].name / ("draw" + std::to_string(x.draw));
            fs::create_directories(at);
            std::ofstream file(at / "draws.txt");
            for (const auto& [own, which] : draws[x.deck]) file << (own && which == x.draw ? 1 : 0) << "\n";
            file.close();
            found[n] = decks[x.deck].values(sim::simulate(c.simulator, at.string(), texts[x.deck], timeout, job.cancel, 1));
            std::error_code ec;
            fs::remove_all(at, ec);
        };
        const auto all = [&](const std::string& what, const std::vector<size_t>& which) {
            job.stage(what + ": " + std::to_string(which.size()) + " simulations");
            inParallel(which.size(), [&](size_t k) { one(which[k]); });
            simulations += int(which.size());
        };
        std::vector<size_t> now, later;
        for (size_t n = 0; n < shifts.size(); ++n) if (decks[shifts[n].deck].like == shifts[n].deck) now.push_back(n);
        all("variation", now);
        std::map<std::pair<size_t, int>, double> part;  // (deck, draw): the largest part it has in a value's variance
        for (const size_t n : now) {
            const Shift& x = shifts[n];
            if (x.draw >= 0) continue;
            const std::vector<double>& mean = found[n];
            for (size_t v = 0; v < mean.size(); ++v) {
                double sum = 0;
                for (const size_t k : now) if (shifts[k].deck == x.deck) sum += (found[k][v] - mean[v]) * (found[k][v] - mean[v]);
                for (const size_t k : now) if (shifts[k].deck == x.deck && sum > 0) part[{x.deck, shifts[k].draw}] = std::max(part[{x.deck, shifts[k].draw}], (found[k][v] - mean[v]) * (found[k][v] - mean[v]) / sum);
            }
        }
        for (size_t n = 0; n < shifts.size(); ++n)
            if (const size_t of = decks[shifts[n].deck].like; of != shifts[n].deck && (shifts[n].draw < 0 || part[{of, shifts[n].draw}] > 2e-4)) later.push_back(n);
        if (!later.empty()) all("variation at the other transitions", later);
        std::vector<std::pair<std::vector<double>, std::vector<double>>> out(decks.size());
        for (size_t n = 0; n < shifts.size(); ++n) {
            auto& [mean, square] = out[shifts[n].deck];
            if (found[n].empty()) continue;  // counts for nothing
            if (std::any_of(found[n].begin(), found[n].end(), [](double v) { return !std::isfinite(v); })) throw std::runtime_error(cell + ": an output did not switch and settle in " + decks[shifts[n].deck].name);
            if (shifts[n].draw < 0) {
                mean = found[n];
                square.assign(mean.size(), 0);
                continue;
            }
            for (size_t v = 0; v < mean.size(); ++v) square[v] += (found[n][v] - mean[v]) * (found[n][v] - mean[v]);
        }
        for (auto& [mean, square] : out) for (double& v : square) v = std::sqrt(v);
        return out;
    };
    const double kEasy = 0.06;  // ns: for tran, steps of 10 ps at the most: what is wanted is how values move from one run to the next, on one another's steps
    // and how long an output may take after its input: half as much again as the reference's own slowest delay and transition
    double slowest = 15 * *std::max_element(loads.begin(), loads.end());  // 15 ns a pF: ten time constants of a unit cell
    if (ref)
        for (const auto& pin : ref->groups)
            for (const auto& t : pin.groups) {
                double delay = 0, transition = 0;
                for (const auto& table : t.groups) {
                    if (t.type != "timing" || !table.complex.count("values")) continue;
                    for (const double v : numbers(table.complex.at("values")))
                        if (table.type == "cell_rise" || table.type == "cell_fall") delay = std::max(delay, v);
                        else if (table.type == "rise_transition" || table.type == "fall_transition") transition = std::max(transition, v);
                }
                slowest = std::max(slowest, 1.5 * (delay + transition));
            }
    std::vector<size_t> variedSlews(slews.size());
    std::iota(variedSlews.begin(), variedSlews.end(), size_t(0));
    const auto variationJson = [&](QJsonArray arcsOut) {
        QJsonArray ys, xs;
        for (const size_t si : variedSlews) xs.append(slews[si]);
        for (const double v : loads) ys.append(v);
        return QJsonObject{{"cell", q(cell)}, {"corner", q(cornerName)}, {"index_1", xs}, {"index_2", ys}, {"arcs", arcsOut}, {"simulations", simulations},
                           {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()}};
    };

    const auto row = [](const std::vector<double>& v) {
        std::string out;
        for (double x : v) out += (out.empty() ? "" : ", ") + num(x);
        return "\"" + out + "\"";
    };
    const auto head = [&] {
        std::ostringstream lib_;
        lib_ << "/* " << cell << " characterized by OpenVLSI on TreeSPICE: " << pdk.name << " " << cornerName << ", " << num(vdd) << " V, " << num(corner->celsius)
             << " C */\nlibrary (" << cell << "_" << cornerName << ") {\n  delay_model : table_lookup;\n  time_unit : \"1ns\";\n  voltage_unit : \"1V\";\n"
             << "  current_unit : \"1mA\";\n  leakage_power_unit : \"1pW\";\n  capacitive_load_unit (1, pf);\n  nom_process : 1;\n  nom_voltage : " << num(vdd) << ";\n  nom_temperature : "
             << num(corner->celsius) << ";\n  input_threshold_pct_rise : 50;\n  input_threshold_pct_fall : 50;\n  output_threshold_pct_rise : 50;\n"
             << "  output_threshold_pct_fall : 50;\n  slew_lower_threshold_pct_rise : 20;\n  slew_lower_threshold_pct_fall : 20;\n"
             << "  slew_upper_threshold_pct_rise : 80;\n  slew_upper_threshold_pct_fall : 80;\n  slew_derate_from_library : 1;\n"
             << "  lu_table_template (delay_template) {\n    variable_1 : input_net_transition;\n    variable_2 : total_output_net_capacitance;\n    index_1 ("
             << row(slews) << ");\n    index_2 (" << row(loads) << ");\n  }\n"
             << (constraintSlews.empty() ? std::string() : "  lu_table_template (constraint_template) {\n    variable_1 : constrained_pin_transition;\n    variable_2 : related_pin_transition;\n    index_1 (" +
                                                             row(constraintSlews) + ");\n    index_2 (" + row(constraintSlews) + ");\n  }\n  lu_table_template (pulse_template) {\n    variable_1 : constrained_pin_transition;\n    index_1 (" + row(constraintSlews) + ");\n  }\n")
             << "  power_lut_template (power_template) {\n    variable_1 : input_transition_time;\n    variable_2 : total_output_net_capacitance;\n    index_1 ("
             << row(slews) << ");\n    index_2 (" << row(loads) << ");\n  }\n  power_lut_template (passive_template) {\n    variable_1 : input_transition_time;\n    index_1 (" << row(slews) << ");\n  }\n  cell (" << cell << ") {\n";
        return lib_.str();
    };
    const auto tableText = [&](const char* name, const char* shape, const Table& t) {
        std::string out = std::string("        ") + name + " (" + shape + ") {\n          values ( \\\n";
        for (size_t si = 0; si < t.size(); ++si) out += "            " + row(t[si]) + (si + 1 < t.size() ? ", \\\n" : " \\\n");
        return out + "          );\n        }\n";
    };

    // The edges of an input that move no output still take energy (a clock's, most of a chip's power): a group a state of the other pins, the
    // pin's own internal_power, and their mean for a tool that knows no state
    struct Quiet {
        std::string in, when;
        std::map<std::string, bool> state;  // the other pins, and a flip-flop's or latch's output
        Tables energy;                      // rise_power, fall_power: one row over the input's transition, pJ
    };
    std::vector<Quiet> quiets;
    const auto noteQuiet = [&](const std::string& in, const std::map<std::string, bool>& state, bool up, const Table& energy) {
        std::string when;
        for (const auto& [pin, v] : state) when += (when.empty() ? "" : "&") + std::string(v ? "" : "!") + pin;
        auto same = std::find_if(quiets.begin(), quiets.end(), [&](const Quiet& x) { return x.in == in && x.when == when; });
        if (same == quiets.end()) same = quiets.insert(quiets.end(), {in, when, state, {}});
        same->energy[up ? "rise_power" : "fall_power"] = energy;
    };
    const auto quietText = [&](const std::string& in, const LibGroup* theirs, QJsonObject& result) {  // theirs: the reference's pin, or null
        std::string text;
        const auto group = [&](const std::string& when, const Tables& all) {
            text += "      internal_power () {\n" + (when.empty() ? "" : "        when : \"" + when + "\";\n");
            for (const auto& [name, t] : all) text += tableText(name.c_str(), "passive_template", t);
            text += "      }\n";
        };
        QJsonArray list;
        Tables mean;
        std::map<std::string, double> states;
        for (const Quiet& x : quiets) {
            if (x.in != in) continue;
            group(x.when, x.energy);
            const LibGroup* match = nullptr;
            if (theirs)
                for (const auto& g : theirs->groups)
                    if (g.type == "internal_power" && !g.attrs.count("related_pin") && g.attrs.count("when") && holds(g.attrs.at("when"), x.state)) match = &g;
            list.append(QJsonObject{{"when", q(x.when)}, {"power", jsonOf(x.energy)}, {"compare", compared(match, x.energy, {}, slews, "pj", nullptr)}});
            for (const auto& [name, e] : x.energy) {
                ++states[name];
                if (mean[name].empty()) mean[name] = Table(1, std::vector<double>(slews.size(), 0));
                for (size_t si = 0; si < slews.size(); ++si) mean[name][0][si] += e[0][si];
            }
        }
        for (auto& [name, e] : mean)
            for (double& v : e[0]) v /= states[name];
        if (!mean.empty()) group("", mean);
        result["quiet"] = list;
        return text;
    };

    // The charge through a source from a time on, C
    const auto charge = [](const sim::Plot& tr, const std::string& name, double from) {
        const auto &time = vec(tr, "time"), &i = vec(tr, name);
        double sum = 0;
        for (size_t n = 1; n < time.size(); ++n)
            if (time[n - 1].real() >= from) sum += 0.5 * (i[n].real() + i[n - 1].real()) * (time[n].real() - time[n - 1].real());
        return sum;
    };

    // A pin's capacitance over the transitions and states it was measured at: its ends matter, as timing tools load a gate with the top of
    // the range for its slowest delay and the bottom for its fastest
    std::map<std::pair<std::string, bool>, std::pair<double, double>> capRange;  // (input, rising) -> least and most, pF
    const auto noteCapacitance = [&](const std::string& in, bool up, double pf) {
        const auto [at, fresh] = capRange.emplace(std::pair{in, up}, std::pair{pf, pf});
        if (!fresh) at->second = {std::min(at->second.first, pf), std::max(at->second.second, pf)};
        return pf;
    };
    const auto capacitanceText = [&](const std::string& in, double rise, double fall) {
        std::string out = "      capacitance : " + num((rise + fall) / 2) + ";\n";
        for (const bool up : {true, false}) {
            const std::string name = up ? "rise_capacitance" : "fall_capacitance";
            const auto& [least, most] = capRange.at({in, up});
            out += "      " + name + " : " + num(up ? rise : fall) + ";\n      " + name + "_range (" + num(least) + ", " + num(most) + ");\n";
        }
        return out;
    };

    // A flip-flop or a latch, by its Liberty's ff or latch group: one clock (a latch's enable), data pins (a scan flip-flop's three), an optional
    // clear and preset
    if (flop) {
        const bool latch = flop->type == "latch";
        struct Pin {
            std::string name;  // "" none
            bool high = true;  // true when the pin at 1 is the state the group names (clocked at a rise, cleared by a 1, ...)
        };
        const auto literal = [&](const char* attr) {
            Pin p;
            if (!flop->attrs.count(attr)) return p;
            static const std::regex one("^\\(?\\s*(!?)\\s*\\(?\\s*([A-Za-z_][A-Za-z0-9_]*)\\s*\\)?\\s*\\)?$");
            std::smatch m;
            const std::string text = flop->attrs.at(attr);
            if (!std::regex_match(text, m, one) || std::find(inputs.begin(), inputs.end(), m[2].str()) == inputs.end())
                throw std::invalid_argument(cell + "'s " + attr + " is " + text + ": only one pin, or its inverse, is characterized there");
            p.name = m[2];
            p.high = m[1].length() == 0;
            return p;
        };
        const Pin clock = literal(latch ? "enable" : "clocked_on"), clear = literal("clear"), preset = literal("preset");
        const char* nextOf = latch ? "data_in" : "next_state";
        if (clock.name.empty() || !flop->attrs.count(nextOf)) throw std::invalid_argument(cell + "'s " + flop->type + " group has no " + (latch ? "enable or data_in" : "clocked_on or next_state"));
        const std::string nextState = flop->attrs.at(nextOf);
        // The data pins: each with the others held where it decides the next state (0 where they can be), and the way it does. One that decides
        // both ways (a scan enable: from data 0 to scan 1, and from 1 to 0) is there twice, and its limits are the worse of the two.
        struct DataPin {
            std::string name;
            bool high = true;  // true when the pin at 1 stores a 1
            std::map<std::string, bool> side;
        };
        std::vector<DataPin> dataPins;
        {
            std::vector<std::string> names;
            for (const auto& in : inputs)
                if (in != clock.name && in != clear.name && in != preset.name) names.push_back(in);
            for (const auto& name : names) {
                std::set<bool> ways;
                for (size_t r = 0; r < (size_t(1) << names.size()); ++r) {
                    std::map<std::string, bool> state;
                    for (size_t k = 0; k < names.size(); ++k) state[names[k]] = r >> k & 1;
                    if (state[name]) continue;
                    const auto next = [&](bool v) {
                        state[name] = v;
                        try {
                            return logic(nextState, state);
                        } catch (const std::out_of_range&) {
                            throw std::invalid_argument(cell + "'s " + nextOf + " is " + nextState + ": it names something that is no input (a flip-flop with an enable is not characterized yet)");
                        }
                    };
                    const bool zero = next(false), one = next(true);
                    if (zero == one || !ways.insert(one).second) continue;
                    state.erase(name);
                    dataPins.push_back({name, one, state});
                }
                if (ways.empty()) throw std::invalid_argument(cell + "'s input " + name + " is in none of its " + flop->type + " group's clock, data, clear and preset");
            }
            // the data pin proper first: the one that decides with the others at 0
            std::stable_partition(dataPins.begin(), dataPins.end(), [](const DataPin& d) { return std::none_of(d.side.begin(), d.side.end(), [](const auto& v) { return v.second; }); });
            if (dataPins.empty()) throw std::invalid_argument(cell + " has no data pin");
        }
        const DataPin& data = dataPins.front();
        std::map<std::string, bool> inverted;  // output -> it shows the inverse of the state
        const std::string stateNames = flop->arg;
        for (const auto& o : outputs) {
            if (gate) {
                inverted[o] = false;
                continue;
            }
            std::string f;
            for (const auto& g : ref->groups)
                if (g.type == "pin" && g.arg == o && g.attrs.count("function")) f = g.attrs.at("function");
            const size_t comma = stateNames.find(',');
            std::string iq = LibReader::unquote(stateNames.substr(0, comma)), iqn = comma == std::string::npos ? "" : LibReader::unquote(stateNames.substr(comma + 1));
            if (f != iq && f != iqn) throw std::invalid_argument(cell + "'s " + o + " is " + f + ", not a state of its ff group");
            inverted[o] = f == iqn;
        }

        // The bench. A fast first clock pulse stores a known state; from tReady the pins are where the measurement wants them and its
        // edges come from predrivers. A pin's voltage is its edge plus, in series, a source that holds what it needs before.
        const double tReady = 1.4;
        const auto edgeOf = [&](double slew) { return size_t(std::find(edges.begin(), edges.end(), slew) - edges.begin()); };
        const auto tie = [&](bool high, const std::string& id) { return (high ? "vd" : "vs") + id; };
        const auto pwl = [&](std::initializer_list<std::pair<double, double>> points) {
            std::string out = "PWL(";
            for (const auto& [t, v] : points) out += (out.size() > 4 ? " " : "") + num(t) + "n " + num(v);
            return out + ")";
        };
        const double on = vdd, ramp = 0.02;
        // a clock pin with its storing pulse, and after it rest (or, `active`, its other level from 2 ns) or the edge at node p<edge>; `back`: the
        // edge is the one back to rest, so the pulse stays until it
        const auto clockDrive = [&](const std::string& id, const std::string& edge, bool active = false, bool back = false) {
            const double sign = clock.high ? on : -on, rest = clock.high ? 0 : on;
            const std::string from = edge.empty() ? "VR" + id + " r" + id + " 0 " + pwl({{0, rest}, {2.0, rest}, {2.0 + ramp, active ? on - rest : rest}}) + "\n" : "ER" + id + " r" + id + " 0 p" + edge + " 0 1\n";
            return from + "VK" + id + " k" + id + " r" + id + " " + (back ? pwl({{0, -sign}, {0.5, -sign}, {0.5 + ramp, 0}}) : pwl({{0, 0}, {0.5, 0}, {0.5 + ramp, sign}, {1.0, sign}, {1.0 + ramp, 0}})) + "\n";
        };
        const auto cellAt = [&](const std::string& id, std::map<std::string, std::string> nets, const std::string& loaded, double load, const DataPin* toggled = nullptr) {
            for (const auto& [pin, v] : (toggled ? *toggled : data).side)
                if (!nets.count(pin)) nets[pin] = tie(v, id);
            for (const Pin* p : {&clear, &preset})
                if (!p->name.empty() && !nets.count(p->name)) nets[p->name] = tie(!p->high, id);  // inactive
            for (const auto& o : outputs) nets[o] = "y" + id + "_" + lower(o);
            return instance(id, nets) + (load > 0 ? "CL" + id + " y" + id + "_" + lower(loaded) + " 0 " + num(load) + "p\n" : "");
        };
        const auto opening = [&](const std::string& what) { return "* " + cell + ": " + what + "\nVVDD vdd 0 " + num(vdd) + "\n" + cards; };

        // The other outputs are unloaded. (IHP's two-output flip-flops were measured with every output loaded and one load's CV^2/2 taken out, so
        // their energies hold the other output's too, which a power tool then counts again.)
        // The arcs: the clock to each output, both ways; an open latch's data to each output; clear and preset to each output, the way they force
        // it. A deck a transition.
        struct FlopArc {
            std::string output, input, type, sense;  // timing_type: rising_edge, falling_edge, combinational, clear, preset
            bool rises[2];                           // which ways the output goes
            Tables tables, energy;
            const Pin* force = nullptr;              // clear or preset; null: the clock's
            bool forced = false;                     // the state it forces
            bool through = false;                    // an open latch's data
        };
        std::vector<FlopArc> flopArcs;
        const auto edgeUpOf = [&](const FlopArc& arc, bool up) { return gate ? up : arc.through ? (up != inverted[arc.output]) == data.high : arc.force ? arc.force->high : clock.high; };  // the input's way for the output's
        for (const auto& o : outputs) {
            if (gate) {
                flopArcs.push_back({o, clock.name, "combinational", "positive_unate", {true, true}, {}, {}});
                continue;
            }
            flopArcs.push_back({o, clock.name, clock.high ? "rising_edge" : "falling_edge", "non_unate", {true, true}, {}, {}});
            if (latch) flopArcs.push_back({o, data.name, "combinational", data.high != inverted[o] ? "positive_unate" : "negative_unate", {true, true}, {}, {}, nullptr, false, true});
            for (const auto& [pin, state] : {std::pair{&clear, false}, {&preset, true}}) {
                if (pin->name.empty() || a["variation"].toBool()) continue;  // ponytail: no spread for clear and preset: few paths go through them
                const bool up = state != inverted[o];  // the output's way
                flopArcs.push_back({o, pin->name, up ? "preset" : "clear", up == pin->high ? "positive_unate" : "negative_unate", {!up, up}, {}, {}, pin, state});
            }
        }
        std::vector<std::pair<std::string, std::string>> decks;
        const double tEdge = 2.0 + 15 * *std::max_element(loads.begin(), loads.end());  // the stored value has reached the heaviest load's output (15 ns a pF: ten time constants of a unit cell)
        for (size_t k = 0; k < flopArcs.size(); ++k)
            for (size_t si = 0; si < slews.size(); ++si) {
                const FlopArc& arc = flopArcs[k];
                std::string d = opening(arc.input + " to " + arc.output), save = ".save";
                for (const bool way : {false, true})  // its edge, or both
                    if ((arc.rises[0] && edgeUpOf(arc, false) == way) || (arc.rises[1] && edgeUpOf(arc, true) == way)) {
                        d += source(way ? "u" : "d", si, way, loadOf[{si, way}], tEdge);
                        save += way ? " v(pu)" : " v(pd)";
                    }
                for (const bool up : {false, true}) {
                    if (!arc.rises[up]) continue;
                    for (size_t n = 0; n < loads.size() * (arc.force ? 2 : 1); ++n) {  // a clear or preset with the clock at either level
                        const size_t li = n % loads.size();
                        const std::string id = std::string(up ? "r" : "f") + std::to_string(n);
                        // the state it takes, and so the data: the other value stored first
                        const bool to = (up != inverted[arc.output]) == data.high;
                        const std::string e = edgeUpOf(arc, up) ? "u" : "d";
                        std::map<std::string, std::string> nets{{clock.name, "k" + id}, {data.name, "d" + id}};
                        if (arc.force) {
                            const bool other = !arc.forced == data.high;
                            d += clockDrive(id, "", n >= loads.size()) + "VDATA" + id + " d" + id + " 0 " + num(other ? on : 0) + "\nEB" + id + " a" + id + " 0 p" + e + " 0 1\n";
                            nets[arc.force->name] = "a" + id;
                        } else if (arc.through) {
                            d += clockDrive(id, "", true) + "ED" + id + " d" + id + " 0 p" + e + " 0 1\n";
                        } else if (gate) {  // on throughout: the clock comes, or it goes
                            d += clockDrive(id, e, false, !up);
                            nets[data.name] = tie(data.high, id);
                        } else {
                            d += clockDrive(id, e) + "VDATA" + id + " d" + id + " 0 " + pwl({{0, to ? 0 : on}, {tReady, to ? 0 : on}, {tReady + ramp, to ? on : 0}}) + "\n";
                        }
                        d += cellAt(id, nets, arc.output, loads[li]);
                        save += " v(y" + id + "_" + lower(arc.output) + ") i(vd" + id + ") i(vg" + id + ")";
                    }
                }
                decks.push_back({"flop" + std::to_string(k + 1) + "_" + std::to_string(si + 1), d + save + (a["variation"].toBool() ? tran(tEdge + 3 * slews[si] / 0.6 + slowest + 0.5, kEasy) : tran(tEdge + 3 * slews[si] / 0.6 + 6.0, slews[si]))});
            }
        if (a["variation"].toBool()) {
            std::vector<Varied> varied;
            for (size_t k = 0; k < flopArcs.size(); ++k)
                for (const size_t si : variedSlews) {
                    const FlopArc& arc = flopArcs[k];
                    const auto& [name, text] = decks[k * slews.size() + si];
                    varied.push_back({"varied_" + name, text, [&, arc](const sim::Run& run) {
                                          const sim::Plot& tr = plotNamed(run, "Transient");
                                          const auto& time = vec(tr, "time");
                                          const double from = tEdge * 1e-9;
                                          std::vector<double> out;
                                          for (const bool up : {false, true}) {
                                              if (!arc.rises[up]) continue;
                                              const double tin = Wave{&time, &vec(tr, edgeUpOf(arc, up) ? "v(pu)" : "v(pd)")}.cross(vdd / 2, edgeUpOf(arc, up), from);
                                              for (size_t li = 0; li < loads.size(); ++li) {
                                                  const Wave y{&time, &vec(tr, "v(y" + std::string(up ? "r" : "f") + std::to_string(li) + "_" + lower(arc.output) + ")")};
                                                  out.push_back((y.cross(vdd / 2, up, from) - tin) * 1e9);
                                                  out.push_back((y.cross((up ? 0.8 : 0.2) * vdd, up, from) - y.cross((up ? 0.2 : 0.8) * vdd, up, from)) * 1e9);
                                              }
                                          }
                                          return out;
                                      }, k * slews.size() + slews.size() / 2});
                }
            const auto found = spreads(varied);
            QJsonArray arcsOut;
            for (size_t k = 0; k < flopArcs.size(); ++k) {
                const FlopArc& arc = flopArcs[k];
                Tables mean, sigma;
                for (size_t x = 0; x < variedSlews.size(); ++x) {
                    const auto& [m, s_] = found[k * variedSlews.size() + x];
                    size_t at = 0;
                    for (const bool up : {false, true}) {
                        if (!arc.rises[up]) continue;
                        for (size_t li = 0; li < loads.size(); ++li)
                            for (const char* t : {up ? "cell_rise" : "cell_fall", up ? "rise_transition" : "fall_transition"}) {
                                for (auto* all : {&mean, &sigma}) (*all)[t].resize(variedSlews.size(), std::vector<double>(loads.size(), 0));
                                mean[t][x][li] = m[at], sigma[t][x][li] = s_[at], ++at;
                            }
                    }
                }
                arcsOut.append(QJsonObject{{"output", q(arc.output)}, {"input", q(arc.input)}, {"type", q(arc.type)}, {"sense", q(arc.sense)}, {"side", QJsonObject()}, {"tables", jsonOf(mean)}, {"sigma", jsonOf(sigma)}});
            }
            return variationJson(arcsOut);
        }
        const std::vector<sim::Run> runs = runAll("arcs", decks);
        double worst = 0;
        QJsonArray arcsOut;
        for (size_t k = 0; k < flopArcs.size(); ++k) {
            FlopArc& arc = flopArcs[k];
            for (const bool up : {false, true}) {
                if (!arc.rises[up]) continue;
                for (const char* t : {up ? "cell_rise" : "cell_fall", up ? "rise_transition" : "fall_transition"}) arc.tables[t].assign(slews.size(), std::vector<double>(loads.size(), 0));
                arc.energy[up ? "rise_power" : "fall_power"].assign(slews.size(), std::vector<double>(loads.size(), 0));
            }
            for (size_t si = 0; si < slews.size(); ++si) {
                const sim::Run& run = runs[k * slews.size() + si];
                const sim::Plot& tr = plotNamed(run, "Transient");
                const auto& time = vec(tr, "time");
                const double from = tEdge * 1e-9;
                for (const bool up : {false, true}) {
                    if (!arc.rises[up]) continue;
                    const double tin = Wave{&time, &vec(tr, edgeUpOf(arc, up) ? "v(pu)" : "v(pd)")}.cross(vdd / 2, edgeUpOf(arc, up), from);
                    for (size_t n = 0; n < loads.size() * (arc.force ? 2 : 1); ++n) {
                        const size_t li = n % loads.size();
                        const std::string id = std::string(up ? "r" : "f") + std::to_string(n);
                        const Wave out{&time, &vec(tr, "v(y" + id + "_" + lower(arc.output) + ")")};
                        const double tout = out.cross(vdd / 2, up, from), t20 = out.cross((up ? 0.2 : 0.8) * vdd, up, from), t80 = out.cross((up ? 0.8 : 0.2) * vdd, up, from);
                        if (std::isnan(tin) || std::isnan(tout) || std::isnan(t20) || std::isnan(t80) || std::abs(out.v->back().real() - (up ? vdd : 0)) > 0.05 * vdd)
                            throw std::runtime_error(cell + ": " + arc.input + " to " + arc.output + " at " + num(slews[si]) + " ns, " + num(loads[li]) + " pF: the output did not switch and settle (" + run.dir + ")");
                        // of the clock's two levels the slowest value, and the mean energy
                        double &delay = arc.tables[up ? "cell_rise" : "cell_fall"][si][li], &transition = arc.tables[up ? "rise_transition" : "fall_transition"][si][li];
                        delay = n < loads.size() ? (tout - tin) * 1e9 : std::max(delay, (tout - tin) * 1e9);
                        transition = std::max(transition, (t80 - t20) * 1e9);
                        arc.energy[up ? "rise_power" : "fall_power"][si][li] += (arc.force ? 0.5 : 1.0) * (0.5 * (charge(tr, "i(vd" + id + ")", from) + charge(tr, "i(vg" + id + ")", from)) * vdd * 1e12 - loads[li] * vdd * vdd / 2);
                    }
                }
            }
            const auto theirs = [&](const char* group) -> const LibGroup* {  // for the state the data pins are held at, else for any
                const LibGroup* any = nullptr;
                for (const auto& pin : ref->groups)
                    if (pin.type == "pin" && pin.arg == arc.output)
                        for (const auto& t : pin.groups) {
                            if (t.type != group || !t.attrs.count("related_pin") || t.attrs.at("related_pin") != arc.input) continue;
                            if (!t.attrs.count("when")) any = &t;
                            else if (holds(t.attrs.at("when"), data.side)) return &t;
                        }
                return any;
            };
            arcsOut.append(QJsonObject{{"output", q(arc.output)}, {"input", q(arc.input)}, {"type", q(arc.type)}, {"sense", q(arc.sense)}, {"tables", jsonOf(arc.tables)}, {"power", jsonOf(arc.energy)},
                                       {"compare", compared(theirs("timing"), arc.tables, slews, loads, "ns", &worst)}, {"power_compare", compared(theirs("internal_power"), arc.energy, slews, loads, "pj", nullptr)}});
        }

        // The constraints, against the edge that captures: a flip-flop's clock edge, a latch's closing. Setup and recovery: how long before it a pin
        // must be there; hold and removal: how long after it must stay. The limit is the closest offset at which the state is still right and the
        // delay to the output (from the clock; from the pin itself for an open latch) at most 10 % longer than with the pin far away: the usual
        // limit, and at IHP's own hold times a dfrbpq_1 is 8 to 15 % slower. The shortest pulse of the clock, the clear and the preset is found the
        // same way, and is never shorter than its two edges need to reach the rail. A comb of offsets, narrowed between the last failing and the
        // first passing.
        const bool captures = latch != clock.high;  // the capturing edge's way
        std::string latchNode;  // a clock gate's, where the netlist has a node of the name its Liberty gives
        if (gate) {
            std::string text = extracted.empty() ? "" : cards;
            const std::string own = ".subckt " + lower(extracted.empty() ? cell : extracted) + " ";
            if (extracted.empty())
                for (const auto& m : models) {
                    std::ifstream in(m.toObject()["file"].toString().toStdString());
                    text += std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()) + "\n";
                }
            text = lower(text);
            const size_t at = text.find(own);
            if (at != std::string::npos) text = text.substr(at, text.find("\n.ends", at) - at);
            for (const auto& g : ref->groups)
                if (at != std::string::npos && g.type == "pin" && g.attrs.count("internal_node") && std::regex_search(text, std::regex("[ \t]" + lower(g.arg) + "[ \t]"))) latchNode = lower(g.arg);
        }
        struct Search {
            enum Kind { ahead, after, pulse } kind;
            std::string pin, type;   // timing_type
            bool up;                 // the pin's edge (a pulse's first)
            const DataPin* toggled;  // setup and hold: the data pin that moves
            const Pin* force;        // the clear or preset released, or pulsed
            bool state;              // what the cell must hold at the end
            size_t i, j;             // its place in the table
            double lowest, highest;  // the bracket: lowest fails (or is the window's end), highest passes
            std::vector<double> offsets;
            double limit = std::nan("");
        };
        const std::string way = captures ? "_rising" : "_falling";
        std::vector<Search> searches;
        for (size_t i = 0; i < constraintSlews.size(); ++i) {
            for (size_t j = 0; j < constraintSlews.size(); ++j) {
                const double window = 0.4 + 0.4 * (constraintSlews[i] + constraintSlews[j]);
                for (const DataPin& d : dataPins)
                    for (const bool up : {true, false}) {
                        searches.push_back({Search::ahead, d.name, "setup" + way, up, &d, nullptr, up == d.high, i, j, -window, window, {}});
                        searches.push_back({Search::after, d.name, "hold" + way, up, &d, nullptr, up != d.high, i, j, -window, window, {}});
                    }
                for (const auto& [pin, state] : {std::pair{&clear, false}, {&preset, true}}) {
                    if (pin->name.empty()) continue;
                    searches.push_back({Search::ahead, pin->name, "recovery" + way, !pin->high, nullptr, pin, !state, i, j, -window, window, {}});
                    searches.push_back({Search::after, pin->name, "removal" + way, !pin->high, nullptr, pin, state, i, j, -window, window, {}});
                }
            }
            const double full = constraintSlews[i] / 0.6;
            for (const bool to : {false, true}) {  // the clock's active pulse, and a flip-flop's idle one, whichever value they capture
                if (to || !gate) searches.push_back({Search::pulse, clock.name, "min_pulse_width", clock.high, nullptr, nullptr, to, i, 0, full, full + 0.8, {}});
                if (!latch) searches.push_back({Search::pulse, clock.name, "min_pulse_width", !clock.high, nullptr, nullptr, to, i, 0, full, full + 0.8, {}});
            }
            for (const auto& [pin, state] : {std::pair{&clear, false}, {&preset, true}})
                if (!pin->name.empty()) searches.push_back({Search::pulse, pin->name, "min_pulse_width", pin->high, nullptr, pin, state, i, 0, full, full + 0.8, {}});
        }
        const std::string watched = outputs.front();
        constexpr int kComb = 8;
        // Setup, hold, recovery, removal: a copy of the cell per offset
        const auto offsetDeck = [&](const Search& f) {
            const double ds = constraintSlews[f.i], cs = constraintSlews[f.j], far = f.offsets.back();
            const size_t de = edgeOf(ds), ce = edgeOf(cs);
            const double tClock = tReady + ramp + far + lagOf[{de, f.up}] + lagOf[{ce, captures}] + 0.05;  // its 50 %
            std::string d = opening(f.type + " of " + f.pin) + source("ck", ce, captures, loadOf[{ce, captures}], tClock - lagOf[{ce, captures}]), save = ".save v(pck)";
            for (size_t k = 0; k < f.offsets.size(); ++k) {
                const std::string id = "o" + std::to_string(k);
                const double at = tClock + (f.kind == Search::ahead ? -f.offsets[k] : f.offsets[k]);
                d += source(id, de, f.up, loadOf[{de, f.up}], at - lagOf[{de, f.up}]);
                // a latch is open until the edge and takes its first value by itself; a flip-flop has it stored
                d += latch ? "EK" + id + " k" + id + " 0 pck 0 1\n" : clockDrive(id, "ck");
                std::map<std::string, std::string> nets{{clock.name, "k" + id}};
                if (f.force) {
                    // held forced from the start, released near the clock, the data asking for the other state
                    const bool forced = f.kind == Search::ahead ? !f.state : f.state;
                    d += "EB" + id + " a" + id + " 0 p" + id + " 0 1\n";
                    nets[f.force->name] = "a" + id;
                    nets[data.name] = tie(!forced == data.high, id);
                } else {
                    // setup: the old value stored, the new one arriving. hold: the captured value set after the other was stored, and leaving
                    const double pre = latch || f.kind == Search::ahead ? 0 : f.up ? on : -on;
                    d += "EB" + id + " b" + id + " 0 p" + id + " 0 1\nVPRE" + id + " a" + id + " b" + id + " " + pwl({{0, pre}, {tReady, pre}, {tReady + ramp, 0}}) + "\n";
                    nets[f.toggled->name] = "a" + id;
                }
                d += cellAt(id, nets, watched, loads.front(), f.toggled);
                save += " v(p" + id + ") v(y" + id + "_" + lower(watched) + ")";
                if (!latchNode.empty() && f.kind == Search::after) save += " v(xc" + id + "." + latchNode + ")";
            }
            return d + save + tran(tClock + cs / 0.6 + 1.5 + (f.kind == Search::ahead ? 0 : 0.5 * ds), std::min(ds, cs));
        };
        // A pulse: the sum of its two edges, each a predriver's, on a pin that stored the other value (the clock) or lets it be (clear, preset) before
        const auto pulseDeck = [&](const Search& f) {
            const double ds = constraintSlews[f.i], offset = f.up ? -on : 0, sign = clock.high ? on : -on;
            const size_t e = edgeOf(ds);
            const double at = tReady + ramp + 0.3 + std::max(lagOf[{e, true}], lagOf[{e, false}]);  // the first edge's 50 %
            std::string d = opening("the shortest pulse of " + f.pin), save = ".save";
            for (size_t k = 0; k < f.offsets.size(); ++k) {
                const std::string id = "o" + std::to_string(k), pin = (f.force ? "a" : "k") + id;
                d += source("a" + id, e, f.up, loadOf[{e, f.up}], at - lagOf[{e, f.up}]) + source("b" + id, e, !f.up, loadOf[{e, !f.up}], at + f.offsets[k] - lagOf[{e, !f.up}]);
                d += "EA" + id + " ka" + id + " 0 pa" + id + " 0 1\nEB" + id + " kb" + id + " ka" + id + " pb" + id + " 0 1\nVP" + id + " " + pin + " kb" + id + " ";
                std::map<std::string, std::string> nets{{clock.name, "k" + id}};
                if (f.force) {
                    d += num(offset) + "\n" + clockDrive(id, "");
                    nets[f.force->name] = pin;
                    nets[data.name] = tie(!f.state == data.high, id);
                } else {
                    d += (f.up == clock.high ? pwl({{0, offset}, {0.5, offset}, {0.5 + ramp, offset + sign}, {1.0, offset + sign}, {1.0 + ramp, offset}})
                                             : pwl({{0, offset - sign}, {0.5, offset - sign}, {0.5 + ramp, offset}})) + "\n";
                    const bool to = f.state == data.high;
                    d += "VDATA" + id + " d" + id + " 0 " + pwl({{0, to ? 0 : on}, {tReady, to ? 0 : on}, {tReady + ramp, to ? on : 0}}) + "\n";
                    nets[data.name] = "d" + id;
                }
                d += cellAt(id, nets, watched, loads.front());
                save += " v(" + pin + ") v(y" + id + "_" + lower(watched) + ")";
            }
            return d + save + tran(at + f.offsets.back() + ds / 0.6 + 1.5, ds);
        };
        for (int pass = 0; pass < 6; ++pass) {
            std::vector<std::pair<std::string, std::string>> combs;
            std::vector<size_t> which;
            for (size_t n = 0; n < searches.size(); ++n) {
                Search& f = searches[n];
                const double ds = constraintSlews[f.i], cs = constraintSlews[f.j], done = std::max(0.001, 0.002 * (ds + cs));
                if (pass && f.highest - f.lowest <= done) continue;
                f.offsets.clear();
                for (int k = pass ? 1 : 0; k <= kComb; ++k) f.offsets.push_back(f.lowest + (f.highest - f.lowest) * k / kComb);
                f.offsets.push_back(f.kind == Search::pulse ? ds / 0.6 + 2.0 : 0.8 + 0.4 * (ds + cs));  // far away: the delay the others are held against
                combs.push_back({"constraint" + std::to_string(n + 1) + "." + std::to_string(pass + 1), f.kind == Search::pulse ? pulseDeck(f) : offsetDeck(f)});
                which.push_back(n);
            }
            if (combs.empty()) break;
            const std::vector<sim::Run> found = runAll("setup, hold and pulse widths, pass " + std::to_string(pass + 1), combs);
            for (size_t c = 0; c < found.size(); ++c) {
                Search& f = searches[which[c]];
                const sim::Plot& tr = plotNamed(found[c], "Transient");
                const auto& time = vec(tr, "time");
                const bool shown = f.state != inverted[watched];  // as the watched output shows it
                const auto delay = [&](size_t k) {  // NaN: the wrong state
                    const std::string id = "o" + std::to_string(k);
                    const Wave out{&time, &vec(tr, "v(y" + id + "_" + lower(watched) + ")")};
                    if (gate && f.kind == Search::pulse && f.up == clock.high) {  // the pulse itself comes out, up to the rail
                        const double at = Wave{&time, &vec(tr, "v(k" + id + ")")}.cross(vdd / 2, f.up, tReady * 1e-9);
                        return std::isnan(out.cross(0.9 * vdd, true, at)) || out.v->back().real() > 0.1 * vdd ? std::nan("") : out.cross(vdd / 2, true, at) - at;
                    }
                    if (std::abs(out.v->back().real() - (shown ? vdd : 0)) > 0.1 * vdd) return std::nan("");
                    double from;
                    if (f.kind == Search::pulse) {
                        const Wave pin{&time, &vec(tr, "v(" + (f.force ? "a" + id : "k" + id) + ")")};
                        from = pin.cross(vdd / 2, f.up, tReady * 1e-9);
                        if (!f.force && f.up != clock.high) from = pin.cross(vdd / 2, !f.up, from);  // an idle pulse ends at the edge that captures
                        if (std::isnan(from)) return std::nan("");
                        if (gate && !shown) return std::isnan(out.cross(vdd / 2, true, from)) ? 0.0 : std::nan("");
                        return out.cross(vdd / 2, shown, from - 0.05e-9) - from;
                    }
                    from = Wave{&time, &vec(tr, "v(pck)")}.cross(vdd / 2, captures, tReady * 1e-9);
                    if (!latchNode.empty() && f.kind == Search::after) {
                        const auto& node = vec(tr, "v(xc" + id + "." + latchNode + ")");
                        for (size_t n = 0; n < node.size(); ++n)
                            if (time[n].real() > (tReady + 0.4) * 1e-9 && std::abs(node[n].real() - (f.state ? vdd : 0)) > 0.15 * vdd) return std::nan("");
                    }
                    if (gate && !shown) return std::isnan(out.cross(0.1 * vdd, true, tReady * 1e-9)) ? 0.0 : std::nan("");  // held off: no glitch
                    if (f.kind == Search::after && (f.force || latch)) return std::isnan(out.cross(vdd / 2, !shown, from)) ? 0.0 : std::nan("");  // it never leaves
                    if (latch) from = Wave{&time, &vec(tr, "v(p" + id + ")")}.cross(vdd / 2, f.up, tReady * 1e-9);  // open: from the pin itself
                    return out.cross(vdd / 2, shown, from - 1e-9) - from;
                };
                const size_t last = f.offsets.size() - 1;
                const double base = delay(last);
                if (std::isnan(base)) throw std::runtime_error(cell + ": " + f.type + " of " + f.pin + ": wrong state even with the pin far from the clock (" + found[c].dir + ")");
                // the closest offset from which every wider one passes; after the first comb its far end has passed already
                size_t first = pass ? last - 1 : last;
                while (first > 0 && !std::isnan(delay(first - 1)) && delay(first - 1) <= 1.1 * base) --first;
                if (pass == 0 && (first == last || (first == 0 && f.kind != Search::pulse)))
                    throw std::runtime_error(cell + ": " + f.type + " of " + f.pin + " at " + num(constraintSlews[f.i]) + ", " + num(constraintSlews[f.j]) + " ns is outside the " + num(f.lowest) + " to " + num(f.highest) + " ns looked in (" + found[c].dir + ")");
                f.highest = f.offsets[first];
                if (first > 0) f.lowest = f.offsets[first - 1];
                else if (pass == 0) f.lowest = f.highest;  // a pulse as short as its edges allow
                f.limit = f.highest;
                // once the comb is fine, the 10 % point is on the line between its last failing and first passing offsets
                const double slow = first > 0 ? delay(first - 1) : std::nan(""), quick = delay(first);
                if (f.highest - f.lowest <= 0.012 * (1 + constraintSlews[f.i] + constraintSlews[f.j]) && !std::isnan(slow) && !std::isnan(quick) && slow > quick && slow > 1.1 * base) {
                    f.limit = f.highest - (f.highest - f.lowest) * std::clamp((1.1 * base - quick) / (slow - quick), 0.0, 1.0);
                    f.lowest = f.highest;
                }
            }
        }
        struct Constraint {
            std::string pin, type;
            Tables tables;  // [pin's transition][clock's]; a pulse's one row, over the pin's
        };
        std::vector<Constraint> constraints;
        for (const Search& f : searches) {
            auto at = std::find_if(constraints.begin(), constraints.end(), [&](const Constraint& c2) { return c2.pin == f.pin && c2.type == f.type; });
            if (at == constraints.end()) at = constraints.insert(constraints.end(), {f.pin, f.type, {}});
            Table& t = at->tables[f.up ? "rise_constraint" : "fall_constraint"];
            const bool pulse = f.kind == Search::pulse;
            if (t.empty()) t.assign(pulse ? 1 : constraintSlews.size(), std::vector<double>(constraintSlews.size(), -1e9));
            double& v = pulse ? t[0][f.i] : t[f.i][f.j];
            v = std::max(v, f.limit);  // the worse of the ways it was measured
        }
        QJsonArray constraintsOut;
        double constraintWorst = 0;
        for (const Constraint& k : constraints) {
            const LibGroup* theirs = nullptr;
            for (const auto& pin : ref->groups)
                if (pin.type == "pin" && pin.arg == k.pin)
                    for (const auto& t : pin.groups)
                        if (!theirs && t.type == "timing" && t.attrs.count("timing_type") && t.attrs.at("timing_type") == k.type && !t.attrs.count("when")) theirs = &t;
            const QJsonObject cmp = compared(theirs, k.tables, k.type == "min_pulse_width" ? std::vector<double>{} : constraintSlews, constraintSlews, "ns", nullptr);
            for (const auto& v : cmp) constraintWorst = std::max(constraintWorst, v.toObject()["max_absolute_ns"].toDouble());
            constraintsOut.append(QJsonObject{{"pin", q(k.pin)}, {"type", q(k.type)}, {"tables", jsonOf(k.tables)}, {"compare", cmp}});
        }

        // Input capacitance: the charge up to the delay threshold, a mean over the transitions, as for a gate, and the clock's two levels (for the
        // clock itself, the data's). An edge that moves no output has an energy too, the same runs give it: a clock's is most of a chip's power.
        std::vector<std::pair<std::string, std::string>> capDecks;
        struct Probe {
            size_t p;
            bool up, other;
            std::string id;
            bool stored;  // the value held, where it is not `other`'s: a flip-flop's clock going back to rest with new data waiting
        };
        std::vector<Probe> probes;
        for (size_t p = 0; p < inputs.size(); ++p)
            for (const bool up : {true, false})
                for (const bool other : {false, true}) {
                    probes.push_back({p, up, other, std::to_string(p) + (up ? "r" : "f") + (other ? "h" : "l"), other});
                    if (!latch && inputs[p] == clock.name && up != clock.high) probes.push_back({p, up, other, std::to_string(p) + (up ? "r" : "f") + (other ? "h" : "l") + "n", !other});
                }
        for (size_t si = 0; si < slews.size(); ++si) {
            std::string d = opening("input capacitance"), save = ".save";
            for (const bool up : {true, false}) d += source(up ? "r" : "f", si, up, loadOf[{si, up}], tEdge);
            for (const auto& [p, up, other, id, stored] : probes) {
                const std::string e = up ? "r" : "f";
                const bool isClock = inputs[p] == clock.name;
                std::map<std::string, std::string> nets{{data.name, tie(other, id)}};
                if (isClock) {
                    d += clockDrive(id, e, false, up != clock.high);
                    if (stored != other) {
                        d += "VDATA" + id + " d" + id + " 0 " + pwl({{0, stored ? on : 0}, {tReady, stored ? on : 0}, {tReady + ramp, other ? on : 0}}) + "\n";
                        nets[data.name] = "d" + id;
                    }
                } else {
                    d += clockDrive(id, "", other) + "EB" + id + " b" + id + " 0 p" + e + " 0 1\n";
                    nets[clock.name] = "k" + id;
                }
                d += "VIN" + id + (isClock ? " k" : " b") + id + " a" + id + " 0\n";
                nets[inputs[p]] = "a" + id;
                const auto toggled = std::find_if(dataPins.begin(), dataPins.end(), [&, p = p](const DataPin& x) { return x.name == inputs[p]; });
                d += cellAt(id, nets, watched, loads.front(), toggled == dataPins.end() ? nullptr : &*toggled);
                save += " v(a" + id + ") i(vin" + id + ") i(vd" + id + ") i(vg" + id + ") v(y" + id + "_" + lower(watched) + ")";
            }
            capDecks.push_back({"capacitance" + std::to_string(si + 1), d + save + tran(tEdge + 3 * slews[si] / 0.6 + 1.0, slews[si])});
        }
        const std::vector<sim::Run> capRuns = runAll("input capacitance", capDecks);
        std::map<std::string, std::pair<double, double>> capacitance;
        for (const auto& [p, up, other, id, stored] : probes) {
            Table energy(1, std::vector<double>(slews.size(), 0));
            bool moves = false, high = false;
            for (size_t si = 0; si < slews.size(); ++si) {
                const sim::Plot& tr = plotNamed(capRuns[si], "Transient");
                const auto& time = vec(tr, "time");
                const auto &i = vec(tr, "i(vin" + id + ")"), &v = vec(tr, "v(a" + id + ")");
                double sum = 0;
                for (size_t n = 1; n < time.size(); ++n) {
                    const double mid = 0.5 * (v[n].real() + v[n - 1].real()) / vdd;
                    if (time[n - 1].real() >= tEdge * 1e-9 && (up ? mid <= 0.5 : mid >= 0.5)) sum += 0.5 * (i[n].real() + i[n - 1].real()) * (time[n].real() - time[n - 1].real());
                }
                if (stored == other)
                    (up ? capacitance[inputs[p]].first : capacitance[inputs[p]].second) += noteCapacitance(inputs[p], up, std::abs(sum) / (0.5 * vdd) * 1e12) / double(2 * slews.size());
                const Wave out{&time, &vec(tr, "v(y" + id + "_" + lower(watched) + ")")};
                for (const bool way : {false, true}) moves = moves || !std::isnan(out.cross(vdd / 2, way, tEdge * 1e-9));
                high = out.v->back().real() > vdd / 2;
                energy[0][si] = 0.5 * (charge(tr, "i(vd" + id + ")", tEdge * 1e-9) + charge(tr, "i(vg" + id + ")", tEdge * 1e-9)) * vdd * 1e12;
            }
            if (moves) continue;
            const auto toggled = std::find_if(dataPins.begin(), dataPins.end(), [&, p = p](const DataPin& x) { return x.name == inputs[p]; });
            std::map<std::string, bool> state = (toggled == dataPins.end() ? data : *toggled).side;
            if (inputs[p] != clock.name) state[clock.name] = other == clock.high;
            state[data.name] = other;
            for (const Pin* x : {&clear, &preset})
                if (!x->name.empty()) state[x->name] = !x->high;
            state.erase(inputs[p]);
            state[watched] = high;
            noteQuiet(inputs[p], state, up, energy);
        }

        // Leakage: every input state with either value stored, long after the last edge. The value is stored and, where the clock ends at its other
        // level, captured again before the other pins move; an open latch or a forced cell then shows its own, and the same state twice is kept once.
        std::map<std::string, double> leakage;  // when -> pW
        {
            const double settled = 1e5;
            std::string d = opening("leakage"), save = ".save";
            const size_t states = size_t(1) << inputs.size();
            for (size_t r = 0; r < states; ++r)
                for (const bool stored : {false, true}) {
                    const std::string id = std::to_string(r) + (stored ? "h" : "l");
                    std::map<std::string, std::string> nets;
                    for (size_t k = 0; k < inputs.size(); ++k) {
                        const std::string& in = inputs[k];
                        const bool v = r >> k & 1;
                        if (in == clock.name) {
                            d += clockDrive(id, "", v == clock.high);
                            nets[in] = "k" + id;
                            continue;
                        }
                        const bool before = in == data.name ? stored == data.high : in == clear.name ? !clear.high : in == preset.name ? !preset.high : data.side.at(in);
                        const std::string n = "l" + std::to_string(k) + "_" + id;
                        d += "V" + n + " " + n + " 0 " + pwl({{0, before ? on : 0}, {2.5, before ? on : 0}, {2.5 + ramp, v ? on : 0}}) + "\n";
                        nets[in] = n;
                    }
                    d += cellAt(id, nets, watched, 0);
                    save += " i(vd" + id + ") v(y" + id + "_" + lower(watched) + ")";
                }
            const sim::Run run = runAll("leakage", {{"leakage", d + save + "\n.options method=gear\n.tran 1n " + num(settled) + "n 0 1u\n.end\n"}}).front();  // it falls like 1/t until 10 us
            const sim::Plot& tr = plotNamed(run, "Transient");
            for (size_t r = 0; r < states; ++r)
                for (const char* stored : {"l", "h"}) {
                    const std::string id = std::to_string(r) + stored;
                    const double v = vec(tr, "v(y" + id + "_" + lower(watched) + ")").back().real();
                    if (v > 0.1 * vdd && v < 0.9 * vdd) throw std::runtime_error(cell + "'s " + watched + " is at " + num(v) + " V at rest (" + run.dir + ")");
                    std::string when;
                    for (size_t k = 0; k < inputs.size(); ++k) when += (r >> k & 1 ? "" : "!") + inputs[k] + "&";
                    leakage[when + (v > vdd / 2 ? "" : "!") + watched] = std::abs(vec(tr, "i(vd" + id + ")").back().real()) * vdd * 1e12;
                }
        }
        double leaks = 0;
        for (const auto& [when, pw] : leakage) leaks += pw / double(leakage.size());

        // Its Liberty
        std::ostringstream out;
        out << head();
        if (ref->attrs.count("area")) out << "    area : " << ref->attrs.at("area") << ";\n";
        for (const auto& [when, pw] : leakage) out << "    leakage_power () {\n      when : \"" << when << "\";\n      value : " << num(pw) << ";\n    }\n";
        out << "    cell_leakage_power : " << num(leaks) << ";\n";
        const auto marks = [&](const std::string& pin) {  // what a clock gate's Liberty says of a pin
            for (const auto& g : ref->groups)
                if (gate && g.type == "pin" && g.arg == pin)
                    for (const auto& [k, v] : g.attrs)
                        if (k.rfind("clock_gate_", 0) == 0) out << "      " << k << " : " << v << ";\n";
        };
        if (gate) {  // its latch: the reference's own words
            out << "    clock_gating_integrated_cell : \"" << ref->attrs.at("clock_gating_integrated_cell") << "\";\n";
            for (const auto& g : ref->groups) {
                if (g.type == "statetable") out << "    statetable (\"" << g.arg << "\") {\n      table : \"" << std::regex_replace(g.attrs.at("table"), std::regex("\\s+"), " ") << "\";\n    }\n";  // (the reader took the outer quotes)
                if (g.type == "pin" && g.attrs.count("internal_node")) out << "    pin (" << g.arg << ") {\n      direction : internal;\n      internal_node : \"" << g.attrs.at("internal_node") << "\";\n    }\n";
            }
        } else {
            out << "    " << flop->type << " (" << stateNames << ") {\n";
            for (const auto& [k, v] : flop->attrs) out << "      " << k << " : \"" << v << "\";\n";
            out << "    }\n";
        }
        QJsonObject pinsOut;
        for (const auto& in : inputs) {
            auto [rise, fall] = capacitance[in];
            const LibGroup* theirs = nullptr;
            for (const auto& g : ref->groups)
                if (g.type == "pin" && g.arg == in) theirs = &g;
            out << "    pin (" << in << ") {\n      direction : input;\n" << (in == clock.name ? "      clock : true;\n" : "");
            marks(in);
            if (theirs && theirs->attrs.count("nextstate_type")) out << "      nextstate_type : " << theirs->attrs.at("nextstate_type") << ";\n";  // which pin is the scan chain's
            out << capacitanceText(in, rise, fall);
            for (const Constraint& k : constraints) {
                if (k.pin != in) continue;
                const bool pulse = k.type == "min_pulse_width";
                out << "      timing () {\n        related_pin : \"" << (pulse ? in : clock.name) << "\";\n        timing_type : " << k.type << ";\n";
                for (const auto& [name, t] : k.tables) out << tableText(name.c_str(), pulse ? "pulse_template" : "constraint_template", t);
                out << "      }\n";
            }
            QJsonObject p{{"capacitance_pf", (rise + fall) / 2}};
            if (theirs && theirs->attrs.count("capacitance")) p["reference_pf"] = std::stod(theirs->attrs.at("capacitance"));
            out << quietText(in, theirs, p);
            out << "    }\n";
            pinsOut[q(in)] = p;
        }
        QJsonObject functions;
        for (const auto& o : outputs) {
            const size_t comma = stateNames.find(',');
            std::string f = LibReader::unquote(inverted[o] ? stateNames.substr(comma + 1) : stateNames.substr(0, comma));
            for (const auto& g : ref->groups)
                if (gate && g.type == "pin" && g.arg == o && g.attrs.count("state_function")) f = g.attrs.at("state_function");
            functions[q(o)] = q(f);
            out << "    pin (" << o << ") {\n      direction : output;\n      " << (gate ? "state_function" : "function") << " : \"" << f << "\";\n      max_capacitance : " << num(*std::max_element(loads.begin(), loads.end())) << ";\n";
            marks(o);
            for (const FlopArc& arc : flopArcs) {
                if (arc.output != o) continue;
                out << "      timing () {\n        related_pin : \"" << arc.input << "\";\n        timing_sense : " << arc.sense << ";\n        timing_type : " << arc.type << ";\n";
                for (const auto& [name, t] : arc.tables) out << tableText(name.c_str(), "delay_template", t);
                out << "      }\n      internal_power () {\n        related_pin : \"" << arc.input << "\";\n";
                for (const auto& [name, t] : arc.energy) out << tableText(name.c_str(), "power_template", t);
                out << "      }\n";
            }
            out << "    }\n";
        }
        out << "    pg_pin (" << power << ") {\n      pg_type : primary_power;\n      voltage_name : \"" << power << "\";\n    }\n    pg_pin (" << ground
            << ") {\n      pg_type : primary_ground;\n      voltage_name : \"" << ground << "\";\n    }\n  }\n}\n";
        QJsonArray leakageOut;
        for (const auto& [when, pw] : leakage) leakageOut.append(QJsonObject{{"when", q(when)}, {"pw", pw}});
        const fs::path libFile = dir / (cell + ".lib");
        std::ofstream(libFile) << out.str();
        const QJsonObject result{{"run", job.rec["run"]}, {"liberty", q(libFile.string())}, {"function", functions}, {"arcs", arcsOut}, {"constraints", constraintsOut},
                                 {"constraint_worst_ns", constraintWorst}, {"latch_node", latchNode.empty() ? QJsonValue() : q(latchNode)}, {"pins", pinsOut}, {"netlist", extracted.empty() ? QString("spice") : q(s(a, "view"))}, {"corner", q(cornerName)}, {"supply_v", vdd},
                                 {"temperature_c", corner->celsius}, {"points", double(slews.size() * loads.size())}, {"simulations", simulations}, {"predriver", predriver.empty() ? QString("ramp") : q(predriver)},
                                 {"reference", q(reference)}, {"worst_relative", worst}, {"leakage_pw", leaks}, {"leakage", leakageOut}, {"reference_leakage_pw", ref->attrs.count("cell_leakage_power") ? std::stod(ref->attrs.at("cell_leakage_power")) : QJsonValue()}, {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()}};
        std::ofstream(dir / "result.json") << QJsonDocument(result).toJson().toStdString();
        return result;
    }

    // 2. The function: every input combination as a copy of the cell, inputs tied to the rails
    job.stage("the function");
    const size_t rows = size_t(1) << inputs.size();
    std::string deck = "* " + cell + ": truth table\nVVDD vdd 0 " + num(vdd) + "\n" + cards;
    for (size_t r = 0; r < rows; ++r) {
        std::map<std::string, std::string> nets;
        for (size_t k = 0; k < inputs.size(); ++k) nets[inputs[k]] = ((r >> k & 1) ? "vd" : "vs") + std::to_string(r);  // its own rails: gate leakage counts
        for (const auto& o : outputs) nets[o] = "o" + std::to_string(r) + "_" + lower(o);
        deck += instance(std::to_string(r), nets);
    }
    fs::create_directories(dir / "truth");
    const sim::Run truthRun = sim::simulate(c.simulator, (dir / "truth").string(), deck + ".op\n.end\n", timeout, job.cancel);
    ++simulations;
    const sim::Plot& op = plotNamed(truthRun, "Operating Point");
    std::map<std::string, std::vector<bool>> truth;  // output -> its value per row
    for (const auto& o : outputs)
        for (size_t r = 0; r < rows; ++r) {
            const double v = vec(op, "v(o" + std::to_string(r) + "_" + lower(o) + ")")[0].real();
            if (v > 0.1 * vdd && v < 0.9 * vdd) {
                std::string state;
                for (size_t k = 0; k < inputs.size(); ++k) state += " " + inputs[k] + "=" + ((r >> k & 1) ? "1" : "0");
                throw std::runtime_error(cell + "'s " + o + " is at " + num(v) + " V with" + state + ": not a static CMOS function");
            }
            truth[o].push_back(v > vdd / 2);
        }
    // what each state leaks from the supply, pW
    std::vector<double> leakage;
    for (size_t r = 0; r < rows; ++r) leakage.push_back(std::abs(vec(op, "i(vd" + std::to_string(r) + ")")[0].real()) * vdd * 1e12);
    QJsonObject functions;
    std::map<std::string, std::string> functionOf;
    for (const auto& o : outputs) {
        const auto& tt = truth[o];
        const size_t ones = size_t(std::count(tt.begin(), tt.end(), true));
        std::string f;
        if (ones == 0 || ones == rows) {
            f = ones ? "1" : "0";
        } else {
            const bool on = ones <= rows / 2;  // the smaller side, as a sum of its minterms
            std::vector<std::string> terms;
            for (size_t r = 0; r < rows; ++r) {
                if (tt[r] != on) continue;
                std::string term;
                for (size_t k = 0; k < inputs.size(); ++k) term += (term.empty() ? "" : "*") + std::string((r >> k & 1) ? "" : "!") + inputs[k];
                terms.push_back(term);
            }
            for (const auto& t : terms) f += (f.empty() ? "" : "+") + (terms.size() > 1 && inputs.size() > 1 ? "(" + t + ")" : t);
            if (!on) f = inputs.size() == 1 && terms.size() == 1 ? "!" + f : "!(" + f + ")";
        }
        functionOf[o] = f;
        functions[q(o)] = q(f);
    }

    // 3. The arcs: an input that toggles an output, once for each state of the others that lets it
    std::vector<Arc> arcs;
    for (const auto& o : outputs)
        for (size_t k = 0; k < inputs.size(); ++k) {
            for (size_t r = 0; r < rows; ++r) {
                if (r >> k & 1) continue;
                const bool lo = truth[o][r], hi = truth[o][r | (size_t(1) << k)];
                if (lo == hi) continue;
                Arc arc{o, inputs[k], hi ? "positive_unate" : "negative_unate", {}, {}, {}};
                for (size_t j = 0; j < inputs.size(); ++j)
                    if (j != k) arc.side[inputs[j]] = r >> j & 1;
                arcs.push_back(arc);
            }
        }
    if (arcs.empty()) throw std::runtime_error(cell + "'s outputs follow none of its inputs");

    const double stop = t1 + 4 * maxSlew / 0.6 + 10.0;  // ns: the edge, and time to settle

    // 4. Each arc: a transient, a copy of the cell per (transition, load, input edge), its input on its edge through an ideal buffer
    struct Copy {
        size_t si, li;
        bool up;
        std::string id;
    };
    const auto copyDeck = [&](const Arc& arc, const std::vector<Copy>& copies, const double* only = nullptr) {  // only: the one transition the copies have, whose own time it takes
        std::string d = "* " + cell + ": " + arc.input + " to " + arc.output + "\nVVDD vdd 0 " + num(vdd) + "\n" + cards, save = ".save";
        for (size_t si = 0; si < slews.size(); ++si)
            for (const bool up : {true, false})
                if (!only || slews[si] == *only) d += source(std::string(up ? "r" : "f") + std::to_string(si), si, up, loadOf[{si, up}], t1);
        for (const Copy& k : copies) {
            // the edge, buffered; the cell's input behind a 0 V source, whose current gives its capacitance
            d += "EB" + k.id + " b" + k.id + " 0 p" + (k.up ? "r" : "f") + std::to_string(k.si) + " 0 1\nVIN" + k.id + " b" + k.id + " a" + k.id + " 0\n";
            std::map<std::string, std::string> nets;
            for (const auto& [pin, v] : arc.side) nets[pin] = (v ? "vd" : "vs") + k.id;  // its own rails: the charge a held gate moves is the cell's energy
            nets[arc.input] = "a" + k.id;
            for (const auto& o : outputs) nets[o] = (o == arc.output ? "y" : "z_" + lower(o) + "_") + k.id;
            d += instance(k.id, nets) + "CL" + k.id + " y" + k.id + " 0 " + num(loads[k.li]) + "p\n";
            save += " v(a" + k.id + ") v(y" + k.id + ") i(vin" + k.id + ") i(vd" + k.id + ") i(vg" + k.id + ")";
        }
        return d + save + (only ? tran(t1 + 3 * *only / 0.6 + slowest + 0.5, kEasy) : tran(stop, minSlew));
    };
    QJsonArray arcsOut;
    std::map<std::string, std::pair<double, double>> capacitance;  // input -> (rise, fall), pF, summed over the arcs' states
    std::map<std::string, int> statesSeen;
    double worst = 0;
    int index = 0;
    std::vector<Copy> copies;
    for (const bool up : {true, false})
        for (size_t si = 0; si < slews.size(); ++si)
            for (size_t li = 0; li < loads.size(); ++li) copies.push_back({si, li, up, std::string(up ? "r" : "f") + std::to_string(si) + "_" + std::to_string(li)});
    if (a["variation"].toBool()) {
        std::vector<Varied> varied;  // a deck an arc and transition
        const auto at = [&](size_t si) {
            std::vector<Copy> some;
            for (const Copy& k : copies) if (k.si == si) some.push_back(k);
            return some;
        };
        // One state of the other inputs stands for all: the slowest, which a table for any state holds
        {
            const size_t si = slews.size() / 2, li = loads.size() / 2;
            std::vector<Copy> pair;
            for (const Copy& k : copies) if (k.si == si && k.li == li) pair.push_back(k);
            std::vector<std::pair<std::string, std::string>> each;
            for (size_t k = 0; k < arcs.size(); ++k) each.push_back({"state" + std::to_string(k + 1), copyDeck(arcs[k], pair, &slews[si])});
            const std::vector<sim::Run> runs = runAll("the slowest state", each);
            std::map<std::tuple<std::string, std::string, std::string>, std::pair<double, size_t>> slowest;
            for (size_t k = 0; k < arcs.size(); ++k) {
                const sim::Plot& tr = plotNamed(runs[k], "Transient");
                double sum = 0;
                for (const Copy& x : pair) sum += Wave{&vec(tr, "time"), &vec(tr, "v(y" + x.id + ")")}.cross(vdd / 2, x.up == (arcs[k].sense == "positive_unate"), t1 * 1e-9);
                const auto [it, fresh] = slowest.try_emplace({arcs[k].output, arcs[k].input, arcs[k].sense}, sum, k);
                if (!fresh && sum > it->second.first) it->second = {sum, k};
            }
            std::vector<Arc> kept;
            for (size_t k = 0; k < arcs.size(); ++k)
                if (std::any_of(slowest.begin(), slowest.end(), [&](const auto& x) { return x.second.second == k; })) kept.push_back(arcs[k]);
            arcs = kept;
        }
        for (size_t k = 0; k < arcs.size(); ++k)
            for (const size_t si : variedSlews)
                varied.push_back({"varied" + std::to_string(k + 1) + "_" + std::to_string(si + 1), copyDeck(arcs[k], at(si), &slews[si]), [&, some = at(si), positive = arcs[k].sense == "positive_unate"](const sim::Run& run) {
                                      const sim::Plot& tr = plotNamed(run, "Transient");
                                      const auto& time = vec(tr, "time");
                                      const double from = t1 * 1e-9;
                                      std::vector<double> out;
                                      for (const Copy& x : some) {
                                          const Wave in{&time, &vec(tr, "v(a" + x.id + ")")}, y{&time, &vec(tr, "v(y" + x.id + ")")};
                                          const bool up = x.up == positive;
                                          out.push_back((y.cross(vdd / 2, up, from) - in.cross(vdd / 2, x.up, from)) * 1e9);
                                          out.push_back((y.cross((up ? 0.8 : 0.2) * vdd, up, from) - y.cross((up ? 0.2 : 0.8) * vdd, up, from)) * 1e9);
                                      }
                                      return out;
                                  }, k * slews.size() + slews.size() / 2});
        const auto found = spreads(varied);
        QJsonArray list;
        for (size_t k = 0; k < arcs.size(); ++k) {
            const Arc& arc = arcs[k];
            Tables mean, sigma;
            for (size_t x = 0; x < variedSlews.size(); ++x) {
                const auto& [m, spread] = found[k * variedSlews.size() + x];
                const std::vector<Copy> some = at(variedSlews[x]);
                for (size_t n = 0; n < some.size(); ++n) {
                    const bool up = some[n].up == (arc.sense == "positive_unate");
                    size_t v = 2 * n;
                    for (const char* t : {up ? "cell_rise" : "cell_fall", up ? "rise_transition" : "fall_transition"}) {
                        for (auto* all : {&mean, &sigma}) (*all)[t].resize(variedSlews.size(), std::vector<double>(loads.size(), 0));
                        mean[t][x][some[n].li] = m[v], sigma[t][x][some[n].li] = spread[v], ++v;
                    }
                }
            }
            QJsonObject side;
            for (const auto& [pin, v] : arc.side) side[q(pin)] = v;
            list.append(QJsonObject{{"output", q(arc.output)}, {"input", q(arc.input)}, {"type", "combinational"}, {"sense", q(arc.sense)}, {"side", side}, {"tables", jsonOf(mean)}, {"sigma", jsonOf(sigma)}});
        }
        return variationJson(list);
    }
    std::vector<std::pair<std::string, std::string>> decks;
    for (size_t k = 0; k < arcs.size(); ++k) decks.push_back({"arc" + std::to_string(k + 1), copyDeck(arcs[k], copies)});
    const std::vector<sim::Run> runs = runAll("arcs", decks);
    const auto statesOf = [&](const Arc& arc) { return std::count_if(arcs.begin(), arcs.end(), [&](const Arc& x) { return x.output == arc.output && x.input == arc.input; }); };
    for (Arc& arc : arcs) {
        const bool positive = arc.sense == "positive_unate";
        const fs::path runDir = dir / ("arc" + std::to_string(index + 1));
        const sim::Plot& tr = plotNamed(runs[size_t(index++)], "Transient");
        const auto& time = vec(tr, "time");
        for (const char* t : {"cell_rise", "cell_fall", "rise_transition", "fall_transition"})
            arc.tables[t].assign(slews.size(), std::vector<double>(loads.size(), 0));
        for (const char* t : {"rise_power", "fall_power"}) arc.energy[t].assign(slews.size(), std::vector<double>(loads.size(), 0));
        for (const Copy& k : copies) {
            const Wave in{&time, &vec(tr, "v(a" + k.id + ")")}, out{&time, &vec(tr, "v(y" + k.id + ")")};
            const double from = t1 * 1e-9, end = stop * 1e-9;
            const bool outUp = k.up == positive;
            const double tin = in.cross(vdd / 2, k.up, from), tout = out.cross(vdd / 2, outUp, from);
            const double t20 = out.cross((outUp ? 0.2 : 0.8) * vdd, outUp, from), t80 = out.cross((outUp ? 0.8 : 0.2) * vdd, outUp, from);
            if (std::isnan(tin) || std::isnan(tout) || std::isnan(t20) || std::isnan(t80) || std::abs(out.at(end * (1 - 1e-6)) - (outUp ? vdd : 0)) > 0.05 * vdd)
                throw std::runtime_error(cell + ": " + arc.input + " to " + arc.output + " at " + num(slews[k.si]) + " ns, " + num(loads[k.li]) +
                                         " pF: the output did not switch and settle by " + num(stop) + " ns (" + runDir.string() + ")");
            arc.tables[outUp ? "cell_rise" : "cell_fall"][k.si][k.li] = (tout - tin) * 1e9;
            arc.tables[outUp ? "rise_transition" : "fall_transition"][k.si][k.li] = (t80 - t20) * 1e9;
            // The energy the edge dissipates in the cell: the mean charge through its two rails times the supply, less the load's
            // CV^2/2 (which timing tools count themselves). Rise and fall then share the cell's own capacitance equally, as IHP's tables do.
            const auto& id = vec(tr, "i(vd" + k.id + ")");
            const auto& ig = vec(tr, "i(vg" + k.id + ")");
            double charge = 0;
            for (size_t n = 1; n < time.size(); ++n)
                charge += 0.25 * (id[n].real() + id[n - 1].real() + ig[n].real() + ig[n - 1].real()) * (time[n].real() - time[n - 1].real());
            arc.energy[outUp ? "rise_power" : "fall_power"][k.si][k.li] = charge * vdd * 1e12 - loads[k.li] * vdd * vdd / 2;
        }
        // The input's capacitance, rising and falling: the charge into it from its edge's start to the delay threshold (50 %), over that
        // swing, at the lightest load, as a mean over the transitions and the other inputs' states: IHP's for an inverter to 0.2 %,
        // 2 to 10 % under for several inputs (an XOR the most). The charge past 50 % holds the output's Miller step, which a delay does not see.
        for (const Copy& k : copies) {
            if (k.li != 0) continue;
            const auto& i = vec(tr, "i(vin" + k.id + ")");
            const auto& v = vec(tr, "v(a" + k.id + ")");
            double charge = 0;
            for (size_t n = 1; n < time.size(); ++n) {
                const double mid = 0.5 * (v[n].real() + v[n - 1].real()) / vdd;
                if (k.up ? mid <= 0.5 : mid >= 0.5) charge += 0.5 * (i[n].real() + i[n - 1].real()) * (time[n].real() - time[n - 1].real());
            }
            auto& sum = capacitance[arc.input];
            (k.up ? sum.first : sum.second) += noteCapacitance(arc.input, k.up, std::abs(charge) / (0.5 * vdd) * 1e12) / double(slews.size());
            if (k.up && k.si == 0) ++statesSeen[arc.input];
        }
        // against the reference's own tables for this arc: `group` is timing or internal_power
        const auto against = [&](const char* group, const Tables& all, const char* unit, double* worstOf) {
            const LibGroup* match = nullptr;
            for (const auto& pin : ref->groups)
                if (pin.type == "pin" && pin.arg == arc.output)
                    for (const auto& t : pin.groups)
                        if (t.type == group && t.attrs.count("related_pin") && t.attrs.at("related_pin") == arc.input &&
                            (!t.attrs.count("timing_sense") || t.attrs.at("timing_sense") == arc.sense)) {
                            // the group for this arc's state; without one, the group for any state, when this arc has only the one
                            if (t.attrs.count("when") ? holds(t.attrs.at("when"), arc.side) : !match && statesOf(arc) == 1) match = &t;
                        }
            return compared(match, all, slews, loads, unit, worstOf);
        };
        QJsonObject side;
        for (const auto& [pin, v] : arc.side) side[q(pin)] = v;
        QJsonObject entry{{"output", q(arc.output)}, {"input", q(arc.input)}, {"sense", q(arc.sense)}, {"side", side}, {"tables", jsonOf(arc.tables)}, {"power", jsonOf(arc.energy)}};
        if (ref) {
            entry["compare"] = against("timing", arc.tables, "ns", &worst);
            entry["power_compare"] = against("internal_power", arc.energy, "pj", nullptr);
        }
        arcsOut.append(entry);
    }

    for (auto& [in, cap] : capacitance) {
        cap.first /= statesSeen[in];
        cap.second /= statesSeen[in];
    }

    // the same for each input at the states of the others that let it move nothing
    {
        struct Still {
            size_t k, r;
            bool up;
            std::string id;
        };
        std::vector<Still> stills;
        for (size_t k = 0; k < inputs.size(); ++k)
            for (size_t r = 0; r < rows; ++r) {
                if (r >> k & 1 || std::any_of(outputs.begin(), outputs.end(), [&](const auto& o) { return truth[o][r] != truth[o][r | (size_t(1) << k)]; })) continue;
                for (const bool up : {true, false}) stills.push_back({k, r, up, std::to_string(k) + "_" + std::to_string(r) + (up ? "r" : "f")});
            }
        std::vector<std::pair<std::string, std::string>> quietDecks;
        for (size_t si = 0; si < slews.size() && !stills.empty(); ++si) {
            std::string d = "* " + cell + ": edges that move no output\nVVDD vdd 0 " + num(vdd) + "\n" + cards, save = ".save";
            for (const bool up : {true, false}) d += source(up ? "r" : "f", si, up, loadOf[{si, up}], t1);
            for (const Still& x : stills) {
                d += "EB" + x.id + " a" + x.id + " 0 p" + (x.up ? "r" : "f") + " 0 1\n";
                std::map<std::string, std::string> nets;
                for (size_t j = 0; j < inputs.size(); ++j) nets[inputs[j]] = j == x.k ? "a" + x.id : ((x.r >> j & 1) ? "vd" : "vs") + x.id;
                for (const auto& o : outputs) nets[o] = "z_" + lower(o) + "_" + x.id;
                d += instance(x.id, nets);
                save += " i(vd" + x.id + ") i(vg" + x.id + ")";
            }
            quietDecks.push_back({"quiet" + std::to_string(si + 1), d + save + tran(t1 + 4 * slews[si] / 0.6 + 1.0, slews[si])});
        }
        const std::vector<sim::Run> quietRuns = quietDecks.empty() ? std::vector<sim::Run>{} : runAll("edges that move no output", quietDecks);
        for (const Still& x : stills) {
            Table energy(1, std::vector<double>(slews.size(), 0));
            for (size_t si = 0; si < slews.size(); ++si) {
                const sim::Plot& tr = plotNamed(quietRuns[si], "Transient");
                energy[0][si] = 0.5 * (charge(tr, "i(vd" + x.id + ")", 0) + charge(tr, "i(vg" + x.id + ")", 0)) * vdd * 1e12;
            }
            std::map<std::string, bool> state;
            for (size_t j = 0; j < inputs.size(); ++j)
                if (j != x.k) state[inputs[j]] = x.r >> j & 1;
            noteQuiet(inputs[x.k], state, x.up, energy);
        }
    }

    // 5. The Liberty
    std::ostringstream lib_;
    lib_ << head();
    if (ref && ref->attrs.count("area")) lib_ << "    area : " << ref->attrs.at("area") << ";\n";
    QJsonArray leakageOut;
    double leaks = 0;
    for (size_t r = 0; r < rows; ++r) {
        std::string when;
        for (size_t k = 0; k < inputs.size(); ++k) when += (when.empty() ? "" : "&") + std::string((r >> k & 1) ? "" : "!") + inputs[k];
        lib_ << "    leakage_power () {\n      when : \"" << when << "\";\n      value : " << num(leakage[r]) << ";\n    }\n";
        leaks += leakage[r] / double(rows);
        leakageOut.append(QJsonObject{{"when", q(when)}, {"pw", leakage[r]}});
    }
    lib_ << "    cell_leakage_power : " << num(leaks) << ";\n";
    QJsonObject pinsOut;
    for (const auto& in : inputs) {
        const auto it = capacitance.find(in);
        if (it == capacitance.end()) throw std::runtime_error(cell + "'s input " + in + " affects no output");
        const double cap = (it->second.first + it->second.second) / 2;
        lib_ << "    pin (" << in << ") {\n      direction : input;\n" << capacitanceText(in, it->second.first, it->second.second);
        QJsonObject p{{"capacitance_pf", cap}, {"rise_capacitance_pf", it->second.first}, {"fall_capacitance_pf", it->second.second}};
        const LibGroup* theirs = nullptr;
        if (ref)
            for (const auto& g : ref->groups)
                if (g.type == "pin" && g.arg == in) theirs = &g;
        if (theirs && theirs->attrs.count("capacitance")) p["reference_pf"] = std::stod(theirs->attrs.at("capacitance"));
        lib_ << quietText(in, theirs, p) << "    }\n";
        pinsOut[q(in)] = p;
    }
    const auto table = [&](const char* name, const char* shape, const Table& t) { lib_ << tableText(name, shape, t); };
    for (const auto& o : outputs) {
        lib_ << "    pin (" << o << ") {\n      direction : output;\n      function : \"" << functionOf[o] << "\";\n      max_capacitance : "
             << num(*std::max_element(loads.begin(), loads.end())) << ";\n";
        const auto group = [&](const std::string& in, const std::string& sense, const std::string& when, const Arc& arc) {
            lib_ << "      timing () {\n        related_pin : \"" << in << "\";\n        timing_sense : " << sense << ";\n        timing_type : combinational;\n";
            if (!when.empty()) lib_ << "        when : \"" << when << "\";\n";
            for (const char* name : {"cell_rise", "rise_transition", "cell_fall", "fall_transition"}) table(name, "delay_template", arc.tables.at(name));
            lib_ << "      }\n      internal_power () {\n        related_pin : \"" << in << "\";\n";
            if (!when.empty()) lib_ << "        when : \"" << when << "\";\n";
            for (const char* name : {"rise_power", "fall_power"}) table(name, "power_template", arc.energy.at(name));
            lib_ << "      }\n";
        };
        for (const auto& in : inputs) {
            std::vector<const Arc*> states;
            for (const Arc& arc : arcs)
                if (arc.output == o && arc.input == in) states.push_back(&arc);
            if (states.empty()) continue;
            if (states.size() == 1) {
                group(in, states[0]->sense, "", *states[0]);
                continue;
            }
            // One group a state, and one for a tool that knows no state: the slowest value at each point, the mean energy
            Arc any = *states[0];
            bool oneSense = true;
            for (const Arc* arc : states) {
                std::string when;
                for (const auto& [pin, v] : arc->side) when += (when.empty() ? "" : "*") + std::string(v ? "" : "!") + pin;
                group(in, arc->sense, when, *arc);
                oneSense = oneSense && arc->sense == any.sense;
                for (auto& [name, t] : any.tables)
                    for (size_t si = 0; si < t.size(); ++si)
                        for (size_t li = 0; li < t[si].size(); ++li) t[si][li] = std::max(t[si][li], arc->tables.at(name)[si][li]);
                if (arc != states[0])
                    for (auto& [name, t] : any.energy)
                        for (size_t si = 0; si < t.size(); ++si)
                            for (size_t li = 0; li < t[si].size(); ++li) t[si][li] += arc->energy.at(name)[si][li];
            }
            for (auto& [name, t] : any.energy)
                for (auto& line : t)
                    for (double& v : line) v /= double(states.size());
            group(in, oneSense ? any.sense : "non_unate", "", any);
        }
        lib_ << "    }\n";
    }
    lib_ << "    pg_pin (" << power << ") {\n      pg_type : primary_power;\n      voltage_name : \"" << power << "\";\n    }\n    pg_pin (" << ground
         << ") {\n      pg_type : primary_ground;\n      voltage_name : \"" << ground << "\";\n    }\n  }\n}\n";
    const fs::path libFile = dir / (cell + ".lib");
    std::ofstream(libFile) << lib_.str();

    QJsonObject result{{"run", job.rec["run"]}, {"liberty", q(libFile.string())}, {"function", functions}, {"arcs", arcsOut}, {"pins", pinsOut},
                       {"netlist", extracted.empty() ? QString("spice") : q(s(a, "view"))}, {"leakage", leakageOut}, {"leakage_pw", leaks},
                       {"corner", q(cornerName)}, {"supply_v", vdd}, {"temperature_c", corner->celsius}, {"points", double(slews.size() * loads.size())}, {"simulations", simulations},
                       {"predriver", predriver.empty() ? QString("ramp") : q(predriver)},
                       {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()}};
    if (ref) {
        result["reference"] = q(reference);
        if (ref->attrs.count("cell_leakage_power")) result["reference_leakage_pw"] = std::stod(ref->attrs.at("cell_leakage_power"));
        result["worst_relative"] = worst;
    }
    std::ofstream(dir / "result.json") << QJsonDocument(result).toJson().toStdString();
    return result;
}

// A library's text with each cell's sigma tables put into its timing groups (ocv_sigma_*, what a statistical timer reads). A cell has one table an input and sense, which all of its states take
std::string withVariation(const std::string& text, const std::map<std::string, QJsonObject>& cells) {
    std::map<size_t, std::string> inserts;  // before the character there
    const auto list = [](const QJsonValue& v) {
        std::string out;
        for (const auto& x : v.toArray()) out += (out.empty() ? "" : ", ") + num(x.toDouble());
        return "\"" + out + "\"";
    };
    for (size_t at = 0; (at = text.find("cell", at)) != std::string::npos;) {
        static const std::regex head("^cell\\s*\\(\\s*\"?([A-Za-z0-9_]+)\"?\\s*\\)\\s*\\{");
        std::match_results<std::string::const_iterator> m;
        const bool word = !at || (!std::isalnum((unsigned char)text[at - 1]) && text[at - 1] != '_');
        if (!word || !std::regex_search(text.begin() + long(at), text.begin() + long(std::min(text.size(), at + 200)), m, head)) {
            at += 4;
            continue;
        }
        const auto of = cells.find(m[1]);
        LibReader r{text, at};
        const LibGroup cell = r.group();
        at = r.i;
        if (of == cells.end()) continue;
        for (const auto& pin : cell.groups)
            for (const auto& t : pin.groups) {
                if (pin.type != "pin" || t.type != "timing" || !t.attrs.count("related_pin")) continue;
                const auto is = [&](const char* k) { return t.attrs.count(k) ? t.attrs.at(k) : std::string(); };
                for (const auto& nominal : t.groups) {
                    static const std::map<std::string, std::string> names{{"cell_rise", "ocv_sigma_cell_rise"}, {"cell_fall", "ocv_sigma_cell_fall"}, {"rise_transition", "ocv_sigma_rise_transition"}, {"fall_transition", "ocv_sigma_fall_transition"}};
                    const auto name = names.find(nominal.type);
                    if (name == names.end()) continue;
                    Table most;
                    for (const auto& v : of->second["arcs"].toArray()) {
                        const QJsonObject arc = v.toObject();
                        const std::string type = is("timing_type"), sense = is("timing_sense"), ours = s(arc, "sense");
                        if (s(arc, "output") != pin.arg || s(arc, "input") != is("related_pin") || s(arc, "type") != (type.empty() ? "combinational" : type)) continue;
                        if (type.empty() || type == "combinational") {
                            if (!sense.empty() && sense != "non_unate" && ours != "non_unate" && sense != ours) continue;
                        }
                        const QJsonArray table = arc["sigma"].toObject()[q(nominal.type)].toArray();
                        if (table.isEmpty()) continue;
                        most.resize(size_t(table.size()));
                        for (int i = 0; i < table.size(); ++i) {
                            const QJsonArray row = table[i].toArray();
                            most[size_t(i)].resize(size_t(row.size()), 0);
                            for (int j = 0; j < row.size(); ++j) most[size_t(i)][size_t(j)] = std::max(most[size_t(i)][size_t(j)], row[j].toDouble());
                        }
                    }
                    if (most.empty()) continue;
                    std::string values;
                    for (const auto& row : most) {
                        std::string line;
                        for (const double v : row) line += (line.empty() ? "" : ", ") + num(v);
                        values += (values.empty() ? "" : ", ") + ("\"" + line + "\"");
                    }
                    inserts[t.end] += "  " + name->second + " (" + nominal.arg + ") {\n          sigma_type : \"early_and_late\";\n          index_1 (" + list(of->second["index_1"]) + ");\n          index_2 (" + list(of->second["index_2"]) +
                                      ");\n          values (" + values + ");\n        }\n      ";
                }
            }
    }
    std::string out;
    size_t from = 0;
    for (const auto& [at, more] : inserts) out += text.substr(from, at - from) + more, from = at;
    return out + text.substr(from);
}

// The cells of a routed netlist that have delays in a library, by name
std::set<std::string> timedCells(const fs::path& netlist, const std::map<std::string, LibGroup>& library) {
    std::ifstream in(netlist);
    if (!in) throw std::invalid_argument("no routed netlist " + netlist.string());
    std::set<std::string> out;
    std::string word;
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        if (!(words >> word)) continue;
        const auto it = library.find(word);
        if (it == library.end()) continue;
        for (const auto& pin : it->second.groups)
            for (const auto& t : pin.groups)
                for (const auto& table : t.groups)
                    if (t.type == "timing" && (table.type == "cell_rise" || table.type == "cell_fall")) out.insert(word);
    }
    return out;
}

// Each cell's variation at a corner, kept beside the workspace: made once
QJsonObject varyLibrary(Context& c, const QJsonObject& a, RunRecord& job) {
    const fs::path base = fs::absolute(fs::path(c.workspace.file()).parent_path());
    const std::string lib = s(a, "library"), corner = s(a, "corner");
    const flow::Platform& pdk = platformOf(c.workspace.library(lib));
    const fs::path kept = base / "characterization" / "variation" / (pdk.name + "_" + corner);
    fs::create_directories(kept);
    const auto read = [](const fs::path& f) {
        std::ifstream in(f);
        return QJsonDocument::fromJson(QByteArray::fromStdString(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()))).object();
    };
    QJsonArray made, without;
    const QJsonArray wanted = a["cells"].toArray();
    int simulations = 0;
    for (int k = 0; k < wanted.size(); ++k) {
        const std::string cell = wanted[k].toString().toStdString();
        if (fs::exists(kept / (cell + ".json")) && !read(kept / (cell + ".json")).contains("without")) continue;  // one refused before may be known now
        job.stage(cell + " (" + std::to_string(k + 1) + " of " + std::to_string(wanted.size()) + ")");
        RunRecord one = job;
        one.dir = job.dir / cell;
        fs::create_directories(one.dir);
        QJsonObject found;
        try {
            found = characterize(c, QJsonObject{{"library", q(lib)}, {"cell", q(cell)}, {"corner", q(corner)}, {"variation", true}}, one);
        } catch (const std::invalid_argument& e) {  // a kind of cell this does not know
            found = {{"cell", q(cell)}, {"without", e.what()}};
        }
        simulations += found["simulations"].toInt();
        std::ofstream(kept / (cell + ".json.tmp")) << QJsonDocument(found).toJson(QJsonDocument::Compact).toStdString();
        fs::rename(kept / (cell + ".json.tmp"), kept / (cell + ".json"));
        std::error_code ec;
        fs::remove_all(one.dir, ec);
        made.append(q(cell));
    }
    // the platform's library with all that is known of it
    std::map<std::string, QJsonObject> cells;
    for (const auto& e : fs::directory_iterator(kept)) {
        if (e.path().extension() != ".json") continue;
        const QJsonObject one = read(e.path());
        if (one.contains("without")) without.append(QJsonObject{{"cell", one["cell"]}, {"why", one["without"]}});
        else cells[s(one, "cell")] = one;
    }
    const RtlFlowTools tools = RtlFlowTools::detect();
    const std::string file = flow::platformFile(pdk, tools.flowDir, flow::libertyFor(pdk, corner).front());
    std::ofstream(kept / "cells.lib") << withVariation(flow::libertyText(file), cells);
    QJsonArray names;
    for (const auto& [name, one] : cells) names.append(q(name));
    return {{"library", q((kept / "cells.lib").string())}, {"platform", q(pdk.name)}, {"corner", q(corner)}, {"made", made}, {"cells", names}, {"without", without}, {"simulations", simulations}};
}

}  // namespace

std::pair<std::string, QJsonArray> variedLibrary(Context& c, const flow::Platform& pdk, const std::string& corner, const std::string& netlist) {
    const fs::path kept = fs::absolute(fs::path(c.workspace.file()).parent_path()) / "characterization" / "variation" / (pdk.name + "_" + corner);
    const RtlFlowTools tools = RtlFlowTools::detect();
    std::string missing;
    QJsonArray without;
    for (const auto& cell : timedCells(netlist, flow::libertyCells({flow::platformFile(pdk, tools.flowDir, flow::libertyFor(pdk, corner).front())}))) {
        std::ifstream in(kept / (cell + ".json"));
        const QJsonObject one = QJsonDocument::fromJson(QByteArray::fromStdString(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()))).object();
        if (one.isEmpty()) missing += " " + cell;
        else if (one.contains("without")) without.append(q(cell));
    }
    if (!missing.empty() || !fs::exists(kept / "cells.lib")) throw std::invalid_argument("the variation of these cells is not known at " + corner + ":" + missing.substr(0, 300) + ". Run lib_variation on this run first");
    return {(kept / "cells.lib").string(), without};
}

void addCharCommands(Registry& r) {
    r.add({"lib_variation",
           "On-chip variation, for timing that knows it (timing_analyze's variation): how far each cell's delays and output transitions spread by the mismatch of its own transistors (Liberate LVF's job). Each random number the "
           "process's mismatch models draw for the cell is moved by one sigma in a TreeSPICE run of its own, and the moves add as squares. Kept per cell and corner, so each is done once, and put into the platform's own Liberty as "
           "ocv_sigma tables. For the cells a run uses, or those named.",
           object({}, {{"flow_run", param("string", "an implementation run, <design>/run.N: every cell in it that has a delay")}, {"cells", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}, {"description", "or these cells"}}},
                       {"library", param("string", "the cells' library (default sg13g2_stdcell; pdk_install_cells)")}, {"corner", param("string", "slow, typ (the default) or fast")},
                       {"wait", param("boolean", "wait for the result (default true); false starts it in the background (jobs_list, job_stop)")}}),
           [](Context& c, const QJsonObject& given) {
               QJsonObject a = given;
               if (!a.contains("library")) a["library"] = "sg13g2_stdcell";
               if (!a.contains("corner")) a["corner"] = "typ";
               if (a.contains("flow_run") == a.contains("cells")) throw std::invalid_argument("give flow_run, or cells");
               const fs::path base = fs::absolute(fs::path(c.workspace.file()).parent_path());
               const flow::Platform& pdk = platformOf(c.workspace.library(s(a, "library")));
               const RtlFlowTools tools = RtlFlowTools::detect();
               if (tools.flowDir.empty()) throw std::runtime_error("the platform's Liberty is needed: " + tools.missing());
               const auto known = flow::libertyCells({flow::platformFile(pdk, tools.flowDir, flow::libertyFor(pdk, s(a, "corner")).front())});
               if (a.contains("flow_run")) {
                   static const std::regex name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
                   if (!std::regex_match(s(a, "flow_run"), name)) throw std::invalid_argument("an implementation run is named <design>/run.N");
                   const fs::path results = base / "implementation" / s(a, "flow_run") / "results" / pdk.name;
                   const std::string design = s(a, "flow_run").substr(0, s(a, "flow_run").find('/'));
                   QJsonArray cells;
                   for (const auto& cell : timedCells(results / design / "base" / "6_final.v", known)) cells.append(q(cell));
                   a["cells"] = cells;
               }
               for (const auto& v : a["cells"].toArray())
                   if (!known.count(v.toString().toStdString())) throw std::invalid_argument(pdk.name + "'s Liberty has no cell " + v.toString().toStdString());
               if (a["cells"].toArray().isEmpty()) throw std::invalid_argument("no cell to do");
               const auto [dir, n] = numberedDirectory(base / "characterization" / "variation", "run.");
               RunRecord job{dir, "characterize.log", QJsonObject{{"run", "variation/run." + QString::number(n)}, {"kind", "variation"}, {"library", a["library"]}, {"cell", a.contains("flow_run") ? "the cells of " + a["flow_run"].toString() : QString::number(a["cells"].toArray().size()) + " cells"},
                                                                  {"state", "running"}, {"stage", "starting"}, {"pid", QCoreApplication::applicationPid()}, {"started", RunRecord::now()}}};
               job.write();
               const auto work = [](Context& c, const QJsonObject& a, RunRecord& job) {
                   try {
                       const QJsonObject result = varyLibrary(c, a, job);
                       for (auto it = result.begin(); it != result.end(); ++it) if (it.key() != "library") job.rec[it.key()] = it.value();
                       job.finish("done");
                       return result;
                   } catch (const std::exception& e) {
                       job.finish(job.stopped() ? "stopped" : "failed", job.stopped() ? "" : e.what());
                       throw;
                   }
               };
               if (a["wait"].toBool(true)) return QJsonValue(work(c, a, job));
               if (!c.jobs) c.jobs = std::make_shared<sim::Jobs>();
               c.jobs->start(job.dir.string(), [work, a, job, file = c.workspace.file(), simulator = c.simulator](const std::atomic<bool>& cancel) mutable {
                   job.cancel = &cancel;
                   try {
                       oadb::Workspace own = oadb::Workspace::load(file);
                       Context mine{own, simulator};
                       work(mine, a, job);
                   } catch (const std::exception& e) {
                       if (job.rec["state"] == "running") job.finish("failed", e.what());
                   }
               });
               return QJsonValue(job.rec);
           },
           true});
    r.add({"lib_characterize",
           "Characterizes a standard cell on TreeSPICE (Liberate's job): a gate's function from a DC truth table, or a flip-flop's, latch's or clock gate's setup, hold, recovery, removal and shortest pulses; "
           "then its power and each timing arc's "
           "delay and output transition over input transitions and output loads, as an NLDM Liberty file. The indices are the reference "
           "Liberty's for the cell (the platform's at the corner, by default), and every value is compared with it. Returns the file, the "
           "function, the arcs with their tables and their differences from the reference, and the pins' capacitance.",
           object({{"library", param("string", "the cell's library (pdk_install_cells)")}, {"cell", param("string", "a gate, flip-flop (scan too), latch or clock gate with a spice property")}},
                  {{"view", param("string", "an extracted view of the cell (verify_extract) to characterize as laid out, with its diffusions and wiring; default the cell's own netlist, "
                                             "which counts every transistor's diffusions whole")},
                   {"wiring", param("boolean", "with view: its wiring capacitance too (default true)")},
                   {"corner", param("string", "the platform's transistor-level corner (slow, typ, fast); default typ")},
                   {"reference", param("string", "a Liberty file to take the indices from and compare with (default: the platform's at the corner)")},
                   {"slews", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "number"}}}, {"description", "input transitions, ns (20-80 %), instead of the reference's"}}},
                   {"loads", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "number"}}}, {"description", "output loads, pF, instead of the reference's"}}},
                   {"predriver", param("string", "the inverter of the library that drives inputs, as characterization tools do (default its *inv_4); ramp: a linear ramp")},
                   {"timeout_s", param("integer", "per simulation (default 600)")},
                   {"wait", param("boolean", "wait for the result (default true); false starts it in the background (jobs_list, lib_characterize_result, job_stop)")}}),
           [](Context& c, const QJsonObject& a) {
               const std::string lib = s(a, "library"), cell = s(a, "cell");
               oadb::Library& l = c.workspace.library(lib);
               if (!l.cellProp(cell, "spice")) throw std::invalid_argument(lib + "/" + cell + " has no spice property: nothing to simulate");
               platformOf(l);
               const auto [dir, n] = numberedDirectory(fs::absolute(fs::path(c.workspace.file()).parent_path()) / "characterization" / (lib + "_" + cell), "run.");
               const std::string run = "run." + std::to_string(n);
               RunRecord job{dir, "characterize.log", QJsonObject{{"run", q(lib + "_" + cell + "/" + run)}, {"library", q(lib)}, {"cell", q(cell)}, {"state", "running"}, {"stage", "starting"},
                                                  {"pid", QCoreApplication::applicationPid()}, {"started", RunRecord::now()}}};
               job.write();
               const auto work = [](Context& c, const QJsonObject& a, RunRecord& job) {
                   try {
                       const QJsonObject result = characterize(c, a, job);
                       job.rec["worst_relative"] = result["worst_relative"];
                       job.finish("done");
                       return result;
                   } catch (const std::exception& e) {
                       const bool stopped = job.cancel && *job.cancel;
                       job.finish(stopped ? "stopped" : "failed", stopped ? "" : e.what());
                       throw;
                   }
               };
               if (a["wait"].toBool(true)) return QJsonValue(work(c, a, job));
               if (!c.jobs) c.jobs = std::make_shared<sim::Jobs>();
               // its own connection to the database: a session's is the caller's thread's
               c.jobs->start(job.dir.string(), [work, a, job, file = c.workspace.file(), simulator = c.simulator](const std::atomic<bool>& cancel) mutable {
                   job.cancel = &cancel;
                   try {
                       oadb::Workspace own = oadb::Workspace::load(file);
                       Context mine{own, simulator};
                       work(mine, a, job);
                   } catch (const std::exception& e) {
                       if (job.rec["state"] == "running") job.finish("failed", e.what());  // else its record says why
                   }
               });
               return QJsonValue(job.rec);
           },
           true});
    r.add({"lib_characterize_result", "A characterization run's result, as lib_characterize returned it when it finished; an error says why there is none (still running, failed).",
           object({{"run", param("string", "<library>_<cell>/run.N, as lib_characterize and jobs_list name it")}}),
           [](Context& c, const QJsonObject& a) {
               static const std::regex name("^[A-Za-z0-9_.]+/run\\.[0-9]+$");
               const std::string run = s(a, "run");
               if (!std::regex_match(run, name) || run.find("..") != std::string::npos) throw std::invalid_argument("a characterization run is named <library>_<cell>/run.N");
               const fs::path dir = fs::absolute(fs::path(c.workspace.file()).parent_path()) / "characterization" / run;
               const auto read = [&](const char* file) {
                   std::ifstream in(dir / file);
                   return QJsonDocument::fromJson(QByteArray::fromStdString(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()))).object();
               };
               const QJsonObject rec = read("run.json");
               if (rec.isEmpty()) throw std::invalid_argument("no characterization run " + run);
               if (rec["state"] != "done") throw std::invalid_argument(run + " is " + rec["state"].toString().toStdString() + (rec.contains("error") ? ": " + rec["error"].toString().toStdString() : ""));
               return QJsonValue(read("result.json"));
           },
           true});
}

}  // namespace cmd
