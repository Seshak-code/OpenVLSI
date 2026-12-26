// The Verify stage: Pegasus's role. DRC and LVS of a layout view through its process's own KLayout decks, and what they found, in
// a form the layout viewer can walk. Runs are directories (verification/<library>_<cell>/<kind>.N: run.json, deck.log, reports).
#include "cmd/devices.h"
#include "cmd/registry.h"
#include "flow/rtl_flow.h"
#include "flow/subprocess.h"
#include "layout/gds.h"
#include "layout/drc.h"
#include "layout/field.h"
#include "layout/tech.h"
#include "oadb/oadb.h"
#include "sch/schematic.h"
#include "sim/ade.h"
#include "sim/netlist.h"

#include <QFile>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QXmlStreamReader>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

namespace cmd {

namespace {

namespace fs = std::filesystem;
using namespace acutesim::compute::orchestration;

const QJsonObject kLib = param("string", "library name"), kCell = param("string", "cell name"), kView = param("string", "the layout view (default \"layout\")");
const QJsonObject kRun = param("string", "a verification run: <library>_<cell>/drc.N or lvs.N");

std::string s(const QJsonObject& a, const char* key) { return a[key].toString().toStdString(); }
QString q(const std::string& text) { return QString::fromStdString(text); }
std::string viewOf(const QJsonObject& a) { return a.contains("view") ? s(a, "view") : "layout"; }
double now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
fs::path base(Context& c) { return fs::absolute(fs::path(c.workspace.file()).parent_path()); }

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

void writeRecord(const fs::path& dir, const QJsonObject& rec) {
    const fs::path tmp = dir / "run.json.tmp";
    std::ofstream(tmp) << QJsonDocument(rec).toJson().toStdString();
    fs::rename(tmp, dir / "run.json");
}

fs::path runPath(Context& c, const QJsonObject& a) {
    static const QRegularExpression name("^[A-Za-z0-9_]+/(drc|lvs)\\.[0-9]+$");
    if (!name.match(a["run"].toString()).hasMatch()) throw std::invalid_argument("a verification run is named <library>_<cell>/drc.N or lvs.N");
    const fs::path d = base(c) / "verification" / s(a, "run");
    if (!fs::is_directory(d)) throw std::invalid_argument("no verification run " + s(a, "run"));
    return d;
}

fs::path newRun(Context& c, const std::string& library, const std::string& cell, const std::string& kind, std::string* name) {
    const fs::path dir = base(c) / "verification" / (library + "_" + cell);
    fs::create_directories(dir);
    int n = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string f = e.path().filename().string();
        if (f.rfind(kind + ".", 0) == 0) n = std::max(n, std::atoi(f.c_str() + kind.size() + 1));
    }
    while (!fs::create_directory(dir / (kind + "." + std::to_string(++n)))) {}
    *name = library + "_" + cell + "/" + kind + "." + std::to_string(n);
    return dir / (kind + "." + std::to_string(n));
}

// A process run from a deck: its log into deck.log. False with the reason.
bool runDeck(const RtlFlowTools& tools, const fs::path& dir, const std::vector<std::string>& args, const std::atomic<bool>* cancel, std::string* why) {
    acutesim::orchestration::Subprocess p(tools.klayout, args);
    p.setWorkingDirectory(dir.string());
    p.setTimeout(std::chrono::hours(4));  // a whole chip's deck takes ten minutes and more; a person stops it sooner
    if (!tools.binDir.empty()) {
        const char* path = std::getenv("PATH");
        p.setEnvironment({{"PATH", tools.binDir + ":" + (path ? path : "")}});
    }
    if (cancel) p.setCancelFlag(cancel);
    std::ofstream log(dir / "deck.log");
    const auto print = [&](const std::string& text) { log << text << std::flush; };  // as it comes, for who watches
    const auto r = p.runWithStreaming(print, print);
    if (r.exit_code != 0) {
        *why = r.timed_out ? std::string("the deck was stopped after four hours") : "the deck stopped with exit " + std::to_string(r.exit_code) + "; see its log";
        return false;
    }
    return true;
}

// A SPICE value in a schematic's parameter, as CDL takes it: passed through once it reads as a number with a unit
std::string plainValue(const std::string& value, const std::string& what) {
    char* end = nullptr;
    std::strtod(value.c_str(), &end);
    if (end == value.c_str()) throw std::invalid_argument(what + " '" + value + "' is an expression; LVS needs its value");
    return value;
}

// A cell's own LVS netlist (a "cdl" cell property: its .SUBCKT, as a PDK's standard cell has): its ports in order
std::vector<std::string> cdlPorts(const std::string& cdl, const std::string& cell) {
    std::istringstream in(cdl);
    std::string line, joined;
    bool inHead = false;
    while (std::getline(in, line)) {
        if (inHead && !line.empty() && line[0] == '+') { joined += " " + line.substr(1); continue; }
        if (inHead) break;
        std::istringstream w(line);
        std::string head, name;
        w >> head >> name;
        for (auto& ch : head) ch = (char)std::toupper((unsigned char)ch);
        if (head == ".SUBCKT" && name == cell) { joined = line; inHead = true; }
    }
    if (joined.empty()) throw std::invalid_argument("the cdl of " + cell + " holds no .SUBCKT " + cell);
    std::istringstream w(joined);
    std::vector<std::string> ports;
    std::string word;
    w >> word >> word;  // .SUBCKT name
    while (w >> word)
        if (word.find('=') == std::string::npos) ports.push_back(word);
    return ports;
}

// A PDK cell's transistors from its CDL's .SUBCKT, as instances of the device library's cells; each net it names goes to `net`.
// Anything but a transistor (a resistor, a diode, a cell it places) is an error: extraction would leave it out.
std::vector<oadb::Instance> cdlTransistors(oadb::Workspace& ws, const oadb::Library& l, const std::string& cell, const std::function<void(const std::string&)>& net) {
    const auto cdl = l.cellProp(cell, "cdl");
    if (!cdl) throw std::runtime_error(cell + " has no cdl to extract against");
    const std::string text = QJsonDocument::fromJson(QByteArray::fromStdString("[" + *cdl + "]")).array()[0].toString().toStdString();
    for (const auto& p : cdlPorts(text, cell)) net(p);
    std::vector<std::string> lines;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line[0] == '+' && !lines.empty()) lines.back() += " " + line.substr(1);
        else lines.push_back(line);
    }
    std::vector<oadb::Instance> out;
    bool inside = false;
    for (const auto& line : lines) {
        std::istringstream words(line);
        std::vector<std::string> w;
        for (std::string x; words >> x;) w.push_back(x);
        if (w.empty() || w[0][0] == '*') continue;
        const std::string first = QString::fromStdString(w[0]).toLower().toStdString();
        if (first == ".subckt") inside = w.size() > 1 && w[1] == cell;
        else if (first == ".ends") inside = false;
        if (!inside || first[0] == '.') continue;
        if (first[0] != 'm' || w.size() < 6) throw std::runtime_error(cell + "'s CDL has " + w[0] + ": only a cell of transistors is extracted from its CDL yet");
        oadb::Instance i;
        i.name = w[0];
        i.cell = w[5];
        i.view = "symbol";
        for (const auto& name : ws.libraries())
            if (const auto cells = ws.library(name).cells(); i.lib.empty() && std::binary_search(cells.begin(), cells.end(), i.cell) && ws.library(name).cellProp(i.cell, "spice")) i.lib = name;
        if (i.lib.empty()) throw std::runtime_error("no library of this workspace has " + i.cell + " with its models (pdk_install)");
        for (size_t k = 1; k < 5; ++k) net(w[k]);
        for (size_t k = 6; k < w.size(); ++k)
            if (const size_t eq = w[k].find('='); eq != std::string::npos) i.params[w[k].substr(0, eq)] = w[k].substr(eq + 1);
        out.push_back(i);
    }
    return out;
}

// A netlist's .SUBCKT blocks, each with its words outside comments (to compare two copies whatever their line breaks)
std::vector<std::tuple<std::string, std::string, std::string>> subcktBlocks(const std::string& text) {
    std::vector<std::tuple<std::string, std::string, std::string>> out;  // name, text, words
    std::istringstream in(text);
    std::string line;
    bool inside = false;
    for (std::string l; std::getline(in, l);) {
        std::istringstream w(l);
        std::string head, name;
        w >> head >> name;
        std::string up = head;
        for (auto& ch : up) ch = (char)std::toupper((unsigned char)ch);
        if (up == ".SUBCKT") {
            out.push_back({name, "", ""});
            inside = true;
        }
        if (!inside) continue;
        std::get<1>(out.back()) += l + "\n";
        if (!head.empty() && head[0] != '*') {
            std::istringstream words(head[0] == '+' ? l.substr(1) : l);
            for (std::string x; words >> x;) std::get<2>(out.back()) += x + " ";
        }
        if (up == ".ENDS") inside = false;
    }
    return out;
}

// The process a schematic is of: the one its library is attached to, else, of those there are, one whose devices it places
const layout::Tech& techFor(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view) {
    if (const auto tech = ws.library(lib).libraryProp("tech")) {
        const std::string name = QJsonDocument::fromJson(QByteArray::fromStdString("[" + *tech + "]")).array()[0].toString().toStdString();
        if (const layout::Tech* t = layout::findTech(name)) return *t;
        throw std::invalid_argument("library " + lib + " is attached to the process " + name + ", and no kit has it (kit_list)");
    }
    for (const auto& i : sch::instances(ws.library(lib), cell, view))
        for (const auto& name : layout::techNames())
            if (layout::deviceNamed(*layout::findTech(name), i.cell)) return *layout::findTech(name);
    for (const auto& name : layout::techNames()) return *layout::findTech(name);  // it places cells alone: none of its devices are asked about
    throw std::invalid_argument("there is no process kit (kit_list)");
}

// The schematic as LVS's reference, its hierarchy as .SUBCKTs (each cell once, after the cells it places): each device as the process's kit writes it for its
// deck; a cell with a "cdl" property as that netlist; any other cell through its schematic view. Fails closed on anything else with a mask.
// boxes: for a process with no deck, each device as an empty .SUBCKT of the cell it is drawn as, on that cell's terminals; their names are put there.
struct Boxes { std::map<std::string, std::vector<std::string>> cells; std::set<std::string> transistors; };
std::string schematicCdl(oadb::Workspace& ws, const layout::Tech& tech, const std::string& lib, const std::string& cell, const std::string& view, Boxes* boxes = nullptr) {
    std::ostringstream out;
    std::map<std::string, std::string> defined;  // .SUBCKT name -> lib/cell/view it came from
    std::map<std::string, std::string> included;  // a .SUBCKT from a cell's own netlist -> its words: a cell's CDL and a block's may both hold it
    std::vector<std::string> stack;
    // A cell's own netlist, each .SUBCKT in it once: a second copy must say the same
    const auto include = [&](const std::string& text, const std::string& from) {
        for (const auto& [name, block, words] : subcktBlocks(text)) {
            if (defined.count(name)) throw std::invalid_argument(from + " defines .SUBCKT " + name + ", and a schematic is that cell too");
            const auto [it, fresh] = included.emplace(name, words);
            if (!fresh) {
                if (it->second != words) throw std::invalid_argument("two netlists define .SUBCKT " + name + " differently (" + from + ")");
                continue;
            }
            out << block;
        }
    };
    const auto plain = [](std::string n) {
        if (!n.empty() && n.back() == '!') n.pop_back();
        return n;
    };
    std::function<void(const std::string&, const std::string&, const std::string&, bool)> define = [&](const std::string& dl, const std::string& dc, const std::string& dv, bool top) {
        const std::string key = dl + "/" + dc + "/" + dv;
        if (std::find(stack.begin(), stack.end(), key) != stack.end()) throw std::invalid_argument(key + " places itself");
        if (const auto it = defined.find(dc); it != defined.end()) {
            if (it->second != key) throw std::invalid_argument("two cells would both be .SUBCKT " + dc + ": " + it->second + " and " + key);
            return;
        }
        if (included.count(dc)) throw std::invalid_argument(key + " is a schematic of " + dc + ", which a cell's own netlist also defines");
        stack.push_back(key);
        oadb::Library& l = ws.library(dl);
        const sch::Connectivity con = sch::extract(ws, dl, dc, dv);
        if (!con.ok()) throw std::invalid_argument(key + " has errors: " + con.errors.front());
        // A global net (name!) is the top's alone: below it, a cell must take its supplies through its pins, as its layout does
        const auto net = [&](const std::string& n) {
            if (!top && !n.empty() && n.back() == '!') throw std::invalid_argument(key + " uses the global net " + n + ": give the cell a pin for it, as its layout has one");
            return plain(n);
        };
        std::ostringstream body;
        for (const auto& i : sch::instances(l, dc, dv)) {
            const layout::DeviceSpec* spec = layout::deviceNamed(tech, i.cell);
            if (i.cell == "vdc" || i.cell == "vsin" || i.cell == "vpulse" || i.cell == "gnd" || i.cell == "idc") continue;  // the testbench's: no mask
            const auto nets = con.instanceNets.find(i.name);
            if (nets == con.instanceNets.end()) throw std::invalid_argument(key + ": " + i.name + " has no connections");
            const auto term = [&](const std::string& t) {
                const auto it = nets->second.find(t);
                if (it == nets->second.end()) throw std::invalid_argument(key + ": " + i.name + " has no net on " + t);
                return net(it->second);
            };
            if (spec && boxes) continue;  // below, as they are drawn
            if (!spec) {
                // A cell: its own netlist, or its schematic, as a subcircuit
                oadb::Library& ml = ws.library(i.lib);
                std::vector<std::string> ports;
                if (const auto cdl = ml.cellProp(i.cell, "cdl")) {
                    const std::string text = QJsonDocument::fromJson(QByteArray::fromStdString("[" + *cdl + "]")).array()[0].toString().toStdString();
                    ports = cdlPorts(text, i.cell);
                    include(text, i.lib + "/" + i.cell);
                } else {
                    std::string sv;
                    for (const auto& v : ml.views(i.cell))
                        if (v.type == "schematic" && (sv.empty() || v.name == "schematic")) sv = v.name;
                    if (sv.empty()) throw std::invalid_argument("LVS has no reference for " + i.lib + "/" + i.cell + " (instance " + i.name + " in " + key + "): it has no schematic and no cdl");
                    define(i.lib, i.cell, sv, false);
                    for (const auto& p : sch::pins(ml, i.cell, sv)) ports.push_back(p.name);
                }
                body << "X" << i.name;
                for (const auto& p : ports) body << " " << term(p);
                body << " " << i.cell << "\n";
                continue;
            }
            const QJsonObject defaults = QJsonDocument::fromJson(QByteArray::fromStdString(ws.library(i.lib).cellProp(i.cell, "params").value_or("{}"))).object();
            const auto value = [&](const std::string& p) {
                const auto it = i.params.find(p);
                return plainValue(it != i.params.end() ? it->second : defaults.value(q(p)).toVariant().toString().toStdString(), i.name + "'s " + p);
            };
            if (spec->lvs.empty()) throw std::invalid_argument(key + ": the kit " + tech.kit + " does not say how its LVS deck has a " + i.cell + " (devices.cells, lvs)");
            if (const std::string m = i.params.count("m") || defaults.contains("m") ? value("m") : "1"; m != "1" && spec->lvs.find("[@m]") == std::string::npos)  // the deck would take it for one
                throw std::invalid_argument(key + ": " + i.name + " has m=" + m + ", and the kit " + tech.kit + "'s lvs line for a " + i.cell + " says nothing of m: LVS could not see it. Add m=[@m] to the line, or place that many");
            body << layout::lvsLine(*spec, i.name, value, term) << "\n";
        }
        if (boxes)
            for (const auto& d : schematicDevices(ws, tech, dl, dc, dv, con).devices) {
                body << "X" << d.name;
                std::vector<std::string> terminals;
                for (const auto& [terminal, n] : d.terminalNets()) body << " " << net(n), terminals.push_back(terminal);
                body << " " << d.drawn.master << "\n";
                boxes->cells[d.drawn.master] = terminals;
                if (d.transistor() && d.partners.empty()) boxes->transistors.insert(d.drawn.master);
            }
        out << ".SUBCKT " << dc;
        for (const auto& p : sch::pins(l, dc, dv)) out << " " << net(p.name);
        out << "\n" << body.str() << ".ENDS\n";
        defined[dc] = key;
        stack.pop_back();
    };
    define(lib, cell, view, true);
    if (boxes)
        for (const auto& [name, terminals] : boxes->cells) {
            out << ".SUBCKT " << name;
            for (const auto& t : terminals) out << " " << t;
            out << "\n.ENDS\n";
        }
    // A bus bit (req_msg[3]): IHP's netlist reader deletes [ ] $ \ / from every element line, and not from .SUBCKT lines, so
    // a port would never meet its own net. The same characters go from the .SUBCKT lines here: ports and nets agree, and LVS
    // pairs them with the layout's pins through the nets they join.
    // ponytail: two names that differ only in those characters (a[1] and a1) become one net; the deck's reader already merges them in bodies.
    std::istringstream in(out.str());
    std::string text;
    for (std::string line; std::getline(in, line);) {
        std::string head = line.substr(0, 7);
        for (auto& ch : head) ch = (char)std::toupper((unsigned char)ch);
        if (head == ".SUBCKT") line.erase(std::remove_if(line.begin(), line.end(), [](char ch) { return ch == '[' || ch == ']' || ch == '$' || ch == '\\' || ch == '/'; }), line.end());
        text += line + "\n";
    }
    return text;
}

// A KLayout report database as rules and their markers: {rules: [{rule, description, count, markers: [{cell, points: [[x, y], ...]}]}]}, microns in the marker's cell.
// ponytail: only the first 2000 markers of a rule are kept: past that a person needs the rule fixed, not a list.
QJsonObject readMarkers(const fs::path& lyrdb) {
    QFile f(QString::fromStdString(lyrdb.string()));
    if (!f.open(QIODevice::ReadOnly)) throw std::runtime_error("no report: " + lyrdb.string());
    QXmlStreamReader x(&f);
    std::map<QString, QString> descriptions;
    struct Rule { int count = 0; QJsonArray markers; };
    std::map<QString, Rule> rules;
    static const QRegularExpression pair("(-?[0-9.eE+-]+),(-?[0-9.eE+-]+)");
    QStringList path;
    QString name, description, category, cell, value;
    QJsonArray points;
    bool sawRoot = false;
    while (!x.atEnd()) {
        x.readNext();
        if (x.isStartElement()) {
            path << x.name().toString();
            sawRoot = true;
            const QString at = path.join('/');
            if (at == "report-database/items/item") {
                category.clear();
                cell.clear();
                points = {};
            } else if (at == "report-database/categories/category") {
                name.clear();
                description.clear();
            }
        } else if (x.isCharacters() && !x.isWhitespace()) {
            const QString at = path.join('/');
            const QString text = x.text().toString();
            if (at == "report-database/categories/category/name") name += text;
            else if (at == "report-database/categories/category/description") description += text;
            else if (at == "report-database/items/item/category") category += text;
            else if (at == "report-database/items/item/cell") cell += text;
            else if (at == "report-database/items/item/values/value") value += text;
        } else if (x.isEndElement()) {
            const QString at = path.join('/');
            if (at == "report-database/categories/category") descriptions[name] = description;
            else if (at == "report-database/items/item/values/value") {
                auto it = pair.globalMatch(value);
                while (it.hasNext()) {
                    const auto m = it.next();
                    points.append(QJsonArray{m.captured(1).toDouble(), m.captured(2).toDouble()});
                }
                value.clear();
            } else if (at == "report-database/items/item") {
                category.remove('\'');
                Rule& r = rules[category];
                ++r.count;
                if (r.markers.size() < 2000) r.markers.append(QJsonObject{{"cell", cell.remove('\'')}, {"points", points}});
            }
            if (!path.isEmpty()) path.removeLast();
        }
    }
    if (x.hasError()) throw std::runtime_error(lyrdb.string() + ": " + x.errorString().toStdString());
    if (!sawRoot) throw std::runtime_error(lyrdb.string() + " is empty");
    QJsonArray list;
    int total = 0;
    for (const auto& [rule, r] : rules) {
        total += r.count;
        list.append(QJsonObject{{"rule", rule}, {"description", descriptions[rule]}, {"count", r.count}, {"markers", r.markers}});
    }
    return {{"total", total}, {"rules", list}};
}

}  // namespace

const flow::Platform& platformOf(const oadb::Library& l) {
    const auto tech = l.libraryProp("tech");
    if (!tech) throw std::invalid_argument("library " + l.name() + " has no process attached (layout_tech_set)");
    const std::string name = QJsonDocument::fromJson(QByteArray::fromStdString("[" + *tech + "]")).array()[0].toString().toStdString();
    if (const flow::Platform* p = flow::processPlatform(name)) return *p;
    throw std::invalid_argument("no process kit has the process " + name + ", which library " + l.name() + " is attached to (kit_list)");
}


// LVS's cross-reference, read by KLayout's own API from its database: every circuit, net, device, pin and subcircuit paired
// layout to schematic with its status, a net's connections on each side, and where each item that differs lies in the layout.
const char* kXrefScript = R"PY(
import json, pya
lvs = pya.LayoutVsSchematic()
lvs.read(lvsdb)
x, ly = lvs.xref(), lvs.internal_layout()
dbu = ly.dbu
status = {x.Match: "match", x.MatchWithWarning: "warning", x.Mismatch: "mismatch", x.NoMatch: "nomatch", x.Skipped: "skipped", x.None_: "none"}
top = lvs.internal_top_cell().name
def name(o): return o.expanded_name() if o else None
def um(b): return [round(b.left * dbu, 4), round(b.bottom * dbu, 4), round(b.right * dbu, 4), round(b.top * dbu, 4)]
def term(t): return "%s.%s" % (t.device().expanded_name(), t.terminal_def().name) if t else None
def scpin(t): return "%s.%s" % (t.subcircuit().expanded_name(), t.pin().name()) if t else None
circuits = []
for cp in x.each_circuit_pair():
    a, b = cp.first(), cp.second()
    items, counts = [], {}
    def add(kind, pair, extra):
        st = status[pair.status()]
        counts.setdefault(kind, {}).setdefault(st, 0)
        counts[kind][st] += 1
        it = {"kind": kind, "layout": name(pair.first()), "schematic": name(pair.second()), "status": st}
        if st != "match":
            it.update(extra(pair))
        items.append(it)
    def net(n):
        out = {"connections": [[term(t.first()), term(t.second())] for t in x.each_net_terminal_pair(n)] +
                              [[scpin(t.first()), scpin(t.second())] for t in x.each_net_subcircuit_pin_pair(n)],
               "pins": [[p.first() and p.first().pin().name(), p.second() and p.second().pin().name()] for p in x.each_net_pin_pair(n)]}
        if n.first():
            box, shapes = pya.Box(), []
            for i in lvs.layer_indexes():  # merged layer by layer: across them, a well would swallow the wires in it
                region = lvs.shapes_of_net(n.first(), lvs.layer_by_index(i), True).merged()
                box += region.bbox()
                shapes += [um(p.bbox()) for p in region.each()]
            if not box.empty():
                out["box"] = um(box)
                out["shapes"] = shapes[:200]  # ponytail: a chip-wide net is cut at 200 boxes; its box is still whole
        return out
    def device(d):
        out = {}
        f, g = d.first(), d.second()
        if f:
            out["class"] = f.device_class().name
            if f.device_abstract:
                bb = ly.cell(f.device_abstract.cell_index()).dbbox().transformed(f.trans)
                out["box"] = [round(bb.left, 4), round(bb.bottom, 4), round(bb.right, 4), round(bb.top, 4)]
        elif g:
            out["class"] = g.device_class().name
        params = {}
        for side, dev in ((0, f), (1, g)):
            if dev:
                for p in dev.device_class().parameter_definitions():
                    params.setdefault(p.name, [None, None])[side] = dev.parameter(p.name)
        out["parameters"] = params
        return out
    def subcircuit(sc):
        out = {}
        f = sc.first()
        ci = f and f.circuit_ref() and f.circuit_ref().cell_index
        ci = ci() if callable(ci) else ci
        if ci is not None and ci is not False:
            bb = ly.cell(ci).dbbox().transformed(f.trans)
            out["box"] = [round(bb.left, 4), round(bb.bottom, 4), round(bb.right, 4), round(bb.top, 4)]
            out["cell"] = f.circuit_ref().name
        return out
    if a and b:
        for n in x.each_net_pair(cp): add("net", n, net)
        for d in x.each_device_pair(cp): add("device", d, device)
        for p in x.each_pin_pair(cp): add("pin", p, lambda p: {})
        for sc in x.each_subcircuit_pair(cp): add("subcircuit", sc, subcircuit)
    circuits.append({"layout": a.name if a else None, "schematic": b.name if b else None, "status": status[cp.status()],
                     "top": bool(a and a.name == top), "counts": counts, "items": items})
json.dump({"top": top, "circuits": circuits}, open(out, "w"))
)PY";

// A script of ours run by KLayout: it reads what defs name and writes JSON to `out`
QJsonObject klayoutJson(const char* text, const fs::path& script, const fs::path& out, const std::vector<std::string>& defs) {
    const RtlFlowTools tools = RtlFlowTools::detect();
    if (tools.klayout.empty()) throw std::runtime_error("KLayout reads LVS's report: " + tools.missing());
    std::ofstream(script) << text;
    const fs::path tmp = out.string() + ".tmp";
    std::vector<std::string> args{"-b", "-rd", "out=" + tmp.string()};
    for (const auto& d : defs) {
        args.push_back("-rd");
        args.push_back(d);
    }
    args.push_back("-r");
    args.push_back(script.string());
    acutesim::orchestration::Subprocess p(tools.klayout, args);
    p.setTimeout(std::chrono::hours(1));
    const auto r = p.run();
    if (r.exit_code != 0 || !fs::exists(tmp)) throw std::runtime_error("KLayout could not read the netlists: " + r.stdout_output + r.stderr_output);
    fs::rename(tmp, out);
    return readJson(out);
}

// A cached result stands while its source has not changed and the script that made it is still this one
bool fresh(const fs::path& cache, const fs::path& source, const fs::path& script, const char* text) {
    if (!fs::exists(cache) || fs::last_write_time(cache) < fs::last_write_time(source)) return false;
    std::ifstream f(script);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()) == text;
}

// Cached beside the database
QJsonObject lvsCrossReference(const fs::path& lvsdb) {
    if (!fs::exists(lvsdb)) throw std::invalid_argument("no LVS report: " + lvsdb.string());
    const fs::path cache = lvsdb.string() + ".xref.json", script = lvsdb.string() + ".xref.py";
    if (fresh(cache, lvsdb, script, kXrefScript)) return readJson(cache);
    return klayoutJson(kXrefScript, script, cache, {"lvsdb=" + lvsdb.string()});
}

// The electrical rule check: what no comparison of two netlists can see, because both may have it. Run over each netlist
// of an LVS report, flat (or over a schematic's CDL alone): device terminals by role (a path through the device, a gate, a bulk,
// a plate), supplies by name.
const char* kErcScript = R"PY(
import json, re, pya
sides, ly, pins = [], None, {"layout": set(), "schematic": set()}
if lvsdb:
    lvs = pya.LayoutVsSchematic()
    lvs.read(lvsdb)
    ly = lvs.internal_layout()
    sides = [("layout", lvs.netlist()), ("schematic", lvs.reference)]
    x, top = lvs.xref(), lvs.internal_top_cell().name
    for cp in x.each_circuit_pair():  # a top-level net that is a pin on one side is one on the other: LVS paired them
        if cp.first() and cp.second() and cp.first().name == top:
            for n in x.each_net_pair(cp):
                if n.first() and n.second() and (n.first().pin_count() or n.second().pin_count()):
                    pins["layout"].add(n.first().expanded_name())
                    pins["schematic"].add(n.second().expanded_name())
else:
    nl = pya.Netlist()
    nl.read(cdl, pya.NetlistSpiceReader())
    sides = [("schematic", nl)]
given = {"power": [n.lower() for n in power.split(",") if n], "ground": [n.lower() for n in ground.split(",") if n]}
usual = {"power": re.compile(r"^(a|d|io)?(vdd|vcc|vpwr)", re.I), "ground": re.compile(r"^((a|d|io)?(vss|gnd|vgnd)|0$)", re.I)}
def supply(kind, name):  # a net joined from several labels is named "a,b" (SkyWater's VNB,VSS): a supply if any of them is
    return any(n.lower() in given[kind] if given[kind] else bool(usual[kind].match(n)) for n in name.split(","))
def roles(dc):
    names = {t.name for t in dc.terminal_definitions()}
    if {"S", "G", "D"} <= names: return {"S": "path", "D": "path", "G": "gate", "B": "bulk"}
    if {"C", "B", "E"} <= names: return {"C": "path", "E": "path", "B": "gate", "S": "bulk"}
    if isinstance(dc, (pya.DeviceClassCapacitor, pya.DeviceClassDiode)): return {"A": "plate", "B": "plate", "C": "plate", "W": "bulk"}
    if {"mim_top", "mim_btm"} <= names: return {"mim_top": "plate", "mim_btm": "plate", "mim_sub": "bulk"}
    if isinstance(dc, (pya.DeviceClassResistor, pya.DeviceClassInductor)): return {"A": "path", "B": "path", "W": "bulk"}
    return {n: "path" for n in names}  # a class this does not know: nothing is claimed about it
def polarity(dc):  # ponytail: by the class's name; a PDK whose names say neither gets no bulk-supply check
    n = dc.name.lower()
    return "p" if re.search(r"pmos|pfet|pch", n) else "n" if re.search(r"nmos|nfet|nch", n) else None
result = {"sides": {}, "violations": []}
for side, netlist in sides:
    nl = netlist.dup()
    # Flat but for black boxes (LVS's blanked macros and pads: pins, no devices), whose pins are what drives and loads their nets
    # ponytail: the whole chip flat in memory; past some millions of transistors, check cell by cell instead
    black = {c.name for c in nl.each_circuit() if c.pin_count() and not any(True for _ in c.each_device()) and not any(True for _ in c.each_subcircuit()) and c.has_refs()}
    for c in list(nl.each_circuit_top_down()):
        if c.has_refs() and c.name not in black:
            nl.flatten_circuit(c)
    counts = {"devices": 0, "nets": 0, "power": [], "ground": []}
    def box(d):
        if side != "layout" or not d.device_abstract: return None
        b = ly.cell(d.device_abstract.cell_index()).dbbox().transformed(d.trans)
        return [round(b.left, 4), round(b.bottom, 4), round(b.right, 4), round(b.top, 4)]
    def add(rule, net, devices, detail):
        boxes = [b for b in (box(d) for d in devices[:50]) if b]  # ponytail: a net's first 50 devices are marked
        result["violations"].append({"rule": rule, "side": side, "net": net and net.expanded_name(), "devices": [d.expanded_name() for d in devices[:50]],
                                  "device_count": len(devices), "detail": detail, "boxes": boxes})
    for c in nl.each_circuit():
        nets = list(c.each_net())
        counts["devices"] += len(list(c.each_device()))
        counts["nets"] += len(nets)
        key = lambda n: (n.expanded_name(), n.cluster_id)  # two pieces of an open net may share a name
        is_pin = lambda n: n.pin_count() > 0 or n.subcircuit_pin_count() > 0 or n.expanded_name() in pins[side]
        kinds = {key(n): ("power" if supply("power", n.expanded_name()) else "ground" if supply("ground", n.expanded_name()) else None) for n in nets}
        for k in ("power", "ground"): counts[k] += sorted({n[0] for n, v in kinds.items() if v == k})
        has_mos = False
        parent = {}
        def find(a):
            while parent.setdefault(a, a) != a:
                parent[a] = parent[parent[a]]
                a = parent[a]
            return a
        reaches = {}  # a net's root -> what its paths reach: a supply, a pin
        by_role = {}
        for n in nets:
            r = {}
            for t in n.each_terminal():
                role = roles(t.device().device_class()).get(t.terminal_def().name, "path")
                r.setdefault(role, []).append(t.device())
            by_role[key(n)] = r
        for d in c.each_device():
            dc = d.device_class()
            rl = roles(dc)
            ends = [d.net_for_terminal(t.id()) for t in dc.terminal_definitions() if rl.get(t.name, "path") == "path"]  # a terminal this does not know conducts
            ends = [key(n) for n in ends if n]
            for a in ends:
                for b in ends:
                    if kinds[a] is None and kinds[b] is None: parent[find(a)] = find(b)
            pol = polarity(dc) if "G" in rl else None
            has_mos = has_mos or "G" in rl
            bulk = d.net_for_terminal("B") if pol else None
            if bulk and kinds[key(bulk)] == ("power" if pol == "n" else "ground"):
                add("bulk_supply", bulk, [d], "the bulk of %s %s is on %s %s: its junctions conduct" % (dc.name, d.expanded_name(), "power" if pol == "n" else "ground", bulk.expanded_name()))
        for d in c.each_device():
            dc = d.device_class()
            rl = roles(dc)
            ends = [d.net_for_terminal(t.id()) for t in dc.terminal_definitions() if rl.get(t.name, "path") == "path"]  # a terminal this does not know conducts
            ends = [key(n) for n in ends if n]
            for a in ends:
                if kinds[a] is None:
                    reaches.setdefault(find(a), set()).update("supply" for b in ends if kinds[b])
        for n in nets:
            if kinds[key(n)] is None and is_pin(n) and key(n) in parent: reaches.setdefault(find(key(n)), set()).add("pin")
        if has_mos:
            for k in ("power", "ground"):
                if not any(v == k for v in kinds.values()): add("supply_missing", None, [], "no net is named as %s" % k)
        islands = {}
        for n in nets:
            name, r = key(n), by_role[key(n)]
            if kinds[name] or is_pin(n): continue
            total = sum(len(v) for v in r.values()) + n.subcircuit_pin_count()
            if "gate" in r and "path" not in r:
                add("floating_gate", n, r["gate"], "it joins only the gates of " + ", ".join(d.expanded_name() for d in r["gate"][:8]))
            elif "bulk" in r and len(r) == 1:
                add("floating_bulk", n, r["bulk"], "it joins only the bulks of " + ", ".join(d.expanded_name() for d in r["bulk"][:8]))
            elif total == 1:
                d = (r.get("path") or r.get("plate"))[0]
                add("dangling", n, [d], "it joins one terminal only, of " + d.expanded_name())
            elif "path" in r and not reaches.get(find(name)):
                islands.setdefault(find(name), []).append(n)
        for root, members in islands.items():
            devices = []
            for n in members: devices += by_role[key(n)]["path"]
            devices = list({d.expanded_name(): d for d in devices}.values())
            add("no_supply_path", members[0], devices, "no channel or resistor leads from %s to a supply or a pin" % ", ".join(n.expanded_name() for n in members[:8]))
    result["sides"][side] = counts
json.dump(result, open(out, "w"))
)PY";

const std::map<QString, QString> kErcRules = {
    {"floating_gate", "a gate that nothing drives"},
    {"floating_bulk", "a well or substrate with no tap"},
    {"bulk_supply", "a bulk on the wrong supply"},
    {"dangling", "a net that joins one terminal"},
    {"no_supply_path", "nodes with no path to a supply or a pin"},
    {"supply_missing", "no power or no ground net"}};

std::string supplyNames(const QJsonObject& a, const char* key) {
    QStringList names;
    for (const auto& v : a[key].toArray()) {
        if (v.toString().isEmpty() || v.toString().contains(',')) throw std::invalid_argument(std::string(key) + ": '" + v.toString().toStdString() + "' is no net name");
        names << v.toString();
    }
    return names.join(',').toStdString();
}

// {clean, total, sides: {layout, schematic: {devices, nets, power, ground}}, rules: [{rule, description, count, violations}]}.
// Of an LVS report (cached beside it while the supplies are the usual names), or of a CDL file.
QJsonObject ercCheck(const fs::path& lvsdb, const fs::path& cdl, const QJsonObject& a = {}) {
    const fs::path source = lvsdb.empty() ? cdl : lvsdb;
    if (!fs::exists(source)) throw std::invalid_argument("no netlist to check: " + source.string());
    const bool usual = !a.contains("power") && !a.contains("ground");
    const fs::path cache = source.string() + (usual ? ".erc.json" : ".erc.named.json"), script = source.string() + ".erc.py";
    const QJsonObject raw = usual && fresh(cache, source, script, kErcScript)
                                ? readJson(cache)
                                : klayoutJson(kErcScript, script, cache,
                                              {"lvsdb=" + lvsdb.string(), "cdl=" + cdl.string(), "power=" + supplyNames(a, "power"), "ground=" + supplyNames(a, "ground")});
    std::map<QString, QJsonArray> byRule;
    for (const auto& v : raw["violations"].toArray()) byRule[v.toObject()["rule"].toString()].append(v);
    QJsonArray rules;
    for (const auto& [rule, list] : byRule) {
        const auto d = kErcRules.find(rule);
        if (d == kErcRules.end()) throw std::runtime_error("the check reported an unknown rule: " + rule.toStdString());
        rules.append(QJsonObject{{"rule", rule}, {"description", d->second}, {"count", list.size()}, {"violations", list}});
    }
    const int total = raw["violations"].toArray().size();
    return {{"clean", total == 0}, {"total", total}, {"sides", raw["sides"]}, {"rules", rules}};
}

int ercViolations(const std::string& lvsdb) { return ercCheck(lvsdb, {})["total"].toInt(); }

// A layout's own netlist, read from a matched LVS: its devices as LVS measured them, on the schematic's net names, and each
// net's wiring by metal: area and perimeter.
// Hierarchy: each cell is extracted on its own; a parent's view holds its own wiring and a line per cell it places.
// With resistance, each net is also a network: a diffusion or a gate is a node, each contact its own resistor from there to the first metal (but a
// poly resistor's and a plate's, which their models have), the metals
// and vias what KLayout's extractor makes of them, and the net's capacitance lies along its wires. A cell placed below is a node a pin: its own
// extraction holds what is inside.
// With coupling, what lies between two nets is between them: every edge with the nearest edge that faces it, and metal over metal, at the values
// layout/field solves for (addCoupling); to ground, a wire has what its neighbours leave it.
// ponytail: without coupling all of it goes to ground, by the tech LEF's area and edge values. A straight run of wire is one resistor with half its
// capacitance at each end. Diffusion, gate and well have no resistance, and gates and diffusions no coupling to the wires over them.
const char* kExtractScript = R"PY(
import json, math, pya
lvs = pya.LayoutVsSchematic()
lvs.read(lvsdb)
ly, top, x = lvs.internal_layout(), lvs.internal_top_cell(), lvs.xref()
dbu = ly.dbu
src = pya.Layout()
src.read(gds)
# Which of LVS's layers holds each metal's wiring: those whose shapes are the drawn metal's (its deck does not name them)
metals, unseen = [], 0.0
process = json.load(open(layers))
for m in process["metals"]:
    at = src.find_layer(m["layer"], m["datatype"])
    drawn = pya.Region(src.top_cell().begin_shapes_rec(at)).merged() if at is not None else pya.Region()
    if drawn.is_empty():
        continue
    if process["boxed"]:
        metals.append((m, []))  # its own LVS's: the wiring is traced below
        continue
    within = [(pya.Region(top.begin_shapes_rec(i)).merged(), i) for i in lvs.layer_indexes()]
    within = [(r.area(), i) for r, i in within if not r.is_empty() and (r - drawn).is_empty()]
    found = [i for area, i in within if area >= 0.9 * drawn.area()]
    if not found and within and max(within)[0] >= 0.3 * drawn.area():
        # some of it is gone: devices alike in series are one to LVS, and the wire between them is no net
        found = [max(within)[1]]
        unseen += (drawn.area() - max(within)[0]) * dbu * dbu
    if not found:
        raise RuntimeError("none of LVS's layers is the drawn " + m["name"] + ": its wiring cannot be measured")
    metals.append((m, found))
pair = None
for cp in x.each_circuit_pair():
    if cp.first() and cp.second() and cp.first().name == top.name:
        pair = cp
if pair is None:
    raise RuntimeError("LVS paired no top circuit")
def drawn(*layers, cell=None):
    out = pya.Region()
    for one in layers:
        at = src.find_layer(*one)
        if at is not None:
            out += pya.Region((cell or src.top_cell()).begin_shapes_rec(at))
    return out.merged()
boxes = process["boxes"]  # a generated device's cell, where the process has no LVS deck -> its terminals: [metal, box]
index = {m["name"]: k for k, (m, found) in enumerate(metals)}
def terminals_at(sc, pin):  # of a device: [(metal, polygon)]
    at = [(index.get(process["all_metals"][int(k)]), pya.Polygon(pya.Box(*map(int, box)))) for k, *box in boxes[sc.circuit_ref().name].get(pin, [])]
    return [(k, p.transformed(sc.trans.to_itrans(dbu))) for k, p in at if k is not None]
if process["boxed"]:
    # That LVS holds nothing of what is inside a device, and metal over one is wiring too: so each net's metal is followed through the drawing itself,
    # from the terminals of the devices LVS found on it
    traced = pya.LayoutToNetlist(top.name, dbu)
    wires = [drawn([m["layer"], m["datatype"]]) for m, found in metals]
    for k, r in enumerate(wires):
        traced.register(r, "metal%d" % k)
        traced.connect(r)
    for j, v in enumerate(process["vias"]):
        if v["lower"] in index and v["upper"] in index:
            r = drawn(v["at"])
            traced.register(r, "via%d" % j)
            traced.connect(r)
            traced.connect(wires[index[v["lower"]]], r)
            traced.connect(r, wires[index[v["upper"]]])
    traced.extract_netlist()
    def starts(net):
        for sp in net.each_subcircuit_pin():
            sc = sp.subcircuit()
            pin = sc.circuit_ref().pin_by_id(sp.pin_id()).name()
            if sc.circuit_ref().name in boxes:
                yield from terminals_at(sc, pin)
            else:
                below = sc.circuit_ref().net_for_pin(sp.pin_id())
                yield from ((k, p.transformed(sc.trans.to_itrans(dbu))) for k, p in (starts(below) if below else []))
    followed = {}
    placed_cells = [(sc, [drawn([m["layer"], m["datatype"]], cell=src.cell(sc.circuit_ref().name)).transformed(sc.trans.to_itrans(dbu)) for m, found in metals])
                    for sc in lvs.netlist().circuit_by_name(top.name).each_subcircuit() if sc.circuit_ref().name not in boxes]
# A net's metal, that inside the cells below too
def metal_of(net, k):
    if not process["boxed"]:
        out = pya.Region()
        for i in metals[k][1]:
            out += lvs.shapes_of_net(net, lvs.layer_by_index(i), True)
        return out.merged()
    if net.cluster_id not in followed:
        found = {}
        for metal, p in starts(net):
            n = traced.probe_net(wires[metal], p.bbox().center())
            if n:
                found[n.cluster_id] = n
        followed[net.cluster_id] = [sum((traced.shapes_of_net(n, r, True) for n in found.values()), pya.Region()).merged() for r in wires]
    return followed[net.cluster_id][k].dup()
# A cell placed as a subcircuit is extracted on its own: here only this cell's own wiring counts, not the metal inside it
def own(net, k):
    region = metal_of(net, k)
    if process["boxed"]:
        for sc, inside in placed_cells:
            region -= inside[k]
        return region
    for sp in net.each_subcircuit_pin():
        sc = sp.subcircuit()
        inner = sc.circuit_ref().net_for_pin(sp.pin_id())
        if inner:
            region -= metal_of(inner, k).transformed(sc.trans.to_itrans(dbu))
    return region
# A transistor's fingers: LVS joins them into one device and says where each was, but a deck that joins them by its own means (SkyWater's) names the first
# only. Those are found in the drawing: gates of its length between its source and its drain, as wide together as it is
if "gates" in process:
    active = drawn(*process["gates"]["active"])
    every_gate = (active & drawn(*process["gates"]["gate"])).merged()
    channels = [(g, g.bbox()) for g in every_gate.each()]
    diffusions = {}  # LVS's own, by its layer: what it takes for a source or a drain, a tie that touches one left out
def abstracts(d):
    return [(d.device_abstract, pya.DCplxTrans())] + [(r.device_abstract, r.trans) for r in d.each_combined_abstract()]
def shapes_on(d, i):  # what the device's fingers, as LVS has them, have on a layer
    out = pya.Region()
    for a, at in abstracts(d):
        out += pya.Region(ly.cell(a.cell_index()).begin_shapes_rec(i)).transformed((d.trans * at).to_itrans(dbu))
    return out.merged()
known = {}
def fingers(d):  # [(gate, across: the current runs along x, [(terminal, diffusion) on either side])], [] where they do not add up to the device
    if d.id() in known:
        return known[d.id()]
    known[d.id()] = []
    ids = {t.name.upper(): t.id() for t in d.device_class().terminal_definitions()}
    if "gates" not in process or not {"G", "S", "D"} <= set(ids) or not d.device_class().has_parameter("W"):
        return []
    net = {k: d.net_for_terminal(ids[k]) for k in ("G", "S", "D")}
    if None in net.values():
        return []
    on_gate = {i for i in lvs.shapes_of_terminal(d.terminal_ref(ids["G"]))}
    on_active = {i for k in ("S", "D") for i in lvs.shapes_of_terminal(d.terminal_ref(ids[k]))}
    def is_on(layers, at, n):
        hit = (lvs.probe_net(lvs.layer_by_index(i), at) for i in layers)
        return any(h and h.cluster_id == n.cluster_id for h in hit)
    seed = pya.Region()
    for i in on_gate:
        seed += shapes_on(d, i)
    seen = []
    for g, b in channels:
        if not is_on(on_gate, b.center(), net["G"]):
            continue
        across = not (active & pya.Region(pya.Box(b.left - 2, b.bottom, b.left, b.top))).is_empty()
        c = b.center()
        ends = [pya.Point(b.left - 2, c.y), pya.Point(b.right + 2, c.y)] if across else [pya.Point(c.x, b.bottom - 2), pya.Point(c.x, b.top + 2)]
        on = [[k for k in ("S", "D") if is_on(on_active, at, net[k])] for at in ends]
        if all(on) and (on[0] != on[1] or len(on[0]) == 2):
            named = (on[0][0], on[1][0]) if on[0] != on[1] else ("S", "D")
            for i in on_active:
                if i not in diffusions:
                    diffusions[i] = pya.Region(top.begin_shapes_rec(i)).merged()
            sides = [(k, next(p for i in on_active for p in diffusions[i].interacting(pya.Region(pya.Box(at.x - 1, at.y - 1, at.x + 1, at.y + 1))).each())) for k, at in zip(named, ends)]
            seen.append((g, across, sides, not (pya.Region(g) & seed).is_empty()))
    length = lambda f: f[0].bbox().width() if f[1] else f[0].bbox().height()
    width = lambda f: f[0].bbox().height() if f[1] else f[0].bbox().width()
    for some in ([f for f in seen if f[3]], [f for f in seen if any(f[3] or length(f) == length(o) for o in seen if o[3])]):
        total = sum(width(f) for f in some) * dbu
        if total > 0 and any(abs(d.parameter("W") / unit / total - 1) < 1e-3 for unit in (1, 1e6)):  # (a deck given plain microns takes them for metres)
            known[d.id()] = [f[:3] for f in some]
            break
    return known[d.id()]
names, nets, pairs = {}, [], {}
plates = [dict(p, shapes=drawn(p["at"])) for p in process["plates"]]  # a capacitor's, each kind's
if process["resistance"]:
    on = process.get("under", {})
    areas = {"poly": drawn(*on.get("poly", []))}
    areas["diffusion"] = drawn(*on.get("diffusion", [])) - areas["poly"]
    areas["strip"] = drawn(*on.get("strip", []))
    if "contact" in process:
        process["contact"]["shapes"] = drawn(process["contact"]["at"])
    for p in plates:
        p["cut"]["shapes"] = drawn(p["cut"]["at"])
    stack = pya.RExtractorTech()
    for k, (m, found) in enumerate(metals):
        c = pya.RExtractorTechConductor()
        c.layer, c.resistance, c.algorithm = k, m["ohm_sq"], pya.RExtractorTechConductor.SquareCounting
        stack.add_conductor(c)
    cuts = {}
    for j, v in enumerate(process["cuts"]):
        shapes = src.find_layer(*v["at"])
        if v["lower"] in index and v["upper"] in index and shapes is not None:
            t = pya.RExtractorTechVia()
            t.bottom_conductor, t.cut_layer, t.top_conductor, t.resistance = index[v["lower"]], 100 + j, index[v["upper"]], v["ohm"] * v["area_um2"]
            stack.add_via(t)
            cuts[100 + j] = (index[v["lower"]], pya.Region(src.top_cell().begin_shapes_rec(shapes)).merged())
    def plate_of(kind, terminal):  # a capacitor's terminal: its plate, and whether this is the metal under it
        for p in plates:
            if p["class"] == kind.name.upper():
                return p, terminal == p["bottom_at"]
        return None, False
    # Every finger of a device: LVS joins them into one, and names the shapes of the first only
    ends = {}  # net's cluster -> [(device, terminal, shape, whether its model has its contacts: a poly resistor's and a plate's do, plate_of)]
    for d in lvs.netlist().circuit_by_name(top.name).each_device():
        drawn_on = {t.id(): set(lvs.shapes_of_terminal(d.terminal_ref(t.id()))) for t in d.device_class().terminal_definitions() if d.net_for_terminal(t.id())}
        for t in d.device_class().terminal_definitions():
            net = d.net_for_terminal(t.id())
            if net is None:
                continue
            # (of devices in series the first has one end on a net only: the other end is on the layers of the first)
            if len(fingers(d)) > len(abstracts(d)) and t.name.upper() in ("G", "S", "D"):
                found = [g for g, across, sides in fingers(d)] if t.name.upper() == "G" else [p for g, across, sides in fingers(d) for k, p in sides if k == t.name.upper()]
                ends.setdefault(net.cluster_id, []).extend((d.expanded_name(), t.name, p, False, (None, False)) for p in {str(p): p for p in found}.values())
                continue
            for i in sorted(drawn_on[t.id()] or set().union(*drawn_on.values())):
                for a, at in abstracts(d):
                    part = pya.Region(ly.cell(a.cell_index()).begin_shapes_rec(i)).transformed((d.trans * at).to_itrans(dbu)).merged()
                    for p in part.each():
                        inside = p.decompose_convex()[0].bbox().center()
                        on = lvs.probe_net(lvs.layer_by_index(i), inside)
                        if on and on.cluster_id == net.cluster_id:
                            ends.setdefault(net.cluster_id, []).append((d.expanded_name(), t.name, p, not d.device_class().has_parameter("W"), plate_of(d.device_class(), t.id())))
    device_nodes, cell_nodes = {}, {}

    def network(f, g, wiring, per):
        """Net f as resistors and capacitors between nodes: the net's name, and the name and a number"""
        parent = {}
        def root(a):
            parent.setdefault(a, a)
            while parent[a] != a:
                a = parent[a]
            return a
        def join(a, b):
            parent[root(a)] = root(b)
        geometry, inner = {}, {}  # by metal; the shapes of placed cells and of devices' terminals, with their nodes
        for k in wiring:
            geometry[k] = metal_of(f, k)
        cells = pya.Region()
        for sp in f.each_subcircuit_pin():
            sc = sp.subcircuit()
            node = ("cell", sc.expanded_name(), sc.circuit_ref().pin_by_id(sp.pin_id()).name())
            root(node)
            below = sc.circuit_ref().net_for_pin(sp.pin_id())
            if sc.circuit_ref().name in boxes:  # a device: known by where its terminals are
                for k, p in terminals_at(sc, node[2]):
                    inner.setdefault(k, []).append((p, node))
                continue
            for k in geometry:
                if process["boxed"]:
                    r = next(inside for one, inside in placed_cells if one.id() == sc.id())[k] & geometry[k]
                else:
                    r = metal_of(below, k).transformed(sc.trans.to_itrans(dbu)) if below else pya.Region()
                inner.setdefault(k, []).extend((p, node) for p in r.merged().each())
                if k == 0:
                    cells += r
        resistors, contacts = [], []
        # where contacts land
        def area_under(shape, plate=None):
            for kind, region in [("plate", plate["shapes"])] if plate else areas.items():
                for p in region.interacting(pya.Region(shape)).each():
                    if not (pya.Region(p) & pya.Region(shape)).is_empty():
                        return (kind, p.bbox().left, p.bbox().bottom, p.bbox().right, p.bbox().top, p.area())
            return None
        landed = set()
        within = {area_under(p, plate) for device, terminal, p, own, (plate, under) in ends.get(f.cluster_id, []) if own}
        kinds = [("contact", 0, None, process["contact"])] if "contact" in process else []
        for what, metal, plate, cut in kinds + [("plate_cut", index.get(p["top"]), p, p["cut"]) for p in plates]:
            if metal not in geometry:
                continue
            for p in cut["shapes"].interacting(geometry[metal]).each():
                if what == "contact" and not (pya.Region(p) & cells).is_empty():
                    continue  # inside a placed cell
                node, at = area_under(p, plate), ("contact", what, len(contacts))
                if node is None:
                    continue
                landed.add(node)
                contacts.append((metal, p, at))
                if node in within:
                    join(at, node)
                else:
                    resistors.append((at, node, cut["ohm"] * cut["area_um2"] / (p.area() * dbu * dbu)))
        # the devices' terminals; one on an area without a contact is a well's, or a diffusion between two transistors
        well = ("well",)
        used = set()
        for device, terminal, p, own, (plate, beneath) in ends.get(f.cluster_id, []):
            node = ("terminal", device, terminal)
            if beneath:  # it is the metal under the plate
                k = index[plate["bottom"]]
                r = pya.Region(p) & plate["shapes"]
                contacts.extend((k, x, node) for x in r.each())
                root(node)
                continue
            under = area_under(p, plate)
            if under in landed:
                used.add(under)
                join(node, under)
            else:
                join(node, well)
        for a in landed - used:
            join(a, well)
        # the cell's own pin, where its label is
        pin = ("pin",)
        labels, is_pin = {}, any(True for _ in f.each_pin())
        for k in geometry:
            at = src.find_layer(metals[k][0]["layer"], process["label_datatype"])
            if at is None:
                continue
            for s in src.top_cell().each_shape(at):
                if s.is_text() and s.text.string.upper() == g.expanded_name().upper():
                    p = pya.Point(s.text.x, s.text.y)
                    if not (pya.Region(pya.Box(p.x - 1, p.y - 1, p.x + 1, p.y + 1)) & geometry[k]).is_empty():
                        labels.setdefault(k, []).append(p)
        # the wires
        points = {k: v[:1] for k, v in list(labels.items())[:1]} if is_pin else {}
        ports, owners = {}, {}
        for k, p, node in contacts:
            ports.setdefault(k, []).append(p)
            owners.setdefault(k, []).append(node)
        for k, shapes in inner.items():
            for p, node in shapes:
                ports.setdefault(k, []).append(p)
                owners.setdefault(k, []).append(node)
        weight, broken, spots = {}, False, {}
        if geometry:
            geo = dict(geometry)
            for j, (lower, region) in cuts.items():
                if lower in geometry:
                    geo[j] = region.interacting(geometry[lower])
            made = pya.RNetExtractor(dbu).extract(stack, geo, points, ports)
            def named(n):
                if n.type() == pya.RNode.PolygonPort:
                    return owners[n.layer()][n.port_index()]
                return pin if n.type() == pya.RNode.VertexPort else ("wire", n.object_id())
            for e in made.each_element():
                a, b = named(e.a()), named(e.b())
                root(a), root(b)
                for n, at in ((a, e.a()), (b, e.b())):
                    spots.setdefault(at.layer(), {})[n] = at.location().center()
                if not math.isfinite(e.resistance()):
                    broken = True  # shapes that meet at a point: nothing flows there
                    continue
                if e.resistance() < 1e-3:
                    join(a, b)
                    continue
                resistors.append((a, b, e.resistance()))
                if e.a().layer() == e.b().layer():  # what this piece of wire holds, by its length and width
                    p, q = e.a().location().center(), e.b().location().center()
                    m = metals[e.a().layer()][0]
                    length = abs(p.x - q.x) + abs(p.y - q.y)
                    held = length * (length * m["ohm_sq"] / e.resistance() * m["area_ff_um2"] + 2 * m["edge_ff_um"])
                    for n in (a, b):
                        weight[n] = weight.get(n, 0) + held / 2
        for a, b, ohm in resistors:
            root(a), root(b)
        # one circuit? What only the well or the substrate joins is joined there
        def pieces():
            seen = {}
            up = {}
            def top_of(a):
                up.setdefault(a, a)
                while up[a] != a:
                    a = up[a]
                return a
            for a in list(parent):
                top_of(root(a))
            for a, b, ohm in resistors:
                up[top_of(root(a))] = top_of(root(b))
            for a in list(parent):
                seen.setdefault(top_of(root(a)), []).append(a)
            return list(seen.values())
        apart = pieces()
        if len(apart) > 1:
            if well not in parent or broken:
                raise RuntimeError("the wires of net " + g.expanded_name() + " do not join all it connects: it cannot have a resistance")
            for piece in apart:
                join(piece[0], well)
        # names: the pin, or else what a device is on, has the net's own
        number, count = {}, 0
        first = pin if pin in parent else next((a for a in parent if a[0] in ("terminal", "cell")), next(iter(parent), None))
        base = g.expanded_name()
        if first is not None:
            number[root(first)] = base
        def label(a):
            nonlocal count
            r = root(a)
            if r not in number:
                count += 1
                number[r] = base + ":" + str(count)
            return number[r]
        for a in list(parent):
            if a[0] == "terminal":
                device_nodes[(a[1], a[2])] = label(a)
            elif a[0] == "cell":
                cell_nodes[(a[1], a[2])] = label(a)
        kept = [(label(a), label(b), ohm) for a, b, ohm in resistors]
        kept = [r for r in kept if r[0] != r[1]]
        total, held = sum(x["c_ff"] for x in per.values()), {}
        for a, w in weight.items():
            held[label(a)] = held.get(label(a), 0) + w
        whole = sum(held.values())
        capacitors = [[n, total * w / whole] for n, w in held.items()] if whole > 0 else ([[base, total]] if total > 0 else [])
        where[g.expanded_name()] = {k: [(p.x / dbu, p.y / dbu, label(a)) for a, p in v.items()] for k, v in spots.items()}
        return {"resistors": kept, "capacitors": capacitors}
where = {}  # net -> metal -> its nodes, with resistance
regions = {}  # net -> metal -> its own wiring
for n in x.each_net_pair(pair):
    f, g = n.first(), n.second()
    if not f or not g:
        continue  # metal on no device (fill, a stray shape) has no net in the schematic, and no part in the circuit
    names[f.cluster_id] = g.expanded_name()
    per, total = {}, 0.0
    for k, (m, found) in enumerate(metals):
        region = own(f, k).merged()
        if region.is_empty():
            continue
        regions.setdefault(g.expanded_name(), {})[k] = region
        area, edge = region.area() * dbu * dbu, region.perimeter() * dbu
        c = area * m["area_ff_um2"] + edge * m["edge_ff_um"]
        per[m["name"]] = {"area_um2": round(area, 6), "perimeter_um": round(edge, 6), "c_ff": c}
        total += c
    nets.append({"name": g.expanded_name(), "layout": f.expanded_name(), "c_ff": total, "layers": per})
    pairs[g.expanded_name()] = (f, g)
between = []  # what lies between two nets: (net, metal, net, metal, where, fF)
if process["coupling"]:
    # To ground, a net now has what its cross-section says it has beside its neighbours: the LEF's edge values hold the usual neighbours already
    for net in nets:
        for name, held in net["layers"].items():
            m = next(m for m, found in metals if m["name"] == name)
            held["c_ff"] = held["area_um2"] * m["area_ff_um2"] + held["perimeter_um"] * m["edge_alone"]
    ground = {net["name"]: net["layers"] for net in nets}
    def table(rows, s):  # [spacing, value, value], straight between rows
        if s <= rows[0][0]:
            return rows[0][1:]
        for p, r in zip(rows, rows[1:]):
            if s <= r[0]:
                t = (s - p[0]) / (r[0] - p[0])
                return [u + t * (v - u) for u, v in zip(p[1:], r[1:])]
        return None
    everything = [pya.Region() for m in metals]
    for per_net in regions.values():
        for k, r in per_net.items():
            everything[k] += r
    # Side by side: each edge sees the nearest edge that faces it, piece by piece
    for k, (m, found) in enumerate(metals):
        lines = {}  # the edges by the line they are on: whose they are
        def line(e):
            return ("h", e.p1.y) if e.p1.y == e.p2.y else ("v", e.p1.x) if e.p1.x == e.p2.x else None
        def span(e, on):
            return (min(e.p1.x, e.p2.x), max(e.p1.x, e.p2.x)) if on[0] == "h" else (min(e.p1.y, e.p2.y), max(e.p1.y, e.p2.y))
        for name, per_net in regions.items():
            if k in per_net:
                for e in per_net[k].edges().each():
                    if line(e):
                        lines.setdefault(line(e), []).append(span(e, line(e)) + (name,))
        reach = int(m["beside"][-1][0] / dbu)
        for name, per_net in regions.items():
            if k not in per_net:
                continue
            facing = {}
            mine = per_net[k]
            seen_by = [(ep.first, ep.second) for ep in mine.separation_check(everything[k] - mine, reach, False, pya.Region.Projection).each()]
            for ep in list(mine.space_check(reach, False, pya.Region.Projection).each()):  # its own other side hides what is behind it
                seen_by += [(ep.first, ep.second), (ep.second, ep.first)]
            for a, b in seen_by:
                if line(a) and line(b) and line(a)[0] == line(b)[0] and line(a) != line(b):
                    up = line(b)[1] > line(a)[1]
                    facing.setdefault((line(a), up), []).append((abs(line(b)[1] - line(a)[1]), span(a, line(a)), line(b)))
            for (at, up), seen in facing.items():
                taken = []  # what nearer edges hide
                for distance, (lo, hi), other in sorted(seen):
                    open_ = [(lo, hi)]
                    for p, r in taken:
                        open_ = [(u, v) for x, y in open_ for u, v in ((x, min(y, p)), (max(x, r), y)) if u < v]
                    taken.append((lo, hi))
                    values = table(m["beside"], distance * dbu)
                    for u, v in open_:
                        length = (v - u) * dbu
                        ground[name][m["name"]]["c_ff"] -= length * (m["edge_alone"] - values[1])
                        for p, r, whose in lines.get(other, []):
                            if whose != name and max(u, p) < min(v, r):
                                a, b = max(u, p), min(v, r)
                                for end in (a, b):  # half at each end, as a wire's own; and the same again is seen from the other side
                                    between.append((name, k, whose, k, (end, at[1]) if at[0] == "h" else (at[1], end), (b - a) * dbu * values[0] / 4))
    # One over the other, where no metal between hides it
    for low, high, v in ((index[v["lower"]], index[v["upper"]], v) for v in process["over"] if v["lower"] in index and v["upper"] in index):
        hidden = pya.Region()
        for k in range(low + 1, high):
            hidden += everything[k]
        for p in plates:
            if metals[high][0]["name"] == p["top"]:
                hidden += p["shapes"]  # a capacitor is a device of its own
        for under, below in regions.items():
            if low not in below or (below[low] & everything[high]).is_empty():
                continue
            face = below[low] - hidden
            for over, above in regions.items():
                if high not in above:
                    continue
                shared = face & above[high]
                if shared.is_empty():
                    continue
                top_edges, low_edges = above[high].edges() & face, below[low].edges() & (above[high] - hidden)
                area = shared.area() * dbu * dbu
                top_edge, low_edge = top_edges.length() * dbu, low_edges.length() * dbu
                ground[over][metals[high][0]["name"]]["c_ff"] -= area * metals[high][0]["area_ff_um2"] + top_edge * metals[high][0]["edge_alone"]
                ground[under][metals[low][0]["name"]]["c_ff"] -= low_edge * (metals[low][0]["edge_alone"] - v["low_ground"])
                if over != under:
                    whole = shared.merged()
                    for p in whole.each():
                        c = p.bbox().center()
                        between.append((under, low, over, high, (c.x, c.y), (area * v["area"] + top_edge * v["top_edge"] + low_edge * v["low_edge"]) * p.area() / whole.area()))
    for net in nets:
        for held in net["layers"].values():
            held["c_ff"] = max(0.0, held["c_ff"])  # a wire closed in on every side has nothing left for the ground
        net["c_ff"] = sum(held["c_ff"] for held in net["layers"].values())
if process["resistance"]:
    for net in nets:
        f, g = pairs[net["name"]]
        with_metal = [k for k, (m, found) in enumerate(metals) if not metal_of(f, k).is_empty()]
        net.update(network(f, g, with_metal, net["layers"]))
def node(net, metal, at):
    spots = where.get(net, {}).get(metal)
    return min(spots, key=lambda s: abs(s[0] - at[0]) + abs(s[1] - at[1]))[2] if spots else net
coupled, couplings = {}, {}
for a, k, b, l, at, ff in between:
    couplings[tuple(sorted((a, b)))] = couplings.get(tuple(sorted((a, b))), 0) + ff
    pair_of = tuple(sorted((node(a, k, at), node(b, l, at))))
    coupled[pair_of] = coupled.get(pair_of, 0) + ff
# How far a transistor's gates are from the ends of their active, which strains the channel: as BSIM4 and PSP take it, sa and sb from the outer fingers and sd
# between two. Those three stand for the fingers wherever they are: the models use the mean over the fingers of 1 / (distance + length / 2), and that is kept
# ponytail: where an active is not a rectangle beside a gate, its farthest point counts
def stress(d):
    at, between = [], []
    for g, across, sides in fingers(d):
        b, far = g.bbox(), 1 << 29
        band = pya.Region(pya.Box(-far, b.bottom, far, b.top) if across else pya.Box(b.left, -far, b.right, far))
        ends = next(p.bbox() for p in (active & band).merged().each() if p.bbox().contains(b.center()))
        low, high, at0, at1 = (ends.left, ends.right, b.left, b.right) if across else (ends.bottom, ends.top, b.bottom, b.top)
        at.append(((at0 - low) * dbu, (high - at1) * dbu, (at1 - at0) * dbu))
        gaps = ((o.bbox().left - b.right if across else o.bbox().bottom - b.top) * dbu for o in (every_gate & pya.Region(ends) & band).merged().each())
        between += [gap for gap in gaps if gap > 0]
    if not at:
        return {}
    n, length = len(at), at[0][2]
    sd = min(between) if between else at[0][0]
    out = {"SD": round(sd, 4)}
    for name, side in (("SA", 0), ("SB", 1)):
        wanted = sum(1 / (f[side] + f[2] / 2) for f in at)
        lo, hi = 1e-3, 1e4
        for _ in range(60):
            s = math.sqrt(lo * hi)
            lo, hi = (s, hi) if sum(1 / (s + length / 2 + i * (sd + length)) for i in range(n)) > wanted else (lo, s)
        out[name] = round(lo, 4)
    return out
# LVS adds its fingers' areas up without looking which side of each is the source: right together, and shared out here by the net each diffusion is on. One
# finger's are right as they are
def shares(d, params):
    if len(fingers(d)) < 2:
        return {}
    held = {"S": [0, 0], "D": [0, 0]}
    for g, across, sides in fingers(d):
        for k, p in sides:
            n = max(1, every_gate.interacting(pya.Region(p)).count())
            held[k][0] += p.area() / n
            held[k][1] += p.perimeter() / n
    out = {}
    for what, (s, dr) in enumerate((("AS", "AD"), ("PS", "PD"))):
        both = held["S"][what] + held["D"][what]
        names = {k.upper(): k for k in params}
        if both and s in names and dr in names:
            total = params[names[s]] + params[names[dr]]
            out[names[s]], out[names[dr]] = total * held["S"][what] / both, total * held["D"][what] / both
    return out
devices = []
for d in x.each_device_pair(pair):
    f, g = d.first(), d.second()
    if not f or not g:
        raise RuntimeError("a device has no counterpart: " + (f or g).expanded_name())
    dc = f.device_class()
    terminals = {}
    for t in dc.terminal_definitions():
        net = f.net_for_terminal(t.id())
        if net is None or net.cluster_id not in names:
            raise RuntimeError("terminal " + t.name + " of " + f.expanded_name() + " is on no net of the schematic")
        terminals[t.name] = names[net.cluster_id]
        if process["resistance"]:
            terminals[t.name] = device_nodes[(f.expanded_name(), t.name)]
    params = {p.name: f.parameter(p.name) for p in dc.parameter_definitions()}
    params.update(shares(f, params))
    devices.append({"layout": f.expanded_name(), "schematic": g.expanded_name(), "class": dc.name, "terminals": terminals, "order": [t.name for t in dc.terminal_definitions()],
                    "params": {**params, **stress(f)}})
placed = {}
if process["resistance"]:
    for s in x.each_subcircuit_pair(pair):
        if s.first() and s.second():
            placed[s.second().expanded_name()] = {pin: node for (name, pin), node in cell_nodes.items() if name == s.first().expanded_name()}
json.dump({"top": top.name, "unseen_um2": unseen, "placed": placed, "coupled": [[a, b, ff] for (a, b), ff in coupled.items()], "couplings": [[a, b, ff] for (a, b), ff in couplings.items()], "metals": [m["name"] for m, found in metals], "nets": nets, "devices": devices}, open(out, "w"))
)PY";

// The tech LEF's layers: a metal's capacitance, fF per um2 of area and per um of edge (LEF's are pF), and its ohms per square; a cut's ohms
struct LefLayer { double area = 0, edge = 0, ohms = 0, height = 0, thickness = 0; };  // um above the substrate, and of metal
std::map<std::string, LefLayer> lefLayers(const fs::path& lef) {
    std::ifstream in(lef);
    if (!in) throw std::runtime_error("cannot read the process's tech LEF: " + lef.string());
    std::map<std::string, LefLayer> out;
    std::string word, layer;
    double perPf = 1;
    while (in >> word) {
        if (word == "LAYER") in >> layer;
        else if (word == "END") in >> word, layer.clear();
        else if (word == "PICOFARADS") in >> perPf;
        else if (word == "CPERSQDIST" && !layer.empty()) in >> out[layer].area;
        else if (word == "EDGECAPACITANCE" && !layer.empty()) in >> out[layer].edge;
        else if (word == "HEIGHT" && !layer.empty()) in >> out[layer].height;
        else if (word == "THICKNESS" && !layer.empty()) in >> out[layer].thickness;
        else if (word == "RESISTANCE" && !layer.empty() && in >> word) {
            if (word == "RPERSQ") in >> word;
            out[layer].ohms = std::atof(word.c_str());
        }
    }
    if (!(perPf > 0)) throw std::runtime_error(lef.string() + ": its capacitance unit does not read");
    for (auto& [name, c] : out) c.area *= 1e3 / perPf, c.edge *= 1e3 / perPf;
    return out;
}

// What each metal and cut has: the kit's own values, else its tech LEF's; and a metal's capacitance, where neither says, by its cross-section
std::map<std::string, LefLayer> wiringOf(const layout::Tech& tech, const flow::Platform& pdk, const std::string& flowDir) {
    const std::string file = pdk.techLef.empty() ? std::string() : flow::platformFile(pdk, flowDir, pdk.techLef);
    std::map<std::string, LefLayer> out;
    if (!file.empty() && fs::exists(file)) out = lefLayers(file);
    const auto own = [](double& value, double kits) { if (kits > 0) value = kits; };
    std::string without;
    for (const auto& m : tech.metals) {
        LefLayer& l = out[m.name];
        own(l.area, m.area), own(l.edge, m.edge), own(l.ohms, m.ohms), own(l.height, m.height), own(l.thickness, m.thickness);
        if (!(l.area > 0 || l.edge > 0) && l.height > 0 && l.thickness > 0 && tech.permittivity > 0) {
            const double w = double(m.minWidth) * tech.metersPerDbu * 1e6;
            l.area = tech.permittivity * 8.8541878128e-3 / l.height;
            l.edge = 0.5 * (layout::capacitance({{0, w, l.height, l.height + l.thickness}}, tech.permittivity)[0][0] - l.area * w);
        }
        if (!(l.area > 0 || l.edge > 0)) without += (without.empty() ? "" : ", ") + m.name;
    }
    if (tech.metals.empty()) throw std::invalid_argument("the kit " + tech.kit + " has no metals");
    if (!without.empty())
        throw std::invalid_argument("the kit " + tech.kit + " does not say what wiring on " + without + " holds: give each metal height_um and thickness_um and the layout its permittivity, or area_ff_um2 and edge_ff_um" +
                                    (file.empty() ? "" : " (its tech LEF " + file + (fs::exists(file) ? " has none for it)" : " is not there)")));
    for (const auto& v : tech.vias) own(out[v.name].ohms, v.ohms);
    return out;
}

// What an extraction with coupling needs of a process, by solving for its wires' field (layout/field): per metal, what an edge alone has to ground and
// what a neighbour at each distance takes of that and has itself; per pair of metals, what one over the other has. Added to process.
// ponytail: wires of the least width, one dielectric (the kit's permittivity, or the LEF's own by its area capacitances); right angles only.
void addCoupling(QJsonObject& process, const layout::Tech& tech, const std::map<std::string, LefLayer>& lef) {
    struct Metal { std::string name; double width, space, height, thickness, area; };
    std::vector<Metal> metals;
    std::vector<double> implied;
    const double um = tech.metersPerDbu * 1e6, vacuum = 8.8541878128e-3;  // fF/um
    for (const auto& m : tech.metals) {
        const auto at = lef.find(m.name);
        if (at == lef.end()) continue;
        const LefLayer& l = at->second;
        if (!(l.height > 0 && l.thickness > 0 && l.area > 0)) throw std::runtime_error("neither the kit (layout.metals, height_um and thickness_um) nor its tech LEF says where " + m.name + " is: coupling comes from the wires' cross-section");
        metals.push_back({m.name, double(m.minWidth) * um, double(m.minSpace) * um, l.height, l.thickness, l.area});
        implied.push_back(l.area * l.height / vacuum);
    }
    std::sort(implied.begin(), implied.end());
    const double er = tech.permittivity > 0 ? tech.permittivity : implied[implied.size() / 2], e = er * vacuum;
    const auto bar = [](const Metal& m, double left, double width) { return layout::Bar{left, left + width, m.height, m.height + m.thickness}; };
    std::map<std::string, double> alone;
    QJsonArray listed = process["metals"].toArray();
    for (int k = 0; k < listed.size(); ++k) {
        QJsonObject o = listed[k].toObject();
        const auto m = std::find_if(metals.begin(), metals.end(), [&](const Metal& x) { return q(x.name) == o["name"].toString(); });
        const double flat = e * m->width / m->height, edge = 0.5 * (layout::capacitance({bar(*m, 0, m->width)}, er)[0][0] - flat);
        QJsonArray rows;
        for (const double times : {0.75, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0, 6.0, 9.0, 13.0, 20.0}) {
            const double space = times * m->space;
            if (space > 10) break;
            const auto c = layout::capacitance({bar(*m, 0, m->width), bar(*m, m->width + space, m->width)}, er);
            rows.append(QJsonArray{space, c[0][1], c[0][0] - flat - edge});
        }
        o["edge_alone"] = alone[m->name] = edge;
        o["beside"] = rows;
        listed[k] = o;
    }
    QJsonArray over;
    for (size_t low = 0; low < metals.size(); ++low)
        for (size_t high = low + 1; high < metals.size(); ++high) {
            const Metal &a = metals[low], &b = metals[high];
            const double apart = b.height - a.height - a.thickness, wide = 10;
            if (!(apart > 0)) throw std::runtime_error("the process has " + b.name + " no higher than the top of " + a.name);
            const double top = layout::capacitance({{0, b.width, apart, apart + b.thickness}}, er)[0][0];
            const auto under = layout::capacitance({bar(a, 0, a.width), bar(b, -wide, a.width + 2 * wide)}, er);
            over.append(QJsonObject{{"lower", q(a.name)}, {"upper", q(b.name)}, {"area", e / apart}, {"top_edge", 0.5 * (top - e * b.width / apart)},
                                    {"low_edge", std::max(0.0, 0.5 * (under[0][1] - e * a.width / apart))}, {"low_ground", std::max(0.0, 0.5 * (under[0][0] - e * a.width / a.height))}});
        }
    process["metals"] = listed;
    process["over"] = over;
    process["permittivity"] = er;
}

std::string jsonText(const QJsonValue& v) {  // a value as oadb stores a property
    const QByteArray a = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
    return a.mid(1, a.size() - 2).toStdString();
}

// An electrical check's violations as markers: a layout one at each device it names, a schematic one by name only
QJsonArray ercMarkers(const QJsonObject& erc) {
    QJsonArray rules;
    for (const auto& rv : erc["rules"].toArray()) {
        QJsonArray markers;
        for (const auto& vv : rv.toObject()["violations"].toArray()) {
            const QJsonObject v = vv.toObject();
            const QString net = v["net"].toString();
            QJsonObject marker{{"cell", QString()}, {"label", (net.isEmpty() ? QString() : net + ", ") + v["side"].toString()}, {"description", v["detail"]},
                               {"schematic_net", net.isEmpty() || net.startsWith('$') ? QJsonValue() : QJsonValue(net)}, {"points", QJsonArray{}}};
            // A schematic-side finding names its devices by their schematic instances: the first is where to look
            if (v["side"] == "schematic" && !v["devices"].toArray().isEmpty()) marker["schematic_instance"] = v["devices"].toArray()[0];
            if (v["boxes"].toArray().isEmpty()) markers.append(marker);
            for (const auto& bv : v["boxes"].toArray()) {
                const QJsonArray b = bv.toArray();
                marker["points"] = QJsonArray{QJsonArray{b[0], b[1]}, QJsonArray{b[2], b[3]}};
                markers.append(marker);
            }
        }
        rules.append(QJsonObject{{"rule", "ERC: " + rv.toObject()["description"].toString()}, {"count", markers.size()},
                                 {"description", "electrical rule " + rv.toObject()["rule"].toString()}, {"markers", markers}});
    }
    return rules;
}

// The LVS report of a verification run or an implementation run
fs::path lvsdbOf(Context& c, const QJsonObject& a) {
    if (a.contains("run") == a.contains("flow_run")) throw std::invalid_argument("give run, or flow_run");
    if (a.contains("run")) {
        if (!a["run"].toString().contains("/lvs.")) throw std::invalid_argument("not an LVS run: " + s(a, "run"));
        return runPath(c, a) / "report.lvsdb";
    }
    static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
    if (!name.match(a["flow_run"].toString()).hasMatch()) throw std::invalid_argument("an implementation run is named <design>/run.N");
    const fs::path dir = base(c) / "implementation" / s(a, "flow_run");
    const QJsonObject rec = readJson(dir / "run.json");
    return dir / "results" / s(rec, "platform") / s(rec, "design") / "base" / "6_lvs.lvsdb";
}

// What differs, as markers the layout viewer walks: one group per kind of difference, each marker named
QJsonObject lvsMarkers(const QJsonObject& xref) {
    std::map<QString, QJsonArray> groups;
    int total = 0;
    for (const auto& cv : xref["circuits"].toArray()) {
        const QJsonObject circuit = cv.toObject();
        for (const auto& iv : circuit["items"].toArray()) {
            const QJsonObject it = iv.toObject();
            if (it["status"] == "match" || it["status"] == "warning") continue;
            const QString kind = it["kind"].toString();
            const QString group = it["schematic"].isNull() ? kind + "s only in the layout" : it["layout"].isNull() ? kind + "s only in the schematic" : kind + "s that differ";
            QStringList joins;
            for (const auto& cn : it["connections"].toArray()) {
                const QJsonArray pair = cn.toArray();
                joins << (pair[0].isNull() ? "(none)" : pair[0].toString()) + " / " + (pair[1].isNull() ? "(none)" : pair[1].toString());
            }
            const QString label = (it["layout"].isNull() ? "(none)" : it["layout"].toString()) + " / " + (it["schematic"].isNull() ? "(none)" : it["schematic"].toString());
            QJsonObject marker{{"cell", circuit["top"].toBool() ? QString() : circuit["layout"].toString()}, {"label", label}, {"schematic_net", kind == "net" ? it["schematic"] : QJsonValue()},
                               {"schematic_instance", kind == "device" ? it["schematic"] : QJsonValue()},
                               {"description", joins.isEmpty() ? QString("layout / schematic") : "joins, layout / schematic: " + joins.join(", ")}};
            if (it.contains("box")) {
                const QJsonArray b = it["box"].toArray();
                marker["points"] = QJsonArray{QJsonArray{b[0], b[1]}, QJsonArray{b[2], b[3]}};
            } else {
                marker["points"] = QJsonArray{};
            }
            groups[group].append(marker);
            ++total;
        }
    }
    QJsonArray rules;
    for (const auto& [group, markers] : groups)
        rules.append(QJsonObject{{"rule", group}, {"count", markers.size()}, {"description", "LVS: " + group + ", named layout / schematic"}, {"markers", markers}});
    return {{"total", total}, {"rules", rules}};
}

// Ruby for an LVS deck: the black boxes' abstracts made one pin per name, without the substrate (BLACK: their names, quoted), and blanked
// A label naming each terminal in the cells of generated devices, on its own metal: how the deck made by layout::boxesDeck knows them
// Devices the layout has and the schematic does not are added to boxes, so that they are seen too; ties and guard rings, which no schematic has, are not
// Returns where they are: cell -> terminal -> [index of its metal, x0, y0, x1, y1], in database units
QJsonObject labelTerminals(const fs::path& gds, const layout::Tech& t, oadb::Workspace& ws, Boxes& boxes) {
    layout::GdsLibrary lib = layout::readGds(gds.string());
    std::map<std::string, QJsonObject> where;
    std::set<std::string> placed;
    for (const auto& cell : lib.cells) placed.insert(cell.name);
    for (const auto& name : ws.libraries())
        for (const auto& cell : ws.library(name).cells()) {
            if (!placed.count(cell)) continue;
            const auto terminals = ws.library(name).prop(cell, "layout", "terminals");
            if (!terminals) continue;
            const QJsonObject on = QJsonDocument::fromJson(QByteArray::fromStdString(*terminals)).object();
            if (on.isEmpty() || on.keys() == QStringList{"B"}) continue;
            where[cell] = on;
            if (!boxes.cells.count(cell)) for (const auto& k : on.keys()) boxes.cells[cell].push_back(k.toStdString());
        }
    for (auto& cell : lib.cells) {
        const auto at = where.find(cell.name);
        if (at == where.end()) continue;
        cell.shapes.erase(std::remove_if(cell.shapes.begin(), cell.shapes.end(), [](const oadb::LayoutShape& x) { return x.kind == "text"; }), cell.shapes.end());
        for (auto it = at->second.begin(); it != at->second.end(); ++it)
            for (const auto& v : it.value().toArray()) {
                const QJsonArray r = v.toArray();
                oadb::LayoutShape text;
                text.layer = t.metals.at(size_t(r[0].toInt())).layer.first, text.datatype = t.textDatatype, text.kind = "text", text.text = it.key().toStdString();
                text.points = {{int64_t(r[1].toDouble() + r[3].toDouble()) / 2, int64_t(r[2].toDouble() + r[4].toDouble()) / 2}};
                cell.shapes.push_back(text);
            }
    }
    layout::writeGds(gds.string(), lib);
    QJsonObject out;
    for (const auto& [cell, on] : where) out[q(cell)] = on;
    return out;
}

constexpr const char* kBlackBoxes = R"(
black = [BLACK]
black.each do |name|
  c = netlist.circuit_by_name(name)
  next unless c
  pins = c.each_pin.to_a
  # A pin is removed only once no parent connects it (else the comparer meets a dangling reference)
  drop = ->(p) { c.each_ref { |sc| sc.disconnect_pin(p.id) }; c.remove_pin(p.id) }
  pins.select { |p| p.name.to_s.empty? }.each { |p| drop.(p) }
  pins.reject { |p| p.name.to_s.empty? }.group_by { |p| p.name }.each do |n, group|
    keep = group[0]
    group[1..-1].each do |pk|
      c.each_ref do |sc|
        a, b = sc.net_for_pin(keep.id), sc.net_for_pin(pk.id)
        if a && b && a != b
          sc.circuit.join_nets(a, b)
        elsif b && !a
          sc.connect_pin(keep.id, b)
        end
      end
      a, b = c.net_for_pin(keep.id), c.net_for_pin(pk.id)
      c.join_nets(a, b) if a && b && a != b
      drop.(pk)
    end
  end
end
# Blank on both sides (the schematic's reader upper-cases names), before align: after it the comparer's circuits are cached
[netlist, schematic].each { |nl| nl.each_circuit.map(&:name).select { |n| black.any? { |b| b.casecmp?(n) } }.each { |n| nl.blank_circuit(n) } }
# A substrate or well tap whose other side reaches no other device and no top pin does nothing. The pad ring's corner and filler cells tie their
# Metal1 rails to the substrate so; with the pads as abstracts (no Metal1) those rails reach nothing, and the schematic places no filler.
dead = lambda do |net, seen|
  return true if net.nil? || !seen.add?([net.circuit.name, net.cluster_id])
  return false if net.each_terminal.any? { |t| t.device.device_class.name !~ /tap/i }
  return false if net.pin_count > 0 && !net.circuit.has_refs?
  net.each_subcircuit_pin.all? { |sp| dead.(sp.subcircuit.circuit_ref.net_for_pin(sp.pin_id), seen) } &&
    (net.pin_count == 0 || net.circuit.each_ref.all? { |sc| net.each_pin.all? { |pr| dead.(sc.net_for_pin(pr.pin_id), seen) } })
end
netlist.each_circuit do |cc|
  cc.each_device.to_a.each do |d|
    next unless d.device_class.name =~ /tap/i
    cc.remove_device(d) if d.device_class.terminal_definitions.any? { |t| n = d.net_for_terminal(t.id); n && dead.(n, Set.new) }
  end
end
)";

void addVerifyCommands(Registry& r) {
    r.add({"verify_drc", "Runs the process's DRC deck over a layout view, or, where its kit has none, a check made from the kit's own rules; returns the run with its violation count (verify_markers lists them). Density rules are off by default: "
                         "they judge a whole chip with its fill. Waits, or with wait false starts it in the background (poll verify_status).",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}, {"density", param("boolean", "apply the deck's density rules")},
                    {"recommended", param("boolean", "apply the deck's recommended rules (default true); IHP's own pad and bond pad cells break two of them")}, {"wait", param("boolean", "wait for it (default true)")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = c.workspace.library(s(a, "library"));
               const flow::Platform& pdk = platformOf(l);
               const RtlFlowTools tools = RtlFlowTools::detect();
               const bool own = pdk.drcDeck.empty();  // the kit has no deck: its rules make one
               const layout::Tech* tech = layout::findTech(pdk.tech);
               if (own && !tech) throw std::invalid_argument("the kit " + pdk.name + " has neither a DRC deck nor a layout whose rules could make one");
               if (tools.klayout.empty() || (!own && tools.flowDir.empty() && !fs::exists(flow::platformFile(pdk, "", pdk.drcDeck)))) throw std::runtime_error("KLayout and the platform's decks are needed: " + tools.missing());
               std::string run;
               const fs::path dir = newRun(c, s(a, "library"), s(a, "cell"), "drc", &run);
               if (own) std::ofstream(dir / "rules.drc") << layout::rulesDeck(*tech);
               exportGds(c.workspace, s(a, "library"), s(a, "cell"), viewOf(a), (dir / "layout.gds").string());
               QJsonObject rec{{"run", q(run)}, {"kind", "drc"}, {"library", a["library"]}, {"cell", a["cell"]}, {"view", q(viewOf(a))}, {"state", "running"}, {"pid", QCoreApplication::applicationPid()}, {"started", now()},
                               {"density", a["density"].toBool(false)}, {"recommended", a["recommended"].toBool(true)}};
               writeRecord(dir, rec);
               std::vector<std::string> args{"-b", "-rd", "in_gds=" + (dir / "layout.gds").string(), "-rd", "report_file=" + (dir / "report.lyrdb").string()};
               if (!a["density"].toBool(false)) { args.push_back("-rd"); args.push_back("densityRules=false"); }
               if (!a["recommended"].toBool(true)) { args.push_back("-rd"); args.push_back("recommendedRules=false"); }
               for (const auto& d : pdk.drcDefines)
                   if (d.rfind("densityRules", 0) != 0) { args.push_back("-rd"); args.push_back(d); }
               args.push_back("-r");
               args.push_back(own ? (dir / "rules.drc").string() : flow::drcDeck(pdk, tools.flowDir, dir.string()));
               const auto execute = [dir, rec, args, tools](const std::atomic<bool>* cancel) {
                   QJsonObject done = rec;
                   std::string why;
                   const bool ran = runDeck(tools, dir, args, cancel, &why);
                   done["finished"] = now();
                   done["state"] = cancel && *cancel ? "stopped" : "done";
                   if (!ran) {
                       done["error"] = q(why);
                   } else {
                       try {
                           const QJsonObject markers = readMarkers(dir / "report.lyrdb");
                           done["violations"] = markers["total"];
                           done["clean"] = markers["total"].toInt() == 0;
                       } catch (const std::exception& e) {
                           done["error"] = q(e.what());
                       }
                   }
                   writeRecord(dir, done);
               };
               if (!a.contains("wait") || a["wait"].toBool()) {
                   execute(nullptr);
                   return QJsonValue(readJson(dir / "run.json"));
               }
               jobs(c).start(dir.string(), [execute](const std::atomic<bool>& cancel) { execute(&cancel); });
               return QJsonValue(rec);
           },
           true});
    r.add({"layout_fill", "Fills a chip's layout with IHP's metal, Activ and GatPoly fill inside its seal ring (layout_seal_ring), by IHP's own filler "
                          "scripts, so whole-chip DRC can apply the density rules (verify_drc with density). The fill becomes the cell <cell>__fill (LVS leaves it out), "
                          "placed at the origin; a fill run again replaces it. Takes about a minute for a millimetre die. Returns its instance count.",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = c.workspace.library(s(a, "library"));
               const std::string cell = s(a, "cell"), view = viewOf(a), fillCell = cell + "__fill";
               if (l.viewType(cell, view) != "layout") throw std::invalid_argument(cell + "/" + view + " is no layout view");
               platformOf(l);
               const RtlFlowTools tools = RtlFlowTools::detect();
               const char* home = std::getenv("HOME");
               const fs::path scripts = fs::path(home ? home : "") / "eda" / "ihp-fill";
               if (tools.klayout.empty() || !fs::is_regular_file(scripts / "filler.py"))
                   throw std::runtime_error("layout_fill runs KLayout with IHP's filler scripts from ~/eda/ihp-fill (filler.py and its sg13g2_filler_*.lym)");
               const fs::path dir = base(c) / "fill" / (s(a, "library") + "_" + cell);
               fs::remove_all(dir);
               fs::create_directories(dir / "pdk" / "sg13g2" / "libs.tech" / "klayout" / "tech" / "macros");
               for (const char* area : {"ActGatP", "Metal", "TopMetal"}) {  // filler.py finds them under $PDK_ROOT/$PDK
                   const std::string lym = std::string("sg13g2_filler_") + area + ".lym";
                   fs::create_symlink(scripts / lym, dir / "pdk" / "sg13g2" / "libs.tech" / "klayout" / "tech" / "macros" / lym);
               }
               // The layout without its old fill
               const auto had = l.cells();
               if (std::find(had.begin(), had.end(), fillCell) != had.end()) {
                   std::vector<int64_t> old;
                   for (const auto& i : l.layoutInstances(cell, view))
                       if (i.cell == fillCell && i.lib.empty()) old.push_back(i.id);
                   l.change("remove the fill of " + cell, [&] {
                       if (!old.empty()) l.deleteLayoutObjects(cell, view, {}, old);
                       l.deleteCell(fillCell);
                   });
               }
               exportGds(c.workspace, s(a, "library"), cell, view, (dir / "in.gds").string());
               acutesim::orchestration::Subprocess p(tools.klayout, {"-n", "sg13g2", "-zz", "-r", (scripts / "filler.py").string(), "-rd", "output_file=" + (dir / "filled.gds").string(),
                                                                    (dir / "in.gds").string()});
               p.setTimeout(std::chrono::hours(1));
               p.setWorkingDirectory(dir.string());
               p.setEnvironment({{"PDK_ROOT", (dir / "pdk").string()}, {"PDK", "sg13g2"}});
               const auto r = p.run();
               std::ofstream(dir / "fill.log") << r.stdout_output << r.stderr_output;
               if (r.exit_code != 0 || !fs::is_regular_file(dir / "filled.gds")) throw std::runtime_error("IHP's filler stopped (exit " + std::to_string(r.exit_code) + "): see " + (dir / "fill.log").string());
               const layout::GdsLibrary out = layout::readGds((dir / "filled.gds").string());
               const auto top = std::find_if(out.cells.begin(), out.cells.end(), [&](const layout::GdsCell& g) { return g.name == cell; });
               if (top == out.cells.end()) throw std::runtime_error("the filled layout has no " + cell);
               std::vector<oadb::LayoutInstance> fills;
               std::set<std::string> masters;
               for (const auto& i : top->instances)
                   if (i.cell.size() > 10 && i.cell.compare(i.cell.size() - 10, 10, "_FILL_CELL") == 0) {
                       fills.push_back(i);
                       masters.insert(i.cell);
                   }
               if (fills.empty()) throw std::runtime_error("nothing was filled: IHP's filler fills inside a seal ring (layout_seal_ring)");
               const auto now = l.cells();
               l.change("fill " + cell, [&] {
                   for (const auto& g : out.cells)
                       if (masters.count(g.name) && std::find(now.begin(), now.end(), g.name) == now.end()) {  // the fill shapes, once per library
                           l.createCell(g.name);
                           l.createView(g.name, "layout", "layout");
                           l.addLayoutObjects(g.name, "layout", g.shapes, g.instances);
                       }
                   l.createCell(fillCell);
                   l.setCellProp(fillCell, "fill", "true");  // LVS leaves it out (verify_lvs)
                   l.createView(fillCell, "layout", "layout");
                   l.addLayoutObjects(fillCell, "layout", {}, fills);
                   oadb::LayoutInstance i;
                   i.cell = fillCell;
                   l.addLayoutInstance(cell, view, i);
               });
               return QJsonValue(QJsonObject{{"cell", q(fillCell)}, {"instances", (double)fills.size()}, {"masters", (double)masters.size()}});
           }});
    r.add({"verify_lvs", "Compares a layout view with its schematic (or, for a cell with none, its own netlist: a hard macro's, a PDK cell's) through the process's LVS deck; returns whether they match, with device and net counts on each side, "
                         "and how many electrical rule violations the two netlists have (verify_erc lists them). Waits, or with wait false starts it in the background.",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}, {"schematic", param("string", "the schematic view (default \"schematic\")")}, {"wait", param("boolean", "wait for it (default true)")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = c.workspace.library(s(a, "library"));
               const flow::Platform& pdk = platformOf(l);
               const layout::Tech* tech = layout::findTech(pdk.tech);
               if (!tech) throw std::invalid_argument("the kit " + pdk.name + " has no layout part");
               const bool made = pdk.lvsDeck.empty();  // no deck: compared by its devices' own terminals
               const RtlFlowTools tools = RtlFlowTools::detect();
               if (tools.klayout.empty() || (!made && tools.flowDir.empty() && !fs::exists(flow::platformFile(pdk, "", pdk.lvsDeck)))) throw std::runtime_error("KLayout and the platform's decks are needed: " + tools.missing());
               const std::string schematicView = a.contains("schematic") ? s(a, "schematic") : "schematic";
               bool hasSchematic = false;
               for (const auto& v : l.views(s(a, "cell"))) hasSchematic = hasSchematic || v.name == schematicView;
               const auto own = l.cellProp(s(a, "cell"), "cdl");
               // A cell with a netlist of its own and no schematic (a hard macro, a PDK cell) is checked against that netlist
               Boxes boxes;
               const std::string cdl = !hasSchematic && own && !a.contains("schematic") ? QJsonDocument::fromJson(QByteArray::fromStdString("[" + *own + "]")).array()[0].toString().toStdString()
                                                                                        : schematicCdl(c.workspace, *tech, s(a, "library"), s(a, "cell"), schematicView, made ? &boxes : nullptr);
               std::string run;
               const fs::path dir = newRun(c, s(a, "library"), s(a, "cell"), "lvs", &run);
               // A cell marked a black box that the schematic places (the PDK's IO cells and SRAM macros: IHP's deck does not extract their ESD
               // structures as their netlists say) is compared by its pins alone, as top-level LVS takes them: the layout writes its abstract
               std::set<std::string> blackBoxes;
               for (const auto& name : c.workspace.libraries())
                   for (const auto& cl : c.workspace.library(name).cells())
                       if (c.workspace.library(name).cellProp(cl, "lvs").value_or("") == "\"blackbox\"" && cl != s(a, "cell") && cdl.find(".SUBCKT " + cl + " ") != std::string::npos)
                           blackBoxes.insert(cl);
               exportGds(c.workspace, s(a, "library"), s(a, "cell"), viewOf(a), (dir / "layout.gds").string(), blackBoxes, true);
               std::ofstream(dir / "schematic.cdl") << cdl;
               // The deck's includes are relative to where it lies; a copy here keeps them findable
               const fs::path deckFile = made ? std::string() : flow::platformFile(pdk, tools.flowDir, pdk.lvsDeck);
               const std::string deck = (dir / (deckFile.extension() == ".lylvs" ? "deck.lylvs" : "deck.lvs")).string();
               if (made) {
                   const auto known = boxes.cells;
                   std::ofstream(dir / "terminals.json") << QJsonDocument(labelTerminals(dir / "layout.gds", *tech, c.workspace, boxes)).toJson().toStdString();
                   std::ofstream more(dir / "schematic.cdl", std::ios::app);
                   for (const auto& [name, terminals] : boxes.cells) {
                       if (known.count(name)) continue;
                       more << ".SUBCKT " << name;
                       for (const auto& t : terminals) more << " " << t;
                       more << "\n.ENDS\n";
                   }
                   std::ofstream(deck) << flow::pinsByName(layout::boxesDeck(*tech, boxes.cells, boxes.transistors));
               } else {
                   std::string text = flow::lvsDeckText(pdk, deckFile.string());
                   const std::string include = "# %include rule_decks/";
                   for (size_t at = 0; (at = text.find(include, at)) != std::string::npos;) {
                       const std::string to = "# %include " + (deckFile.parent_path() / "rule_decks").string() + "/";
                       text.replace(at, include.size(), to);
                       at += to.size();
                   }
                   // The black boxes' abstracts: their same-named pieces, which the real cell joins, become one pin (their nets joined in the parent
                   // too), their substrate is no pin, and no side purges a black box's pins as floating
                   std::string black;
                   for (const auto& cl : blackBoxes) black += (black.empty() ? "\"" : ", \"") + cl + "\"";
                   // The platform's cells whose devices its deck extracts in the parent (IHP's antenna cells), flat on both sides, as the flow's LVS.
                   // And a flow-built block below the top that places them: IHP's deck extracts their diodes where the substrate is, the chip's top,
                   // so such a block is compared flat in the chip (alone, it matches level by level)
                   std::string flat;
                   if (!pdk.lvsFlatten.empty()) flat += "netlist.flatten_circuit(\"" + pdk.lvsFlatten + "\")\nschematic.flatten_circuit(\"" + pdk.lvsFlatten + "\")\n";
                   for (const auto& name : c.workspace.libraries())
                       for (const auto& cl : c.workspace.library(name).cells())
                           if (cl != s(a, "cell") && c.workspace.library(name).cellProp(cl, "macro") && cdl.find(".SUBCKT " + cl + " ") != std::string::npos &&
                               !pdk.lvsFlatten.empty() && [&] {
                                   const std::string prefix = pdk.lvsFlatten.substr(0, pdk.lvsFlatten.find('*'));
                                   for (const auto& i : c.workspace.library(name).layoutInstances(cl, "layout"))
                                       if (i.cell.rfind(prefix, 0) == 0) return true;
                                   return false;
                               }())
                               flat += "[netlist, schematic].each { |nl| nl.each_circuit.map(&:name).select { |n| n.casecmp?(\"" + cl + "\") }.each { |n| nl.flatten_circuit(n) } }\n";
                   if (!flat.empty()) {
                       const std::string align = "\nalign\n";
                       if (text.find(align) == std::string::npos) throw std::runtime_error("the LVS deck changed (no align): update verify_lvs");
                       text.replace(text.find(align), align.size(), "\n" + flat + "align\n");
                   }
                   if (!black.empty()) {
                       const std::string align = "\nalign\n", simplify = "netlist.simplify if SIMPLIFY\nschematic.simplify if SIMPLIFY\n";
                       if (text.find(align) == std::string::npos || text.find(simplify) == std::string::npos)
                           throw std::runtime_error("the LVS deck changed (no align, or not its simplify lines): update verify_lvs");
                       text.replace(text.find(align), align.size(), "\n" + std::string(kBlackBoxes).replace(std::string(kBlackBoxes).find("BLACK"), 5, black) + "align\n");
                       text.replace(text.find(simplify), simplify.size(),
                                                                        "[netlist, schematic].each { |nl| nl.make_top_level_pins; nl.combine_devices; nl.each_circuit { |cc| cc.purge_nets_keep_pins }\n"
                                    "  loop { gone = nl.each_circuit.select { |cc| !cc.has_refs? && cc.name.downcase != $topcell.to_s.downcase }; break if gone.empty?; gone.each { |cc| nl.purge_circuit(cc) } } } if SIMPLIFY\n");
                   }
                   std::ofstream(deck) << flow::pinsByName(text);
               }
               QJsonObject rec{{"run", q(run)}, {"kind", "lvs"}, {"library", a["library"]}, {"cell", a["cell"]}, {"view", q(viewOf(a))},
                               {"schematic", !hasSchematic && own && !a.contains("schematic") ? QJsonValue("cdl") : QJsonValue(q(schematicView))}, {"state", "running"}, {"pid", QCoreApplication::applicationPid()}, {"started", now()}};
               if (made) rec["compared"] = "the wiring between generated devices, each known by its cell's terminals: the kit has no LVS deck, so shapes inside a device, its body and its tie are not compared";
               writeRecord(dir, rec);
               const std::vector<std::string> args{"-b", "-rd", "input=" + (dir / "layout.gds").string(), "-rd", "schematic=" + (dir / "schematic.cdl").string(), "-rd", "topcell=" + s(a, "cell"), "-rd", "in_gds=" + (dir / "layout.gds").string(),
                                                   "-rd", "cdl_file=" + (dir / "schematic.cdl").string(), "-rd", "top_cell=" + s(a, "cell"), "-rd", "report_file=" + (dir / "report.lvsdb").string(), "-rd", "report=" + (dir / "report.lvsdb").string(), "-rd", "target_netlist=" + (dir / "extracted.cir").string(), "-rd", "run_mode=deep",
                                                   "-r", deck};
               const auto execute = [dir, rec, args, tools](const std::atomic<bool>* cancel) {
                   QJsonObject done = rec;
                   std::string why;
                   const bool ran = runDeck(tools, dir, args, cancel, &why);
                   done["finished"] = now();
                   done["state"] = cancel && *cancel ? "stopped" : "done";
                   std::ifstream logFile(dir / "deck.log");
                   const std::string log((std::istreambuf_iterator<char>(logFile)), std::istreambuf_iterator<char>());
                   if (!ran && log.find("Netlists") == std::string::npos) {
                       done["error"] = q(why);
                   } else {
                       const LVSResult lvs = readLvsReport((dir / "report.lvsdb").string());
                       if (!lvs.success) {
                           done["error"] = lvs.errors.empty() ? QString("its report could not be read") : q(lvs.errors.front());
                       } else {
                           // A pin labelled on metal that reaches nothing: decks drop such nets before they compare, and match without it
                           QJsonArray loose;
                           for (const auto& pin : flow::loosePins(log)) loose.append(q(pin));
                           if (!loose.isEmpty()) done["loose_pins"] = loose;
                           done["matched"] = lvs.matched && loose.isEmpty();
                           done["clean"] = lvs.matched && loose.isEmpty();
                           done["mismatches"] = lvs.mismatchCount;
                           done["devices_layout"] = lvs.deviceCountLayout;
                           done["devices_schematic"] = lvs.deviceCountSchematic;
                           done["nets_layout"] = lvs.netCountLayout;
                           done["nets_schematic"] = lvs.netCountSchematic;
                           try {
                               done["erc_violations"] = ercViolations((dir / "report.lvsdb").string());
                           } catch (const std::exception& e) {
                               done["erc_error"] = q(e.what());
                           }
                       }
                   }
                   writeRecord(dir, done);
               };
               if (!a.contains("wait") || a["wait"].toBool()) {
                   execute(nullptr);
                   return QJsonValue(readJson(dir / "run.json"));
               }
               jobs(c).start(dir.string(), [execute](const std::atomic<bool>& cancel) { execute(&cancel); });
               return QJsonValue(rec);
           },
           true});
    r.add({"verify_status", "A verification run's state and findings, with its log's tail.", object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const fs::path dir = runPath(c, a);
               QJsonObject rec = readJson(dir / "run.json");
               std::ifstream f(dir / "deck.log");
               if (f) {
                   const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                   rec["log_tail"] = q(text.size() > 32768 ? text.substr(text.size() - 32768) : text);
               }
               return QJsonValue(rec);
           },
           true});
    r.add({"verify_list", "The verification runs on disk, per layout oldest first.", object({}),
           [](Context& c, const QJsonObject&) {
               QJsonArray out;
               const fs::path root = base(c) / "verification";
               if (!fs::is_directory(root)) return QJsonValue(out);
               std::vector<std::string> names;
               for (const auto& t : fs::directory_iterator(root)) {
                   if (!t.is_directory()) continue;
                   for (const auto& e : fs::directory_iterator(t.path()))
                       if (e.is_directory()) names.push_back(t.path().filename().string() + "/" + e.path().filename().string());
               }
               std::sort(names.begin(), names.end());
               for (const auto& name : names) {
                   try {
                       out.append(readJson(root / name / "run.json"));
                   } catch (const std::exception& e) {
                       out.append(QJsonObject{{"run", q(name)}, {"error", q(e.what())}});
                   }
               }
               return QJsonValue(out);
           },
           true});
    r.add({"verify_lvs_report", "LVS's cross-reference, read from its report by KLayout: each circuit layout to schematic with its status and counts, and its nets, devices, "
                                "pins and subcircuits, each named on both sides with its status (match, warning, mismatch, nomatch). One that differs says what it joins on "
                                "each side (device.terminal, subcircuit.pin), its parameters on each side, and where it lies in the layout, in microns in its circuit's cell. "
                                "Only what differs, unless all.",
           object({}, {{"run", kRun}, {"flow_run", param("string", "an implementation run: <design>/run.N")}, {"all", param("boolean", "every item, matched ones too")}}),
           [](Context& c, const QJsonObject& a) {
               QJsonObject xref = lvsCrossReference(lvsdbOf(c, a));
               bool matched = true;
               QJsonArray circuits;
               for (const auto& cv : xref["circuits"].toArray()) {
                   QJsonObject circuit = cv.toObject();
                   matched = matched && (circuit["status"] == "match" || circuit["status"] == "warning");
                   if (!a["all"].toBool()) {
                       QJsonArray differ;
                       for (const auto& iv : circuit["items"].toArray())
                           if (iv.toObject()["status"] != "match") differ.append(iv);
                       circuit["items"] = differ;
                   }
                   circuits.append(circuit);
               }
               xref["circuits"] = circuits;
               xref["matched"] = matched;
               return QJsonValue(xref);
           },
           true});
    r.add({"verify_erc", "The electrical rule check: gates that nothing drives, wells with no tap, bulks on the wrong supply, nets that join one terminal, nodes with "
                         "no path to a supply or a pin, a missing supply. Of the layout's and the schematic's netlists in an LVS run (run) or an implementation run "
                         "(flow_run), each flat, or of a schematic alone (library, cell). Supplies are nets named like vdd, vcc, vpwr and vss, gnd, unless power and "
                         "ground name them. Returns rules with their violations: the side, the net, the devices, why, and each device's box in the layout in microns.",
           object({}, {{"run", kRun}, {"flow_run", param("string", "an implementation run: <design>/run.N")}, {"library", kLib}, {"cell", kCell},
                       {"schematic", param("string", "with library and cell: the schematic view (default \"schematic\")")},
                       {"power", QJsonObject{{"type", "array"}, {"description", "the power nets' names"}, {"items", QJsonObject{{"type", "string"}}}}},
                       {"ground", QJsonObject{{"type", "array"}, {"description", "the ground nets' names"}, {"items", QJsonObject{{"type", "string"}}}}}}),
           [](Context& c, const QJsonObject& a) {
               if (a.contains("library") != a.contains("cell")) throw std::invalid_argument("library and cell go together");
               if (a.contains("run") + a.contains("flow_run") + a.contains("library") != 1) throw std::invalid_argument("give run, flow_run, or library and cell");
               if (!a.contains("library")) {
                   if (a.contains("schematic")) throw std::invalid_argument("schematic goes with library and cell");
                   QJsonObject which;
                   for (const char* k : {"run", "flow_run"})
                       if (a.contains(k)) which[k] = a[k];
                   return QJsonValue(ercCheck(lvsdbOf(c, which), {}, a));
               }
               QTemporaryDir tmp;
               if (!tmp.isValid()) throw std::runtime_error("no temporary directory");
               const fs::path cdl = fs::path(tmp.path().toStdString()) / "schematic.cdl";
               std::ofstream(cdl) << schematicCdl(c.workspace, techFor(c.workspace, s(a, "library"), s(a, "cell"), a.contains("schematic") ? s(a, "schematic") : "schematic"), s(a, "library"), s(a, "cell"), a.contains("schematic") ? s(a, "schematic") : "schematic");
               return QJsonValue(ercCheck({}, cdl, a));
           },
           true});
    r.add({"verify_extract", "Extracts a layout (hand-drawn, or a PDK cell's, against its CDL) from an LVS run that matched, into an extracted view of its cell: the layout's own devices with the "
                             "sizes (and diffusion areas) LVS measured, on the schematic's net names, and each net's wiring capacitance to ground from the process's own area and edge values "
                             "per metal, or its height, thickness and insulator (docs/kits.md). On a process with no LVS deck, the devices are as they were drawn from the schematic, and wiring is what lies between their terminals and on them. A config view whose viewList puts that view first then simulates the layout in place of the schematic. Returns each net's capacitance "
                             "by metal and the netlist. With resistance, also each contact's, wire's and via's: a net is then nodes, its own name at its pin (or a device) and name:1, name:2, ... "
                             "along the wires. unmeasured_um2 is metal LVS has on no net (between devices alike in series, which are one device to it). With coupling, the capacitance between nets, beside each other or one over the other, solved from the wires' cross-section, and to ground what that leaves.",
           object({{"run", kRun}}, {{"to", param("string", "the view to write (default \"extracted\")")}, {"resistance", param("boolean", "the wires' resistance too (default false)")}, {"coupling", param("boolean", "the capacitance between nets as such, not all to ground (default false)")}}),
           [](Context& c, const QJsonObject& a) {
               if (!a["run"].toString().contains("/lvs.")) throw std::invalid_argument("not an LVS run: " + s(a, "run"));
               const fs::path dir = runPath(c, a);
               const QJsonObject rec = readJson(dir / "run.json");
               if (rec["state"] != "done" || !rec["matched"].toBool()) throw std::invalid_argument("that LVS did not match: an extraction of it would be another circuit than the schematic");
               const std::string lib = s(rec, "library"), cell = s(rec, "cell"), schematic = rec["schematic"].toString("schematic").toStdString();
               const std::string to = a.contains("to") ? s(a, "to") : "extracted";
               const bool resistance = a["resistance"].toBool(), coupling = a["coupling"].toBool();
               static const QRegularExpression viewName("^[A-Za-z0-9_]+$");
               if (!viewName.match(q(to)).hasMatch()) throw std::invalid_argument("a view's name is letters, digits and _");
               oadb::Library& l = c.workspace.library(lib);
               for (const auto& v : l.views(cell))
                   if (v.name == to && v.type != "extracted") throw std::invalid_argument(to + " is a " + v.type + " view of " + cell + ": it is not replaced by an extraction");
               const flow::Platform& pdk = platformOf(l);
               const RtlFlowTools tools = RtlFlowTools::detect();
               const layout::Tech* tech = layout::findTech(pdk.tech);
               if (!tech) throw std::runtime_error("process " + pdk.tech + " has no layer table");
               const auto lef = wiringOf(*tech, pdk, tools.flowDir);
               const bool boxed = rec.contains("compared");  // LVS without a deck: each device is its cell's terminals
               QJsonArray layers;
               for (const auto& m : tech->metals) {
                   const LefLayer& l = lef.at(m.name);
                   if (resistance && !(l.ohms > 0)) throw std::invalid_argument("the kit " + tech->kit + " gives no resistance for " + m.name + " (layout.metals, ohm_sq)");
                   layers.append(QJsonObject{{"name", q(m.name)}, {"layer", m.layer.first}, {"datatype", m.layer.second}, {"area_ff_um2", l.area}, {"edge_ff_um", l.edge}, {"ohm_sq", l.ohms}});
               }
               const auto at = [](const layout::LayerKey& k) { return QJsonArray{k.first, k.second}; };
               const auto cut = [&](const std::string& name, const layout::LayerKey& layer, int64_t side) {
                   const auto l = lef.find(name);
                   if (resistance && (l == lef.end() || !(l->second.ohms > 0))) throw std::invalid_argument("the kit " + tech->kit + " gives no resistance for " + name + " (layout.vias, ohm)");
                   const double um = double(side) * tech->metersPerDbu * 1e6;
                   return QJsonObject{{"at", at(layer)}, {"ohm", l == lef.end() ? 0 : l->second.ohms}, {"area_um2", um * um}};
               };
               QJsonArray plates, all;
               for (const auto& m : tech->metals) all.append(q(m.name));
               for (const auto& d : tech->devices) {
                   if (d.make != "capacitor" || d.top < 1) continue;
                   const layout::LvsForm form = layout::lvsForm(d);
                   const auto minus = std::find(form.pins.begin(), form.pins.end(), d.pins.back());  // (a capacitor's pins: its plate's, and the metal's under it)
                   plates.append(QJsonObject{{"class", q(form.type).toUpper()}, {"bottom_at", int(minus - form.pins.begin())}, {"at", at(d.plate)}, {"top", all[d.top]}, {"bottom", all[d.bottom]},
                                             {"cut", cut(tech->vias[size_t(d.top - 1)].name, d.cut, d.cutSize)}});  // its cuts are in all but name those between the same metals
               }
               QJsonObject process{{"metals", layers}, {"all_metals", all}, {"resistance", resistance}, {"coupling", coupling}, {"label_datatype", tech->textDatatype}, {"plates", plates},
                                   {"boxed", boxed}, {"boxes", boxed ? readJson(dir / "terminals.json") : QJsonObject()}};
               QJsonArray vias;
               for (const auto& v : tech->vias) vias.append(QJsonObject{{"at", at(v.cutLayer)}, {"lower", all[v.lower]}, {"upper", all[v.upper]}});
               process["vias"] = vias;
               if (!boxed && tech->planar) process["gates"] = QJsonObject{{"gate", QJsonArray{at(tech->planar->gate)}}, {"active", QJsonArray{at(tech->planar->active)}}};
               if (coupling) addCoupling(process, *tech, lef);
               if (resistance) {
                   QJsonArray cuts;
                   for (const auto& v : tech->vias) {
                       QJsonObject o = cut(v.name, v.cutLayer, v.cut);
                       o["lower"] = q(tech->metals[size_t(v.lower)].name), o["upper"] = q(tech->metals[size_t(v.upper)].name);
                       cuts.append(o);
                   }
                   process["cuts"] = cuts;
                   if (!boxed) {  // what a contact lands on: with no deck a device's own are inside it
                       if (!tech->planar) throw std::invalid_argument("the kit " + tech->kit + " does not say what its contacts are (devices.planar): an extraction with resistance starts from them");
                       const layout::DeviceRules& p = *tech->planar;
                       std::set<layout::LayerKey> active{p.active}, strips;
                       for (const auto& tie : tech->tie) if (tie) active.insert(tie->active);
                       for (const auto& d : tech->devices) if (d.make == "resistor" && d.strip != p.gate) strips.insert(d.strip);
                       const auto list = [&](const std::set<layout::LayerKey>& of) { QJsonArray out; for (const auto& k : of) out.append(at(k)); return out; };
                       process["under"] = QJsonObject{{"poly", list({p.gate})}, {"diffusion", list(active)}, {"strip", list(strips)}};
                       double ohm = p.contactOhms;
                       if (!(ohm > 0))
                           for (const auto& t : tech->layers)  // the LEF's own, by its layer's name
                               if (layout::LayerKey{t.layer, t.datatype} == p.contact && lef.count(t.name)) ohm = lef.at(t.name).ohms;
                       if (!(ohm > 0)) throw std::invalid_argument("the kit " + tech->kit + " gives no resistance for a contact (devices.planar, contact_ohm)");
                       const double side = double(p.contactSize) * tech->metersPerDbu * 1e6;
                       process["contact"] = QJsonObject{{"at", at(p.contact)}, {"ohm", ohm}, {"area_um2", side * side}};
                   }
               }
               std::ofstream(dir / "extract.layers.json") << QJsonDocument(process).toJson().toStdString();
               const QJsonObject found = klayoutJson(kExtractScript, dir / "extract.py", dir / "extract.json",
                                                     {"lvsdb=" + (dir / "report.lvsdb").string(), "gds=" + (dir / "layout.gds").string(), "layers=" + (dir / "extract.layers.json").string()});

               // The schematic's own names for its nets and instances: LVS's reader holds them in upper case
               // (a PDK cell has no schematic: its CDL's, whose transistors are the device library's)
               const bool fromCdl = schematic == "cdl";
               const sch::Connectivity con = fromCdl ? sch::Connectivity{} : sch::extract(c.workspace, lib, cell, schematic);
               const auto upper = [](std::string t) {
                   for (auto& ch : t) ch = (char)std::toupper((unsigned char)ch);
                   return t;
               };
               std::map<std::string, std::string> netNamed;
               for (const auto& n : con.nets) {
                   if (!n.name.empty() && n.name.back() == '!') throw std::invalid_argument("the schematic has the global net " + n.name + ": a cell with global nets is not extracted yet");
                   netNamed[upper(n.name)] = n.name;
               }
               const auto net = [&](const QString& name) {  // or a node of its wiring: the net's name, a colon and a number
                   const std::string text = name.toStdString(), base = text.substr(0, text.rfind(':'));
                   const auto at = netNamed.find(upper(base));
                   if (at == netNamed.end()) throw std::runtime_error("LVS names net " + base + ", which the schematic does not have");
                   return at->second + text.substr(base.size());
               };
               std::map<std::string, oadb::Instance> instanceNamed;
               if (fromCdl) {
                   for (const oadb::Instance& i : cdlTransistors(c.workspace, l, cell, [&](const std::string& n) { netNamed[upper(n)] = n; }))
                       instanceNamed[upper(i.name.substr(1))] = i;  // LVS's reader takes the element's letter off
               } else {
                   for (const auto& i : sch::instances(l, cell, schematic)) instanceNamed[upper(i.name)] = i;
               }

               std::ostringstream body;
               qsizetype drawnDevices = 0;
               QJsonArray models;
               QJsonObject globals;
               const auto number = [](double v, const char* unit) { return QString::number(v, 'g', 9).toStdString() + unit; };
               const auto place = [&](const oadb::Instance& i, const std::map<std::string, std::string>& nets, const std::string& more) {
                   const auto stored = c.workspace.library(i.lib).cellProp(i.cell, "spice");
                   if (!stored) throw std::invalid_argument("nothing says how a simulation has a " + i.cell + ", which " + i.name + " is: give it a netlist line in the kit " + tech->kit + " (devices.cells), then kit_install");
                   std::string line = sim::primitiveLine(c.workspace, i, nets);
                   // what was measured stands in place of what the line takes for granted
                   static const std::regex given(R"((\w+)=\S+)");
                   for (std::sregex_iterator m(more.begin(), more.end(), given), last; m != last; ++m) line = std::regex_replace(line, std::regex(" " + (*m)[1].str() + R"(=(\{[^}]*\}|\S+))"), "");
                   body << line << (more.empty() ? "" : " ") << more << "\n";
                   const QJsonObject spice = QJsonDocument::fromJson(QByteArray::fromStdString(*stored)).object();
                   for (const auto& m : spice["models"].toArray())
                       if (!models.contains(m)) models.append(m);
                   const QJsonObject g = spice["globals"].toObject();
                   for (auto it = g.begin(); it != g.end(); ++it) globals[it.key()] = it.value();
               };
               for (const auto& dv : found["devices"].toArray()) {
                   const QJsonObject d = dv.toObject(), params = d["params"].toObject(), terminals = d["terminals"].toObject();
                   const auto at = instanceNamed.find(upper(s(d, "schematic")));
                   if (at == instanceNamed.end()) throw std::runtime_error("LVS names device " + s(d, "schematic") + ", which the schematic does not have");
                   oadb::Instance i = at->second;
                   const layout::DeviceSpec* spec = layout::deviceNamed(*tech, i.cell);
                   if (!spec) throw std::runtime_error("the kit " + tech->kit + " does not name " + i.cell + ", which " + i.name + " is (devices.cells)");
                   const layout::LvsForm form = layout::lvsForm(*spec);
                   if (upper(form.type) != upper(s(d, "class"))) throw std::runtime_error(i.name + " is a " + i.cell + " in the schematic and a " + s(d, "class") + " in the layout");
                   const QJsonObject defaults = QJsonDocument::fromJson(QByteArray::fromStdString(c.workspace.library(i.lib).cellProp(i.cell, "params").value_or("{}"))).object();
                   const auto whole = [&](const char* p) {
                       const auto it = i.params.find(p);
                       const std::string text = it != i.params.end() ? it->second : defaults[p].toVariant().toString().toStdString();
                       char* end = nullptr;
                       const long v = std::strtol(text.c_str(), &end, 10);
                       if (end == text.c_str() || *end || v < 1) throw std::runtime_error(i.name + "'s " + p + " '" + text + "' is not a whole number");
                       return v;
                   };
                   const auto measured = [&](const std::string& name) -> std::optional<double> {  // by the deck, whichever way it writes the name
                       for (auto p = params.begin(); p != params.end(); ++p)
                           if (upper(p.key().toStdString()) == upper(name)) return p.value().toDouble();
                       return std::nullopt;
                   };
                   // Its sizes as measured
                   for (const auto& [theirs, param] : form.params) {
                       const std::string& ours = param.ours;
                       if (ours == "ng" || ours == "m") continue;
                       const auto v = measured(theirs);
                       if (!v) continue;
                       const auto given = i.params.find(ours);
                       const std::string text = given != i.params.end() ? given->second : defaults[q(ours)].toVariant().toString().toStdString();
                       char* end = nullptr;
                       const double was = std::strtod(text.c_str(), &end);
                       i.params[ours] = number(param.microns ? *v / 1e6 : *v, param.microns || *end || std::abs(was) < 1e-3 ? "u" : "");  // a length, which decks have in microns, or a count
                   }
                   for (const auto& [theirs, value] : form.fixed)
                       if (const auto v = measured(theirs); v && std::abs(*v - std::atof(value.c_str())) > 1e-6)
                           throw std::runtime_error(i.name + "'s " + theirs + " is " + number(*v, "") + " in the layout, and a " + i.cell + " as the kit has it is " + value + ": it is not extracted as something else");
                   if (spec->make == "transistor") {  // LVS joins fingers and multiples into one device of their whole width
                       i.params["ng"] = std::to_string(whole("ng") * whole("m"));
                       i.params["m"] = "1";
                   }
                   // Its terminals: by name, or in the order of its line, as the deck reads that. A pin the layout has no terminal for (a resistor's body) keeps the schematic's net
                   std::map<std::string, std::string> nets;
                   const QJsonArray order = d["order"].toArray();
                   const bool byName = std::all_of(form.pins.begin(), form.pins.end(), [&](const std::string& p) { return terminals.contains(q(p)); });
                   if (!byName && order.size() != qsizetype(form.pins.size())) throw std::runtime_error(i.name + " has " + std::to_string(order.size()) + " terminals in the LVS deck, and the kit's line for a " + i.cell + " has " + std::to_string(form.pins.size()));
                   for (size_t k = 0; k < form.pins.size(); ++k) nets[form.pins[k]] = net(terminals[byName ? q(form.pins[k]) : order[qsizetype(k)].toString()].toString());
                   if (const auto own = con.instanceNets.find(i.name); own != con.instanceNets.end())
                       for (const auto& [pin, name] : own->second) nets.emplace(pin, name);
                   std::string more;
                   static const std::regex hole(R"(\[@(\w+)(:um2?)?\])");
                   size_t from = 0;
                   for (std::sregex_iterator m(spec->extracted.begin(), spec->extracted.end(), hole), last; m != last; ++m) {
                       const auto v = measured((*m)[1]);
                       if (!v) throw std::runtime_error("the LVS deck does not measure " + (*m)[1].str() + ", which the kit adds to a " + i.cell + " (devices.cells, extracted)");
                       more += spec->extracted.substr(from, size_t(m->position()) - from) + number(*v / ((*m)[2] == ":um" ? 1e6 : (*m)[2] == ":um2" ? 1e12 : 1), "");
                       from = size_t(m->position() + m->length());
                   }
                   more += spec->extracted.substr(from);
                   place(i, nets, more);
               }
               if (boxed) {  // every generated device, at the size it was drawn from
                   const SchematicDevices had = schematicDevices(c.workspace, *tech, lib, cell, schematic, con);
                   std::map<std::string, std::map<std::string, std::string>> nodes;  // with resistance: where on its net each terminal is
                   for (const QJsonObject placed = found["placed"].toObject(); const auto& key : placed.keys())
                       for (const QJsonObject pins = placed[key].toObject(); const auto& pin : pins.keys()) nodes[upper(key.toStdString())][upper(pin.toStdString())] = net(pins[pin].toString());
                   for (const auto& d : had.devices) {
                       std::map<std::string, std::map<std::string, std::string>> nets{{d.name, d.nets}};
                       for (const auto& [name, own] : d.partners) nets[name] = own;
                       if (resistance)
                           for (const auto& [terminal, pins] : d.terminalPins())
                               for (const auto& [name, pin] : pins) {
                                   const auto& own = nodes[upper(d.name)];
                                   if (!own.count(upper(terminal))) throw std::runtime_error("the layout has no wiring at " + name + "'s " + pin);
                                   nets[name][pin] = own.at(upper(terminal));
                               }
                       drawnDevices += qsizetype(nets.size());
                       for (const auto& [name, own] : nets) place(instanceNamed.at(upper(name)), own, "");
                   }
               }
               // The cells this one places: a line each, on the schematic's nets in their masters' port order; the netlist resolves
               // each through its config (its own extraction, if it has one)
               QJsonArray places;
               for (const auto& i : fromCdl ? std::vector<oadb::Instance>{} : sch::instances(l, cell, schematic)) {
                   const bool primitive = layout::deviceNamed(*tech, i.cell) ||
                                          i.cell == "vdc" || i.cell == "vsin" || i.cell == "vpulse" || i.cell == "gnd" || i.cell == "idc";
                   if (primitive) continue;
                   oadb::Library& ml = c.workspace.library(i.lib);
                   // Its ports in order: its own netlist's (a PDK cell's CDL), else its schematic's
                   std::vector<std::string> ports;
                   if (const auto cdl = ml.cellProp(i.cell, "cdl")) {
                       ports = cdlPorts(QJsonDocument::fromJson(QByteArray::fromStdString("[" + *cdl + "]")).array()[0].toString().toStdString(), i.cell);
                   } else {
                       std::string sv;
                       for (const auto& v : ml.views(i.cell))
                           if (v.type == "schematic" && (sv.empty() || v.name == "schematic")) sv = v.name;
                       if (sv.empty()) throw std::runtime_error(i.name + " places " + i.lib + "/" + i.cell + ", which has no schematic and no cdl to extract against");
                       for (const auto& p : sch::pins(ml, i.cell, sv)) ports.push_back(p.name);
                   }
                   const auto own = con.instanceNets.find(i.name);
                   if (own == con.instanceNets.end()) throw std::runtime_error(i.name + " has no connections");
                   body << (i.name.rfind('X', 0) == 0 || i.name.rfind('x', 0) == 0 ? i.name : "X" + i.name);
                   std::map<std::string, std::string> nodes;  // with resistance: where on its net each pin is
                   for (const QJsonObject placed = found["placed"].toObject(); const auto& key : placed.keys())
                       if (upper(key.toStdString()) == upper(i.name))
                           for (const QJsonObject pins = placed[key].toObject(); const auto& pin : pins.keys()) nodes[upper(pin.toStdString())] = net(pins[pin].toString());
                   for (const auto& p : ports) {
                       const auto n = own->second.find(p);
                       if (n == own->second.end()) throw std::runtime_error(i.name + " has no net on " + p);
                       if (resistance && !nodes.count(upper(p))) throw std::runtime_error("the layout has no wiring at " + i.name + "'s " + p);
                       body << " " << (resistance ? nodes.at(upper(p)) : n->second);
                   }
                   body << " " << i.cell << "\n";
                   const QJsonObject where{{"library", q(i.lib)}, {"cell", q(i.cell)}};
                   if (!places.contains(where)) places.append(where);
               }
               QJsonArray nets;
               double total = 0;
               int index = 0, resistors = 0;
               for (const auto& nv : found["nets"].toArray()) {
                   QJsonObject n = nv.toObject();
                   n["name"] = q(net(n["name"].toString()));
                   const double ff = n["c_ff"].toDouble();
                   if (resistance) {
                       for (const auto& v : n["capacitors"].toArray())
                           if (v.toArray()[1].toDouble() > 0) body << "Cpar" << ++index << " " << net(v.toArray()[0].toString()) << " 0 " << number(v.toArray()[1].toDouble(), "f") << "\n";
                       for (const auto& v : n["resistors"].toArray())
                           body << "Rpar" << ++resistors << " " << net(v.toArray()[0].toString()) << " " << net(v.toArray()[1].toString()) << " " << number(v.toArray()[2].toDouble(), "") << "\n";
                       const qsizetype count = n["resistors"].toArray().size();
                       n["resistors"] = count;
                       n.remove("capacitors");
                   } else if (ff > 0) {
                       body << "Cpar" << ++index << " " << s(n, "name") << " 0 " << number(ff, "f") << "\n";
                   }
                   total += ff;
                   nets.append(n);
               }
               for (const auto& v : found["coupled"].toArray()) {
                   const QJsonArray one = v.toArray();
                   if (one[2].toDouble() > 0) body << "Cpar" << ++index << " " << net(one[0].toString()) << " " << net(one[1].toString()) << " " << number(one[2].toDouble(), "f") << "\n";
               }
               QJsonArray couplings;
               double between = 0;
               for (const auto& v : found["couplings"].toArray()) {
                   const QJsonArray one = v.toArray();
                   couplings.append(QJsonObject{{"a", q(net(one[0].toString()))}, {"b", q(net(one[1].toString()))}, {"c_ff", one[2]}});
                   between += one[2].toDouble();
               }
               QJsonArray ports;
               for (const auto& p : sch::pins(l, cell, fromCdl ? "symbol" : schematic)) ports.append(q(p.name));
               const QJsonObject summary{{"run", a["run"]}, {"devices", boxed ? drawnDevices : found["devices"].toArray().size()}, {"metals", found["metals"]}, {"unmeasured_um2", found["unseen_um2"]}, {"total_ff", total}, {"resistors", resistors}, {"nets", nets}, {"coupling_ff", between}, {"couplings", couplings},
                                         {"method", QString(resistance ? boxed ? "resistance of wires and vias from the process's values, along the wires, from each device's terminals on; " : "resistance of contacts, wires and vias from the process's values, along the wires; " : "") +
                                                        (coupling ? "capacitance to ground and between nets from the wires' cross-section" : "capacitance to ground per metal, area and edge, from the process's values")}};
               l.change("extract " + cell, [&] {
                   for (const auto& v : l.views(cell))
                       if (v.name == to) l.deleteView(cell, to);
                   l.createView(cell, to, "extracted");
                   l.setProp(cell, to, "netlist", jsonText(q(body.str())));
                   l.setProp(cell, to, "ports", jsonText(ports));
                   l.setProp(cell, to, "models", jsonText(models));
                   l.setProp(cell, to, "globals", jsonText(globals));
                   l.setProp(cell, to, "extraction", jsonText(summary));
                   l.setProp(cell, to, "places", jsonText(places));
               });
               QJsonObject out = summary;
               out["library"] = q(lib);
               out["cell"] = q(cell);
               out["view"] = q(to);
               out["netlist"] = q(body.str());
               return QJsonValue(out);
           }});
    r.add({"verify_markers", "What a check found, as markers: a DRC's rule by rule, or an LVS's differences kind by kind (each named layout / schematic, with the "
                             "schematic's net or instance to cross-probe to) and then its electrical rule violations (rules named ERC: ...). run, or flow_run with check drc (default) or lvs for an implementation run's. Each marker "
                             "gives its cell and points, in microns in that cell.",
           object({}, {{"run", kRun}, {"flow_run", param("string", "an implementation run: <design>/run.N")},
                       {"check", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"drc", "lvs"}}, {"description", "for flow_run: which check's (default drc)"}}}}),
           [](Context& c, const QJsonObject& a) {
               if (a.contains("run") == a.contains("flow_run")) throw std::invalid_argument("give run, or flow_run");
               if (a.contains("check") && a.contains("run")) throw std::invalid_argument("check is for flow_run: a verification run is one check");
               if ((a.contains("run") && a["run"].toString().contains("/lvs.")) || a["check"] == "lvs") {
                   QJsonObject which = a;
                   which.remove("check");
                   const fs::path lvsdb = lvsdbOf(c, which);
                   QJsonObject markers = lvsMarkers(lvsCrossReference(lvsdb));
                   QJsonArray rules = markers["rules"].toArray();
                   int total = markers["total"].toInt();
                   for (const auto& rule : ercMarkers(ercCheck(lvsdb, {}))) {
                       rules.append(rule);
                       total += rule.toObject()["count"].toInt();
                   }
                   markers["rules"] = rules;
                   markers["total"] = total;
                   if (a.contains("run")) markers["schematic_view"] = readJson(runPath(c, a) / "run.json")["schematic"].toString("schematic");
                   return QJsonValue(markers);
               }
               if (a.contains("run")) {
                   const fs::path dir = runPath(c, a);
                   if (!fs::exists(dir / "report.lyrdb")) throw std::invalid_argument("this run has no DRC report");
                   return QJsonValue(readMarkers(dir / "report.lyrdb"));
               }
               static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
               if (!name.match(a["flow_run"].toString()).hasMatch()) throw std::invalid_argument("an implementation run is named <design>/run.N");
               const fs::path dir = base(c) / "implementation" / s(a, "flow_run");
               const QJsonObject rec = readJson(dir / "run.json");
               return QJsonValue(readMarkers(dir / "reports" / s(rec, "platform") / s(rec, "design") / "base" / "6_drc.lyrdb"));
           },
           true});
}

}  // namespace cmd
