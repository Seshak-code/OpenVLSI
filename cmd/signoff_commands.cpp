// Tempus's and Voltus's roles over an implementation run: static timing through OpenSTA, IR drop and electromigration through OpenROAD's PSM,
// with the routed design's own parasitics. Results land in the run's directory (signoff/), so they survive the app.
#include "cmd/registry.h"
#include "flow/crosstalk.h"
#include "flow/dynamic.h"
#include "flow/rtl_flow.h"
#include "flow/subprocess.h"
#include "flow/vcd.h"
#include "oadb/oadb.h"
#include "sim/ade.h"
#include "sim/run.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

namespace cmd {

namespace {

namespace fs = std::filesystem;
using namespace acutesim::compute::orchestration;

const QJsonObject kRun = param("string", "an implementation run: <design>/run.N");

std::string s(const QJsonObject& a, const char* key) { return a[key].toString().toStdString(); }
QString q(const std::string& text) { return QString::fromStdString(text); }

sim::Jobs& jobs(Context& c) {
    if (!c.jobs) c.jobs = std::make_shared<sim::Jobs>();
    return *c.jobs;
}

QJsonObject readJson(const fs::path& file) {
    QFile f(QString::fromStdString(file.string()));
    if (!f.open(QIODevice::ReadOnly)) throw std::runtime_error("cannot read " + file.string());
    QJsonParseError e;
    const QJsonDocument d = QJsonDocument::fromJson(f.readAll(), &e);
    if (e.error != QJsonParseError::NoError) throw std::runtime_error(file.string() + ": " + e.errorString().toStdString());
    return d.object();
}

void writeJson(const fs::path& file, const QJsonObject& o) {
    const fs::path tmp = file.string() + ".tmp";
    std::ofstream(tmp) << QJsonDocument(o).toJson(QJsonDocument::Compact).toStdString();
    fs::rename(tmp, file);
}

struct Run {
    fs::path dir, results, signoff;
    QJsonObject record;
    const flow::Platform* pdk;
};

Run runOf(Context& c, const QJsonObject& a) {
    static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
    if (!name.match(a["run"].toString()).hasMatch()) throw std::invalid_argument("an implementation run is named <design>/run.N");
    Run r;
    r.dir = fs::absolute(fs::path(c.workspace.file()).parent_path()) / "implementation" / s(a, "run");
    if (!fs::is_directory(r.dir)) throw std::invalid_argument("no implementation run " + s(a, "run"));
    r.record = readJson(r.dir / "run.json");
    r.pdk = flow::findPlatform(s(r.record, "platform"));
    if (!r.pdk) throw std::runtime_error("the run's platform is not known");
    r.results = r.dir / "results" / s(r.record, "platform") / s(r.record, "design") / "base";
    r.signoff = r.dir / "signoff";
    if (!fs::exists(r.results / "6_final.odb")) throw std::runtime_error("this run has no routed design (" + (r.results / "6_final.odb").string() + ")");
    return r;
}

// The script's common start: libraries, the routed design, its constraints, and the best parasitics the run has
// (sdc: other constraints than the run's own; parasitics: another SPEF than the run's own, and earliest one more for the earliest arrivals)
std::string loadDesign(const Run& r, const RtlFlowTools& tools, bool* spef, const std::string& corner = {}, const fs::path& sdc = {}, const fs::path& parasitics = {}, const fs::path& earliest = {},
                       const std::string& varied = {}, double sigmas = 0) {
    std::ostringstream t;
    bool first = true;  // the cells' own
    for (const auto& lib : flow::libertyFor(*r.pdk, corner)) t << "read_liberty " << (std::exchange(first, false) && !varied.empty() ? varied : flow::platformFile(*r.pdk, tools.flowDir, lib)) << "\n";
    if (!varied.empty()) t << "set sta_pocv_mode normal\nset sta_pocv_quantile " << sigmas << "\n";
    for (const auto& lib : flow::macrosOf(*r.pdk, r.results.string(), corner).liberty) t << "read_liberty " << lib << "\n";  // else a path into a macro is no path
    t << "read_db " << (r.results / "6_final.odb").string() << "\nread_sdc {" << (sdc.empty() ? r.results / "6_final.sdc" : sdc).string() << "}\nsource "
      << flow::platformFile(*r.pdk, tools.flowDir, r.pdk->setRC) << "\n";
    *spef = fs::exists(r.results / "6_final.spef");
    if (!earliest.empty()) t << "set_operating_conditions -analysis_type on_chip_variation\nread_spef -max " << parasitics.string() << "\nread_spef -min " << earliest.string() << "\n";
    else if (*spef) t << "read_spef " << (parasitics.empty() ? r.results / "6_final.spef" : parasitics).string() << "\n";
    else t << "estimate_parasitics -global_routing\n";
    return t.str();
}

// One analysis view: a mode's constraints at a corner's libraries, with the extracted parasitics derated
struct View {
    std::string mode, corner;
    fs::path sdc;       // empty: the run's own
    double r = 1, c = 1;  // what the extracted resistance and capacitance are multiplied by
    double early = 1, late = 1;  // on-chip variation: what the delays of the early and late paths of a check are multiplied by
    bool crosstalk = false;
    std::string liberty;    // the platform's cells with their variation (variedLibrary); empty: the platform's own
    double sigmas = 0;      // and how many standard deviations a path is held to
    double noiseLimit = 0;  // the largest bump on a quiet net, as a part of the supply
};

// The run's SPEF with every resistance and capacitance scaled, by its unit lines: the values themselves stay as extracted.
// ponytail: one factor for all layers, and a copy of the file per derated view; a rule file per RC corner in the platform's
// extraction is the upgrade, when a PDK ships one.
void derateSpef(const fs::path& from, const fs::path& to, double r, double c) {
    std::ifstream in(from);
    std::ofstream out(to);
    out.precision(12);
    std::string line;
    int scaled = 0;
    while (std::getline(in, line)) {
        const bool res = line.rfind("*R_UNIT ", 0) == 0, cap = line.rfind("*C_UNIT ", 0) == 0;
        if (res || cap) {
            std::istringstream parts(line.substr(8));
            double value = 0;
            std::string unit;
            if (!(parts >> value >> unit) || !(value > 0)) throw std::runtime_error("the SPEF's unit line does not read: " + line);
            out << line.substr(0, 8) << value * (res ? r : c) << " " << unit << "\n";
            ++scaled;
        } else {
            out << line << "\n";
        }
    }
    if (scaled != 2) throw std::runtime_error("the SPEF has no *R_UNIT and *C_UNIT to scale: " + from.string());
    if (!out.flush()) throw std::runtime_error("cannot write " + to.string());
}

bool openroad(const RtlFlowTools& tools, const fs::path& dir, const std::string& script, const std::atomic<bool>* cancel, std::string* log, std::string* why) {
    fs::create_directories(dir);
    std::ofstream(dir / "run.tcl") << script << "exit\n";
    acutesim::orchestration::Subprocess p(tools.openroad, {"-no_init", "-exit", (dir / "run.tcl").string()});
    p.setTimeout(std::chrono::hours(1));
    p.setWorkingDirectory(dir.string());
    if (cancel) p.setCancelFlag(cancel);
    const auto res = p.run();
    *log = res.stdout_output + res.stderr_output;
    std::ofstream(dir / "run.log") << *log;
    if (res.exit_code != 0) {
        const auto error = log->find("[ERROR");
        *why = error == std::string::npos ? "OpenROAD stopped with exit " + std::to_string(res.exit_code) : log->substr(error, log->find('\n', error) - error);
        return false;
    }
    return true;
}

// One path from OpenSTA's JSON, in nanoseconds and microns
QJsonObject shownPath(const QJsonObject& check) {
    QJsonArray steps;
    for (const auto& v : check["source_path"].toArray()) {
        const QJsonObject p = v.toObject();
        steps.append(QJsonObject{{"instance", p["instance"]}, {"cell", p["cell"]}, {"pin", p["pin"]}, {"net", p["net"]}, {"x_um", p["x"].toDouble() * 1e6}, {"y_um", p["y"].toDouble() * 1e6},
                                 {"arrival_ns", p["arrival"].toDouble() * 1e9}, {"slew_ns", p["slew"].toDouble() * 1e9}});
    }
    return {{"startpoint", check["startpoint"]}, {"endpoint", check["endpoint"]}, {"group", check["path_group"]}, {"clock", check["target_clock"]},
            {"slack_ns", check["slack"].toDouble() * 1e9}, {"arrival_ns", check["data_arrival_time"].toDouble() * 1e9}, {"required_ns", check["required_time"].toDouble() * 1e9}, {"steps", steps}};
}

QJsonArray pathsIn(const fs::path& file) {
    QJsonArray out;
    for (const auto& v : readJson(file)["checks"].toArray()) out.append(shownPath(v.toObject()));
    return out;
}

QJsonArray worstFirst(std::vector<QJsonObject> all, size_t most) {
    std::stable_sort(all.begin(), all.end(), [](const QJsonObject& a, const QJsonObject& b) { return a["slack_ns"].toDouble() < b["slack_ns"].toDouble(); });
    QJsonArray list;
    for (size_t k = 0; k < all.size() && k < most; ++k) list.append(all[k]);
    return list;
}

// Every net's switching times, for flow/crosstalk: its driver's arrivals and slews, and the driver's resistance each way. After a timing update (without one
// OpenSTA crashes on an arrival).
const char* kSwitching = R"TCL(report_worst_slack -max -digits 6
report_worst_slack -min -digits 6
set out [open switching.txt w]
foreach net [get_nets *] {
  set pin [lindex [get_pins -quiet -of_objects $net -filter "direction==output"] 0]
  if { $pin eq "" } { continue }
  set full [get_full_name $pin]
  set inst [lindex [get_cells -of_objects $pin] 0]
  set kind "[get_property $inst ref_name]/[lindex [split $full /] end]"
  if { ![info exists resistance($kind)] } {
    set resistance($kind) "0\t0"
    catch {
      set of [lindex [get_lib_pins */$kind] 0]
      set scale [sta::unit_scale resistance]
      set resistance($kind) "[expr {[get_property $of drive_resistance_max_fall] * $scale}]\t[expr {[get_property $of drive_resistance_max_rise] * $scale}]"
    }
  }
  set pins 0
  foreach load [get_pins -quiet -of_objects $net -filter "direction==input"] {
    set of "[get_property [lindex [get_cells -of_objects $load] 0] ref_name]/[lindex [split [get_full_name $load] /] end]"
    if { ![info exists capacitance($of)] } {
      set capacitance($of) 0
      catch { set capacitance($of) [expr {[get_property [lindex [get_lib_pins */$of] 0] capacitance] * [sta::unit_scale capacitance] * 1e12}] }
    }
    set pins [expr {$pins + $capacitance($of)}]
  }
  set line "[get_full_name $net]\t$resistance($kind)\t$pins"
  foreach what {arrival_min_rise arrival_max_rise arrival_min_fall arrival_max_fall slew_min_rise slew_max_rise slew_min_fall slew_max_fall} { append line "\t[get_property $pin $what]" }
  puts $out $line
}
close $out
)TCL";

std::map<std::string, flow::Switching> switchingIn(const fs::path& file, const flow::Spef& spef, double unit) {
    std::map<std::string, flow::Switching> at;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        std::string name, w;
        std::vector<double> v;
        std::getline(words, name, '\t');
        while (std::getline(words, w, '\t')) v.push_back(w == "INF" || w == "-INF" || w == "NA" || w.empty() ? NAN : std::atof(w.c_str()));
        if (v.size() != 11) throw std::runtime_error("OpenSTA's switching times do not read: " + line);
        name.erase(std::remove(name.begin(), name.end(), '\\'), name.end());
        flow::Switching s{{v[3] * unit, v[4] * unit}, {v[5] * unit, v[6] * unit}, {v[7] * unit, v[8] * unit}, {v[9] * unit, v[10] * unit}, v[0], v[1], v[2], true, false};
        for (size_t k = 3; k < 11; ++k) s.switches = s.switches && std::isfinite(v[k]) && std::fabs(v[k]) < 1e9;  // a tie cell's output never arrives
        at[name] = s;
    }
    if (at.empty()) throw std::runtime_error("OpenSTA gave no switching times");
    // a net no cell drives comes from outside, whenever it likes, with an edge as fast as any here
    double fastest = 1;
    for (const auto& [name, s] : at) if (s.switches) fastest = std::min({fastest, s.riseSlew[0], s.fallSlew[0]});
    for (const auto& n : spef.nets)
        if (!at.count(n.name)) at[n.name] = {{0, 0}, {0, 0}, {fastest, fastest}, {fastest, fastest}, 0, 0, 0, true, true};
    return at;
}

// One view, in its own OpenROAD: its libraries, the routed design, its constraints and its parasitics. Throws why it could not.
// ponytail: a process per view; define_corners and one process per mode is the upgrade when runs get long.
QJsonObject timingAt(const Run& r, const View& view, int paths, const RtlFlowTools& tools, const std::atomic<bool>* cancel) {
    bool spef = false;
    std::string log, why;
    const std::string& corner = view.corner;
    const std::string label = view.mode + " " + corner;
    const fs::path dir = r.signoff / "timing" / view.mode / corner;
    fs::create_directories(dir);
    const bool derated = view.r != 1 || view.c != 1;
    if (derated) {
        if (!fs::exists(r.results / "6_final.spef")) throw std::runtime_error(label + ": the run has no extracted parasitics to derate");
        derateSpef(r.results / "6_final.spef", dir / "derated.spef", view.r, view.c);
    }
    fs::path wires = derated ? dir / "derated.spef" : fs::path(), earliest;
    QJsonObject crosstalk;
    if (view.crosstalk) {
        // Timed as extracted for the edges' speeds; then with every neighbour lined up, which gives the widest windows there can be; then twice more with
        // only the neighbours whose windows meet. Each pass's windows hold the true ones, so each result is a bound.
        const flow::Spef extracted = flow::readSpef((derated ? wires : r.results / "6_final.spef").string());
        const double unit = r.pdk->nsPerTimeUnit;
        double period = 0;
        std::map<std::string, flow::Switching> at;
        flow::Factors by;
        static const QRegularExpression slack("worst slack (max|min) (-?[0-9.eE+-]+)"), clockLine("CLOCK_PERIOD (\\S+) ([0-9.eE+-]+)");
        for (int pass = 0; pass < 4; ++pass) {
            const std::string load = loadDesign(r, tools, &spef, corner, view.sdc, wires, earliest, view.liberty, view.sigmas) + (pass ? "" : "set_operating_conditions -analysis_type on_chip_variation\n") +
                                     "set_timing_derate -early " + std::to_string(view.early) + "\nset_timing_derate -late " + std::to_string(view.late) + "\n";
            if (!openroad(tools, dir, load + "foreach c [all_clocks] { puts \"CLOCK_PERIOD [get_name $c] [get_property $c period]\" }\n" + kSwitching, cancel, &log, &why)) throw std::runtime_error(label + ": " + why);
            at = switchingIn(dir / "switching.txt", extracted, unit);
            if (!pass) {
                for (auto it = slack.globalMatch(q(log)); it.hasNext();) {
                    const auto m = it.next();
                    crosstalk[m.captured(1) == "max" ? "setup_slack_without_ns" : "hold_slack_without_ns"] = m.captured(2).toDouble() * unit;
                }
                // ponytail: several clocks of different periods never line up for good, so nothing is ruled out between them; per pair of clocks is the upgrade
                std::set<double> periods;
                for (auto it = clockLine.globalMatch(q(log)); it.hasNext();) periods.insert(it.next().captured(2).toDouble() * unit);
                if (periods.size() == 1) period = *periods.begin();
            }
            if (pass == 3) break;  // its windows are for the bumps
            by = flow::factors(extracted, at, period, pass > 0);
            wires = dir / "latest.spef", earliest = dir / "earliest.spef";
            std::ofstream late(wires), early(earliest);
            flow::writeSpef(extracted, by.late, late);
            flow::writeSpef(extracted, by.early, early);
            if (!pass) {  // kept for tools/crosstalk_check.py: the bound itself, before any neighbour is ruled out
                std::ofstream all(dir / "lined_up.spef");
                flow::writeSpef(extracted, by.late, all);
            }
            if (!late.flush() || !early.flush()) throw std::runtime_error(label + ": cannot write the parasitics in " + dir.string());
        }
        double coupled = 0, all = 0;
        for (const auto& n : extracted.nets) all += n.total(), coupled += n.total() - n.ground;
        const size_t worst = size_t(std::max_element(by.late.begin(), by.late.end()) - by.late.begin());
        crosstalk["coupled_part"] = all > 0 ? coupled / all : 0;
        crosstalk["most_loaded"] = QJsonObject{{"net", q(extracted.nets[worst].name)}, {"factor", by.late[worst]}};
        QJsonArray list;
        int over = 0;
        for (const auto& b : flow::bumps(extracted, at, period)) {
            over += b.peak > view.noiseLimit;
            if (list.size() >= 20) continue;
            QJsonArray from;
            for (size_t k = 0; k < b.from.size() && k < 5; ++k) from.append(q(extracted.nets[(size_t)b.from[k]].name));
            list.append(QJsonObject{{"net", q(extracted.nets[(size_t)b.net].name)}, {"peak", b.peak}, {"driver_ohm", QJsonArray{at[extracted.nets[(size_t)b.net].name].low, at[extracted.nets[(size_t)b.net].name].high}}, {"from", from}});
        }
        crosstalk["noise"] = QJsonObject{{"limit", view.noiseLimit}, {"over", over}, {"worst", list}};
    }
    const std::string script = loadDesign(r, tools, &spef, corner, view.sdc, wires, earliest, view.liberty, view.sigmas) +
                               "set_timing_derate -early " + std::to_string(view.early) + "\nset_timing_derate -late " + std::to_string(view.late) + "\n" +
                               "foreach c [all_clocks] { puts \"CLOCK_PERIOD [get_name $c] [get_property $c period]\" }\nreport_wns\nreport_tns\nreport_clock_min_period\nreport_checks -path_delay max -group_path_count " + std::to_string(paths) +
                               " -format json > setup.json\n"
                               // from one edge of a clock to the other: report_clock_min_period leaves these out
                               "report_checks -path_delay max -rise_from [all_clocks] -fall_to [all_clocks] -group_path_count 500 -format json > half_rf.json\n"
                               "report_checks -path_delay max -fall_from [all_clocks] -rise_to [all_clocks] -group_path_count 500 -format json > half_fr.json\nreport_checks -path_delay min -group_path_count " + std::to_string(paths) + " -format json > hold.json\n" +
                               // With variation the JSON's slacks are means, and report_wns adds the spread where it should take it away (OpenROAD bfac054): the endpoints' report is right
                               (view.sigmas > 0 ? "puts ENDS_max\nreport_checks -path_delay max -format end -group_path_count 1000000 -digits 6\nputs ENDS_min\nreport_checks -path_delay min -format end -group_path_count 1000000 -digits 6\nputs ENDS_\n" : "");
    if (!openroad(tools, dir, script, cancel, &log, &why)) throw std::runtime_error(label + ": " + why);
    const double unit = r.pdk->nsPerTimeUnit;
    static const QRegularExpression wns("wns max (-?[0-9.eE+-]+)"), tns("tns max (-?[0-9.eE+-]+)"), period("(\\S+) period_min = (-?[0-9.eE+-]+) fmax = (-?[0-9.eE+-]+)");
    const QString text = q(log);
    const auto wm = wns.match(text), tm = tns.match(text);
    std::map<QString, double> ends[2];  // with variation: an endpoint -> its worst setup and hold slack, ns
    if (view.sigmas > 0) {
        static const QRegularExpression line("^(\\S+) \\(.*\\)\\s+-?[0-9.]+\\s+-?[0-9.]+\\s+(-?[0-9.]+) \\((?:MET|VIOLATED)\\)$");
        int which = -1;
        for (const QString& l : text.split('\n')) {
            if (l.startsWith("ENDS_")) which = l == "ENDS_max" ? 0 : l == "ENDS_min" ? 1 : -1;
            if (which < 0) continue;
            if (const auto m = line.match(l); m.hasMatch()) {
                const auto [at, fresh] = ends[which].try_emplace(m.captured(1), m.captured(2).toDouble() * unit);
                if (!fresh) at->second = std::min(at->second, m.captured(2).toDouble() * unit);
            }
        }
        if (ends[0].empty() || ends[1].empty()) throw std::runtime_error(label + ": OpenSTA reported no endpoints with their variation");
    }
    // A path with half a cycle (an SRAM on the falling edge) limits the period twice as hard: T - 2 slack, between registers, on an even clock.
    // ponytail: of each kind's 500 worst; a clock of another duty needs its own waveform in this
    std::map<QString, double> halves;
    static const QRegularExpression made("CLOCK_PERIOD (\\S+) ([0-9.eE+-]+)");
    std::map<QString, double> periodOf;
    for (auto c = made.globalMatch(text); c.hasNext();) {
        const auto m = c.next();
        periodOf[m.captured(1)] = m.captured(2).toDouble() * unit;
    }
    for (const char* file : {"half_rf.json", "half_fr.json"})
        for (const auto& v : readJson(dir / file)["checks"].toArray()) {
            const QJsonObject p = v.toObject();
            const QString clock = p["target_clock"].toString();
            if (p["source_clock"] != p["target_clock"] || !p["startpoint"].toString().contains('/') || !p["endpoint"].toString().contains('/')) continue;
            if (!periodOf.count(clock)) throw std::runtime_error(label + ": OpenSTA gave no period for " + clock.toStdString() + ", which has paths of half a cycle");
            halves[clock] = std::max(halves[clock], periodOf[clock] - 2 * std::min(p["slack"].toDouble() * 1e9, ends[0].count(p["endpoint"].toString()) ? ends[0][p["endpoint"].toString()] : INFINITY));
        }
    QJsonArray clocks;
    auto it = period.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        // period_min is in the library's time unit; fmax is MHz at a nanosecond library's scale: derive it from the period
        const double whole = m.captured(2).toDouble() * unit, half = halves.count(m.captured(1)) ? halves[m.captured(1)] : 0, ns = std::max(whole, half);
        clocks.append(QJsonObject{{"clock", m.captured(1)}, {"min_period_ns", ns}, {"half_cycle_limit", half > whole}, {"fmax_mhz", ns > 0 ? 1000.0 / ns : 0.0}});
    }
    if (!wm.hasMatch() || !tm.hasMatch()) throw std::runtime_error(label + ": OpenSTA printed no WNS or TNS");
    if (clocks.isEmpty()) throw std::runtime_error(label + ": OpenSTA printed no clock period (do its constraints create a clock?)");
    // OpenSTA lists its path groups one after another (the asynchronous checks first): the worst of all is wanted first
    const auto tagged = [&](const fs::path& file, std::map<QString, double>& varied) {
        std::vector<QJsonObject> all;
        for (const auto& v : pathsIn(file)) {
            QJsonObject p = v.toObject();
            p["corner"] = q(corner);
            p["mode"] = q(view.mode);
            if (view.sigmas > 0) {
                const auto at = varied.find(p["endpoint"].toString());
                if (at == varied.end()) throw std::runtime_error(label + ": OpenSTA gave no slack with variation for " + s(p, "endpoint"));
                p["mean_slack_ns"] = p["slack_ns"].toDouble(), p["slack_ns"] = at->second;  // the value: a reference into p moves when p grows
            }
            all.push_back(p);
        }
        return worstFirst(all, all.size());
    };
    const QJsonArray setup = tagged(dir / "setup.json", ends[0]), hold = tagged(dir / "hold.json", ends[1]);
    double wnsNs = wm.captured(1).toDouble() * unit, tnsNs = tm.captured(1).toDouble() * unit;
    if (view.sigmas > 0) {
        wnsNs = tnsNs = 0;
        for (const auto& [end, slack] : ends[0]) wnsNs = std::min(wnsNs, slack), tnsNs += std::min(0.0, slack);
    }
    if (setup.isEmpty() || hold.isEmpty()) throw std::runtime_error(label + ": OpenSTA reported no paths");
    QJsonArray libs;
    for (const auto& lib : flow::libertyFor(*r.pdk, corner)) libs.append(q(fs::path(lib).filename().string()));
    for (const auto& lib : flow::macrosOf(*r.pdk, r.results.string(), corner).liberty) libs.append(q(fs::path(lib).filename().string()));
    QJsonObject out{{"mode", q(view.mode)}, {"corner", q(corner)}, {"liberty", libs}, {"rc", QJsonObject{{"r", view.r}, {"c", view.c}}}, {"ocv", QJsonObject{{"early", view.early}, {"late", view.late}}},
            {"wns_ns", wnsNs}, {"tns_ns", tnsNs}, {"clocks", clocks},
            {"setup_slack_ns", setup[0].toObject()["slack_ns"]}, {"hold_slack_ns", hold[0].toObject()["slack_ns"]},
            {"met", setup[0].toObject()["slack_ns"].toDouble() >= 0 && hold[0].toObject()["slack_ns"].toDouble() >= 0}, {"setup", setup}, {"hold", hold},
            {"parasitics", spef ? "extracted (SPEF)" : "estimated from global routing"}};
    if (view.sigmas > 0) out["variation"] = view.sigmas;
    if (view.crosstalk) out["crosstalk"] = crosstalk;  // its bumps are a screen, not a verdict: met stays the timing's
    return out;
}

// Every view asked for, at once; the report's top level is the worst of them, and each path says whose it is. `analysis` is
// what was asked, kept with the result so that it can be run again.
void analyzeTiming(const Run& r, const std::vector<View>& views, int paths, const QJsonObject& analysis, const RtlFlowTools& tools, const std::atomic<bool>* cancel) {
    std::vector<QJsonObject> results(views.size());
    std::vector<std::string> errors(views.size());
    std::vector<std::thread> threads;
    for (size_t k = 0; k < views.size(); ++k)
        threads.emplace_back([&, k] {
            try {
                results[k] = timingAt(r, views[k], paths, tools, cancel);
            } catch (const std::exception& e) {
                errors[k] = e.what();
            }
        });
    for (auto& t : threads) t.join();
    QJsonObject out;
    for (const auto& e : errors)
        if (!e.empty()) {  // a view that did not report is no pass: the whole analysis fails with its reason
            writeJson(r.signoff / "timing.json", {{"state", cancel && *cancel ? "stopped" : "failed"}, {"error", q(e)}, {"analysis", analysis}});
            return;
        }
    QJsonArray perCorner, setup, hold;
    double wns = 0, tns = 0;
    bool met = true;
    std::map<QString, QJsonObject> clocks;
    std::vector<QJsonObject> allSetup, allHold;
    for (const QJsonObject& c : results) {
        QJsonObject brief = c;
        brief.remove("setup");
        brief.remove("hold");
        perCorner.append(brief);
        wns = std::min(wns, c["wns_ns"].toDouble());
        tns = std::min(tns, c["tns_ns"].toDouble());
        met = met && c["met"].toBool();
        for (const auto& v : c["clocks"].toArray()) {
            QJsonObject clock = v.toObject();
            clock["corner"] = c["corner"];
            clock["mode"] = c["mode"];
            auto [it, fresh] = clocks.try_emplace(clock["clock"].toString(), clock);
            if (!fresh && clock["min_period_ns"].toDouble() > it->second["min_period_ns"].toDouble()) it->second = clock;
        }
        for (const auto& v : c["setup"].toArray()) allSetup.push_back(v.toObject());
        for (const auto& v : c["hold"].toArray()) allHold.push_back(v.toObject());
    }
    QJsonArray clockList;
    for (const auto& [name, clock] : clocks) clockList.append(clock);
    writeJson(r.signoff / "timing.json", {{"state", "done"}, {"parasitics", results[0]["parasitics"]}, {"corners", perCorner}, {"wns_ns", wns}, {"tns_ns", tns}, {"clocks", clockList},
                                          {"setup", worstFirst(allSetup, (size_t)paths)}, {"hold", worstFirst(allHold, (size_t)paths)}, {"met", met}, {"analysis", analysis}});
}

// What a power analysis takes its activity from: a gate-level test's recording, else OpenSTA's own estimate
struct Activity {
    fs::path recording;
    std::string scope, test;  // the design's instance in it, as tb/dut
    bool dynamic = false;     // also over time: flow/dynamic
    std::string simulator;    // TreeSPICE, for that
    double stepSeconds = 10e-12, packageOhm = 0, packageHenry = 0;
    long cycle = -1;          // the clock cycle to look at; -1 the busiest
};

// The recording with the netlist's own names: the simulator was given plain ones (\a.b[0] as a_b_0_), as Icarus splits names at dots
void nameAsNetlist(const fs::path& recording, const fs::path& netlist, const fs::path& to) {
    std::ifstream v(netlist);
    if (!v) throw std::runtime_error("cannot read " + netlist.string());
    const std::string text((std::istreambuf_iterator<char>(v)), std::istreambuf_iterator<char>());
    std::map<std::string, std::string> names;
    for (size_t i = 0; (i = text.find('\\', i)) != std::string::npos;) {
        const size_t e = text.find_first_of(" \t\r\n", i);
        const std::string own = text.substr(i + 1, e - i - 1);
        std::string plain = own;
        for (char& ch : plain)
            if (!std::isalnum((unsigned char)ch)) ch = '_';
        names[plain] = own;
        i = e;
    }
    std::ifstream in(recording);
    std::ofstream out(to);
    bool header = true;
    for (std::string line; std::getline(in, line);) {
        if (header && line.rfind("$var", 0) == 0) {
            std::istringstream f(line);
            std::string word[5], rest;
            for (auto& w : word) f >> w;
            std::getline(f, rest);
            if (const auto it = names.find(word[4]); it != names.end()) line = word[0] + " " + word[1] + " " + word[2] + " " + word[3] + " \\" + it->second + rest;
        }
        header = header && line.rfind("$enddefinitions", 0) != 0;
        out << line << "\n";
    }
    if (!out.flush()) throw std::runtime_error("cannot write " + to.string());
}

// The process's direct-current limits, from its technology LEF: mA a micron of width on a routing layer, mA a cut on a via's (as IHP's and
// SkyWater's files mean them)
struct CurrentLimits {
    std::map<std::string, double> wire, cut;
    std::vector<std::string> layers;  // every layer, bottom up
};
CurrentLimits currentLimits(const fs::path& lef) {
    CurrentLimits out;
    std::ifstream in(lef);
    std::string layer, type;
    for (std::string line; std::getline(in, line);) {
        std::istringstream f(line);
        std::string a, b;
        double v = 0;
        f >> a >> b;
        std::string more;
        if (a == "LAYER" && !(f >> more)) layer = b, type.clear(), out.layers.push_back(b);  // more: a property's definition, not a layer's
        else if (a == "TYPE") type = b;
        else if (a == "END" && b == layer) layer.clear();
        else if (a == "DCCURRENTDENSITY" && b == "AVERAGE" && f >> v && !layer.empty()) (type == "CUT" ? out.cut : out.wire)[layer] = v;
    }
    return out;
}

// Each grid resistor's current against what its wire's width, or its via's cuts, may carry. PSM gives the currents, `shapes` the net's drawn
// rectangles: "W layer x0 y0 x1 y1" (a via's metal too) and "V cut-layer cuts x0 y0 x1 y1", microns. PSM makes several resistors of a via array:
// the array carries their sum. What is in no shape of the net is a cell's own metal, which the cell's maker answers for.
// ponytail: every resistor looks through every shape of its layer: fine for a block's grid (thousands by hundreds), a grid index for a chip's
QJsonObject electromigration(const fs::path& currents, const fs::path& shapes, const CurrentLimits& limits) {
    struct Wire { double x0, y0, x1, y1; };
    struct Via { double x0, y0, x1, y1; int cuts; double ma = 0; };
    std::map<std::string, std::vector<Wire>> wires;
    std::map<std::string, std::vector<Via>> vias;
    std::ifstream s(shapes);
    for (std::string line; std::getline(s, line);) {
        std::istringstream f(line);
        std::string kind, layer;
        f >> kind >> layer;
        if (kind == "W") {
            Wire w;
            f >> w.x0 >> w.y0 >> w.x1 >> w.y1;
            wires[layer].push_back(w);
        } else if (kind == "V") {
            Via v{};
            f >> v.cuts >> v.x0 >> v.y0 >> v.x1 >> v.y1;
            vias[layer].push_back(v);
        }
    }
    std::map<std::string, size_t> level;
    for (size_t k = 0; k < limits.layers.size(); ++k) level[limits.layers[k]] = k;
    std::ifstream in(currents);
    std::string line;
    std::getline(in, line);
    double worst = 0;
    long over = 0, judged = 0, inside = 0;
    QJsonObject at;
    const auto judge = [&](const std::string& layer, double x, double y, double ma, double allowed) {
        ++judged;
        over += ma > allowed;
        if (ma / allowed <= worst) return;
        worst = ma / allowed;
        at = QJsonObject{{"layer", q(layer)}, {"x_um", x}, {"y_um", y}, {"current_ma", ma}, {"limit_ma", allowed}};
    };
    while (std::getline(in, line)) {
        std::istringstream f(line);
        std::string c[7];
        for (auto& x : c) std::getline(f, x, ',');
        const double xa = std::atof(c[1].c_str()), ya = std::atof(c[2].c_str()), xb = std::atof(c[4].c_str()), yb = std::atof(c[5].c_str()), ma = std::fabs(std::atof(c[6].c_str())) * 1e3;
        constexpr double e = 0.002;
        if (c[0] == c[3]) {
            const auto limit = limits.wire.find(c[0]);
            const double mx = (xa + xb) / 2, my = (ya + yb) / 2;
            const bool along = std::fabs(xb - xa) >= std::fabs(yb - ya);
            double width = 0;
            for (const Wire& w : wires[c[0]])
                if (mx > w.x0 - e && mx < w.x1 + e && my > w.y0 - e && my < w.y1 + e) width = std::max(width, along ? w.y1 - w.y0 : w.x1 - w.x0);
            if (limit == limits.wire.end() || !(width > 0)) ++inside;
            else judge(c[0], mx, my, ma, width * limit->second);
        } else {
            const size_t la = level[c[0]], lb = level[c[3]];
            bool found = false;
            for (size_t k = std::min(la, lb) + 1; k < std::max(la, lb); ++k)  // the cut layer between
                if (limits.cut.count(limits.layers[k]))
                    for (Via& v : vias[limits.layers[k]])
                        if (!found && xa > v.x0 - e && xa < v.x1 + e && ya > v.y0 - e && ya < v.y1 + e) v.ma += ma, found = true;
            inside += !found;
        }
    }
    for (const auto& [layer, all] : vias)
        for (const Via& v : all)
            if (v.ma > 0) judge(layer, (v.x0 + v.x1) / 2, (v.y0 + v.y1) / 2, v.ma, v.cuts * limits.cut.at(layer));
    if (!judged) throw std::runtime_error("no resistor of the grid could be matched to a drawn shape");
    return {{"worst_of_limit", worst}, {"worst", at}, {"over_limit", double(over)}, {"judged", double(judged)}, {"inside_cells", double(inside)}};
}

// Each cell of the design, for flow/dynamic: its kind, how fast its output goes, the net on its clock pin, the nets it drives
const char* kCells = R"TCL(report_worst_slack -max
set out [open cells_nets.txt w]
foreach inst [get_cells *] {
  set slew 0
  set pins {}
  foreach pin [get_pins -of_objects $inst] {
    set net [lindex [get_nets -quiet -of_objects $pin] 0]
    if { $net eq "" || $net eq "NULL" } { continue }
    set own 0
    foreach s [list [get_property $pin slew_max_rise] [get_property $pin slew_max_fall]] { if { [string is double -strict $s] && $s < 1e9 } { set own [expr {max($own, $s)}] } }
    set way [get_property $pin direction]
    if { $way eq "output" } { set slew [expr {max($slew, $own)}] } elseif { [get_property $pin is_register_clock] } { set way clock }
    lappend pins "[string range [get_full_name $pin] [expr {[string last / [get_full_name $pin]] + 1}] end]\t[get_full_name $net]\t$way\t$own"
  }
  puts $out "[get_full_name $inst]\t[get_property $inst ref_name]\t$slew\t[join $pins \t]"
}
close $out
)TCL";

// The gates' area of each cell in a CDL, um2
std::map<std::string, double> gateAreas(const fs::path& cdl) {
    std::ifstream in(cdl);
    std::map<std::string, double> out;
    std::string cell;
    const auto size = [](const std::string& line, const char* key) {
        static const std::map<char, double> scale = {{'u', 1}, {'n', 1e-3}, {'m', 1e3}};
        const size_t at = line.find(key);
        if (at == std::string::npos) return 0.0;
        char* end = nullptr;
        const double v = std::strtod(line.c_str() + at + 3, &end);
        const auto s = scale.find(*end);
        return s != scale.end() ? v * s->second : v * 1e6;  // um; a bare number is metres
    };
    for (std::string line; std::getline(in, line);) {
        for (auto& ch : line) ch = (char)std::tolower((unsigned char)ch);
        std::istringstream words(line);
        std::string word;
        words >> word;
        if (word == ".subckt" && words >> cell) out[cell] = 0;  // a filler has no transistors
        else if (word == ".ends") cell.clear();
        else if (!cell.empty() && !word.empty() && word[0] == 'm') {
            const size_t m = line.find(" m=");  // how many side by side
            out[cell] += size(line, " w=") * size(line, " l=") * (m == std::string::npos ? 1 : std::max(1.0, std::atof(line.c_str() + m + 3)));
        }
    }
    return out;
}

QJsonObject dynamicDrop(const Run& r, const std::string& corner, double supply, const Activity& activity, const std::vector<QJsonObject>& power, const fs::path& dir, const RtlFlowTools& tools, const std::atomic<bool>* cancel) {
    std::map<std::string, QJsonObject> watts;
    const auto plain = [](std::string name) { name.erase(std::remove(name.begin(), name.end(), '\\'), name.end()); return name; };
    for (const auto& p : power) watts[plain(p["name"].toString().toStdString())] = p;
    const std::map<std::string, double> gates = gateAreas(flow::platformFile(*r.pdk, tools.flowDir, r.pdk->cdl));
    flow::DynamicConfig cfg;
    std::ifstream in(dir / "cells_nets.txt");
    long unmeasured = 0;
    std::vector<std::string> kinds;
    for (std::string line; std::getline(in, line);) {
        std::vector<std::string> v;
        std::istringstream fields(line);
        for (std::string f; std::getline(fields, f, '\t');) v.push_back(plain(f));
        if (v.size() < 3) throw std::runtime_error("OpenSTA's list of cells does not read: " + line);
        flow::DynamicCell cell;
        cell.name = v[0];
        cell.ramp = std::atof(v[2].c_str()) * r.pdk->nsPerTimeUnit * flow::kPulse;
        for (size_t k = 3; k + 3 < v.size(); k += 4) {
            const bool output = v[k + 2] == "output";
            cell.pins.push_back({v[k], v[k + 1], output, std::atof(v[k + 3].c_str()) * r.pdk->nsPerTimeUnit});
            if (output) cell.outputs.push_back(v[k + 1]);
            if (v[k + 2] == "clock") cell.clock = v[k + 1];
        }
        kinds.push_back(v[1]);
        if (const auto p = watts.find(cell.name); p != watts.end())
            cell.internal = p->second["internal"].toDouble(), cell.switching = p->second["switching"].toDouble(), cell.leakage = p->second["leakage"].toDouble();
        std::string kind = v[1];
        for (auto& ch : kind) ch = (char)std::tolower((unsigned char)ch);
        const auto area = gates.find(kind);
        if (area == gates.end()) ++unmeasured;  // a macro: its own capacitance is left out, which makes the drop larger
        else cell.capacitance = area->second * (kind.find("decap") != std::string::npos ? r.pdk->decapCapacitance : r.pdk->cellCapacitance) * 1e-15;
        cfg.cells.push_back(std::move(cell));
    }
    if (cfg.cells.empty()) throw std::runtime_error("OpenSTA listed no cells");
    std::vector<std::string> liberty = flow::macrosOf(*r.pdk, r.results.string(), corner).liberty;
    for (const auto& f : flow::libertyFor(*r.pdk, corner)) liberty.push_back(flow::platformFile(*r.pdk, tools.flowDir, f));
    const auto energies = flow::readEnergies(liberty, {kinds.begin(), kinds.end()});
    for (size_t k = 0; k < kinds.size(); ++k) if (const auto e = energies.find(kinds[k]); e != energies.end()) cfg.cells[k].energy = e->second;
    cfg.vddGrid = (dir / "grid_VDD.sp").string(), cfg.vssGrid = (dir / "grid_VSS.sp").string();
    cfg.scope = activity.scope;
    std::replace(cfg.scope.begin(), cfg.scope.end(), '/', '.');
    cfg.clock = r.record["clock_port"].toString("clk").toStdString();
    cfg.supply = supply;
    cfg.stepSeconds = activity.stepSeconds;
    cfg.packageOhm = activity.packageOhm, cfg.packageHenry = activity.packageHenry;
    cfg.cycle = activity.cycle;
    const flow::DynamicDeck deck = flow::dynamicDeck(cfg, flow::readVcd((dir / "activity.vcd").string()));
    const fs::path runDir = dir / "dynamic";
    fs::remove_all(runDir);
    fs::create_directories(runDir);
    const sim::Run done = sim::simulate(activity.simulator, runDir.string(), deck.text, std::chrono::hours(1), cancel);
    const sim::Plot* plot = nullptr;
    for (const auto& p : done.plots) if (p.name == "Transient Analysis") plot = &p;
    if (!plot || plot->data.empty() || plot->data[0].size() < 2) throw std::runtime_error("TreeSPICE wrote no transient of the grid");
    std::map<std::string, size_t> at;
    for (size_t k = 0; k < plot->vectors.size(); ++k) {
        std::string n = plot->vectors[k];
        for (auto& ch : n) ch = (char)std::tolower((unsigned char)ch);
        at[n] = k;
    }
    const auto vector = [&](std::string node) -> const std::vector<std::complex<double>>& {
        for (auto& ch : node) ch = (char)std::tolower((unsigned char)ch);
        const auto it = at.find("v(" + node + ")");
        if (it == at.end()) throw std::runtime_error("the grid's results have no node " + node);
        return plot->data[it->second];
    };
    // What each cell has between its supplies, against the full supply: its worst moment
    struct Worst { std::string cell; double drop, time, x, y; };
    std::vector<Worst> worst;
    const auto& time = plot->data[0];
    double sum = 0;
    for (const auto& p : deck.places) {
        const auto &up = vector(p.vdd), &down = vector(p.vss);
        Worst w{p.cell, 0, 0, p.x, p.y};
        for (size_t k = 0; k < time.size(); ++k)
            if (const double drop = supply - (up[k].real() - down[k].real()); drop > w.drop) w.drop = drop, w.time = time[k].real();
        sum += w.drop;
        worst.push_back(std::move(w));
    }
    std::sort(worst.begin(), worst.end(), [](const Worst& a, const Worst& b) { return a.drop > b.drop; });
    std::ofstream map(dir / "dynamic.csv");  // in microns, as PSM's
    map << "Instance,Terminal,Layer,X location,Y location,Voltage\n";
    QJsonArray list;
    // PSM's own file has microns beside the same nodes: the grid file's are the database's
    const double um = [&] {
        std::ifstream f(dir / "ir_VDD.csv");
        std::string line;
        std::getline(f, line);
        std::map<std::string, double> xOf;
        for (const auto& w : worst) xOf[w.cell] = w.x;
        while (std::getline(f, line)) {
            std::vector<std::string> v;
            std::istringstream cells(line);
            for (std::string c; std::getline(cells, c, ',');) v.push_back(c);
            if (v.size() == 6)
                if (const auto it = xOf.find(plain(v[0])); it != xOf.end() && std::atof(v[3].c_str()) > 0 && it->second > 0) return std::round(it->second / std::atof(v[3].c_str()));
        }
        return 1000.0;
    }();
    for (const auto& w : worst) {
        map << w.cell << ",VDD,-," << w.x / um << "," << w.y / um << "," << supply - w.drop << "\n";
        if (list.size() < 20) list.append(QJsonObject{{"instance", q(w.cell)}, {"drop_mv", w.drop * 1e3}, {"at_ns", (deck.start + w.time) * 1e9}, {"x_um", w.x / um}, {"y_um", w.y / um}});
    }
    return {{"worst_drop_mv", worst[0].drop * 1e3}, {"worst_percent", worst[0].drop / supply * 100}, {"average_worst_mv", sum / (double)worst.size() * 1e3}, {"worst_instance", q(worst[0].cell)},
            {"at_ns", (deck.start + worst[0].time) * 1e9}, {"cycle", (double)deck.cycle}, {"cycles", (double)deck.cycles}, {"cycle_pc", deck.cycleCharge * 1e12}, {"average_cycle_pc", deck.averageCharge * 1e12},
            {"peak_current_ma", deck.peakCurrent * 1e3}, {"capacitance_pf", deck.capacitance * 1e12}, {"events", (double)deck.events}, {"window_ns", (deck.stop - deck.start) * 1e9}, {"nodes", (double)deck.nodes}, {"nodes_read", (double)deck.nodesRead}, {"power_mw", deck.power * 1e3}, {"unmeasured_cells", (double)unmeasured}, {"highest", list}};
}

void analyzePower(const Run& r, double supply, const Activity& activity, const std::string& corner, const QJsonObject& analysis, const RtlFlowTools& tools, const std::atomic<bool>* cancel) {
    bool spef = false;
    std::string log, why;
    std::ostringstream t;
    const fs::path dir = r.signoff / "power";
    const auto failed = [&](const std::string& e) { writeJson(r.signoff / "power.json", {{"state", cancel && *cancel ? "stopped" : "failed"}, {"error", q(e)}, {"analysis", analysis}}); };
    QJsonObject out{{"state", "done"}, {"supply_v", supply}, {"analysis", analysis}, {"activity", activity.test.empty() ? QString("estimated: no test given") : q(activity.test)}};
    try {
        fs::create_directories(dir);
        t << loadDesign(r, tools, &spef, corner);
        if (!activity.recording.empty()) {
            nameAsNetlist(activity.recording, r.results / "6_final.v", dir / "activity.vcd");
            // the clock as the test ran it: the constraints' period would give its tree, and every register's clock pin, another power
            const std::string port = r.record["clock_port"].toString("clk").toStdString();
            QString clock = q(activity.scope + "/" + port);
            const std::string signal = clock.replace('/', '.').toStdString();
            const flow::Vcd recorded = flow::readVcd(activity.recording.string(), false, {signal});
            std::vector<int64_t> rises;
            for (const auto& [code, changes] : recorded.changes)
                for (const auto& x : changes)
                    if (x.value == "1") rises.push_back(x.time);
            if (rises.size() < 3) throw std::runtime_error("the test's recording has no clock at " + signal);
            const double period = double(rises.back() - rises.front()) / double(rises.size() - 1) * recorded.secondsPerUnit * 1e9;
            out["clock_period_ns"] = period;
            t << "create_clock -name [get_name [lindex [all_clocks] 0]] -period " << period / r.pdk->nsPerTimeUnit << " [get_ports " << port << "]\nset_propagated_clock [all_clocks]\n";
            t << "read_vcd -scope " << activity.scope << " activity.vcd\nreport_activity_annotation > annotated.txt\n";
        }
        if (activity.dynamic) t << kCells;
        t << "report_power -format json > power.txt\nreport_power -instances [get_cells *] -format json > cells.txt\n"
             "proc openvlsi_shapes {name file} {\n  set u [[ord::get_db_tech] getDbUnitsPerMicron]\n  set f [open $file w]\n  foreach w [[[ord::get_db_block] findNet $name] getSWires] {\n    foreach b [$w getWires] {\n"
             "      if {[$b isVia]} {\n        set v [$b getTechVia]\n        if {$v == \"NULL\"} {set v [$b getBlockVia]}\n        array unset n\n        array unset s\n"
             "        lassign [$b getViaXY] x y\n        foreach c [$v getBoxes] {\n          set l [$c getTechLayer]\n          set r [list [expr $x+[$c xMin]] [expr $y+[$c yMin]] [expr $x+[$c xMax]] [expr $y+[$c yMax]]]\n"
             "          if {[$l getType] != \"CUT\"} {puts $f \"W [$l getName] [join [lmap q $r {expr double($q)/$u}]]\"; continue}\n          set l [$l getName]\n          incr n($l)\n"
             "          if {![info exists s($l)]} {set s($l) $r} else {lassign $s($l) a b c0 d; lassign $r a1 b1 c1 d1; set s($l) [list [expr min($a,$a1)] [expr min($b,$b1)] [expr max($c0,$c1)] [expr max($d,$d1)]]}\n        }\n"
             "        foreach l [array names n] {puts $f \"V $l $n($l) [join [lmap q $s($l) {expr double($q)/$u}]]\"}\n"
             "      } else {\n        puts $f \"W [[$b getTechLayer] getName] [expr double([$b xMin])/$u] [expr double([$b yMin])/$u] [expr double([$b xMax])/$u] [expr double([$b yMax])/$u]\"\n      }\n    }\n  }\n  close $f\n}\n";
        for (const auto& [net, volts] : {std::pair{"VDD", supply}, {"VSS", 0.0}}) {
            t << "set_pdnsim_net_voltage -net " << net << " -voltage " << volts << "\n";
            t << "analyze_power_grid -net " << net << " -voltage_file ir_" << net << ".csv -enable_em -em_outfile em_" << net << ".csv\nopenvlsi_shapes " << net << " shapes_" << net << ".txt\n";
            if (activity.dynamic) t << "write_pg_spice -net " << net << " grid_" << net << ".sp\n";
        }
        if (!openroad(tools, dir, t.str(), cancel, &log, &why)) return failed(why);

        // The power itself, by kind of cell and cell by cell
        const auto json = [&](const char* name) {
            QFile f(q((dir / name).string()));
            if (!f.open(QIODevice::ReadOnly)) throw std::runtime_error(std::string("OpenSTA wrote no ") + name);
            // a register's name keeps its brackets escaped as Tcl does (\[), which JSON does not know
            const QJsonDocument d = QJsonDocument::fromJson(f.readAll().replace("\\[", "[").replace("\\]", "]"));
            if (d.isNull()) throw std::runtime_error(std::string("OpenSTA's ") + name + " does not read");
            return d;
        };
        const QJsonObject groups = json("power.txt").object();
        if (!groups.contains("Total")) throw std::runtime_error("OpenSTA reported no total power");
        QJsonObject power;
        for (auto it = groups.begin(); it != groups.end(); ++it) {
            const QJsonObject g = it.value().toObject();
            if (g["total"].toDouble() > 0) power[it.key().toLower()] = QJsonObject{{"internal_mw", g["internal"].toDouble() * 1e3}, {"switching_mw", g["switching"].toDouble() * 1e3}, {"leakage_mw", g["leakage"].toDouble() * 1e3}, {"total_mw", g["total"].toDouble() * 1e3}};
        }
        out["power"] = power;
        std::vector<QJsonObject> cells;
        for (const auto& v : json("cells.txt").array()) cells.push_back(v.toObject());
        std::stable_sort(cells.begin(), cells.end(), [](const QJsonObject& a, const QJsonObject& b) { return a["total"].toDouble() > b["total"].toDouble(); });
        QJsonArray top;
        for (size_t k = 0; k < std::min<size_t>(20, cells.size()); ++k) top.append(QJsonObject{{"instance", cells[k]["name"]}, {"total_mw", cells[k]["total"].toDouble() * 1e3}});
        out["highest"] = top;
        if (!activity.recording.empty()) {
            std::ifstream f(dir / "annotated.txt");
            double from = 0, not_ = 0;
            for (std::string word, n; f >> word >> n;) (word == "vcd" ? from : word == "unannotated" ? not_ : from) += std::atof(n.c_str());
            if (!(from > 0)) throw std::runtime_error("the test's recording has none of the design's pins under " + activity.scope);
            out["pins_from_test"] = from / (from + not_);
        }

        // The grid. Read from the voltage files themselves, not the printed report: every node is there
        const CurrentLimits limits = r.pdk->techLef.empty() ? CurrentLimits{} : currentLimits(flow::platformFile(*r.pdk, tools.flowDir, r.pdk->techLef));
        QJsonArray nets;
        for (const auto& [net, rail] : {std::pair{"VDD", supply}, {"VSS", 0.0}}) {
            std::ifstream f(dir / (std::string("ir_") + net + ".csv"));
            if (!f) throw std::runtime_error(std::string("PSM wrote no voltages for ") + net);
            std::string line;
            std::getline(f, line);
            double worst = 0, sum = 0;
            long n = 0;
            std::string where;
            while (std::getline(f, line)) {
                const auto last = line.rfind(',');
                if (last == std::string::npos) continue;
                const double drop = std::fabs(std::atof(line.c_str() + last + 1) - rail);
                sum += drop;
                ++n;
                if (drop > worst) {
                    worst = drop;
                    where = line.substr(0, line.find(','));
                }
            }
            if (!n) throw std::runtime_error(std::string("no node in the voltages of ") + net);
            const fs::path currents = dir / (std::string("em_") + net + ".csv");
            std::ifstream em(currents);
            std::getline(em, line);
            double maxCurrent = 0;
            long resistors = 0;
            while (std::getline(em, line)) {
                const auto last = line.rfind(',');
                if (last == std::string::npos) continue;
                maxCurrent = std::max(maxCurrent, std::fabs(std::atof(line.c_str() + last + 1)));
                ++resistors;
            }
            QJsonObject o{{"net", net}, {"nodes", (double)n}, {"worst_drop_mv", worst * 1e3}, {"average_drop_mv", sum / (double)n * 1e3}, {"worst_percent", supply > 0 ? worst / supply * 100 : 0.0},
                          {"worst_instance", q(where)}, {"max_current_ma", maxCurrent * 1e3}, {"resistors", (double)resistors}};
            if (limits.wire.empty()) o["em_note"] = q(r.pdk->name + "'s technology file gives no current limits");
            else o["em"] = electromigration(currents, dir / (std::string("shapes_") + net + ".txt"), limits);
            nets.append(o);
        }
        if (const auto blocks = flow::macrosOf(*r.pdk, r.results.string(), corner).blocks; !blocks.empty()) {
            QStringList names;
            for (const auto& b : blocks) names << q(b.cell);
            out["blocks_note"] = "what the blocks burn inside is not in these figures (" + names.join(", ") + "): analyze each block's own run";
        }
        out["nets"] = nets;
        if (activity.dynamic) out["dynamic"] = dynamicDrop(r, corner, supply, activity, cells, dir, tools, cancel);
    } catch (const std::exception& e) {
        return failed(e.what());
    }
    writeJson(r.signoff / "power.json", out);
}

}  // namespace

void addSignoffCommands(Registry& r) {
    r.add({"timing_analyze", "Static timing of a run's routed design through OpenSTA, in every mode at every corner of its platform (or those named), with its extracted parasitics: "
                             "per mode and corner (the entries of corners) WNS, TNS, each clock's minimum period and whether it is met; overall the worst of them, and the worst setup "
                             "and hold paths across them step by step, each saying its mode and corner. A mode is a set of constraints (an SDC file); with none given there is one, "
                             "func, the run's own. rc derates the extracted resistance and capacitance at a corner, ocv the delays of early and late paths. analysis in the result is what was asked, to run it again. "
                             "Waits and returns it, or with wait false starts it in the background (poll timing_report).",
           object({{"run", kRun}}, {{"paths", param("integer", "how many paths per group (default 20)")},
                                    {"corners", QJsonObject{{"type", "array"}, {"description", "corner names, as slow, typ, fast (default all the platform has)"}, {"items", QJsonObject{{"type", "string"}}}}},
                                    {"rc", QJsonObject{{"type", "object"}, {"description", "per corner, what to multiply the extracted resistance and capacitance by, as {\"slow\": {\"r\": 1.15, \"c\": 1.1}}; "
                                                                                           "a corner not named keeps what was extracted"}}},
                                    {"ocv", QJsonObject{{"type", "object"}, {"description", "on-chip variation: per corner, what early and late path delays are multiplied by, as {\"slow\": {\"early\": 0.95, \"late\": 1.05}}; "
                                                                                            "the clock path both share is counted once"}}},
                                    {"variation", param("number", "on-chip variation from the cells' own mismatch (lib_variation, run first): each path is held to its mean delay and this many of its standard deviations, 3 say, the cells' independent spreads adding as squares")},
                                    {"crosstalk", param("boolean", "count what neighbouring wires do: arrivals later (earlier for hold) by the neighbours that can switch against (with) each net at the same time; and, as a screen on the high side, the bump on each quiet net (crosstalk.noise). Needs the extracted parasitics")},
                                    {"noise_limit", param("number", "with crosstalk: the largest bump allowed on a quiet net, as a part of the supply (default 0.5)")},
                                    {"modes", QJsonObject{{"type", "array"}, {"description", "the modes, as [{\"name\": \"func\"}, {\"name\": \"scan\", \"sdc\": \"/abs/scan.sdc\"}]; sdc left out is the run's own constraints"},
                                                          {"items", object({{"name", param("string", "the mode's name: letters, digits, _")}}, {{"sdc", param("string", "its constraints: an absolute path")}})}}},
                                    {"wait", param("boolean", "wait for it (default true)")}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               const RtlFlowTools tools = RtlFlowTools::detect();
               if (tools.openroad.empty() || tools.flowDir.empty()) throw std::runtime_error("OpenROAD and the platform are needed: " + tools.missing());
               const int paths = a["paths"].toInt(20);
               if (paths < 1 || paths > 10000) throw std::invalid_argument("paths is 1 to 10000");
               std::vector<std::string> corners;
               for (const auto& v : a["corners"].toArray()) {
                   flow::libertyFor(*run.pdk, v.toString().toStdString());
                   if (v.toString().isEmpty() || std::find(corners.begin(), corners.end(), v.toString().toStdString()) != corners.end()) throw std::invalid_argument("corners are named once each");
                   corners.push_back(v.toString().toStdString());
               }
               if (corners.empty())
                   for (const auto& [name, files] : run.pdk->corners) corners.push_back(name);
               if (corners.empty()) throw std::runtime_error("platform " + run.pdk->name + " has no timing corners");
               const QJsonObject rc = a["rc"].toObject();
               for (auto it = rc.begin(); it != rc.end(); ++it) {
                   if (std::find(corners.begin(), corners.end(), it.key().toStdString()) == corners.end()) throw std::invalid_argument("rc names " + it.key().toStdString() + ", which is not a corner analysed");
                   const QJsonObject f = it.value().toObject();
                   for (const QString& k : f.keys())
                       if (k != "r" && k != "c") throw std::invalid_argument("rc." + it.key().toStdString() + " takes r and c");
                   for (const char* k : {"r", "c"})
                       if (f.contains(k) && !(f[k].isDouble() && f[k].toDouble() > 0 && f[k].toDouble() <= 10)) throw std::invalid_argument("rc." + it.key().toStdString() + "." + k + " is a factor above 0, to 10");
                   if (f.isEmpty()) throw std::invalid_argument("rc." + it.key().toStdString() + " takes r and c");
               }
               const QJsonObject ocv = a["ocv"].toObject();
               for (auto it = ocv.begin(); it != ocv.end(); ++it) {
                   if (std::find(corners.begin(), corners.end(), it.key().toStdString()) == corners.end()) throw std::invalid_argument("ocv names " + it.key().toStdString() + ", which is not a corner analysed");
                   const QJsonObject f = it.value().toObject();
                   const double early = f["early"].toDouble(1), late = f["late"].toDouble(1);
                   for (const QString& k : f.keys())
                       if (k != "early" && k != "late") throw std::invalid_argument("ocv." + it.key().toStdString() + " takes early and late");
                   if (f.isEmpty() || !(early > 0 && early <= 1 && late >= 1 && late <= 10)) throw std::invalid_argument("ocv." + it.key().toStdString() + " takes early, above 0 to 1, and late, from 1");
               }
               static const QRegularExpression modeName("^[A-Za-z0-9_]+$");
               std::vector<std::pair<std::string, fs::path>> modes;
               for (const auto& v : a["modes"].toArray()) {
                   const QJsonObject m = v.toObject();
                   const std::string name = s(m, "name");
                   if (!modeName.match(m["name"].toString()).hasMatch()) throw std::invalid_argument("a mode's name is letters, digits and _: '" + name + "'");
                   for (const auto& [other, file] : modes)
                       if (other == name) throw std::invalid_argument("modes are named once each: " + name);
                   fs::path sdc;
                   if (m.contains("sdc")) {
                       sdc = s(m, "sdc");
                       if (!sdc.is_absolute() || !fs::is_regular_file(sdc)) throw std::invalid_argument("mode " + name + ": no constraints file at the absolute path '" + sdc.string() + "'");
                       if (sdc.string().find_first_of("{}") != std::string::npos) throw std::invalid_argument("mode " + name + ": a path with braces cannot be passed to the tool");
                   }
                   modes.emplace_back(name, sdc);
               }
               if (a.contains("modes") && modes.empty()) throw std::invalid_argument("modes names at least one");
               if (modes.empty()) modes.emplace_back("func", fs::path());
               const bool crosstalk = a["crosstalk"].toBool();
               const double noiseLimit = a["noise_limit"].toDouble(0.5);
               if (a.contains("noise_limit") && !crosstalk) throw std::invalid_argument("noise_limit goes with crosstalk");
               if (!(noiseLimit > 0 && noiseLimit < 1)) throw std::invalid_argument("noise_limit is a part of the supply, between 0 and 1");
               if (crosstalk && !fs::exists(run.results / "6_final.spef")) throw std::runtime_error("the run has no extracted parasitics to find crosstalk in");
               const double sigmas = a["variation"].toDouble(0);
               if (a.contains("variation") && !(sigmas > 0 && sigmas <= 10)) throw std::invalid_argument("variation is how many sigmas, above 0 to 10");
               std::map<std::string, std::string> varied;
               QJsonArray without;  // cells whose variation is not known
               if (sigmas > 0)
                   for (const auto& corner : corners) std::tie(varied[corner], without) = variedLibrary(c, *run.pdk, corner, (run.results / "6_final.v").string());
               std::vector<View> views;
               for (const auto& [mode, sdc] : modes)
                   for (const auto& corner : corners) {
                       const QJsonObject f = rc[q(corner)].toObject();
                       const QJsonObject v = ocv[q(corner)].toObject();
                       views.push_back({mode, corner, sdc, f["r"].toDouble(1), f["c"].toDouble(1), v["early"].toDouble(1), v["late"].toDouble(1), crosstalk, varied[corner], sigmas, noiseLimit});
                   }
               if (!rc.isEmpty() && !fs::exists(run.results / "6_final.spef")) throw std::runtime_error("the run has no extracted parasitics to derate");
               QJsonObject analysis{{"paths", paths}};
               for (const char* k : {"corners", "rc", "ocv", "modes", "crosstalk", "noise_limit", "variation"})
                   if (a.contains(k)) analysis[k] = a[k];
               if (!without.isEmpty()) analysis["without_variation"] = without;
               fs::create_directories(run.signoff);
               writeJson(run.signoff / "timing.json", {{"state", "running"}, {"analysis", analysis}});
               if (!a.contains("wait") || a["wait"].toBool()) {
                   analyzeTiming(run, views, paths, analysis, tools, nullptr);
                   return QJsonValue(readJson(run.signoff / "timing.json"));
               }
               jobs(c).start((run.signoff / "timing").string(), [run, views, paths, analysis, tools](const std::atomic<bool>& cancel) { analyzeTiming(run, views, paths, analysis, tools, &cancel); });
               return QJsonValue(QJsonObject{{"state", "running"}});
           },
           true});
    r.add({"timing_report", "A run's last timing analysis: its state and results (see timing_analyze); an error when it has none.", object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               if (!fs::exists(run.signoff / "timing.json")) throw std::runtime_error("this run has no timing analysis yet (timing_analyze)");
               return QJsonValue(readJson(run.signoff / "timing.json"));
           },
           true});
    r.add({"power_analyze", "A run's power, and what its power grid makes of it. The power by kind of cell and the cells that take most, with the activity of a gate-level test when one is given (its "
                            "recording, its clock as the test ran it), else OpenSTA's estimate. Through OpenROAD's PSM, net by net: worst and average IR drop and where; the largest current, and electromigration: each wire's and via's "
                            "current against the process's limit for its width or cuts. supply_v defaults to the platform's. Waits and returns it, or with wait false starts it in the background (poll power_report).",
           object({{"run", kRun}}, {{"supply_v", param("number", "the supply, in volts")}, {"test", param("string", "a gate-level test of this run, <name>/run.N: its activity")},
                                    {"dut", param("string", "the design's instance in that test, as tb.dut (default: as the test was run)")}, {"corner", param("string", "a corner's Liberty (default the platform's nominal)")},
                                    {"dynamic", param("boolean", "with a test: also the drop over time, each cell drawing its current as the test says it switched, in TreeSPICE, over the test's busiest clock cycle")},
                                    {"step_ps", param("number", "with dynamic: the time step (default 10)")}, {"cycle", param("integer", "with dynamic: the clock cycle of the test to look at, from 0, instead of its busiest")},
                                    {"package", param("object", "with dynamic: {r_mohm, l_nh}, the resistance and inductance of each supply's way from the board to the die, its bond wires and leads together (default none: ideal at the die)")}, {"wait", param("boolean", "wait for it (default true)")}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               const RtlFlowTools tools = RtlFlowTools::detect();
               if (tools.openroad.empty() || tools.flowDir.empty()) throw std::runtime_error("OpenROAD and the platform are needed: " + tools.missing());
               const double supply = a.contains("supply_v") ? a["supply_v"].toDouble() : run.pdk->supplyVolts;
               if (!(supply > 0)) throw std::invalid_argument("the supply must be above 0 V");
               Activity activity;
               if (a.contains("test")) {
                   static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$"), path("^[A-Za-z_][A-Za-z0-9_$]*([.][A-Za-z_][A-Za-z0-9_$]*)*$");
                   activity.test = s(a, "test");
                   if (!name.match(a["test"].toString()).hasMatch()) throw std::invalid_argument("a test run is named <name>/run.N");
                   const fs::path dir = fs::absolute(fs::path(c.workspace.file()).parent_path()) / "testing" / activity.test;
                   const QJsonObject rec = fs::exists(dir / "run.json") ? readJson(dir / "run.json") : QJsonObject();
                   activity.recording = dir / "dump.vcd";
                   if (rec.isEmpty() || !fs::exists(activity.recording)) throw std::invalid_argument("no recording of a test " + activity.test);
                   if (rec["level"] != "gate" || rec["flow_run"] != a["run"]) throw std::invalid_argument(activity.test + " is not a gate-level test of " + s(a, "run"));
                   const QString dut = a.contains("dut") ? a["dut"].toString() : rec["dut"].toString();
                   if (!path.match(dut).hasMatch()) throw std::invalid_argument("give dut: the design's instance in the test, as tb.dut");
                   activity.scope = dut.split('.').join('/').toStdString();
               }
               if (a["dynamic"].toBool()) {
                   if (activity.recording.empty()) throw std::invalid_argument("dynamic needs a gate-level test of this run: when each cell switches is what it is made of");
                   if (!(run.pdk->cellCapacitance > 0)) throw std::invalid_argument("what " + run.pdk->name + "'s cells put between the supplies is not known: no dynamic drop on it yet");
                   const double step = a["step_ps"].toDouble(10);
                   if (!(step >= 0.1 && step <= 1000)) throw std::invalid_argument("step_ps is 0.1 to 1000");
                   activity.dynamic = true;
                   activity.simulator = c.simulator;
                   activity.stepSeconds = step * 1e-12;
                   const QJsonObject package = a["package"].toObject();
                   for (const auto& k : package.keys())
                       if ((k != "r_mohm" && k != "l_nh") || !(package[k].toDouble(-1) >= 0)) throw std::invalid_argument("package is {r_mohm, l_nh}, each 0 or more");
                   activity.packageOhm = package["r_mohm"].toDouble() * 1e-3, activity.packageHenry = package["l_nh"].toDouble() * 1e-9;
                   if (a.contains("cycle") && a["cycle"].toInt(-1) < 0) throw std::invalid_argument("cycle is counted from 0");
                   activity.cycle = a["cycle"].toInt(-1);
               } else if (a.contains("step_ps") || a.contains("cycle") || a.contains("package")) throw std::invalid_argument("step_ps, cycle and package go with dynamic");
               const std::string corner = s(a, "corner");
               flow::libertyFor(*run.pdk, corner);
               QJsonObject analysis;
               for (const char* k : {"supply_v", "test", "dut", "corner", "dynamic", "step_ps", "cycle", "package"})
                   if (a.contains(k)) analysis[k] = a[k];
               fs::create_directories(run.signoff);
               writeJson(run.signoff / "power.json", {{"state", "running"}, {"analysis", analysis}});
               if (!a.contains("wait") || a["wait"].toBool()) {
                   analyzePower(run, supply, activity, corner, analysis, tools, nullptr);
                   return QJsonValue(readJson(run.signoff / "power.json"));
               }
               jobs(c).start((run.signoff / "power").string(), [run, supply, activity, corner, analysis, tools](const std::atomic<bool>& cancel) { analyzePower(run, supply, activity, corner, analysis, tools, &cancel); });
               return QJsonValue(QJsonObject{{"state", "running"}});
           },
           true});
    r.add({"power_report", "A run's last power-grid analysis: its state and results (see power_analyze); an error when it has none.", object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               if (!fs::exists(run.signoff / "power.json")) throw std::runtime_error("this run has no power-grid analysis yet (power_analyze)");
               return QJsonValue(readJson(run.signoff / "power.json"));
           },
           true});
    r.add({"power_map", "The voltage drop at every node of a power net, for a map: [x, y, drop] in microns and millivolts, with the worst.", object({{"run", kRun}, {"net", param("string", "VDD or VSS; or dynamic, each cell's worst moment between the two")}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               const QString net = a["net"].toString();
               if (net != "VDD" && net != "VSS" && net != "dynamic") throw std::invalid_argument("net is VDD, VSS or dynamic");
               const QJsonObject report = fs::exists(run.signoff / "power.json") ? readJson(run.signoff / "power.json") : QJsonObject{};
               if (!report.contains("supply_v")) throw std::runtime_error("this run has no finished power-grid analysis (power_analyze)");
               if (net == "dynamic" && !report.contains("dynamic")) throw std::runtime_error("this run's power was not analyzed over time (power_analyze with dynamic)");
               const double rail = net != "VSS" ? report["supply_v"].toDouble() : 0.0;
               std::ifstream f(run.signoff / "power" / (net == "dynamic" ? "dynamic.csv" : "ir_" + net.toStdString() + ".csv"));
               if (!f) throw std::runtime_error("no voltages for " + net.toStdString());
               std::string line;
               std::getline(f, line);
               QJsonArray nodes;
               double worst = 0;
               while (std::getline(f, line)) {
                   // Instance, terminal, layer, x, y, voltage
                   std::istringstream cells(line);
                   std::string cell;
                   std::vector<std::string> v;
                   while (std::getline(cells, cell, ',')) v.push_back(cell);
                   if (v.size() != 6) continue;
                   const double drop = std::fabs(std::atof(v[5].c_str()) - rail) * 1e3;
                   worst = std::max(worst, drop);
                   nodes.append(QJsonArray{std::atof(v[3].c_str()), std::atof(v[4].c_str()), drop});
               }
               return QJsonValue(QJsonObject{{"net", net}, {"worst_mv", worst}, {"nodes", nodes}});
           },
           true});
    r.add({"flow_stage_layout", "Brings a run's layout at a stage (floorplan, place, cts or route) into a library of its own, standard cells' own layouts merged in, with the platform's layer colours; returns the library, cell and view.",
           object({{"run", kRun}, {"stage", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"floorplan", "place", "cts", "route"}}, {"description", "the stage"}}}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               static const std::map<QString, std::string> odbs = {{"floorplan", "2_floorplan.odb"}, {"place", "3_place.odb"}, {"cts", "4_cts.odb"}, {"route", "5_route.odb"}};
               const auto odb = odbs.find(a["stage"].toString());
               if (odb == odbs.end()) throw std::invalid_argument("a stage is floorplan, place, cts or route");
               if (!fs::exists(run.results / odb->second)) throw std::runtime_error("this run has no " + odb->second);
               const std::string design = s(run.record, "design"), top = s(run.record, "top"), stage = s(a, "stage");
               const std::string library = design + "_run" + run.dir.filename().string().substr(4) + "_" + stage;
               const QJsonObject out{{"library", q(library)}, {"cell", q(top)}, {"view", "layout"}};
               const fs::path file = run.dir / ("layout_" + stage + ".oalib");
               const auto known = c.workspace.libraries();
               if (std::find(known.begin(), known.end(), library) != known.end()) return QJsonValue(out);
               if (fs::exists(file)) {
                   c.workspace.defineLibrary(library, file.string());
                   return QJsonValue(out);
               }
               const RtlFlowTools tools = RtlFlowTools::detect();
               if (tools.openroad.empty() || tools.klayout.empty() || tools.flowDir.empty()) throw std::runtime_error("OpenROAD, KLayout and the platform are needed: " + tools.missing());
               const fs::path dir = run.signoff / "stages" / stage;
               std::string log, why;
               if (!openroad(tools, dir, "read_db " + (run.results / odb->second).string() + "\nwrite_def stage.def\n", nullptr, &log, &why)) throw std::runtime_error("OpenROAD: " + why);
               const fs::path tech = run.dir / "objects" / s(run.record, "platform") / design / "base" / "klayout.lyt";
               if (!fs::exists(tech)) throw std::runtime_error("this run has no KLayout technology (" + tech.string() + ")");
               std::string cells;
               for (const auto& g : run.pdk->cellGds) cells += (cells.empty() ? "" : " ") + flow::platformFile(*run.pdk, tools.flowDir, g);
               acutesim::orchestration::Subprocess k(tools.klayout, {"-zz", "-rd", "design_name=" + top, "-rd", "in_def=" + (dir / "stage.def").string(), "-rd", "in_files=" + cells, "-rd", "seal_file=", "-rd",
                                                                    "out_file=" + (dir / "stage.gds").string(), "-rd", "tech_file=" + tech.string(), "-rd", "layer_map=", "-r", (fs::path(tools.flowDir) / "util" / "def2stream.py").string()});
               k.setWorkingDirectory(dir.string());
               if (!tools.binDir.empty()) {
                   const char* path = std::getenv("PATH");
                   k.setEnvironment({{"PATH", tools.binDir + ":" + (path ? path : "")}});
               }
               const auto res = k.run();
               std::ofstream(dir / "stream.log") << res.stdout_output << res.stderr_output;
               if (res.exit_code != 0 || !fs::exists(dir / "stage.gds")) throw std::runtime_error("KLayout could not stream this stage: see " + (dir / "stream.log").string());
               oadb::Library& l = c.workspace.createLibrary(library, file.string());
               const std::string lyp = run.pdk->layerProperties.empty() ? std::string() : flow::platformFile(*run.pdk, tools.flowDir, run.pdk->layerProperties);
               importGds(l, (dir / "stage.gds").string(), lyp);
               if (!run.pdk->tech.empty()) l.setLibraryProp("tech", "\"" + run.pdk->tech + "\"");
               return QJsonValue(out);
           }});
    r.add({"flow_artifacts", "The files an implementation run made, stage by stage: netlists, databases, constraints, parasitics, GDS, reports. For tools outside this app.", object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const Run run = runOf(c, a);
               QJsonObject out;
               const auto list = [](const fs::path& d) {
                   QJsonArray files;
                   if (fs::is_directory(d)) {
                       std::vector<std::string> names;
                       for (const auto& e : fs::recursive_directory_iterator(d))  // sign-off keeps a folder per corner
                           if (e.is_regular_file()) names.push_back(e.path().string());
                       std::sort(names.begin(), names.end());
                       for (const auto& n : names) files.append(q(n));
                   }
                   return files;
               };
               const fs::path tail = fs::path(s(run.record, "platform")) / s(run.record, "design") / "base";
               out["results"] = list(run.dir / "results" / tail);
               out["reports"] = list(run.dir / "reports" / tail);
               out["logs"] = list(run.dir / "logs" / tail);
               out["signoff"] = list(run.signoff / "timing");
               QJsonArray power = list(run.signoff / "power");
               for (const auto& v : power) out["signoff"] = [&] { QJsonArray j = out["signoff"].toArray(); j.append(v); return j; }();
               return QJsonValue(out);
           },
           true});
}

}  // namespace cmd
