// Netlisting and simulation commands: a schematic (or config) to SPICE, run on TreeSPICE, results read back
#include "cmd/registry.h"
#include "oadb/oadb.h"
#include "sim/calc.h"
#include "sim/netlist.h"
#include "sim/run.h"
#include "sim/veriloga.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>

namespace cmd {

namespace {

namespace fs = std::filesystem;

std::string s(const QJsonObject& a, const char* key) { return a[key].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }

const QJsonObject kLib = param("string", "library name"), kCell = param("string", "cell name"),
                  kView = param("string", "view name: a schematic, or a config naming one");

// The cards a test bench may add after the netlist: analyses and their controls, one card each; `analysis` is set
// when it is one
std::string card(const QJsonValue& v, bool& analysis) {
    static const std::set<std::string> analyses = {".op", ".dc", ".ac", ".tran", ".noise", ".pz", ".sens", ".tf", ".stb", ".sp", ".pss", ".pac", ".pnoise", ".hb"};
    static const std::set<std::string> allowed = {".op", ".dc", ".ac", ".tran", ".noise", ".pz", ".sens", ".tf", ".stb", ".sp", ".pss", ".pac", ".pnoise", ".hb", ".options", ".option",
                                                  ".temp", ".param", ".ic", ".nodeset", ".save", ".include", ".lib", ".model", ".meas", ".measure"};
    const std::string c = v.toString().toStdString();
    std::string kw = c.substr(0, c.find_first_of(" \t"));
    for (auto& ch : kw) ch = (char)std::tolower((unsigned char)ch);
    if (c.find_first_of("\r\n") != std::string::npos || !allowed.count(kw))
        throw std::invalid_argument("card '" + c + "': one line starting with .op .dc .ac .tran .noise .pz .sens .tf .stb .sp .pss .pac .pnoise .hb .options .temp .param .ic "
                                    ".nodeset .save .include .lib .model or .meas");
    analysis = analysis || analyses.count(kw);
    return c;
}

fs::path simulationRoot(Context& c) { return fs::absolute(fs::path(c.workspace.file()).parent_path() / "simulation"); }


QJsonObject summary(const sim::Plot& p, int index) {
    QJsonArray names;
    for (const auto& n : p.vectors) names.append(q(n));
    QJsonObject o{{"index", index}, {"name", q(p.name)}, {"complex", p.complex}, {"vectors", names},
                  {"points", p.data.empty() ? 0 : (int)p.data[0].size()}};
    if (!p.complex && !p.data.empty() && p.data[0].size() == 1) {  // an operating point, a transfer function: the numbers
        QJsonObject values;
        for (size_t k = 0; k < p.vectors.size(); ++k) values[q(p.vectors[k])] = p.data[k][0].real();
        o["values"] = values;
    }
    return o;
}

// A config as a netlist resolves it (config_get, and what config_set returns)
QJsonObject configJson(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view) {
    const sim::ConfigInfo info = sim::configInfo(ws, lib, cell, view);
    QJsonArray list, cells;
    for (const auto& v : info.viewList) list.append(q(v));
    QJsonObject bindings;
    for (const auto& [key, v] : info.bindings) bindings[q(key)] = q(v);
    for (const auto& entry : info.cells) {
        QJsonArray views;
        for (const auto& v : entry.views) views.append(q(v));
        QJsonObject o{{"library", q(entry.lib)}, {"cell", q(entry.cell)}, {"placed", entry.placed}, {"views", views}, {"bound", entry.bound}};
        if (entry.error.empty()) o["uses"] = q(entry.uses);
        else o["error"] = q(entry.error);
        cells.append(o);
    }
    QJsonObject instances;
    for (const auto& [path, v] : info.instances) instances[q(path)] = q(v);
    return {{"top", q(info.top)}, {"viewList", list}, {"bindings", bindings}, {"instances", instances}, {"cells", cells}};
}

}  // namespace

// A simulation's directory: under simulation/, or a transistor-level test's under testing/ (test_spice). Nowhere else.
std::string runDirectory(Context& c, const std::string& run) {
    std::error_code e;
    const fs::path dir = fs::weakly_canonical(fs::path(run), e);
    for (const fs::path& base : {simulationRoot(c), simulationRoot(c).parent_path() / "testing"}) {
        std::error_code b;
        const fs::path root = fs::weakly_canonical(base, b);
        const auto [r, d] = std::mismatch(root.begin(), root.end(), dir.begin(), dir.end());
        if (!e && !b && r == root.end() && fs::is_regular_file(dir / "out.raw")) return dir.string();
    }
    throw std::invalid_argument("no run '" + run + "' under " + simulationRoot(c).string() + " or a transistor-level test's under testing/");
}

void addSimulationCommands(Registry& r) {
    const QJsonObject kVa = param("string", "the veriloga view (default veriloga)");
    r.add({"veriloga_set", "Writes a cell's behaviour in Verilog-A: the text of a veriloga view, made if need be, with its module's ports as the view's pins (symbol_generate makes a symbol from them). It is compiled (OpenVAF) and "
                           "saved either way: errors holds what the compiler said, empty when it is good. A netlist takes the cell by it where a config's view list or binding says so, or when it has nothing else; an instance's "
                           "parameters are the module's.",
           object({{"library", kLib}, {"cell", kCell}, {"source", param("string", "the text: `include \"disciplines.vams\", then one module")}}, {{"view", kVa}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = c.workspace.library(s(a, "library"));
               const std::string cell = s(a, "cell"), view = a.contains("view") ? s(a, "view") : "veriloga", source = s(a, "source");
               std::string errors;
               sim::VerilogA module;
               try {
                   module = sim::readVerilogA(source);
                   sim::compileVerilogA(source, (fs::absolute(fs::path(c.workspace.file()).parent_path()) / "veriloga" / (l.name() + "_" + cell)).string());
               } catch (const std::exception& e) { errors = e.what(); }
               l.change("write " + cell + "/" + view, [&] {
                   const auto views = l.views(cell);
                   const auto at = std::find_if(views.begin(), views.end(), [&](const auto& v) { return v.name == view; });
                   if (at == views.end()) l.createView(cell, view, "veriloga");
                   else if (at->type != "veriloga") throw std::invalid_argument(cell + "/" + view + " is a " + at->type + " view");
                   const QByteArray text = QJsonDocument(QJsonArray{a["source"]}).toJson(QJsonDocument::Compact);
                   l.setProp(cell, view, "source", text.mid(1, text.size() - 2).toStdString());
                   if (module.module.empty()) return;  // not to be read yet: the pins stay
                   for (const auto& p : l.pins(cell, view)) l.deleteObject(cell, view, "pin", std::to_string(p.id));
                   int64_t y = 0;
                   for (const auto& p : module.ports) l.addPin(cell, view, {0, p.name, p.direction, {0, y -= 100}});
               });
               QJsonArray ports, parameters;
               for (const auto& p : module.ports) ports.append(QJsonObject{{"name", q(p.name)}, {"direction", q(p.direction)}});
               for (const auto& p : module.parameters) parameters.append(q(p));
               return QJsonValue(QJsonObject{{"view", q(view)}, {"module", q(module.module)}, {"ports", ports}, {"parameters", parameters}, {"errors", q(errors)}});
           }});
    r.add({"veriloga_get", "A veriloga view's text.", object({{"library", kLib}, {"cell", kCell}}, {{"view", kVa}}),
           [](Context& c, const QJsonObject& a) {
               const std::string view = a.contains("view") ? s(a, "view") : "veriloga";
               oadb::Library& l = c.workspace.library(s(a, "library"));
               if (l.viewType(s(a, "cell"), view) != "veriloga") throw std::invalid_argument(s(a, "cell") + "/" + view + " is not a veriloga view");
               const auto text = l.prop(s(a, "cell"), view, "source");
               return text ? QJsonDocument::fromJson(QByteArray::fromStdString("[" + *text + "]")).array().at(0) : QJsonValue("");
           },
           true});
    r.add({"netlist", "Returns a schematic's (or a config view's) hierarchy as SPICE for TreeSPICE.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}}),
           [](Context& c, const QJsonObject& a) { return QJsonValue(q(sim::netlist(c.workspace, s(a, "library"), s(a, "cell"), s(a, "view")))); },
           true});
    r.add({"config_get", "A config view as a netlist resolves it (a hierarchy editor's table): its top, view list and bindings, and every cell its hierarchy places with the "
                         "views a netlist could use for it (schematic and extracted views, spice for a primitive), the one it gets, whether a binding chose it, and the reason "
                         "when it gets none. On a schematic view: the same under the default view list.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}}),
           [](Context& c, const QJsonObject& a) { return QJsonValue(configJson(c.workspace, s(a, "library"), s(a, "cell"), s(a, "view"))); },
           true});
    r.add({"config_set", "Writes a config view, creating it when the cell has none of that name: its top (the schematic a netlist starts from), its view list (the order "
                         "views are tried in for each cell), and its bindings (a cell's view ahead of the list, or one instance's ahead of both; the whole map, so one left out is unbound). What is not "
                         "given stays. One undo step. Returns it as config_get does.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}},
                  {{"top", param("string", "the schematic it starts from: lib/cell/view")},
                   {"viewList", QJsonObject{{"type", "array"}, {"description", "view names in the order tried, as [\"extracted\", \"schematic\", \"spice\"]"}, {"items", QJsonObject{{"type", "string"}}}}},
                   {"bindings", QJsonObject{{"type", "object"}, {"description", "a cell's view ahead of the list: {\"lib/cell\": \"view\"}"}}},
                   {"instances", QJsonObject{{"type", "object"}, {"description", "one instance's view ahead of both, by its path from the top: {\"I1\": \"extracted\", \"I2/X3\": \"schematic\"}; the whole map"}}}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = c.workspace.library(s(a, "library"));
               const std::string cell = s(a, "cell"), view = s(a, "view");
               bool exists = false;
               for (const auto& v : l.views(cell))
                   if (v.name == view) {
                       if (v.type != "config") throw std::invalid_argument(view + " is a " + v.type + " view of " + cell + ", not a config");
                       exists = true;
                   }
               if (a.contains("top")) {
                   const QStringList parts = a["top"].toString().split('/');
                   if (parts.size() != 3) throw std::invalid_argument("top is lib/cell/view");
                   if (c.workspace.library(parts[0].toStdString()).viewType(parts[1].toStdString(), parts[2].toStdString()) != "schematic")
                       throw std::invalid_argument("the top " + s(a, "top") + " is not a schematic");
               }
               if (a.contains("viewList")) {
                   if (a["viewList"].toArray().isEmpty()) throw std::invalid_argument("a view list names at least one view");
                   for (const auto& v : a["viewList"].toArray())
                       if (v.toString().isEmpty()) throw std::invalid_argument("a view list holds view names");
               }
               const QJsonObject bindings = a["bindings"].toObject();
               for (auto it = bindings.begin(); it != bindings.end(); ++it)
                   if (it.key().split('/').size() != 2 || !it.value().isString() || it.value().toString().isEmpty())
                       throw std::invalid_argument("a binding is \"lib/cell\": \"view\", and '" + it.key().toStdString() + "' is not");
               const QJsonObject instances = a["instances"].toObject();
               for (auto it = instances.begin(); it != instances.end(); ++it)
                   if (it.key().isEmpty() || it.key().startsWith('/') || it.key().endsWith('/') || !it.value().isString() || it.value().toString().isEmpty())
                       throw std::invalid_argument("an instance's binding is \"I1/X2\": \"view\", and '" + it.key().toStdString() + "' is not");
               const auto text = [](const QJsonValue& v) {
                   const QByteArray j = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
                   return j.mid(1, j.size() - 2).toStdString();
               };
               l.change("config " + cell + "/" + view, [&] {
                   if (!exists) l.createView(cell, view, "config");
                   for (const char* key : {"top", "viewList", "bindings", "instances"})
                       if (a.contains(key)) l.setProp(cell, view, key, text(a[key]));
               });
               return QJsonValue(configJson(c.workspace, s(a, "library"), cell, view));
           }});
    r.add({"simulate", "Netlists a schematic or config, adds the cards (analyses, .options, .include, ...) and runs it on TreeSPICE "
                       "in a worker process; returns the run directory and each analysis' vectors (an operating point's values).",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView},
                   {"cards", QJsonObject{{"type", "array"}, {"description", "SPICE cards, one each: \".tran 1n 100n\", \".options reltol=1e-4\", ..."},
                                         {"items", QJsonObject{{"type", "string"}}}}}},
                  {{"timeout", param("integer", "seconds (default 600)")}}),
           [](Context& c, const QJsonObject& a) {
               std::string text = sim::netlist(c.workspace, s(a, "library"), s(a, "cell"), s(a, "view"));
               bool analysis = false;
               for (const auto& v : a["cards"].toArray()) text += card(v, analysis) + "\n";
               if (!analysis) throw std::invalid_argument("no analysis among the cards (.op, .dc, .ac, .tran, ...)");
               text += ".end\n";
               const int timeout = a.contains("timeout") ? a["timeout"].toInt() : 600;
               if (timeout <= 0) throw std::invalid_argument("timeout: a positive number of seconds");
               const fs::path base = simulationRoot(c) / s(a, "library") / s(a, "cell") / s(a, "view");
               fs::create_directories(base);
               fs::path dir;
               for (int n = 1;; ++n)  // the next free runN (atomic: another process may be starting one)
                   if (fs::create_directory(dir = base / ("run" + std::to_string(n)))) break;
               // ponytail: the caller waits for the run (right for scripts and MCP); ADE Explorer runs it in the background
               const sim::Run run = sim::simulate(c.simulator, dir.string(), text, std::chrono::seconds(timeout));
               QJsonArray plots;
               for (size_t k = 0; k < run.plots.size(); ++k) plots.append(summary(run.plots[k], (int)k));
               return QJsonValue(QJsonObject{{"run", q(dir.string())}, {"plots", plots}});
           },
           true});
    r.add({"results_get", "Returns a run's vectors for one analysis (by index): real values, or {re, im} for an AC analysis.",
           object({{"run", param("string", "the run directory simulate returned")}, {"plot", param("integer", "the analysis' index")}},
                  {{"vectors", QJsonObject{{"type", "array"}, {"description", "names (default: all)"}, {"items", QJsonObject{{"type", "string"}}}}}}),
           [](Context& c, const QJsonObject& a) {
               const auto plots = sim::readRaw((fs::path(runDirectory(c, s(a, "run"))) / "out.raw").string());
               const int k = a["plot"].toInt();
               if (k < 0 || k >= (int)plots.size()) throw std::invalid_argument("no plot " + std::to_string(k) + " (the run has " + std::to_string(plots.size()) + ")");
               const sim::Plot& p = plots[(size_t)k];
               std::set<std::string> want;
               for (const auto& v : a["vectors"].toArray()) want.insert(v.toString().toStdString());
               const bool all = want.empty();
               QJsonObject out;
               for (size_t v = 0; v < p.vectors.size(); ++v) {
                   if (!all && !want.erase(p.vectors[v])) continue;
                   QJsonArray re, im;
                   for (const auto& x : p.data[v]) re.append(x.real()), im.append(x.imag());
                   out[q(p.vectors[v])] = p.complex ? QJsonValue(QJsonObject{{"re", re}, {"im", im}}) : QJsonValue(re);
               }
               if (!want.empty()) throw std::invalid_argument("plot " + std::to_string(k) + " has no vector " + *want.begin());
               return QJsonValue(QJsonObject{{"name", q(p.name)}, {"complex", p.complex}, {"vectors", out}});
           },
           true});
    r.add({"wave_eval", "Evaluates a calculator expression (VT(out), riseTime(VT(out)), dB20(VF(out)), ...) on a run's results: "
                        "a number, {re, im}, or a waveform {x, y} ({x, re, im} when complex).",
           object({{"run", param("string", "the run directory (simulate's run, or an ADE point's dir)")},
                   {"expression", param("string", "a calculator expression (sim/calc.h)")}},
                  {{"explain", param("boolean", "also return the derivation: {value, steps} (default false)")}}),
           [](Context& c, const QJsonObject& a) {
               const auto plots = sim::readRaw((fs::path(runDirectory(c, s(a, "run"))) / "out.raw").string());
               std::vector<std::string> steps;
               const sim::Wave w = sim::evaluate(s(a, "expression"), sim::resultsLookup(plots), &steps);
               const bool complex = std::any_of(w.y.begin(), w.y.end(), [](const std::complex<double>& v) { return v.imag() != 0; });
               QJsonValue value;
               if (w.scalar()) {
                   value = complex ? QJsonValue(QJsonObject{{"re", w.y[0].real()}, {"im", w.y[0].imag()}}) : QJsonValue(w.y[0].real());
               } else {
                   QJsonArray x, re, im;
                   for (const double v : w.x) x.append(v);
                   for (const auto& v : w.y) re.append(v.real()), im.append(v.imag());
                   value = complex ? QJsonObject{{"x", x}, {"re", re}, {"im", im}} : QJsonObject{{"x", x}, {"y", re}};
               }
               if (!a["explain"].toBool()) return value;
               QJsonArray st;
               for (const auto& t : steps) st.append(q(t));
               return QJsonValue(QJsonObject{{"value", value}, {"steps", st}});
           },
           true});
}

}  // namespace cmd
