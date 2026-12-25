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
// ponytail: gates and simple flip-flops (no scan, no latches), NLDM only (no CCS, no LVF), no minimum pulse width, no flip-flop leakage, no
// energy for an input edge that moves no output; a function written as a sum of minterms (correct, not minimal).
#include "cmd/registry.h"
#include "flow/rtl_flow.h"
#include "sim/netlist.h"
#include "sim/run.h"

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
#include <optional>
#include <sstream>

namespace cmd {

namespace {

namespace fs = std::filesystem;
using acutesim::compute::orchestration::RtlFlowTools;

std::string s(const QJsonObject& a, const char* k) { return a[k].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }
std::string num(double v) {
    std::ostringstream o;
    o.precision(6);
    o << v;
    return o.str();
}

// ── A Liberty file, read as nested groups: enough to find a cell's pins and timing tables ───────────────────────────────
struct LibGroup {
    std::string type, arg;
    std::map<std::string, std::string> attrs;     // simple attributes, quotes removed
    std::map<std::string, std::string> complex;  // index_1 (...), values (...): the text between the parentheses
    std::vector<LibGroup> groups;
};

struct LibReader {
    const std::string& t;
    size_t i = 0;
    void space() {
        for (;;) {
            while (i < t.size() && (std::isspace((unsigned char)t[i]) || (t[i] == '\\' && i + 1 < t.size() && (t[i + 1] == '\n' || t[i + 1] == '\r')))) ++i;
            if (t.compare(i, 2, "/*") == 0) {
                const size_t e = t.find("*/", i + 2);
                i = e == std::string::npos ? t.size() : e + 2;
            } else if (t.compare(i, 2, "//") == 0) {
                while (i < t.size() && t[i] != '\n') ++i;
            } else {
                return;
            }
        }
    }
    std::string word() {
        space();
        const size_t b = i;
        while (i < t.size() && (std::isalnum((unsigned char)t[i]) || t[i] == '_' || t[i] == '.' || t[i] == '-' || t[i] == '!')) ++i;
        return t.substr(b, i - b);
    }
    std::string until(char end) {  // up to an unquoted end, which is consumed
        std::string out;
        bool quoted = false;
        for (; i < t.size(); ++i) {
            if (t[i] == '"') quoted = !quoted;
            else if (!quoted && t[i] == end) return ++i, out;
            if (t[i] == '\\' && i + 1 < t.size() && (t[i + 1] == '\n' || t[i + 1] == '\r')) continue;
            out += t[i];
        }
        throw std::runtime_error("Liberty: unterminated, expected '" + std::string(1, end) + "'");
    }
    static std::string unquote(std::string v) {
        v.erase(0, v.find_first_not_of(" \t\r\n"));
        v.erase(v.find_last_not_of(" \t\r\n") + 1);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        return v;
    }
    LibGroup group() {  // at "type (arg) {"
        LibGroup g;
        g.type = word();
        space();
        if (i >= t.size() || t[i] != '(') throw std::runtime_error("Liberty: expected ( after " + g.type);
        ++i;
        g.arg = unquote(until(')'));
        space();
        if (i >= t.size() || t[i] != '{') throw std::runtime_error("Liberty: expected { after " + g.type + " (" + g.arg + ")");
        ++i;
        for (;;) {
            space();
            if (i >= t.size()) throw std::runtime_error("Liberty: group " + g.type + " (" + g.arg + ") is not closed");
            if (t[i] == '}') return ++i, g;
            const size_t at = i;
            const std::string name = word();
            if (name.empty()) throw std::runtime_error("Liberty: unexpected '" + std::string(1, t[i]) + "' in " + g.type + " (" + g.arg + ")");
            space();
            if (t[i] == ':') {
                ++i;
                g.attrs[name] = unquote(until(';'));
            } else if (t[i] == '(') {
                ++i;
                const std::string args = until(')');
                space();
                if (i < t.size() && t[i] == '{') {
                    i = at;
                    g.groups.push_back(group());
                } else {
                    if (i < t.size() && t[i] == ';') ++i;
                    g.complex[name] = args;
                }
            } else {
                throw std::runtime_error("Liberty: expected : or ( after " + name);
            }
        }
    }
};

std::vector<double> numbers(const std::string& text) {
    std::vector<double> out;
    std::string cleaned = text;
    for (char& ch : cleaned)
        if (ch == '"' || ch == ',' || ch == '\\') ch = ' ';
    std::istringstream in(cleaned);
    for (double v; in >> v;) out.push_back(v);
    return out;
}

// The cell's group in a Liberty file, or nothing when it has no such cell
std::optional<LibGroup> libertyCell(const std::string& file, const std::string& cell) {
    std::ifstream in(file);
    if (!in) throw std::invalid_argument("cannot read Liberty " + file);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::smatch m;
    if (!std::regex_search(text, m, std::regex("\\bcell\\s*\\(\\s*\"?" + cell + "\"?\\s*\\)\\s*\\{"))) return std::nullopt;
    LibReader r{text, size_t(m.position(0))};
    return r.group();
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

// Whether a `when` that is a product of literals (A1 * !A2, with & or * and any brackets) holds in a state; one with a sum never does here
bool holds(const std::string& when, const std::map<std::string, bool>& state) {
    if (when.find_first_of("+|^") != std::string::npos) return false;
    static const std::regex literal("(!?)\\s*([A-Za-z_][A-Za-z0-9_]*)");
    for (std::sregex_iterator it(when.begin(), when.end(), literal), end; it != end; ++it) {
        const auto at = state.find((*it)[2]);
        if (at == state.end() || at->second == ((*it)[1].length() > 0)) return false;
    }
    return true;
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
// crosses zero (a setup time): those callers read the absolute one.
QJsonObject compared(const LibGroup* match, const Tables& all, const std::vector<double>& xs, const std::vector<double>& ys, const char* unit, double* worstOf) {
    QJsonObject compare;
    for (const auto& [name, t] : all) {
        const LibGroup* theirs = nullptr;
        if (match)
            for (const auto& g : match->groups)
                if (g.type == name) theirs = &g;
        if (!theirs || !theirs->complex.count("values") || !theirs->complex.count("index_1") || !theirs->complex.count("index_2")) {
            compare[q(name)] = "the reference has no " + q(name) + " table for this arc";
            continue;
        }
        if (numbers(theirs->complex.at("index_1")) != xs || numbers(theirs->complex.at("index_2")) != ys) {
            compare[q(name)] = "the reference's indices differ: not compared";
            continue;
        }
        const std::vector<double> values = numbers(theirs->complex.at("values"));
        if (values.size() != xs.size() * ys.size()) throw std::runtime_error("the reference's " + name + " has " + std::to_string(values.size()) + " values");
        double maxRel = 0, maxAbs = 0, sumRel = 0, sumAbs = 0;
        QJsonObject at;
        for (size_t i = 0; i < xs.size(); ++i)
            for (size_t j = 0; j < ys.size(); ++j) {
                const double ours = t[i][j], other = values[i * ys.size() + j], rel = std::abs(ours - other) / std::abs(other);
                sumRel += rel;
                sumAbs += std::abs(ours - other);
                maxAbs = std::max(maxAbs, std::abs(ours - other));
                if (rel > maxRel) {
                    maxRel = rel;
                    at = QJsonObject{{"index_1", xs[i]}, {"index_2", ys[j]}, {QString("ours_") + unit, ours}, {QString("reference_") + unit, other}};
                }
            }
        if (worstOf) *worstOf = std::max(*worstOf, maxRel);
        const double n = double(xs.size() * ys.size());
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

}  // namespace

void addCharCommands(Registry& r) {
    r.add({"lib_characterize",
           "Characterizes a standard cell on TreeSPICE (Liberate's job): a gate's function from a DC truth table, or a flip-flop's setup, hold, recovery and removal; "
           "then its power and each timing arc's "
           "delay and output transition over input transitions and output loads, as an NLDM Liberty file. The indices are the reference "
           "Liberty's for the cell (the platform's at the corner, by default), and every value is compared with it. Returns the file, the "
           "function, the arcs with their tables and their differences from the reference, and the pins' capacitance.",
           object({{"library", param("string", "the cell's library (pdk_install_cells)")}, {"cell", param("string", "a gate, or a flip-flop without scan, with a spice property")}},
                  {{"view", param("string", "an extracted view of the cell (verify_extract) to characterize as laid out, with its diffusions and wiring; default the cell's own netlist, "
                                             "which counts every transistor's diffusions whole")},
                   {"wiring", param("boolean", "with view: its wiring capacitance too (default true)")},
                   {"corner", param("string", "the platform's transistor-level corner (slow, typ, fast); default typ")},
                   {"reference", param("string", "a Liberty file to take the indices from and compare with (default: the platform's at the corner)")},
                   {"slews", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "number"}}}, {"description", "input transitions, ns (20-80 %), instead of the reference's"}}},
                   {"loads", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "number"}}}, {"description", "output loads, pF, instead of the reference's"}}},
                   {"predriver", param("string", "the inverter of the library that drives inputs, as characterization tools do (default its *inv_4); ramp: a linear ramp")},
                   {"timeout_s", param("integer", "per simulation (default 600)")}}),
           [](Context& c, const QJsonObject& a) {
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
               if (ref)
                   for (const auto& g : ref->groups) {
                       if (g.type == "ff") flop = &g;
                       if (g.type == "latch" || g.type == "statetable") throw std::invalid_argument(cell + " has a " + g.type + " in its Liberty: only combinational cells and flip-flops are characterized yet");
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

               fs::path dir = fs::absolute(fs::path(c.workspace.file()).parent_path()) / "characterization" / (lib + "_" + cell);
               fs::create_directories(dir);
               int n = 0;
               while (!fs::create_directory(dir / ("run." + std::to_string(++n)))) {}
               dir /= "run." + std::to_string(n);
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
                       return sim::simulate(c.simulator, d.string(), calDeck(cs), timeout, nullptr, 1);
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
               const auto runAll = [&](const std::vector<std::pair<std::string, std::string>>& decks) {
                   std::vector<std::packaged_task<sim::Run()>> tasks;
                   std::vector<std::future<sim::Run>> pending;
                   for (const auto& [name, text] : decks) {
                       const fs::path d = dir / name;
                       fs::create_directories(d);
                       tasks.emplace_back([simulator = c.simulator, d = d.string(), text = text, timeout] { return sim::simulate(simulator, d, text, timeout, nullptr, 1); });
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
                                                                        row(constraintSlews) + ");\n    index_2 (" + row(constraintSlews) + ");\n  }\n")
                        << "  power_lut_template (power_template) {\n    variable_1 : input_transition_time;\n    variable_2 : total_output_net_capacitance;\n    index_1 ("
                        << row(slews) << ");\n    index_2 (" << row(loads) << ");\n  }\n  cell (" << cell << ") {\n";
                   return lib_.str();
               };
               const auto tableText = [&](const char* name, const char* shape, const Table& t) {
                   std::string out = std::string("        ") + name + " (" + shape + ") {\n          values ( \\\n";
                   for (size_t si = 0; si < t.size(); ++si) out += "            " + row(t[si]) + (si + 1 < t.size() ? ", \\\n" : " \\\n");
                   return out + "          );\n        }\n";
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

               // A flip-flop, by its Liberty's ff group: one clock, a data pin, an optional clear and preset
               if (flop) {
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
                           throw std::invalid_argument(cell + "'s " + attr + " is " + text + ": a flip-flop of one clock, one data pin and an optional clear and preset is characterized yet, not a scan one");
                       p.name = m[2];
                       p.high = m[1].length() == 0;
                       return p;
                   };
                   const Pin clock = literal("clocked_on"), data = literal("next_state"), clear = literal("clear"), preset = literal("preset");
                   if (clock.name.empty() || data.name.empty()) throw std::invalid_argument(cell + "'s ff group has no clocked_on or next_state");
                   for (const auto& in : inputs)
                       if (in != clock.name && in != data.name && in != clear.name && in != preset.name) throw std::invalid_argument(cell + "'s input " + in + " is in none of its ff group's clock, data, clear and preset");
                   std::map<std::string, bool> inverted;  // output -> it shows the inverse of the state
                   const std::string stateNames = flop->arg;
                   for (const auto& o : outputs) {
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
                   // a clock pin with its storing pulse, and after it rest (or, `active`, its other level from 2 ns) or the edge at node p<edge>
                   const auto clockDrive = [&](const std::string& id, const std::string& edge, bool active = false) {
                       const double sign = clock.high ? on : -on, rest = clock.high ? 0 : on;
                       const std::string from = edge.empty() ? "VR" + id + " r" + id + " 0 " + pwl({{0, rest}, {2.0, rest}, {2.0 + ramp, active ? on - rest : rest}}) + "\n" : "ER" + id + " r" + id + " 0 p" + edge + " 0 1\n";
                       return from + "VK" + id + " k" + id + " r" + id + " " + pwl({{0, 0}, {0.5, 0}, {0.5 + ramp, sign}, {1.0, sign}, {1.0 + ramp, 0}}) + "\n";
                   };
                   const auto cellAt = [&](const std::string& id, std::map<std::string, std::string> nets, const std::string& loaded, double load) {
                       for (const Pin* p : {&clear, &preset})
                           if (!p->name.empty() && !nets.count(p->name)) nets[p->name] = tie(!p->high, id);  // inactive
                       for (const auto& o : outputs) nets[o] = "y" + id + "_" + lower(o);
                       return instance(id, nets) + (load > 0 ? "CL" + id + " y" + id + "_" + lower(loaded) + " 0 " + num(load) + "p\n" : "");
                   };
                   const auto opening = [&](const std::string& what) { return "* " + cell + ": " + what + "\nVVDD vdd 0 " + num(vdd) + "\n" + cards; };
                   const auto charge = [](const sim::Plot& tr, const std::string& name, double from) {
                       const auto &time = vec(tr, "time"), &i = vec(tr, name);
                       double sum = 0;
                       for (size_t n = 1; n < time.size(); ++n)
                           if (time[n - 1].real() >= from) sum += 0.5 * (i[n].real() + i[n - 1].real()) * (time[n].real() - time[n - 1].real());
                       return sum;
                   };

                   // The other outputs are unloaded. (IHP's two-output flip-flops were measured with every output loaded and one load's CV^2/2 taken out, so
                   // their energies hold the other output's too, which a power tool then counts again.)
                   // The arcs: the clock to each output, both ways; clear and preset to each output, the way they force it. A deck a transition.
                   struct FlopArc {
                       std::string output, input, type, sense;  // timing_type: rising_edge, falling_edge, clear, preset
                       bool rises[2];                           // which ways the output goes
                       Tables tables, energy;
                       const Pin* force = nullptr;              // clear or preset; null: the clock's
                       bool forced = false;                     // the state it forces
                   };
                   std::vector<FlopArc> flopArcs;
                   for (const auto& o : outputs) {
                       flopArcs.push_back({o, clock.name, clock.high ? "rising_edge" : "falling_edge", "non_unate", {true, true}, {}, {}});
                       for (const auto& [pin, state] : {std::pair{&clear, false}, {&preset, true}}) {
                           if (pin->name.empty()) continue;
                           const bool up = state != inverted[o];  // the output's way
                           flopArcs.push_back({o, pin->name, up ? "preset" : "clear", up == pin->high ? "positive_unate" : "negative_unate", {!up, up}, {}, {}, pin, state});
                       }
                   }
                   std::vector<std::pair<std::string, std::string>> decks;
                   const double tEdge = 2.0 + 15 * *std::max_element(loads.begin(), loads.end());  // the stored value has reached the heaviest load's output (15 ns a pF: ten time constants of a unit cell)
                   for (size_t k = 0; k < flopArcs.size(); ++k)
                       for (size_t si = 0; si < slews.size(); ++si) {
                           const FlopArc& arc = flopArcs[k];
                           const bool edgeUp = arc.force ? arc.force->high : clock.high;
                           std::string d = opening(arc.input + " to " + arc.output) + source("e", si, edgeUp, loadOf[{si, edgeUp}], tEdge), save = ".save";
                           for (const bool up : {false, true}) {
                               if (!arc.rises[up]) continue;
                               for (size_t n = 0; n < loads.size() * (arc.force ? 2 : 1); ++n) {  // a clear or preset with the clock at either level
                                   const size_t li = n % loads.size();
                                   const std::string id = std::string(up ? "r" : "f") + std::to_string(n);
                                   // the state it takes, and so the data: the other value stored first
                                   const bool to = (up != inverted[arc.output]) == data.high;
                                   std::map<std::string, std::string> nets{{clock.name, "k" + id}, {data.name, "d" + id}};
                                   if (arc.force) {
                                       const bool other = !arc.forced == data.high;
                                       d += clockDrive(id, "", n >= loads.size()) + "VDATA" + id + " d" + id + " 0 " + num(other ? on : 0) + "\nEB" + id + " b" + id + " 0 pe 0 1\nVIN" + id + " b" + id + " a" + id + " 0\n";
                                       nets[arc.force->name] = "a" + id;
                                   } else {
                                       d += clockDrive(id, "e") + "VDATA" + id + " d" + id + " 0 " + pwl({{0, to ? 0 : on}, {tReady, to ? 0 : on}, {tReady + ramp, to ? on : 0}}) + "\n";
                                   }
                                   d += cellAt(id, nets, arc.output, loads[li]);
                                   save += " v(y" + id + "_" + lower(arc.output) + ") i(vd" + id + ") i(vg" + id + ")";
                               }
                           }
                           decks.push_back({"flop" + std::to_string(k + 1) + "_" + std::to_string(si + 1), d + save + " v(pe)" + tran(tEdge + 3 * slews[si] / 0.6 + 6.0, slews[si])});
                       }
                   const std::vector<sim::Run> runs = runAll(decks);
                   double worst = 0;
                   QJsonArray arcsOut;
                   for (size_t k = 0; k < flopArcs.size(); ++k) {
                       FlopArc& arc = flopArcs[k];
                       const bool edgeUp = arc.force ? arc.force->high : clock.high;
                       for (const bool up : {false, true}) {
                           if (!arc.rises[up]) continue;
                           for (const char* t : {up ? "cell_rise" : "cell_fall", up ? "rise_transition" : "fall_transition"}) arc.tables[t].assign(slews.size(), std::vector<double>(loads.size(), 0));
                           arc.energy[up ? "rise_power" : "fall_power"].assign(slews.size(), std::vector<double>(loads.size(), 0));
                       }
                       for (size_t si = 0; si < slews.size(); ++si) {
                           const sim::Run& run = runs[k * slews.size() + si];
                           const sim::Plot& tr = plotNamed(run, "Transient");
                           const auto& time = vec(tr, "time");
                           const double from = tEdge * 1e-9, tin = Wave{&time, &vec(tr, "v(pe)")}.cross(vdd / 2, edgeUp, from);
                           for (const bool up : {false, true}) {
                               if (!arc.rises[up]) continue;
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
                       const auto theirs = [&](const char* group) -> const LibGroup* {
                           for (const auto& pin : ref->groups)
                               if (pin.type == "pin" && pin.arg == arc.output)
                                   for (const auto& t : pin.groups)
                                       if (t.type == group && !t.attrs.count("when") && t.attrs.count("related_pin") && t.attrs.at("related_pin") == arc.input) return &t;
                           return nullptr;
                       };
                       arcsOut.append(QJsonObject{{"output", q(arc.output)}, {"input", q(arc.input)}, {"type", q(arc.type)}, {"sense", q(arc.sense)}, {"tables", jsonOf(arc.tables)}, {"power", jsonOf(arc.energy)},
                                                  {"compare", compared(theirs("timing"), arc.tables, slews, loads, "ns", &worst)}, {"power_compare", compared(theirs("internal_power"), arc.energy, slews, loads, "pj", nullptr)}});
                   }

                   // The constraints. Setup and recovery: how long before the clock a pin must be there; hold and removal: how long after it must stay.
                   // The limit is the closest offset at which the state is still right and the clock-to-output delay at most 10 % longer than with the
                   // pin far away: the usual limit, and at IHP's own hold times this flip-flop is 8 to 15 % slower. Found by a comb of offsets, narrowed between the last failing and the first passing.
                   struct Search {
                       std::string pin, type;         // timing_type
                       bool up, before;               // the pin's edge; its offset is ahead of the clock's
                       const Pin* force;              // recovery and removal: the clear or preset released
                       bool forced;
                       size_t i, j;                   // its place in the table
                       double lowest, highest;  // the bracket: lowest fails (or is the window's end), highest passes
                       std::vector<double> offsets;
                       double limit = std::nan("");
                   };
                   const std::string way = clock.high ? "_rising" : "_falling";
                   std::vector<Search> searches;
                   for (size_t i = 0; i < constraintSlews.size(); ++i)
                       for (size_t j = 0; j < constraintSlews.size(); ++j) {
                           const double window = 0.2 + 0.4 * (constraintSlews[i] + constraintSlews[j]);
                           for (const bool up : {true, false}) {
                               searches.push_back({data.name, "setup" + way, up, true, nullptr, false, i, j, -window, window, {}});
                               searches.push_back({data.name, "hold" + way, up, false, nullptr, false, i, j, -window, window, {}});
                           }
                           for (const auto& [pin, state] : {std::pair{&clear, false}, {&preset, true}}) {
                               if (pin->name.empty()) continue;
                               searches.push_back({pin->name, "recovery" + way, !pin->high, true, pin, state, i, j, -window, window, {}});
                               searches.push_back({pin->name, "removal" + way, !pin->high, false, pin, state, i, j, -window, window, {}});
                           }
                       }
                   const std::string watched = outputs.front();
                   constexpr int kComb = 8;
                   for (int pass = 0; pass < 6; ++pass) {
                       std::vector<std::pair<std::string, std::string>> combs;
                       std::vector<size_t> which;
                       for (size_t n = 0; n < searches.size(); ++n) {
                           Search& f = searches[n];
                           const double ds = constraintSlews[f.i], cs = constraintSlews[f.j], done = std::max(0.001, 0.002 * (ds + cs));
                           if (pass && f.highest - f.lowest <= done) continue;
                           f.offsets.clear();
                           for (int k = pass ? 1 : 0; k <= kComb; ++k) f.offsets.push_back(f.lowest + (f.highest - f.lowest) * k / kComb);
                           const double far = 0.4 + 0.4 * (ds + cs) + 0.3;
                           f.offsets.push_back(far);  // the pin out of the way: the delay the others are held against
                           const size_t de = edgeOf(ds), ce = edgeOf(cs);
                           const double tClock = tReady + ramp + far + lagOf[{de, f.up}] + lagOf[{ce, clock.high}] + 0.05;  // its 50 %
                           std::string d = opening(f.type + " of " + f.pin) + source("ck", ce, clock.high, loadOf[{ce, clock.high}], tClock - lagOf[{ce, clock.high}]), save = ".save v(pck)";
                           for (size_t k = 0; k < f.offsets.size(); ++k) {
                               const std::string id = "o" + std::to_string(k);
                               const double at = tClock + (f.before ? -f.offsets[k] : f.offsets[k]);
                               d += source(id, de, f.up, loadOf[{de, f.up}], at - lagOf[{de, f.up}]) + clockDrive(id, "ck");
                               std::map<std::string, std::string> nets{{clock.name, "k" + id}};
                               if (f.force) {
                                   // held forced from the start, released near the clock, the data asking for the other state
                                   d += "EB" + id + " a" + id + " 0 p" + id + " 0 1\n";
                                   nets[f.force->name] = "a" + id;
                                   nets[data.name] = tie(!f.forced == data.high, id);
                               } else {
                                   // setup: the old value stored, the new one arriving. hold: the captured value set after the other was stored, and leaving
                                   const double pre = f.before ? 0 : f.up ? on : -on;
                                   d += "EB" + id + " b" + id + " 0 p" + id + " 0 1\nVPRE" + id + " a" + id + " b" + id + " " + pwl({{0, pre}, {tReady, pre}, {tReady + ramp, 0}}) + "\n";
                                   nets[data.name] = "a" + id;
                               }
                               d += cellAt(id, nets, watched, loads.front());
                               save += " v(y" + id + "_" + lower(watched) + ")";
                           }
                           combs.push_back({"constraint" + std::to_string(n + 1) + "." + std::to_string(pass + 1), d + save + tran(tClock + cs / 0.6 + 1.5 + (f.before ? 0 : 0.5 * ds), std::min(ds, cs))});
                           which.push_back(n);
                       }
                       if (combs.empty()) break;
                       const std::vector<sim::Run> found = runAll(combs);
                       for (size_t c = 0; c < found.size(); ++c) {
                           Search& f = searches[which[c]];
                           const sim::Plot& tr = plotNamed(found[c], "Transient");
                           const auto& time = vec(tr, "time");
                           const double clk = Wave{&time, &vec(tr, "v(pck)")}.cross(vdd / 2, clock.high, tReady * 1e-9);
                           // the state it must end in, as the watched output shows it
                           const bool state = f.force ? (f.before ? !f.forced : f.forced) : (f.before ? f.up : !f.up) == data.high, shown = state != inverted[watched];
                           const auto delay = [&](size_t k) {  // NaN: the wrong state
                               const Wave out{&time, &vec(tr, "v(yo" + std::to_string(k) + "_" + lower(watched) + ")")};
                               if (std::abs(out.v->back().real() - (shown ? vdd : 0)) > 0.1 * vdd) return std::nan("");
                               if (f.force && !f.before) return std::isnan(out.cross(vdd / 2, !shown, clk)) ? 0.0 : std::nan("");  // removal: it never leaves
                               return out.cross(vdd / 2, shown, clk - 1e-9) - clk;
                           };
                           const size_t last = f.offsets.size() - 1;
                           const double base = delay(last);
                           if (std::isnan(base)) throw std::runtime_error(cell + ": " + f.type + " of " + f.pin + ": wrong state even with the pin far from the clock (" + found[c].dir + ")");
                           // the closest offset from which every wider one passes; after the first comb its far end has passed already
                           size_t first = pass ? last - 1 : last;
                           while (first > 0 && !std::isnan(delay(first - 1)) && delay(first - 1) <= 1.1 * base) --first;
                           if (pass == 0 && (first == last || first == 0))
                               throw std::runtime_error(cell + ": " + f.type + " of " + f.pin + " at " + num(constraintSlews[f.i]) + ", " + num(constraintSlews[f.j]) + " ns is outside the " + num(f.lowest) + " to " + num(f.highest) + " ns looked in (" + found[c].dir + ")");
                           f.highest = f.offsets[first];
                           if (first > 0) f.lowest = f.offsets[first - 1];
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
                       Tables tables;
                   };
                   std::vector<Constraint> constraints;
                   for (const Search& f : searches) {
                       auto at = std::find_if(constraints.begin(), constraints.end(), [&](const Constraint& c2) { return c2.pin == f.pin && c2.type == f.type; });
                       if (at == constraints.end()) at = constraints.insert(constraints.end(), {f.pin, f.type, {}});
                       Table& t = at->tables[f.up ? "rise_constraint" : "fall_constraint"];
                       if (t.empty()) t.assign(constraintSlews.size(), std::vector<double>(constraintSlews.size(), 0));
                       t[f.i][f.j] = f.limit;
                   }
                   QJsonArray constraintsOut;
                   double constraintWorst = 0;
                   for (const Constraint& k : constraints) {
                       const LibGroup* theirs = nullptr;
                       for (const auto& pin : ref->groups)
                           if (pin.type == "pin" && pin.arg == k.pin)
                               for (const auto& t : pin.groups)
                                   if (!theirs && t.type == "timing" && t.attrs.count("timing_type") && t.attrs.at("timing_type") == k.type && !t.attrs.count("when")) theirs = &t;
                       const QJsonObject cmp = compared(theirs, k.tables, constraintSlews, constraintSlews, "ns", nullptr);
                       for (const auto& v : cmp) constraintWorst = std::max(constraintWorst, v.toObject()["max_absolute_ns"].toDouble());
                       constraintsOut.append(QJsonObject{{"pin", q(k.pin)}, {"type", q(k.type)}, {"tables", jsonOf(k.tables)}, {"compare", cmp}});
                   }

                   // Input capacitance: the charge up to the delay threshold, a mean over the transitions, as for a gate, and the clock's two levels
                   std::vector<std::pair<std::string, std::string>> capDecks;
                   for (size_t si = 0; si < slews.size(); ++si) {
                       std::string d = opening("input capacitance"), save = ".save";
                       for (const bool up : {true, false}) d += source(up ? "r" : "f", si, up, loadOf[{si, up}], tEdge);
                       for (size_t p = 0; p < inputs.size(); ++p)
                           for (const bool up : {true, false})
                               for (const bool other : {false, true}) {  // the clock at either level; for the clock itself, the data at either
                                   if (inputs[p] == clock.name && up != clock.high) continue;  // the edge back is the pulse's own; the active edge stands for both
                                   const std::string id = std::to_string(p) + (up ? "r" : "f") + (other ? "h" : "l"), e = up ? "r" : "f";
                                   std::map<std::string, std::string> nets{{data.name, tie(other, id)}};
                                   if (inputs[p] == clock.name) {
                                       d += clockDrive(id, e);
                                   } else {
                                       d += clockDrive(id, "", other) + "EB" + id + " b" + id + " 0 p" + e + " 0 1\n";
                                       nets[clock.name] = "k" + id;
                                   }
                                   d += "VIN" + id + (inputs[p] == clock.name ? " k" : " b") + id + " a" + id + " 0\n";
                                   nets[inputs[p]] = "a" + id;
                                   d += cellAt(id, nets, watched, loads.front());
                                   save += " v(a" + id + ") i(vin" + id + ")";
                               }
                       capDecks.push_back({"capacitance" + std::to_string(si + 1), d + save + tran(tEdge + 3 * slews[si] / 0.6 + 1.0, slews[si])});
                   }
                   const std::vector<sim::Run> capRuns = runAll(capDecks);
                   std::map<std::string, std::pair<double, double>> capacitance;
                   for (const sim::Run& run : capRuns) {
                       const sim::Plot& tr = plotNamed(run, "Transient");
                       const auto& time = vec(tr, "time");
                       for (size_t n2 = 0; n2 < 4 * inputs.size(); ++n2) {
                               const size_t p = n2 / 4;
                               const bool up = n2 & 1;
                               if (inputs[p] == clock.name && up != clock.high) continue;
                               const std::string id = std::to_string(p) + (up ? "r" : "f") + (n2 & 2 ? "h" : "l");
                               const auto &i = vec(tr, "i(vin" + id + ")"), &v = vec(tr, "v(a" + id + ")");
                               double sum = 0;
                               for (size_t n = 1; n < time.size(); ++n) {
                                   const double mid = 0.5 * (v[n].real() + v[n - 1].real()) / vdd;
                                   if (time[n - 1].real() >= tEdge * 1e-9 && (up ? mid <= 0.5 : mid >= 0.5)) sum += 0.5 * (i[n].real() + i[n - 1].real()) * (time[n].real() - time[n - 1].real());
                               }
                               (up ? capacitance[inputs[p]].first : capacitance[inputs[p]].second) += noteCapacitance(inputs[p], up, std::abs(sum) / (0.5 * vdd) * 1e12) / double(2 * slews.size());
                           }
                   }

                   // Its Liberty
                   std::ostringstream out;
                   out << head();
                   if (ref->attrs.count("area")) out << "    area : " << ref->attrs.at("area") << ";\n";
                   out << "    ff (" << stateNames << ") {\n";
                   for (const auto& [k, v] : flop->attrs) out << "      " << k << " : \"" << v << "\";\n";
                   out << "    }\n";
                   QJsonObject pinsOut;
                   for (const auto& in : inputs) {
                       auto [rise, fall] = capacitance[in];
                       if (in == clock.name) {
                           (clock.high ? fall : rise) = clock.high ? rise : fall;
                           capRange[{in, !clock.high}] = capRange.at({in, clock.high});
                       }
                       out << "    pin (" << in << ") {\n      direction : input;\n" << (in == clock.name ? "      clock : true;\n" : "") << capacitanceText(in, rise, fall);
                       for (const Constraint& k : constraints) {
                           if (k.pin != in) continue;
                           out << "      timing () {\n        related_pin : \"" << clock.name << "\";\n        timing_type : " << k.type << ";\n";
                           for (const auto& [name, t] : k.tables) out << tableText(name.c_str(), "constraint_template", t);
                           out << "      }\n";
                       }
                       out << "    }\n";
                       QJsonObject p{{"capacitance_pf", (rise + fall) / 2}};
                       for (const auto& g : ref->groups)
                           if (g.type == "pin" && g.arg == in && g.attrs.count("capacitance")) p["reference_pf"] = std::stod(g.attrs.at("capacitance"));
                       pinsOut[q(in)] = p;
                   }
                   QJsonObject functions;
                   for (const auto& o : outputs) {
                       const size_t comma = stateNames.find(',');
                       const std::string f = LibReader::unquote(inverted[o] ? stateNames.substr(comma + 1) : stateNames.substr(0, comma));
                       functions[q(o)] = q(f);
                       out << "    pin (" << o << ") {\n      direction : output;\n      function : \"" << f << "\";\n      max_capacitance : " << num(*std::max_element(loads.begin(), loads.end())) << ";\n";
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
                   const fs::path libFile = dir / (cell + ".lib");
                   std::ofstream(libFile) << out.str();
                   const QJsonObject result{{"run", q(lib + "_" + cell + "/run." + std::to_string(n))}, {"liberty", q(libFile.string())}, {"function", functions}, {"arcs", arcsOut}, {"constraints", constraintsOut},
                                            {"constraint_worst_ns", constraintWorst}, {"pins", pinsOut}, {"netlist", extracted.empty() ? QString("spice") : q(s(a, "view"))}, {"corner", q(cornerName)}, {"supply_v", vdd},
                                            {"temperature_c", corner->celsius}, {"points", double(slews.size() * loads.size())}, {"simulations", simulations}, {"predriver", predriver.empty() ? QString("ramp") : q(predriver)},
                                            {"reference", q(reference)}, {"worst_relative", worst}, {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()}};
                   std::ofstream(dir / "result.json") << QJsonDocument(result).toJson().toStdString();
                   return QJsonValue(result);
               }

               // 2. The function: every input combination as a copy of the cell, inputs tied to the rails
               const size_t rows = size_t(1) << inputs.size();
               std::string deck = "* " + cell + ": truth table\nVVDD vdd 0 " + num(vdd) + "\n" + cards;
               for (size_t r = 0; r < rows; ++r) {
                   std::map<std::string, std::string> nets;
                   for (size_t k = 0; k < inputs.size(); ++k) nets[inputs[k]] = ((r >> k & 1) ? "vd" : "vs") + std::to_string(r);  // its own rails: gate leakage counts
                   for (const auto& o : outputs) nets[o] = "o" + std::to_string(r) + "_" + lower(o);
                   deck += instance(std::to_string(r), nets);
               }
               fs::create_directories(dir / "truth");
               const sim::Run truthRun = sim::simulate(c.simulator, (dir / "truth").string(), deck + ".op\n.end\n", timeout);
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
               const auto copyDeck = [&](const Arc& arc, const std::vector<Copy>& copies) {
                   std::string d = "* " + cell + ": " + arc.input + " to " + arc.output + "\nVVDD vdd 0 " + num(vdd) + "\n" + cards, save = ".save";
                   for (size_t si = 0; si < slews.size(); ++si)
                       for (const bool up : {true, false}) d += source(std::string(up ? "r" : "f") + std::to_string(si), si, up, loadOf[{si, up}], t1);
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
                   return d + save + tran(stop, minSlew);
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
               std::vector<std::pair<std::string, std::string>> decks;
               for (size_t k = 0; k < arcs.size(); ++k) decks.push_back({"arc" + std::to_string(k + 1), copyDeck(arcs[k], copies)});
               const std::vector<sim::Run> runs = runAll(decks);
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
                   lib_ << "    pin (" << in << ") {\n      direction : input;\n" << capacitanceText(in, it->second.first, it->second.second) << "    }\n";
                   QJsonObject p{{"capacitance_pf", cap}, {"rise_capacitance_pf", it->second.first}, {"fall_capacitance_pf", it->second.second}};
                   if (ref)
                       for (const auto& g : ref->groups)
                           if (g.type == "pin" && g.arg == in && g.attrs.count("capacitance")) p["reference_pf"] = std::stod(g.attrs.at("capacitance"));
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

               std::string runName = lib + "_" + cell + "/run." + std::to_string(n);
               QJsonObject result{{"run", q(runName)}, {"liberty", q(libFile.string())}, {"function", functions}, {"arcs", arcsOut}, {"pins", pinsOut},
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
               return QJsonValue(result);
           }});
}

}  // namespace cmd
