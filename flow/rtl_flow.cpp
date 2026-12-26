#include <functional>
#include <cstdint>
#include "rtl_flow.h"
#include "subprocess.h"

#ifndef _WIN32
#include <unistd.h>
#endif

#include <algorithm>
#include <mutex>
#include <memory>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace flow {

namespace {
// A fill configuration (ORFS's fill.json) without these layers: each is an object under its name
std::string withoutFill(std::string json, const std::vector<std::string>& layers) {
    for (const auto& layer : layers) {
        std::smatch key;
        const bool there = std::regex_search(json, key, std::regex("\"" + layer + "\"\\s*:\\s*\\{"));
        const size_t at = there ? (size_t)key.position(0) : 0;
        if (!there) throw std::runtime_error("the platform's fill configuration has no layer " + layer);
        size_t end = json.find('{', at);
        for (int depth = 0; end < json.size(); ++end)
            if ((json[end] == '{' && ++depth) || (json[end] == '}' && --depth == 0)) { if (!depth) break; }
        size_t from = at;
        if (const size_t next = json.find_first_not_of(" \t\r\n", end + 1); next != std::string::npos && json[next] == ',') end = next;
        else from = json.rfind(',', at);  // the last one: the comma before it
        json.erase(from, end - from + 1);
    }
    return json;
}
}  // namespace

Platform platformFrom(const kit::Kit& k, std::vector<std::string>* problems) {
    Platform p;
    p.name = k.name;
    p.kitFolders = k.folders;
    const kit::Reader r(k.json, "", problems), layout = r.object("layout"), checks = r.object("checks"), d = r.object("digital");
    p.tech = r.has("layout") ? layout.text("process", k.name) : "";
    checks.known({"drc", "lvs"});
    const kit::Reader drc = checks.object("drc"), lvs = checks.object("lvs");
    drc.known({"deck", "defines", "edits"});
    p.drcDeck = drc.text("deck"), p.drcDefines = drc.texts("defines");
    for (const auto& e : drc.rows("edits")) e.known({"replace", "with"}), p.drcEdits.push_back({e.requiredText("replace"), e.text("with")});
    lvs.known({"deck", "none_because", "cell_netlists", "flatten", "edits"});
    for (const auto& e : lvs.rows("edits")) e.known({"replace", "with"}), p.lvsEdits.push_back({e.requiredText("replace"), e.text("with")});
    p.lvsDeck = lvs.text("deck"), p.cdl = lvs.text("cell_netlists"), p.lvsFlatten = lvs.text("flatten");
    if (p.lvsDeck.empty()) p.noLvs = lvs.text("none_because", "the kit " + k.name + " has no LVS deck (checks.lvs.deck)");
    p.digital = r.has("digital");
    if (!p.digital) return p;

    d.known({"time_unit", "supply_v", "liberty", "corners", "wire_rc", "cell_gds", "layer_properties", "flow_config", "cell_verilog", "gate_simulation", "tech_lef", "clock_gate", "scan_clock_gate",
             "cell_capacitance_ff_um2", "decap_capacitance_ff_um2", "blocks"});
    p.timeUnit = d.text("time_unit", "1ns");
    if (p.timeUnit != "1ns" && p.timeUnit != "1ps") d.problem("time_unit", "is " + p.timeUnit + ": 1ns or 1ps, as the Liberty files have it");
    p.nsPerTimeUnit = p.timeUnit == "1ps" ? 1e-3 : 1;
    p.supplyVolts = d.required("supply_v", 1e-6);
    p.liberty = d.texts("liberty");
    if (p.liberty.empty()) d.problem("liberty", "is missing: the timing files the flow closes at");
    for (const auto& c : d.rows("corners")) {
        c.known({"name", "liberty", "transistors"});
        const std::string name = c.requiredText("name");
        p.corners.push_back({name, c.texts("liberty")});
        if (p.corners.back().second.empty()) c.problem("liberty", "is missing");
        if (!c.has("transistors")) continue;
        const kit::Reader t = c.object("transistors");
        t.known({"section", "volts", "celsius"});
        p.spiceCorners.push_back({name, t.requiredText("section"), t.required("volts", 1e-6), t.required("celsius", -273)});
    }
    p.setRC = d.requiredText("wire_rc");
    p.orfsConfig = d.texts("flow_config"), p.cellVerilog = d.texts("cell_verilog"), p.gateSim = d.flag("gate_simulation");
    p.layerProperties = d.text("layer_properties"), p.cellGds = d.texts("cell_gds"), p.techLef = d.text("tech_lef");
    p.clockGate = d.text("clock_gate"), p.scanClockGate = d.text("scan_clock_gate");
    p.cellCapacitance = d.number("cell_capacitance_ff_um2", 0, 0), p.decapCapacitance = d.number("decap_capacitance_ff_um2", 0, 0);
    if (d.has("blocks")) {
        const kit::Reader b = d.object("blocks");
        b.known({"top_metal", "grid", "grid_over", "seat", "chip_metals", "least_um"});
        const auto script = [&](const char* key) {
            const std::string file = b.requiredText(key), text = file.empty() ? "" : kit::text(k, file);
            if (!file.empty() && text.empty()) b.problem(key, "is " + file + ", which the kit does not have");
            return text;
        };
        p.blockTop = b.requiredText("top_metal"), p.blockGrid = script("grid"), p.gridOverBlocks = script("grid_over"), p.seatBlocks = script("seat");
        p.chipMetals = b.texts("chip_metals"), p.blockLeast = b.number("least_um", 0, 0);
    }
    return p;
}

namespace {
// Every kit as a platform; what was handed out before one changed stays valid
std::vector<const Platform*> everyKit() {
    static std::mutex lock;
    static uint64_t of = 0;
    static std::vector<const Platform*> now;
    static std::map<std::string, std::pair<QJsonObject, const Platform*>> had;
    static std::vector<std::unique_ptr<Platform>> ever;
    const std::lock_guard<std::mutex> hold(lock);
    if (const uint64_t g = kit::generation(); of != g) {
        now.clear();
        for (const auto& k : kit::all()) {
            if (!k->error.empty()) continue;
            std::vector<std::string> problems;
            auto p = std::make_unique<Platform>(platformFrom(*k, &problems));
            if (!problems.empty()) continue;  // kit_check says why
            const auto at = had.find(k->name);
            const bool same = at != had.end() && at->second.first == k->json && at->second.second->kitFolders == p->kitFolders && at->second.second->blockGrid == p->blockGrid &&
                              at->second.second->gridOverBlocks == p->gridOverBlocks && at->second.second->seatBlocks == p->seatBlocks;
            if (!same) had[k->name] = {k->json, p.get()}, ever.push_back(std::move(p));
            now.push_back(had[k->name].second);
        }
        of = g;
    }
    return now;
}
}  // namespace

std::vector<const Platform*> platforms() {
    std::vector<const Platform*> out;
    for (const Platform* p : everyKit()) if (p->digital) out.push_back(p);
    return out;
}

const Platform* findPlatform(const std::string& name) {
    for (const Platform* p : platforms())
        if (p->name == name) return p;
    return nullptr;
}

const Platform* processPlatform(const std::string& tech) {
    for (const Platform* p : everyKit())
        if (!tech.empty() && p->tech == tech) return p;
    return nullptr;
}

const std::vector<std::string>& libertyFor(const Platform& p, const std::string& corner) {
    if (corner.empty()) return p.liberty;
    std::string known;
    for (const auto& [name, files] : p.corners) {
        if (name == corner) return files;
        known += (known.empty() ? "" : ", ") + name;
    }
    throw std::invalid_argument(p.name + " has no corner '" + corner + "' (it has " + known + ")");
}

std::string withStraps(const std::string& grid, const std::map<std::string, Straps>& by) {
    // add_pdn_stripe ... to the end of its line, continued lines taken in; the rails (followpins) are the cells' own
    static const std::regex stripe("add_pdn_stripe\\b(?:[^\\n\\\\]|\\\\\\n|\\\\.)*"), layerOf("-layer\\s+\\{?\\s*([A-Za-z0-9_]+)");
    std::map<std::string, int> changed;
    std::string out, known;
    auto from = grid.cbegin();
    for (std::smatch m; std::regex_search(from, grid.cend(), m, stripe); from = m.suffix().first) {
        std::string text = m[0];
        out += m.prefix();
        std::smatch l;
        if (text.find("-followpins") == std::string::npos && std::regex_search(text, l, layerOf)) {
            const std::string layer = l[1];
            if ((" " + known + " ").find(" " + layer + " ") == std::string::npos) known += (known.empty() ? "" : " ") + layer;
            if (const auto at = by.find(layer); at != by.end()) {
                ++changed[layer];
                const auto put = [&](const char* option, double value) {
                    if (!(value > 0)) return;
                    std::ostringstream number;
                    number << value;
                    const std::regex old(std::string(option) + "\\s+(\\{[^}]*\\}|\\S+)");
                    if (std::regex_search(text, old)) text = std::regex_replace(text, old, std::string(option) + " {" + number.str() + "}");
                    else text += std::string(" ") + option + " {" + number.str() + "}";
                };
                put("-width", at->second.width), put("-pitch", at->second.pitch), put("-offset", at->second.offset);
            }
        }
        out += text;
    }
    out.append(from, grid.cend());
    for (const auto& [layer, x] : by) if (!changed.count(layer)) throw std::invalid_argument("the power grid has no straps on " + layer + " (it has them on " + (known.empty() ? "none" : known) + ")");
    return out;
}

std::string knownPlatforms() {
    std::string names;
    for (const Platform* p : platforms()) names += (names.empty() ? "" : ", ") + p->name;
    return names;
}

std::string platformDir(const Platform& p, const std::string& flowDir) {
    for (const auto& folder : p.kitFolders) {
        if (folder.rfind(':', 0) != 0 && fs::exists(fs::path(folder) / "config.mk")) return folder;
        if (const fs::path flows = fs::path(flowDir) / "platforms" / fs::path(folder).filename(); !flowDir.empty() && fs::exists(flows)) return flows.string();
    }
    return (fs::path(flowDir) / "platforms" / p.name).string();
}

std::string platformFile(const Platform& p, const std::string& flowDir, const std::string& file) {
    if (file.rfind("~/", 0) == 0) return std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + file.substr(1);
    if (file.rfind('/', 0) == 0) return file;
    for (const auto& folder : p.kitFolders)  // the kit's own; one built in names ORFS's
        if (const fs::path own = fs::path(folder) / file; folder.rfind(':', 0) != 0 && fs::exists(own)) return own.string();
    return (fs::path(platformDir(p, flowDir)) / file).string();
}

static std::string nominalCorner(const Platform& p) {
    for (const auto& [name, files] : p.corners) if (files == p.liberty) return name;
    return p.corners.empty() ? "typ" : p.corners.front().first;
}

Macros macrosOf(const Platform& p, const std::string& results, const std::string& corner) {
    Macros m;
    const std::string wanted = corner.empty() ? nominalCorner(p) : corner;
    // A macro given one Liberty has it at every corner, unless its name says its corner (..._typ_1p20V_25C.lib) and one file beside it says this one
    const auto atCorner = [&](const std::string& file) {
        const std::string name = fs::path(file).filename().string(), word = "_" + nominalCorner(p) + "_";
        const size_t at = name.rfind(word);
        if (at == std::string::npos || wanted == nominalCorner(p)) return file;
        const std::string start = name.substr(0, at) + "_" + wanted + "_";
        std::vector<std::string> found;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(fs::path(file).parent_path(), ec))
            if (e.path().filename().string().rfind(start, 0) == 0) found.push_back(e.path().string());
        return found.size() == 1 ? found.front() : file;
    };
    std::ifstream in(fs::path(results) / "6_macros.txt");
    if (!in) {  // a run from before the flow wrote it: its configuration's (results is <run>/results/<platform>/<design>/base)
        const fs::path design = fs::path(results).parent_path();
        std::ifstream config(design.parent_path().parent_path().parent_path() / "src" / design.filename() / "config.mk");
        static const std::string key = "export ADDITIONAL_LIBS = ";
        for (std::string line; std::getline(config, line);) {
            if (line.rfind(key, 0) != 0) continue;
            std::istringstream words(line.substr(key.size()));
            for (std::string f; words >> f;) m.liberty.push_back(atCorner(f));
        }
        return m;
    }
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        std::string kind, first, second;
        words >> kind >> first >> second;
        if (kind == "liberty") m.liberty.push_back(atCorner(first));
        if (kind != "block") continue;
        m.blocks.push_back({first, second});
        const fs::path lib = fs::path(second) / (first + "_" + wanted + ".lib");
        if (!fs::exists(lib)) throw std::runtime_error("the block " + first + " has no timing at " + wanted + ": " + lib.string());
        m.liberty.push_back(lib.string());
    }
    return m;
}

std::string pinsByName(std::string deck) {
    static const std::regex compare(R"(\n(compare\n|if ?! ?compare))");
    std::smatch at;
    if (!std::regex_search(deck, at, compare)) throw std::runtime_error("the LVS deck changed (no compare): update flow::pinsByName");
    // no & or < in it: a .lylvs deck is XML. The nets themselves, not their names: same_nets! reads a name as a pattern, and buses have brackets
    deck.insert((size_t)at.position(0) + 1, R"RUBY(lambda do
  top = ($topcell || $top_cell).to_s
  layout, circuit = [netlist, schematic].map { |nl| nl.each_circuit.find { |c| c.name.casecmp?(top) } }
  next unless layout
  next unless circuit
  named = Hash.new { |h, k| h[k] = [] }
  layout.each_net { |n| n.name.to_s.split(",").each { |x| named[x.downcase].push(n) } }
  circuit.each_pin do |p|
    net, same = circuit.net_for_pin(p.id), named[p.name.to_s.downcase]
    same_nets!(layout, same[0], circuit, net) if net unless same.size != 1
  end
end.call
)RUBY");
    // A pin that the schematic uses, labelled on metal that reaches nothing. Asked before the deck simplifies, which drops such a net; and where the substrate has the
    // name too (SkyWater's VNB), it would stand in for the pin
    if (const size_t align = deck.find("\nalign\n"); align != std::string::npos) deck.insert(align + 1, R"RUBY(lambda do
  top = ($topcell || $top_cell).to_s
  layout, circuit = [netlist, schematic].map { |nl| nl.each_circuit.find { |c| c.name.casecmp?(top) } }
  next unless layout
  next unless circuit
  used = lambda { |n| n.each_terminal.any? || n.each_subcircuit_pin.any? }
  wanted = circuit.each_pin.select { |p| n = circuit.net_for_pin(p.id); n ? used.call(n) : false }.map { |p| p.name.to_s.downcase }
  loose = []
  layout.each_net { |n| loose.concat(n.name.to_s.split(",")) unless used.call(n) }
  loose.uniq.each { |x| puts "LOOSE PIN: " + x if wanted.include?(x.downcase) }
end.call
)RUBY");
    return deck;
}

std::vector<std::string> loosePins(const std::string& log) {
    std::vector<std::string> out;
    std::istringstream lines(log);
    const std::string mark = "LOOSE PIN: ";
    for (std::string line; std::getline(lines, line);)
        if (line.rfind(mark, 0) == 0) out.push_back(line.substr(mark.size(), line.find_last_not_of(" \r") + 1 - mark.size()));
    return out;
}

std::string lvsDeckText(const Platform& p, const std::string& file) {
    std::ifstream in(file);
    if (!in) throw std::runtime_error("cannot read the LVS deck " + file);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (const auto& [from, to] : p.lvsEdits) {
        const size_t at = text.find(from);
        if (at == std::string::npos) throw std::runtime_error(p.name + "'s LVS deck changed (it has no '" + from + "'): update its kit's checks.lvs.edits");
        text.replace(at, from.size(), to);
    }
    return text;
}

std::string drcDeck(const Platform& p, const std::string& flowDir, const std::string& dir) {
    const std::string deck = platformFile(p, flowDir, p.drcDeck);
    if (p.drcEdits.empty()) return deck;
    std::ifstream in(deck);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (const auto& [from, to] : p.drcEdits) {
        const size_t at = text.find(from);
        if (at == std::string::npos) throw std::runtime_error(p.name + "'s DRC deck changed (it has no '" + from.substr(1) + "'): update rtl_flow.cpp");
        text.replace(at, from.size(), to);
    }
    const std::string copy = (fs::path(dir) / ("drc" + fs::path(deck).extension().string())).string();
    std::ofstream(copy) << text;
    return copy;
}

std::vector<std::string> missingFiles(const Platform& p, const std::string& flowDir) {
    std::vector<std::string> needed{p.drcDeck, p.setRC}, out;
    needed.insert(needed.end(), p.liberty.begin(), p.liberty.end());
    if (!p.lvsDeck.empty()) {
        needed.push_back(p.lvsDeck);
        needed.push_back(p.cdl);
    }
    for (const auto& f : needed)
        if (const std::string path = platformFile(p, flowDir, f); !fs::exists(path)) out.push_back(path);
    return out;
}

}  // namespace flow

namespace acutesim::compute::orchestration {

using acutesim::orchestration::Subprocess;

namespace {

#ifdef _WIN32
constexpr char kPathSep = ';';
bool executable(const std::string& p) { std::error_code ec; return !p.empty() && fs::is_regular_file(p, ec); }
#else
constexpr char kPathSep = ':';
bool executable(const std::string& p) { return !p.empty() && access(p.c_str(), X_OK) == 0; }
#endif

std::string onPath(const std::string& name) {
    std::stringstream path(std::getenv("PATH") ? std::getenv("PATH") : "");
    for (std::string dir; std::getline(path, dir, kPathSep);) {
        if (executable(dir + "/" + name)) return dir + "/" + name;
#ifdef _WIN32
        if (executable(dir + "/" + name + ".exe")) return dir + "/" + name + ".exe";
#endif
    }
    return "";
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Last capture of `re` in `text`, or "" when it never matches
std::string lastMatch(const std::string& text, const std::regex& re, int group = 1) {
    std::string found;
    for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it) found = (*it)[group];
    return found;
}

double num(const std::string& s, double fallback = 0.0) {
    try { return s.empty() ? fallback : std::stod(s); } catch (...) { return fallback; }
}

// Runs one tool in `work` (tools.binDir first on PATH), handing every output line to onLine;
// false, with `error` set, when it failed, timed out or was cancelled
bool run(const RtlFlowTools& tools, const fs::path& work, const std::string& exe, const std::vector<std::string>& args,
         const std::atomic<bool>* cancel, std::string& error, std::string* output,
         const std::function<void(const std::string&)>& onLine) {
    Subprocess p(exe, args);
    p.setWorkingDirectory(work.string());
    const char* path = std::getenv("PATH");
    p.setEnvironment({{"PATH", (tools.binDir.empty() ? "" : tools.binDir + kPathSep) + (path ? path : "")}});
    p.setTimeout(std::chrono::hours(4));
    p.setCancelFlag(cancel);
    std::string pending;
    auto onChunk = [&](const std::string& chunk) {
        pending += chunk;
        for (size_t nl; (nl = pending.find('\n')) != std::string::npos; pending.erase(0, nl + 1))
            if (onLine) onLine(pending.substr(0, nl));
    };
    const auto r = p.runWithStreaming(onChunk, onChunk);
    if (output) *output = r.stdout_output + r.stderr_output;
    if (r.cancelled) error = "cancelled";
    else if (r.timed_out) error = exe + " timed out";
    else if (r.exit_code != 0) error = fs::path(exe).filename().string() + " failed (exit " + std::to_string(r.exit_code) + ")";
    return r.exit_code == 0 && !r.cancelled && !r.timed_out;
}

// Escaped Verilog identifiers (\a.b[0]$x) to plain ones (a_b_0__x): Icarus splits them on '.'
// when it annotates SDF. The SDF's escaped characters (a\.b\[0\]\$x) map to the same name.
std::string plainNames(const std::string& v) {
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] != '\\') { out += v[i]; continue; }
        for (++i; i < v.size() && !std::isspace((unsigned char)v[i]); ++i) out += std::isalnum((unsigned char)v[i]) ? v[i] : '_';
        --i;
    }
    return out;
}

// `wire delayed_A, delayed_B;` -> the wires plus `assign delayed_A = A; ...`; a memory's `wire [5:0] A_DELAY;` alike
std::string aliasDelayed(const std::string& given) {
    static const std::regex after(R"((wire\s+(?:\[[^\]]*\]\s*)?(\w+)_DELAY\s*;))");
    const std::string cells = std::regex_replace(given, after, "$1 assign $2_DELAY = $2;");
    static const std::regex declRe(R"(wire (delayed_[\w, ]*);)");
    std::string out;
    auto it = cells.cbegin();
    for (std::sregex_iterator m(cells.begin(), cells.end(), declRe), end; m != end; ++m) {
        out.append(it, (*m)[0].second);
        std::stringstream names((*m)[1].str());
        for (std::string n; std::getline(names, n, ',');) {
            n.erase(std::remove_if(n.begin(), n.end(), ::isspace), n.end());
            out += " assign " + n + " = " + n.substr(8) + ";";
        }
        it = (*m)[0].second;
    }
    out.append(it, cells.cend());
    return out;
}

}  // namespace

std::string functionalCellModels(const std::string& cells) { return aliasDelayed(cells); }

std::string sdfForIcarus(const std::string& sdf) {
    static const std::regex escaped(R"(\\(.))"), noTypical(R"(\((-?[\d.]+)::(-?[\d.]+)\))"), triple(R"(\((-?[\d.]+):(-?[\d.]+):(-?[\d.]+)\))");
    std::istringstream lines(std::regex_replace(std::regex_replace(sdf, escaped, "_"), noTypical, "($1:$2:$2)"));
    std::string out, path;           // the path the last line gives, while it is a bus's
    std::array<std::string, 3> most; // its longest delays: min, typ, max
    size_t at = 0;                   // where it starts in out
    bool checks = false;
    for (std::string line; std::getline(lines, line);) {
        const std::string word = line.substr(std::min(line.find_first_not_of(' '), line.size()));
        if (word == "(TIMINGCHECK") checks = true;
        if (checks) {
            checks = word != ")";
            continue;
        }
        const size_t io = line.find("(IOPATH "), bit = io == std::string::npos ? io : line.find('[', io);
        const std::sregex_iterator first(line.begin(), line.end(), triple), end;
        if (bit == std::string::npos || first == end) {
            path.clear();
            out += line + "\n";
            continue;
        }
        std::string ports;
        for (size_t i = 0; i < (size_t)first->position(); ++i) {
            if (i > io && line[i] == '[') i = line.find(']', i);
            else ports += line[i];
        }
        if (ports == path) out.erase(at);
        else most = {(*first)[1], (*first)[2], (*first)[3]};
        std::string delays;
        size_t rest = 0;
        for (auto t = first; t != end; rest = size_t(t->position() + t->length()), ++t) {
            for (size_t k = 0; k < 3; ++k)
                if (std::atof((*t)[k + 1].str().c_str()) > std::atof(most[k].c_str())) most[k] = (*t)[k + 1];
            delays += " ";
        }
        std::string both;
        for (size_t k = 0; k < delays.size(); ++k) both += (k ? " (" : "(") + most[0] + ":" + most[1] + ":" + most[2] + ")";
        path = ports, at = out.size();
        out += ports + both + line.substr(rest) + "\n";
    }
    return out;
}

RtlFlowTools RtlFlowTools::detect() {
    RtlFlowTools t;
    const std::string eda = std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + "/eda";
    auto pick = [](const char* env, const std::string& built, const char* name) -> std::string {
        if (const char* e = std::getenv(env)) return executable(e) ? e : "";  // never another tool than the one asked for
        if (executable(built)) return built;
        return onPath(name);
    };
    const char* flow = std::getenv("ORFS_FLOW_HOME");
    t.flowDir = flow ? flow : eda + "/orfs/flow";
    if (!fs::exists(fs::path(t.flowDir) / "Makefile")) t.flowDir.clear();
    t.make = pick("MAKE_EXE", "", "gmake");  // ORFS needs GNU make 4; macOS's make is 3.81
    t.yosys = pick("YOSYS_EXE", "", "yosys");
    t.openroad = pick("OPENROAD_EXE", eda + "/bin/openroad", "openroad");
    t.klayout = pick("KLAYOUT_CMD", eda + "/bin/klayout", "klayout");
    if (executable(eda + "/bin/pmap")) t.binDir = eda + "/bin";
    t.iverilog = pick("IVERILOG_EXE", "", "iverilog");
    t.vvp = pick("VVP_EXE", "", "vvp");
    t.verilator = pick("VERILATOR_EXE", "", "verilator");
    return t;
}

std::vector<std::pair<std::string, std::string>> RtlFlowTools::flowTools() const {
    return {{"OpenROAD-flow-scripts", flowDir}, {"gmake", make}, {"yosys", yosys}, {"openroad", openroad}, {"klayout", klayout}};
}

std::string RtlFlowTools::missing() const {
    std::string m;
    for (const auto& [name, path] : flowTools())
        if (path.empty()) m += (m.empty() ? "" : ", ") + name;
    return m;
}

std::string RtlFlowTools::simMissing(const std::string& platform) const {
    std::string m;
    for (const auto& [name, path] : {std::pair{"iverilog", iverilog}, {"vvp", vvp}, {"openroad", openroad}})
        if (path.empty()) m += (m.empty() ? "" : ", ") + std::string(name);
    if (const flow::Platform* p = flow::findPlatform(platform))
        for (const auto& f : p->cellVerilog)
            if (const std::string path = flow::platformFile(*p, flowDir, f); !fs::exists(path)) m += (m.empty() ? "" : ", ") + path;
    return m;
}

std::string rtlFlowConfigError(const RtlFlowConfig& cfg, const RtlFlowTools& tools) {
    // They reach make: a name of capitals, a value with nothing make or a shell would read further (a path's slashes are fine). What this app sets itself stays its own.
    static const std::regex settingName("^[A-Z][A-Z0-9_]*$"), settingValue("^[A-Za-z0-9_./+ -]*$");
    static const std::set<std::string> reserved = {"DESIGN_NAME", "DESIGN_NICKNAME", "PLATFORM", "PLATFORM_DIR", "VERILOG_FILES", "SDC_FILE", "WORK_HOME", "FLOW_HOME", "CORE_UTILIZATION"};
    for (const auto& [key, value] : cfg.settings) {
        if (!std::regex_match(key, settingName)) return "the flow setting '" + key + "' is not an ORFS variable's name";
        if (reserved.count(key)) return "the flow setting " + key + " is set by flow_run's own parameters";
        if (!std::regex_match(value, settingValue)) return "the value of flow setting " + key + " has a character make would read";
    }
    {
        static const std::set<std::string> orients = {"R0", "R180", "MX", "MY"};  // R90 and the like would turn a memory's wires against the layers'
        for (const auto& m : cfg.macros)
            if (m.instance.empty() || m.instance.find_first_of("{}\\ \t\r\n;\"") != std::string::npos || !orients.count(m.orient) || !(m.x >= 0 && m.y >= 0)) return "a macro's place is its instance, x and y in um from 0, and R0, R180, MX or MY: '" + m.instance + "'";
        const bool sized = cfg.dieWidth != 0 || cfg.dieHeight != 0;
        if (sized && !(cfg.dieWidth > 2 * cfg.coreMargin && cfg.dieHeight > 2 * cfg.coreMargin && cfg.coreMargin >= 0)) return "a die is wider and higher than twice the core's margin";
        if (sized && (cfg.settings.count("DIE_AREA") || cfg.settings.count("CORE_AREA"))) return "the die's size is given twice: as DIE_AREA or CORE_AREA too";
    }
    for (const auto& [layer, x] : cfg.powerGrid)
        if (!(x.width >= 0 && x.pitch >= 0 && x.offset >= 0) || (x.width == 0 && x.pitch == 0 && x.offset == 0) || (x.pitch > 0 && x.pitch <= 2 * x.width)) return "the power grid's straps on " + layer + " need a width or a pitch, in um, the pitch over twice the width: a supply and a ground strap lie in it";
    if (cfg.clockGating) {
        if (const flow::Platform* p = flow::findPlatform(cfg.platform); p && p->clockGate.empty()) return "no clock gate is known on " + cfg.platform;
        if (const flow::Platform* p = flow::findPlatform(cfg.platform); p && cfg.scanChains && p->scanClockGate.empty()) return "no clock gate that a test can hold open is known on " + cfg.platform + ": clock gating or scan chains, not both";
    }
    if (cfg.eco) {
        // braces and backslashes would end or escape a Tcl word; a newline another command
        const auto plain = [](const std::string& n) { return !n.empty() && n.find_first_of("{}\\ \t\r\n;\"") == std::string::npos; };
        bool named = true;
        for (const auto& c : cfg.eco->swaps) named = named && plain(c.instance) && plain(c.cell);
        for (const auto& c : cfg.eco->buffers) named = named && plain(c.cell) && c.net.empty() != c.pin.empty() && plain(c.net + c.pin);
        for (const auto& c : cfg.eco->connects) named = named && plain(c.pin) && plain(c.net);
        if (!named) return "a change names an instance and a cell, a buffer's cell and a net or a pin, or a pin and a net: names as in the routed netlist, without escapes";
        if (cfg.eco->swaps.empty() && cfg.eco->buffers.empty() && cfg.eco->connects.empty() && !cfg.eco->repair) return "no change was asked for";
    }
    if (cfg.block || !cfg.blocks.empty()) {
        const flow::Platform* p = flow::findPlatform(cfg.platform);
        if (p && p->blockTop.empty()) return "RTL flow: no recipe for blocks on " + p->name + " yet";
        for (const char* key : {"PDN_TCL", "TAPCELL_TCL", "MAX_ROUTING_LAYER", "FILL_CONFIG", "SYNTH_BLACKBOXES"})
            if (cfg.settings.count(key)) return std::string("the flow setting ") + key + " is what blocks use";
        std::set<std::string> cells;
        for (const auto& b : cfg.blocks) {
            if (!cells.insert(b.cell).second) return "RTL flow: two blocks are named " + b.cell;
            if (b.cell == cfg.top) return "RTL flow: the design and a block of it are both named " + b.cell;
            const std::string lef = slurp(fs::path(b.results) / (b.cell + ".lef"));
            static const std::regex size(R"(SIZE\s+([\d.]+)\s+BY\s+([\d.]+))");
            std::smatch m;
            if (!std::regex_search(lef, m, size)) return "RTL flow: " + b.cell + " was not built as a block (no outline in " + b.results + "): flow_run with block";
            if (p && std::min(std::stod(m[1]), std::stod(m[2])) < p->blockLeast)
                return "RTL flow: the block " + b.cell + " is " + m[1].str() + " by " + m[2].str() + " um: under " + std::to_string((int)p->blockLeast) + " um the power grid over it may miss a supply";
        }
    }
    if (cfg.scanChains < 0 || cfg.scanChains > 64) return "RTL flow: 0 to 64 scan chains";
    if (cfg.scanChains)
        for (const char* key : {"POST_SYNTH_TCL", "GPL_TIMING_DRIVEN"})
            if (cfg.settings.count(key)) return std::string("the flow setting ") + key + " is what scan chains use";
    static const std::regex identifier("[A-Za-z_][A-Za-z0-9_]*"), fileName("[A-Za-z0-9_.+-]+");
    const flow::Platform* p = flow::findPlatform(cfg.platform);
    if (!p) return "RTL flow: unknown platform '" + cfg.platform + "' (known: " + flow::knownPlatforms() + ")";
    if (const std::string m = tools.missing(); !m.empty()) return "RTL flow: missing " + m;
    if (const auto m = flow::missingFiles(*p, tools.flowDir); !m.empty()) return "RTL flow: platform " + p->name + " has no " + m.front();
    if (cfg.workDir.empty() || cfg.workDir.find_first_of(" \t") != std::string::npos)
        return "RTL flow: the work directory must be set and contain no spaces (make splits paths on them): '" + cfg.workDir + "'";
    if (cfg.top.empty() || cfg.verilog.empty()) return "RTL flow: a top module and Verilog sources are required";
    if (!std::regex_match(cfg.design, std::regex("[A-Za-z0-9_]+")))
        return "RTL flow: the design name may use only letters, digits and _";
    if (!std::regex_match(cfg.top, identifier)) return "RTL flow: the top module is not a plain identifier: '" + cfg.top + "'";
    if (!std::regex_match(cfg.clockPort, identifier)) return "RTL flow: the clock port is not a plain identifier: '" + cfg.clockPort + "'";
    if (!(cfg.clockPeriodNs > 0.0) || !(cfg.coreUtilization > 0.0 && cfg.coreUtilization < 100.0))
        return "RTL flow: the clock period must be > 0 and the utilization within (0, 100) %";
    std::set<std::string> names;
    for (const auto& v : cfg.verilog) {
        const fs::path path(v);
        const std::string name = path.filename().string();
        if (!path.is_absolute() || !fs::is_regular_file(path)) return "RTL flow: no source file at the absolute path '" + v + "'";
        if (!std::regex_match(name, fileName)) return "RTL flow: a source's file name may use only letters, digits and _ . + -: '" + name + "'";
        if (!names.insert(name).second) return "RTL flow: two sources are named " + name;
    }
    return "";
}

// OpenROAD links a scan chain by name, and its scan_opt does nothing yet: here, once the registers have places, each chain takes a short way through them. Its first net
// and its last register stay (the ports are theirs); any order shifts alike, and the pattern generator reads the chain from the netlist.
// ponytail: nearest neighbour, then 2-opt, in Tcl: past 3,000 registers in a chain only the first (about 1.3 times the best way)
static const char* kScanOrder = R"TCL(proc chain_place { inst } {
  set b [$inst getBBox]
  return [list [expr { ([$b xMin] + [$b xMax]) / 2 }] [expr { ([$b yMin] + [$b yMax]) / 2 }]]
}
proc chain_far { a b } { expr { abs([lindex $a 0] - [lindex $b 0]) + abs([lindex $a 1] - [lindex $b 1]) } }
proc chain_length { places } {
  set sum 0
  foreach a [lrange $places 0 end-1] b [lrange $places 1 end] { incr sum [chain_far $a $b] }
  return $sum
}
proc chain_order { port } {
  set first [$port getNet]
  # past the port's buffers: cells of one input and one output
  while { 1 } {
    set sinks {}
    foreach t [$first getITerms] { if { [$t isInputSignal] } { lappend sinks $t } }
    if { [llength $sinks] != 1 } { break }
    set ins {}
    set drives {}
    foreach t [[[lindex $sinks 0] getInst] getITerms] {
      if { [$t isInputSignal] } { lappend ins $t }
      if { [$t isOutputSignal] } { lappend drives $t }
    }
    if { [llength $ins] != 1 || [llength $drives] != 1 } { break }
    set first [[lindex $drives 0] getNet]
  }
  set net $first
  set pin ""
  set insts {}
  set outs {}
  # along the chain: from a net to the scan input on it, whose name the first one tells, to that register's outputs
  while { 1 } {
    set next ""
    foreach n $net {
      foreach t [$n getITerms] {
        set name [[$t getMTerm] getName]
        if { [$t isInputSignal] && ($pin eq "" || $name eq $pin) && [lsearch -exact $insts [$t getInst]] < 0 } { set next $t; set through $n; set pin $name; break }
      }
      if { $next ne "" } { break }
    }
    if { $next eq "" } { break }
    if { [llength $insts] } { lappend outs $through }
    lappend insts [$next getInst]
    set net {}
    foreach t [[$next getInst] getITerms] { if { [$t isOutputSignal] && [$t getNet] ne "NULL" } { lappend net [$t getNet] } }
  }
  set count [llength $insts]
  if { $count < 4 } { return }
  set b [$port getBBox]
  set places [list [list [$b xMin] [$b yMin]]]
  foreach i $insts { lappend places [chain_place $i] }
  set was [chain_length $places]
  # 0 is the port, count the last register: both stay
  set order {0}
  set here [lindex $places 0]
  for { set k 1 } { $k < $count } { incr k } { set left($k) 1 }
  while { [array size left] } {
    set best -1
    foreach k [array names left] {
      set d [chain_far $here [lindex $places $k]]
      if { $best < 0 || $d < $best } { set best $d; set at $k }
    }
    lappend order $at
    set here [lindex $places $at]
    unset left($at)
  }
  lappend order $count
  set tour {}
  foreach k $order { lappend tour [lindex $places $k] }
  for { set better 1; set pass 0 } { $better && $pass < 20 && $count <= 3000 } { incr pass } {
    set better 0
    for { set i 1 } { $i < $count - 1 } { incr i } {
      set a [lindex $tour [expr { $i - 1 }]]
      set b [lindex $tour $i]
      set ab [chain_far $a $b]
      for { set j [expr { $i + 1 }] } { $j < $count } { incr j } {
        set c [lindex $tour $j]
        set ac [chain_far $a $c]
        if { $ac >= $ab } { continue }
        set d [lindex $tour [expr { $j + 1 }]]
        if { $ac + [chain_far $b $d] < $ab + [chain_far $c $d] } {
          set tour [concat [lrange $tour 0 [expr { $i - 1 }]] [lreverse [lrange $tour $i $j]] [lrange $tour [expr { $j + 1 }] end]]
          set order [concat [lrange $order 0 [expr { $i - 1 }]] [lreverse [lrange $order $i $j]] [lrange $order [expr { $j + 1 }] end]]
          set b [lindex $tour $i]
          set ab [chain_far $a $b]
          set better 1
        }
      }
    }
  }
  set now [chain_length $tour]
  set um [expr { double([[ord::get_db_block] getDbUnitsPerMicron]) }]
  if { $now < $was } {
    set from $first
    foreach k [lrange $order 1 end] {
      set t [[lindex $insts [expr { $k - 1 }]] findITerm $pin]
      $t disconnect
      $t connect $from
      if { $k < $count } { set from [lindex $outs [expr { $k - 1 }]] }
    }
  } else { set now $was }
  puts [format "Scan chain at %s: %d registers, %.0f um of wire by name, %.0f by place" [$port getName] $count [expr { $was / $um }] [expr { $now / $um }]]
}
foreach port [[ord::get_db_block] getBTerms] { if { [regexp {^scan_in_[0-9]+$} [$port getName]] && [$port getNet] ne "NULL" } { chain_order $port } }
)TCL";

// The changes, run just before global routing on the placement they are made on
static std::string ecoTcl(const Eco& eco) {
    std::ostringstream t;
    t << R"TCL(proc eco_plain { name } { return [string map {"\\" ""} $name] }
foreach i [get_cells *] { set ::eco_cell([eco_plain [get_full_name $i]]) $i }
foreach n [get_nets *] { set ::eco_net([eco_plain [get_full_name $n]]) $n }
proc eco_the { kind name } {
  upvar #0 eco_$kind all
  if { ![info exists all($name)] } { error "The change cannot be made: the design has no $kind $name" }
  return $all($name)
}
proc eco_lib { name } {
  set found [get_lib_cells -quiet */$name]
  if { [llength $found] == 0 } { error "The change cannot be made: the libraries have no cell $name" }
  return [lindex $found 0]
}
proc eco_pin { name } {
  set at [string last / $name]
  set i [eco_the cell [string range $name 0 [expr { $at - 1 }]]]
  foreach p [get_pins -of_objects $i] {
    if { [string range $name $at end] eq [string range [get_full_name $p] [string last / [get_full_name $p]] end] } { return $p }
  }
  error "The change cannot be made: the design has no pin $name"
}
proc eco_swap { name cell } {
  set i [eco_the cell $name]
  set was [get_property $i ref_name]
  if { ![replace_cell $i [eco_lib $cell]] } { error "The change cannot be made: $name, a $was, cannot become a $cell: their pins differ" }
  puts "ECO: $name was a $was, is a $cell"
}
proc eco_connect { name net } {
  set p [eco_pin $name]
  set was [lindex [get_nets -quiet -of_objects $p] 0]
  if { [get_property $p direction] ne "input" } { error "The change cannot be made: $name is not an input" }
  if { $was ne "" && $was ne "NULL" } { disconnect_pin $was $p }
  connect_pin [eco_the net $net] $p
  puts "ECO: $name was on [expr { $was eq "" || $was eq "NULL" ? "nothing" : [eco_plain [get_full_name $was]] }], is on $net"
}
)TCL";
    for (const auto& c : eco.swaps) t << "eco_swap {" << c.instance << "} {" << c.cell << "}\n";
    for (const auto& c : eco.connects) t << "eco_connect {" << c.pin << "} {" << c.net << "}\n";
    int n = 0;
    for (const auto& c : eco.buffers) {
        t << "insert_buffer -buffer_cell [eco_lib {" << c.cell << "}] " << (c.net.empty() ? "-load_pins [list [eco_pin {" + c.pin + "}]]" : "-net [eco_the net {" + c.net + "}]") << " -buffer_name eco_buffer_" << ++n
          << "\nputs \"ECO: a " << c.cell << " " << (c.net.empty() ? "before " + c.pin : "driving " + c.net) << "\"\n";
    }
    // the cells that no longer fit move; the rest stay
    t << "set_placement_padding -global -left $::env(CELL_PAD_IN_SITES_DETAIL_PLACEMENT) -right $::env(CELL_PAD_IN_SITES_DETAIL_PLACEMENT)\ndetailed_placement_helper\ncheck_placement -verbose\n";
    return t.str();
}

// A finished run's stages up to its repaired placement, in work: make then has routing left to do. "", or what is missing.
static std::string startFrom(const fs::path& from, const fs::path& work, const fs::path& tail) {
    if (!fs::exists(from / "results" / tail / "5_1_grt.odb")) return "the run to change has no placement left (" + (from / "results" / tail / "5_1_grt.odb").string() + ")";
    std::error_code ec;
    std::vector<fs::path> made;
    for (const char* kind : {"results", "objects", "reports", "logs"}) {
        const fs::path source = from / kind / tail, into = work / kind / tail;
        for (fs::recursive_directory_iterator it(source, ec), end; it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            const fs::path to = into / fs::relative(it->path(), source);
            if (it->is_directory()) continue;
            // routing's own, and what comes after it
            if (std::string(kind) != "objects" && (name[0] == '5' || name[0] == '6' || name == "route.guide" || name == "maze.log")) continue;
            fs::create_directories(to.parent_path(), ec);
            fs::copy_file(it->path(), to, fs::copy_options::overwrite_existing, ec);
            if (ec) return "cannot copy " + it->path().string() + ": " + ec.message();
            made.push_back(to);
        }
    }
    for (const char* f : {".odb", ".sdc"}) {
        const fs::path to = work / "results" / tail / (std::string("4_cts") + f);
        fs::copy_file(from / "results" / tail / (std::string("5_1_grt") + f), to, fs::copy_options::overwrite_existing, ec);
        if (ec) return "cannot copy the placement: " + ec.message();
        made.push_back(to);
    }
    const auto now = fs::file_time_type::clock::now();  // all of one age, so that none is out of date by another
    for (const auto& f : made) fs::last_write_time(f, now, ec);
    return "";
}

DRCResult readDrcReport(const std::string& lyrdb) {
    DRCResult r;
    if (!fs::exists(lyrdb)) {
        r.errors.push_back("no DRC report: " + lyrdb);
        return r;
    }
    const std::string text = slurp(lyrdb);
    size_t at = text.find("<items>");
    if (at == std::string::npos || text.find("</report-database>") == std::string::npos) {
        r.errors.push_back("incomplete DRC report: " + lyrdb);
        return r;
    }
    std::map<std::string, int> rules;  // a report's item names its rule, quoted when the name needs it
    static const std::string open = "<category>", close = "</category>";
    while ((at = text.find(open, at)) != std::string::npos) {
        const size_t end = text.find(close, at);
        if (end == std::string::npos) {
            r.errors.push_back("incomplete DRC report: " + lyrdb);
            return r;
        }
        std::string rule = text.substr(at + open.size(), end - at - open.size());
        rule.erase(std::remove(rule.begin(), rule.end(), '\''), rule.end());
        if (rule.find_first_not_of(' ') == std::string::npos) {  // asap7's deck names M1.S.2 "  ": its description has the name
            const size_t def = text.find("<name>" + rule + "</name>"), desc = text.find("<description>", def);
            rule = def == std::string::npos || desc == std::string::npos ? "(unnamed rule)" : text.substr(desc + 13, text.find_first_of(" <", desc + 13) - desc - 13);
        }
        ++rules[rule];
        at = end;
    }
    for (const auto& [rule, n] : rules) {
        DRCViolation v;
        v.ruleName = rule;
        v.count = n;
        v.severity = "error";
        r.violations.push_back(v);
        r.totalViolations += n;
    }
    r.errorCount = r.totalViolations;
    r.success = true;
    r.cleanDRC = r.totalViolations == 0;
    return r;
}

LVSResult readLvsReport(const std::string& lvsdb) {
    LVSResult r;
    if (!fs::exists(lvsdb)) {
        r.errors.push_back("no LVS report: " + lvsdb);
        return r;
    }
    // The cross-reference is the last section, "Z(" at the margin: each circuit X(layout schematic status), in it its
    // nets N, pins P, devices D and subcircuits X(layout schematic status), "()" for no counterpart, 1 (or W) a match
    std::ifstream in(lvsdb);
    // (a status may carry a message: S B('Circuits ... could not be compared ...'), one that was not compared at all)
    static const std::regex entry(R"(\s*([NPDX])\((\S+) ([^\s)]+|\(\))(?: ([^\s)]+))?(?: .*)?\)?)"), wrong(R"(\s*M\(E .*)");
    bool xref = false, any = false;
    std::smatch m;
    for (std::string line; std::getline(in, line);) {
        if (line == "Z(") xref = true;
        if (!xref) continue;
        if (std::regex_match(line, wrong)) ++r.mismatchCount;  // an error of the comparison itself
        if (!std::regex_match(line, m, entry)) continue;
        any = true;
        const char kind = m[1].str()[0];
        const bool layout = m[2] != "()", schematic = m[3] != "()";
        if (m[4] != "1" && m[4] != "W") ++r.mismatchCount;
        if (kind == 'D') r.deviceCountLayout += layout, r.deviceCountSchematic += schematic;
        if (kind == 'N') r.netCountLayout += layout, r.netCountSchematic += schematic;
    }
    if (!any) {
        r.errors.push_back("LVS report has no cross-reference (the netlists were not compared): " + lvsdb);
        return r;
    }
    r.success = true;
    r.matched = r.mismatchCount == 0;
    if (!r.matched) r.errors.push_back("layout and schematic netlists do not match (" + lvsdb + ")");
    return r;
}

RtlFlowResult runRtlToGds(const RtlFlowConfig& cfg, const RtlFlowTools& tools, FlowLog log, FlowStage stage,
                          const std::atomic<bool>* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    RtlFlowResult res;
    auto fail = [&](const std::string& e) {
        res.error = e;
        res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (log) log(e, true);
        return res;
    };
    if (const std::string e = rtlFlowConfigError(cfg, tools); !e.empty()) return fail(e);
    const flow::Platform& pdk = *flow::findPlatform(cfg.platform);

    // Sources are copied in, so their own paths may hold spaces
    const fs::path work = fs::absolute(cfg.workDir), src = work / "src" / cfg.design;
    std::error_code ec;
    fs::create_directories(src, ec);
    std::string verilog;
    for (const auto& v : cfg.verilog) {
        const std::string name = fs::path(v).filename().string();
        fs::copy_file(v, src / name, fs::copy_options::overwrite_existing, ec);
        if (ec) return fail("RTL flow: cannot copy " + v + ": " + ec.message());
        verilog += " " + (src / name).string();
    }
    const fs::path sdc = src / "constraint.sdc", mk = src / "config.mk";
    const double period = cfg.clockPeriodNs / pdk.nsPerTimeUnit;  // the Liberty's time unit
    std::ofstream sdcFile(sdc);
    sdcFile.precision(12);
    sdcFile << "create_clock -name core_clock -period " << period << " [get_ports {" << cfg.clockPort
            << "}]\n"
               "set non_clock_inputs [delete_from_list [all_inputs] [get_ports {" << cfg.clockPort << "}]]\n"
               "set_input_delay " << 0.2 * period << " -clock core_clock $non_clock_inputs\n"
               "set_output_delay " << 0.2 * period << " -clock core_clock [all_outputs]\n";
    sdcFile.close();
    // ORFS finds some of a platform's files by its name (its layer map): a kit that extends one of ORFS's runs under that name, its results under both
    const std::string folder = flow::platformDir(pdk, tools.flowDir);
    std::string platform = cfg.platform;
    if (std::error_code ec; fs::equivalent(fs::path(folder).parent_path(), fs::path(tools.flowDir) / "platforms", ec)) platform = fs::path(folder).filename().string();
    if (platform != cfg.platform)
        for (const char* part : {"logs", "objects", "reports", "results"}) {
            const fs::path at = work / part;
            fs::create_directories(at / platform);
            if (!fs::exists(at / cfg.platform)) fs::create_directory_symlink(platform, at / cfg.platform);
        }
    std::ofstream mkFile(mk);
    mkFile << "export DESIGN_NICKNAME = " << cfg.design << "\nexport DESIGN_NAME = " << cfg.top
           << "\nexport PLATFORM = " << platform << "\nexport PLATFORM_DIR = " << folder << "\nexport VERILOG_FILES =" << verilog
           << "\nexport SDC_FILE = " << sdc.string();
    // A floorplan of its own (DIE_AREA and CORE_AREA: a block sized to its macros) replaces the utilization: ORFS takes one or the other
    if (!cfg.settings.count("DIE_AREA") && !cfg.settings.count("CORE_AREA") && !(cfg.dieWidth > 0)) mkFile << "\nexport CORE_UTILIZATION = " << cfg.coreUtilization;
    mkFile << "\nexport PLACE_DENSITY_LB_ADDON = 0.2\nexport TNS_END_PERCENT = 100\n";
    for (const auto& line : pdk.orfsConfig) mkFile << "export " << line << "\n";
    if (cfg.scanChains) {
        // Scan registers for the others and the chains through them, right after synthesis: the chains' ports are then placed with the rest
        std::ofstream(src / "scan.tcl") << "set_dft_config -max_chains " << cfg.scanChains << " -clock_mixing no_mix\nscan_replace\nreport_dft_plan -verbose\nexecute_dft_plan\n"
                                          << (cfg.clockGating ? std::string("# the scan enable opens every clock gate, so that the chains shift\nset block [ord::get_db_block]\nset enable [[$block findBTerm scan_enable_0] getNet]\n"
                                                                            "foreach inst [$block getInsts] {\n  if { [[$inst getMaster] getName] ne \"") + pdk.scanClockGate.substr(0, pdk.scanClockGate.find(' ')) +
                                                                    "\" } { continue }\n  set pin [$inst findITerm " + pdk.scanClockGate.substr(pdk.scanClockGate.rfind(' ') + 1) + "]\n  $pin disconnect\n  $pin connect $enable\n}\n" : "");
        std::ofstream(src / "scan_order.tcl") << kScanOrder;
        mkFile << "export POST_GLOBAL_PLACE_TCL = " << (src / "scan_order.tcl").string() << "\n";
        // OpenROAD bfac054's timing-driven placement crashes on a netlist with chains
        mkFile << "export POST_SYNTH_TCL = " << (src / "scan.tcl").string() << "\nexport GPL_TIMING_DRIVEN = 0\n";
    }
    std::map<std::string, std::string> settings = cfg.settings;
    const std::string userLibs = settings.count("ADDITIONAL_LIBS") ? settings["ADDITIONAL_LIBS"] : "";
    try {
        if (cfg.block) {
            std::ofstream(src / "grid.tcl") << pdk.blockGrid;
            std::ofstream(src / "fill.json") << flow::withoutFill(slurp(flow::platformFile(pdk, tools.flowDir, "fill.json")), pdk.chipMetals);
            settings["PDN_TCL"] = (src / "grid.tcl").string();
            settings["MAX_ROUTING_LAYER"] = pdk.blockTop;
            // the platform's own file sets it after this one, and make lets an override stand
            mkFile << "override FILL_CONFIG = " << (src / "fill.json").string() << "\nexport FILL_CONFIG\n";
        }
        if (!cfg.blocks.empty()) {
            const auto add = [&](const char* key, const std::string& value) { settings[key] += (settings[key].empty() ? "" : " ") + value; };
            std::string cells;
            for (const auto& b : cfg.blocks) {
                const fs::path from = b.results;
                add("ADDITIONAL_LEFS", (from / (b.cell + ".lef")).string());
                add("ADDITIONAL_LIBS", (from / (b.cell + "_" + flow::nominalCorner(pdk) + ".lib")).string());
                add("ADDITIONAL_GDS", (from / "6_final.gds").string());
                add("ADDITIONAL_CDL", (from / "6_lvs.cdl").string());
                cells += (cells.empty() ? "" : " ") + b.cell;
                // its source may be among this design's: the block as built is what is placed
                const std::regex own("(^|\\s)module\\s+" + b.cell + "\\b");
                for (const auto& v : cfg.verilog)
                    if (std::regex_search(slurp(v), own)) { add("SYNTH_BLACKBOXES", b.cell); break; }
            }
            std::ofstream(src / "grid.tcl") << std::regex_replace(cfg.block ? pdk.blockGrid + pdk.gridOverBlocks : pdk.gridOverBlocks, std::regex("BLOCKS"), cells);
            std::ofstream(src / "seat.tcl") << pdk.seatBlocks;
            settings["PDN_TCL"] = (src / "grid.tcl").string();
            settings["TAPCELL_TCL"] = (src / "seat.tcl").string();
            settings.emplace("MACRO_PLACE_HALO", "10 10");  // room for the rows between them, not a channel of ORFS's 80 um
            settings.emplace("RTLMP_MIN_CHANNEL_SIZE", "20 20");
        }
    } catch (const std::exception& e) {
        return fail(std::string("RTL flow: ") + e.what());
    }
    if (!cfg.powerGrid.empty()) try {
        // the design's own grid, or blocks', else the platform's
        std::string file = settings.count("PDN_TCL") ? settings["PDN_TCL"] : std::string();
        if (file.empty()) {
            static const std::regex own("PDN_TCL\\s*\\?=\\s*\\$\\(PLATFORM_DIR\\)/(\\S+)");
            std::smatch m;
            const std::string config = slurp(flow::platformFile(pdk, tools.flowDir, "config.mk"));
            if (!std::regex_search(config, m, own)) return fail("RTL flow: the platform " + pdk.name + " names no power grid to change");
            file = flow::platformFile(pdk, tools.flowDir, m[1]);
        }
        const std::string grid = flow::withStraps(slurp(file), cfg.powerGrid);
        std::ofstream(src / "straps.tcl") << grid;
        settings["PDN_TCL"] = (src / "straps.tcl").string();
    } catch (const std::exception& e) {
        return fail(std::string("RTL flow: ") + e.what());
    }
    if (cfg.dieWidth > 0) {
        std::ostringstream die, core;
        die << "0 0 " << cfg.dieWidth << " " << cfg.dieHeight;
        core << cfg.coreMargin << " " << cfg.coreMargin << " " << cfg.dieWidth - cfg.coreMargin << " " << cfg.dieHeight - cfg.coreMargin;
        settings["DIE_AREA"] = die.str(), settings["CORE_AREA"] = core.str();
    }
    if (!cfg.macros.empty()) {
        std::ofstream places(src / "macros.tcl");
        for (const auto& m : cfg.macros) places << "place_macro -macro_name {" << m.instance << "} -location {" << m.x << " " << m.y << "} -orientation " << m.orient << "\n";
        settings["MACRO_PLACEMENT_TCL"] = (src / "macros.tcl").string();
    }
    if (cfg.clockGating) {  // worth its cell from about four registers on
        settings["INFER_CLKGATES"] = "1";
        const std::string& scan = pdk.scanClockGate;
        settings["POS_CLKGATE_AND_PORTS"] = (cfg.scanChains ? scan.substr(0, scan.rfind(' ')) + " -tie_lo " + scan.substr(scan.rfind(' ') + 1) : pdk.clockGate) + " -min_net_size 4";
    }
    if (cfg.eco) {
        std::ofstream(src / "eco.tcl") << ecoTcl(*cfg.eco);
        settings["PRE_GLOBAL_ROUTE_TCL"] = (src / "eco.tcl").string();
        settings["SKIP_INCREMENTAL_REPAIR"] = cfg.eco->repair ? "0" : "1";  // what was not asked for stays as it was
        if (cfg.eco->repair) {
            settings["SETUP_SLACK_MARGIN"] = std::to_string(cfg.eco->setupMargin / pdk.nsPerTimeUnit);
            settings["HOLD_SLACK_MARGIN"] = std::to_string(cfg.eco->holdMargin / pdk.nsPerTimeUnit);
        }
    }
    for (const auto& [key, value] : settings) mkFile << "export " << key << " = " << value << "\n";
    mkFile.close();
    if (cfg.eco)
        if (const std::string e = startFrom(cfg.eco->from, work, fs::path(cfg.platform) / cfg.design / "base"); !e.empty()) return fail("RTL flow: " + e);

    const std::string threads = std::to_string(cfg.threads > 0 ? cfg.threads : std::max(1, (int)std::thread::hardware_concurrency() - 2));
    std::string refused, complaint;  // why a change to a layout could not be made; the last thing a tool called an error
    // Runs one tool, streaming whole lines to the log (and ORFS's stages to `stage`)
    auto runTool = [&](const std::string& exe, const std::vector<std::string>& args, std::string* output = nullptr) {
        return run(tools, work, exe, args, cancel, res.error, output, [&](const std::string& line) {
            if (log) log(line, false);
            if (refused.empty() && line.rfind("The change cannot be made: ", 0) == 0) refused = line;
            if (line.rfind("[ERROR ", 0) == 0) complaint = line;
            static const std::regex stageRe(R"(flow\.sh ([1-6])_(\S+))");
            std::smatch m;
            if (stage && std::regex_search(line, m, stageRe)) {
                static const double at[] = {0, 0.05, 0.15, 0.25, 0.40, 0.50, 0.80};
                stage(m[1].str() + "_" + m[2].str(), at[m[1].str()[0] - '0']);
            }
        });
    };

    // Synthesis -> floorplan -> PDN -> placement -> CTS -> routing -> fill -> GDS (ORFS "finish")
    if (stage) stage("synthesis", 0.0);
    if (!runTool(tools.make, {"-C", tools.flowDir, "DESIGN_CONFIG=" + mk.string(), "WORK_HOME=" + work.string(),
                              "YOSYS_EXE=" + tools.yosys, "OPENROAD_EXE=" + tools.openroad, "KLAYOUT_CMD=" + tools.klayout,
                              "NUM_CORES=" + threads, "finish"}))
        return fail(!refused.empty() ? refused : "RTL flow: " + (complaint.empty() ? res.error : complaint));

    const fs::path tail = fs::path(cfg.platform) / cfg.design / "base";
    const fs::path results = work / "results" / tail, reports = work / "reports" / tail, logs = work / "logs" / tail;
    auto file = [&](const std::string& f) { return flow::platformFile(pdk, tools.flowDir, f); };
    res.gds = (results / "6_final.gds").string();
    res.reportDir = reports.string();

    const std::string stat = slurp(reports / "synth_stat.txt");
    // Hierarchical designs list every module and the top last ("for top module"), flat ones one
    res.synth.estimatedArea = num(lastMatch(stat, std::regex(R"(Chip area for (?:top )?module '[^']*': ([0-9.eE+-]+))")));
    res.synth.cellCount = (int)num(lastMatch(stat, std::regex(R"(\n\s*(\d+)\s+\S+\s+\d+\s+\S+\s+cells\n)")));
    res.synth.success = res.synth.cellCount > 0;

    // Sign-off reads its reports: a missing one is an error, never a clean zero
    const std::string finish = slurp(reports / "6_finish.rpt"), report = slurp(logs / "6_report.log");
    auto& pnr = res.pnr;
    const std::string wns = lastMatch(finish, std::regex(R"(\nwns max ([0-9.eE+-]+))"));
    if (wns.empty()) return fail("RTL flow: " + (reports / "6_finish.rpt").string() + " reports no wns (timing unknown)");
    pnr.timing.wns = num(wns) * pdk.nsPerTimeUnit;  // ns, on every platform
    pnr.timing.tns = num(lastMatch(finish, std::regex(R"(\ntns max ([0-9.eE+-]+))"))) * pdk.nsPerTimeUnit;
    pnr.timing.timingClean = pnr.timing.wns >= 0.0;
    // The PnR dialog's units: power in mW, utilization as a fraction
    static const std::regex powerRe(R"(\nTotal\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+))");
    if (std::smatch m; std::regex_search(finish, m, powerRe)) {
        pnr.power.internalPower = 1e3 * num(m[1]);
        pnr.power.dynamicPower = 1e3 * (num(m[1]) + num(m[2]));
        pnr.power.leakagePower = 1e3 * num(m[3]);
        pnr.power.totalPower = 1e3 * num(m[4]);
    }
    pnr.placement.totalArea = num(lastMatch(report, std::regex(R"(Design area ([0-9.]+) um\^2)")));
    pnr.placement.utilization = num(lastMatch(report, std::regex(R"(Design area [0-9.]+ um\^2 ([0-9.]+)% utilization)"))) / 100.0;
    pnr.placement.instanceCount = res.synth.cellCount;
    if (!fs::exists(reports / "5_route_drc.rpt")) return fail("RTL flow: no 5_route_drc.rpt (routing DRC unknown)");
    const std::string routeDrc = slurp(reports / "5_route_drc.rpt");
    for (size_t at = 0; (at = routeDrc.find("violation type", at)) != std::string::npos; ++at) ++pnr.routing.drcViolations;
    // check_antennas logs its count ("[INFO ANT-0002] Found N net violations.") to the route log; its report file
    // (drt_antennas.log) lists violations only and is empty when there are none
    const std::string antenna = lastMatch(slurp(logs / "5_2_route.log"), std::regex(R"(Found (\d+) net violations)"));
    if (antenna.empty()) return fail("RTL flow: " + (logs / "5_2_route.log").string() + " reports no antenna check");
    pnr.routing.antennaViolations = (int)num(antenna);
    pnr.routing.drcClean = pnr.routing.drcViolations == 0 && pnr.routing.antennaViolations == 0;
    pnr.success = fs::exists(res.gds);
    if (!pnr.success) return fail("RTL flow: no GDS was written");
    {
        std::ofstream list(results / "6_macros.txt");  // what flow::macrosOf reads
        std::istringstream given(userLibs);
        for (std::string f; given >> f;) list << "liberty " << f << "\n";
        for (const auto& b : cfg.blocks) list << "block " << b.cell << " " << b.results << "\n";
    }
    if (cfg.block) {  // what a parent places: its outline, and its timing at every corner with its own clock tree and wires
        std::string corners, unplaced;
        for (const auto& [name, unused] : pdk.corners) corners += (corners.empty() ? "" : " ") + name;
        if (!runTool(tools.make, {"-C", tools.flowDir, "DESIGN_CONFIG=" + mk.string(), "WORK_HOME=" + work.string(), "YOSYS_EXE=" + tools.yosys, "OPENROAD_EXE=" + tools.openroad,
                                  "KLAYOUT_CMD=" + tools.klayout, "NUM_CORES=" + threads, "CORNERS=" + corners, "do-generate_abstract"}))
            return fail("RTL flow: the block's outline and timing: " + res.error);
        for (const auto& [name, unused] : pdk.corners)
            if (!fs::exists(results / (cfg.top + "_" + name + ".lib"))) unplaced += " " + name;
        if (!fs::exists(results / (cfg.top + ".lef")) || !unplaced.empty()) return fail("RTL flow: no outline or no timing was written for the block" + unplaced);
    }

    // DRC: the platform's deck, read back from the report it writes
    if (stage) stage("DRC", 0.88);
    std::string drcLog;
    const fs::path drcReport = reports / "6_drc.lyrdb";
    std::vector<std::string> drcArgs{"-b", "-rd", "in_gds=" + res.gds, "-rd", "report_file=" + drcReport.string(), "-rd", "threads=" + threads};
    for (const auto& d : pdk.drcDefines) {
        drcArgs.push_back("-rd");
        drcArgs.push_back(d);
    }
    drcArgs.push_back("-r");
    try {
        drcArgs.push_back(flow::drcDeck(pdk, tools.flowDir, reports.string()));
    } catch (const std::exception& e) {
        return fail(std::string("RTL flow: ") + e.what());
    }
    if (!runTool(tools.klayout, drcArgs, &drcLog)) return fail("RTL flow: DRC " + res.error);
    std::ofstream(logs / "6_drc.log") << drcLog;
    res.drc = readDrcReport(drcReport.string());
    if (!res.drc.success) return fail("RTL flow: DRC: " + res.drc.errors.front());

    // LVS needs the platform's deck: without one nothing was compared, and the run is not clean
    if (pdk.lvsDeck.empty()) {
        res.lvs.errors.push_back(pdk.noLvs);
        res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (stage) stage("done", 1.0);
        return res;
    }

    // LVS: the netlist must include the decap and fill cells (physical-only, but decaps hold
    // transistors between VDD and VSS), then the platform's KLayout LVS deck
    if (stage) stage("LVS", 0.95);
    const fs::path cdl = results / "6_lvs.cdl", cdlTcl = results / "6_lvs_cdl.tcl";
    // A macro's netlist (an SRAM's, say) comes in the run's ADDITIONAL_CDL, as its LEF in ADDITIONAL_LEFS
    std::vector<std::string> masters{file(pdk.cdl)};
    if (const auto more = settings.find("ADDITIONAL_CDL"); more != settings.end()) {
        std::istringstream words(more->second);
        for (std::string f; words >> f;) {
            if (!fs::is_regular_file(f)) return fail("RTL flow: ADDITIONAL_CDL names " + f + ", which is no file");
            masters.push_back(f);
        }
    }
    std::string list;
    for (const auto& m : masters) list += (list.empty() ? "" : " ") + m;
    std::ofstream(cdlTcl) << "read_db " << (results / "6_final.odb").string() << "\nwrite_cdl -include_fillers -masters {"
                          << list << "} " << cdl.string() << "\n";
    if (!runTool(tools.openroad, {"-no_init", "-exit", cdlTcl.string()})) return fail("RTL flow: CDL netlist " + res.error);
    // each circuit once: a block's netlist brings the standard cells' again
    {
        std::ofstream out(cdl, std::ios::app);
        std::set<std::string> have;
        for (const auto& m : masters) {
            std::ifstream in(m);
            bool skip = false;
            for (std::string line; std::getline(in, line);) {
                std::istringstream words(line);
                std::string word, name;
                words >> word >> name;
                for (auto* w : {&word, &name}) for (auto& ch : *w) ch = (char)std::tolower((unsigned char)ch);
                if (word == ".subckt") skip = !have.insert(name).second;
                if (!skip) out << line << "\n";
                if (word == ".ends") skip = false;
            }
        }
    }
    // IHP's deck extracts an antenna cell's diodes in the parent (the cell's wells merge with
    // its row's), so the layout cell comes out empty, simplify purges it after align, and the
    // schematic's antenna instances are left without a counterpart. A copy of the deck
    // flattens the antenna cells on both sides before align: their diodes are still compared,
    // one level up.
    // ponytail: the -rd names and this patching are the shape of IHP's deck, the only one; M3's asap7 deck shows what generalizes
    const fs::path lvsDeck = file(pdk.lvsDeck), lvsDir = lvsDeck.parent_path(),
                   deck = results / ("6_lvs" + lvsDeck.extension().string());
    std::string deckText;
    try {
        deckText = flow::lvsDeckText(pdk, lvsDeck.string());
    } catch (const std::exception& e) {
        return fail(std::string("RTL flow: ") + e.what());
    }
    const std::string inc = "# %include rule_decks/", align = "\nalign\n";
    if (deckText.find(align) == std::string::npos) return fail("RTL flow: the LVS deck changed (no align): update rtl_flow.cpp");
    for (size_t at = 0; (at = deckText.find(inc, at)) != std::string::npos; at += inc.size())
        deckText.replace(at, inc.size(), "# %include " + (lvsDir / "rule_decks").string() + "/");
    // A macro of the run's (ADDITIONAL_LEFS: an SRAM, say) is compared by its pins: IHP's deck does not match an SRAM macro's own cells to
    // its CDL. Blanked on both sides before align (the schematic's reader upper-cases names), its pins kept through simplification.
    std::string black;
    if (const auto lefs = settings.find("ADDITIONAL_LEFS"); lefs != settings.end()) {
        std::istringstream files(lefs->second);
        for (std::string f; files >> f;) {
            std::ifstream lef(f);
            for (std::string w; lef >> w;)
                if (w == "MACRO" && lef >> w) black += (black.empty() ? "\"" : ", \"") + w + "\"";
        }
    }
    std::string blank;
    if (!black.empty()) {
        blank = "black = [" + black + "]\n[netlist, schematic].each { |nl| nl.each_circuit.map(&:name).select { |n| black.any? { |b| b.casecmp?(n) } }"
                ".each { |n| nl.blank_circuit(n) } }\n";
        const std::string simplify = "netlist.simplify if SIMPLIFY\nschematic.simplify if SIMPLIFY\n";
        if (deckText.find(simplify) == std::string::npos) return fail("RTL flow: the LVS deck changed (not its simplify lines): update rtl_flow.cpp");
        deckText.replace(deckText.find(simplify), simplify.size(),
                         "[netlist, schematic].each { |nl| nl.make_top_level_pins; nl.combine_devices; nl.each_circuit { |cc| cc.purge_nets_keep_pins }\n"
                         "  loop { gone = nl.each_circuit.select { |cc| !cc.has_refs? && cc.name.downcase != $topcell.to_s.downcase }; break if gone.empty?; "
                         "gone.each { |cc| nl.purge_circuit(cc) } } } if SIMPLIFY\n");
    }
    std::string before = blank;
    if (!pdk.lvsFlatten.empty())
        before = "netlist.flatten_circuit(\"" + pdk.lvsFlatten + "\")\nschematic.flatten_circuit(\"" + pdk.lvsFlatten + "\")\n" + before;
    // a .lylvs deck is a KLayout macro: its script is XML text
    if (lvsDeck.extension() == ".lylvs") before = std::regex_replace(std::regex_replace(before, std::regex("&"), "&amp;"), std::regex("<"), "&lt;");
    deckText.replace(deckText.find(align), align.size(), "\n" + before + "align\n");
    std::string lvsLog;
    // IHP's deck reads input/topcell/schematic/report, SkyWater's in_gds/top_cell/cdl_file/report_file: each ignores the other's
    try {
        std::ofstream(deck) << flow::pinsByName(deckText);
    } catch (const std::exception& e) {
        return fail(std::string("RTL flow: ") + e.what());
    }
    const std::string lvsdb = (results / "6_lvs.lvsdb").string();
    if (!runTool(tools.klayout, {"-b", "-rd", "input=" + res.gds, "-rd", "topcell=" + cfg.top, "-rd", "schematic=" + cdl.string(),
                                 "-rd", "report=" + lvsdb, "-rd", "in_gds=" + res.gds, "-rd", "top_cell=" + cfg.top, "-rd",
                                 "cdl_file=" + cdl.string(), "-rd", "report_file=" + lvsdb, "-rd",
                                 "target_netlist=" + (results / "6_lvs_extracted.cir").string(), "-rd", "run_mode=deep", "-r",
                                 deck.string()},
                 &lvsLog))
        return fail("RTL flow: LVS " + res.error);
    std::ofstream(logs / "6_lvs.log") << lvsLog;
    res.lvs = readLvsReport((results / "6_lvs.lvsdb").string());
    if (!res.lvs.success) return fail("RTL flow: LVS: " + res.lvs.errors.front());
    for (const auto& pin : flow::loosePins(lvsLog)) res.lvs.matched = false, ++res.lvs.mismatchCount, res.lvs.errors.push_back("the pin " + pin + " is on metal that reaches nothing");

    res.success = pnr.timing.timingClean && pnr.routing.drcClean && res.drc.cleanDRC && res.lvs.matched;
    res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (stage) stage("done", 1.0);
    return res;
}

double staMinPeriodNs(const std::string& results, const std::string& platform, const RtlFlowTools& tools,
                      double ioDelayNs, std::string& error) {
    // At a period P the worst slack S says the paths need P - S: measure at a loose 100 ns
    const flow::Platform* pdk = flow::findPlatform(platform);
    if (!pdk) {
        error = "unknown platform '" + platform + "' (known: " + flow::knownPlatforms() + ")";
        return -1.0;
    }
    const double unit = pdk->nsPerTimeUnit;  // the Liberty's time unit, in ns
    const fs::path res = results, tcl = res / "sta_min_period.tcl";
    std::ofstream sta(tcl);
    for (const auto& lib : pdk->liberty) sta << "read_liberty " << flow::platformFile(*pdk, tools.flowDir, lib) << "\n";
    sta << "read_db " << (res / "6_final.odb").string() << "\ncreate_clock -name clk -period " << 100.0 / unit << " [get_ports clk]\n"
                       << "set_propagated_clock [all_clocks]\n"
                       << "set_input_delay " << ioDelayNs / unit << " -clock clk [delete_from_list [all_inputs] [get_ports clk]]\n"
                       << "set_output_delay " << ioDelayNs / unit << " -clock clk [all_outputs]\nsource "
                       << flow::platformFile(*pdk, tools.flowDir, pdk->setRC)
                       << "\nestimate_parasitics -global_routing\nputs \"SLACK [sta::worst_slack -max]\"\nexit\n";
    sta.close();
    std::string out;
    if (!run(tools, res, tools.openroad, {"-no_init", "-exit", tcl.string()}, nullptr, error, &out, nullptr)) return -1.0;
    std::smatch m;
    if (!std::regex_search(out, m, std::regex(R"(SLACK (-?[0-9.eE+-]+))"))) {
        error = "STA printed no slack";
        return -1.0;
    }
    return 100.0 - std::stod(m[1]) * unit;
}

// The $sdf_annotate calls of a gate-level run (none for one of the RTL)
static std::string annotations(const std::vector<std::pair<std::string, std::string>>& delays, const std::string& dut, const std::string& more) {
    std::string out;
    for (const auto& [file, under] : delays) out += "    $sdf_annotate(\"" + file + "\", " + dut + under + more + ");\n";
    return out;
}

// Everything Icarus needs for the routed design: the cells with their specify blocks made plain, the netlist with plain names,
// and design.sdf (and block_<cell>.sdf for each block placed) from OpenROAD with the routed designs' parasitics, all in work. False with error.
static bool prepareGateSources(const flow::Platform& platform, const RtlFlowTools& tools, const fs::path& results, const fs::path& work,
                               const std::atomic<bool>* cancel, std::string& error, std::vector<std::string>& sources, const FlowLog& log,
                               std::vector<std::pair<std::string, std::string>>& delays, const std::string& corner = {}) {
    const flow::Platform* pdk = &platform;
    auto file = [&](const std::string& f) { return flow::platformFile(*pdk, tools.flowDir, f); };
    // A routed design, and each block it places once, whatever holds it: its netlist, and its delays with its own layout's parasitics
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> placed;  // a design's blocks: (cell, instance)
    std::ofstream netlist(work / "netlist.v");
    const std::function<bool(const std::string&, const fs::path&)> add = [&](const std::string& name, const fs::path& from) {
        // SDF from the layout: OpenROAD with the routed design's global-route parasitics
        const flow::Macros macros = flow::macrosOf(*pdk, from.string(), corner);
        const fs::path tcl = work / (name + ".tcl"), raw = work / (name + ".raw.sdf");
        std::ofstream sdfTcl(tcl);
        for (const auto& lib : flow::libertyFor(*pdk, corner)) sdfTcl << "read_liberty " << file(lib) << "\n";
        for (const auto& lib : macros.liberty) sdfTcl << "read_liberty " << lib << "\n";
        sdfTcl << "read_db " << (from / "6_final.odb").string() << "\nread_sdc " << (from / "6_final.sdc").string() << "\nsource " << file(pdk->setRC)
               << "\nestimate_parasitics -global_routing\nwrite_sdf " << raw.string() << "\nexit\n";
        sdfTcl.close();
        if (!run(tools, work, tools.openroad, {"-no_init", "-exit", tcl.string()}, cancel, error, nullptr, [&](const std::string& line) { if (log) log(line, false); })) {
            error = "SDF " + error;
            return false;
        }
        std::string sdf = sdfForIcarus(slurp(raw));
        const std::string text = plainNames(slurp(from / "6_final.v"));
        netlist << text << "\n";
        placed[name];
        for (const auto& b : macros.blocks) {
            // a block's cell-to-cell delays are its own file's: its summary in this one would count them twice
            for (size_t at = 0; (at = sdf.find("(CELL", at)) != std::string::npos;) {
                const size_t next = std::min(sdf.find("(CELL\n", at + 5), sdf.find("(CELL ", at + 5)), end = next == std::string::npos ? sdf.rfind(')') : next;
                const std::string type = "(CELLTYPE \"" + b.cell + "\")";
                if (const size_t is = sdf.find(type, at); is != std::string::npos && is < end) sdf.erase(at, end - at);
                else at = end;
                if (next == std::string::npos) break;
            }
            const std::regex instance("(^|\\s)" + b.cell + "\\s+([A-Za-z_][A-Za-z0-9_$]*)\\s*\\(");
            for (std::sregex_iterator i(text.begin(), text.end(), instance), end; i != end; ++i) placed[name].push_back({b.cell, (*i)[2]});
        }
        std::ofstream(work / (name + ".sdf")) << sdf;
        for (const auto& b : macros.blocks)
            if (!placed.count("block_" + b.cell) && !add("block_" + b.cell, b.results)) return false;
        return true;
    };
    if (!add("design", results)) return false;
    netlist.close();
    // each file with the instance it is of, under the design's own
    const std::function<void(const std::string&, const std::string&)> annotate = [&](const std::string& name, const std::string& under) {
        delays.push_back({name + ".sdf", under});
        for (const auto& [cell, instance] : placed.at(name)) annotate("block_" + cell, under + "." + instance);
    };
    annotate("design", "");
    // IHP's flops clock on delayed_* copies of their pins, which only the timing checks drive
    // and Icarus does not run them: alias them. The specify blocks become plain pin-to-pin
    // paths, the shape of the SDF's IOPATHs (2.8x faster to annotate and run).
    // ponytail: state-dependent (COND) delays collapse to the path's maximum.
    const std::string cells = aliasDelayed(slurp(file(pdk->cellVerilog.front())));
    std::string patched;
    static const std::regex specRe(R"(specify([\s\S]*?)endspecify)"),
        pathRe(R"(\(\s*(?:posedge|negedge)?\s*(\w+)\s*=>\s*\(\s*(\w+)\s*:)");
    auto it = cells.cbegin();
    for (std::sregex_iterator m(cells.begin(), cells.end(), specRe), end; m != end; ++m) {
        patched.append(it, (*m)[0].first);
        std::set<std::pair<std::string, std::string>> paths;
        std::string block = "specify\n";
        const std::string body = (*m)[1];
        for (std::sregex_iterator p(body.begin(), body.end(), pathRe); p != end; ++p)
            if (paths.insert({(*p)[1], (*p)[2]}).second) block += "\t(" + (*p)[1].str() + " => " + (*p)[2].str() + ") = (0.0, 0.0);\n";
        patched += block + "endspecify";
        it = (*m)[0].second;
    }
    patched.append(it, cells.cend());
    std::ofstream(work / "cells.v") << patched;
    sources = {(work / "cells.v").string()};
    for (size_t i = 1; i < pdk->cellVerilog.size(); ++i) sources.push_back(file(pdk->cellVerilog[i]));
    // The platform's models of the macros it places, their delayed pins too
    const std::string text = slurp(work / "netlist.v");
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(flow::platformDir(*pdk, tools.flowDir)) / "verilog", ec)) {
        const std::string cell = e.path().stem().string();
        if (e.path().extension() != ".v" || text.find("\n " + cell + " ") == std::string::npos) continue;
        std::ofstream(work / (cell + ".v")) << aliasDelayed(slurp(e.path()));
        sources.push_back((work / (cell + ".v")).string());
    }
    sources.push_back((work / "netlist.v").string());
    return true;
}

FirmwareSimResult runFirmware(const FirmwareSimConfig& cfg, const RtlFlowTools& tools, FlowLog log,
                              const std::atomic<bool>* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    FirmwareSimResult res;
    auto fail = [&](const std::string& e) {
        res.error = e;
        res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (log) log(e, true);
        return res;
    };
    const bool gate = cfg.rtl.empty();
    const flow::Platform* pdk = flow::findPlatform(cfg.platform);
    if (!pdk) return fail("firmware sim: unknown platform '" + cfg.platform + "' (known: " + flow::knownPlatforms() + ")");
    if (gate && !pdk->gateSim) return fail("firmware sim: gate-level simulation is not checked on " + pdk->name);
    if (const std::string m = tools.simMissing(cfg.platform); !m.empty()) return fail("firmware sim: missing " + m);
    if (cfg.workDir.empty() || cfg.rom.empty()) return fail("firmware sim: a work directory and firmware are required");
    if (!(cfg.clockPeriodNs > 0.0)) return fail("firmware sim: the clock period must be > 0");
    const fs::path work = fs::absolute(cfg.workDir), results = cfg.results;
    std::error_code ec;
    fs::create_directories(work, ec);
    if (gate && !fs::exists(results / "6_final.v")) return fail("firmware sim: no routed netlist in " + cfg.results);
    auto tool = [&](const std::string& exe, const std::vector<std::string>& args, std::string* out = nullptr) {
        return run(tools, work, exe, args, cancel, res.error, out, [&](const std::string& line) { if (log) log(line, false); });
    };

    {
        std::ofstream rom(work / "rom.hex");
        char word[16];
        for (uint32_t w : cfg.rom) {
            std::snprintf(word, sizeof word, "%08x\n", w);
            rom << word;
        }
    }
    std::vector<std::string> sources;
    std::vector<std::pair<std::string, std::string>> delays;  // SDF files, and the instance under the design each is of
    if (gate) {
        std::string why;
        if (!prepareGateSources(*pdk, tools, results, work, cancel, why, sources, log, delays)) return fail("firmware sim: " + why);
    } else {
        sources = cfg.rtl;
    }

    // The testbench: soc/'s memory map around the core; the memories answer combinationally
    // after memReadDelayNs (a single-cycle core reads within the cycle), stores land at the edge
    const double half = cfg.clockPeriodNs / 2, mem = std::max(0.0, cfg.memReadDelayNs);
    std::ofstream(work / "tb.v")
        << "`timescale 1ns/1ps\nmodule tb;\n"
           "  reg clk = 0, reset = 1;\n  wire [31:0] pc, aluout, writedata, instr, readdata;\n  wire memwrite, memread, suspend;\n"
           "  reg [31:0] rom [0:1023];\n  reg [31:0] sram [0:1023];\n"
           "  initial $readmemh(\"rom.hex\", rom);\n"
           "  assign #" << mem << " instr = rom[pc[11:2]];\n"
           "  assign #" << mem << " readdata = aluout[31:28] == 4'h1 ? sram[aluout[11:2]] : rom[aluout[11:2]];\n"
           "  " << cfg.top << " dut(.clk(clk), .reset(reset), .instr(instr), .readdata(readdata), .pc(pc), .aluout(aluout),\n"
           "      .writedata(writedata), .memwrite(memwrite), .memread(memread), .suspend(suspend));\n"
           "  always #" << half << " clk = ~clk;\n"
           "  integer cycles = 0;\n"
           "  always @(posedge clk) if (!reset) begin\n"
           "    if (memwrite && aluout[31:28] == 4'h2) $display(\"UART %0d\", writedata[7:0]);\n"
           "    if (memwrite && aluout[31:28] == 4'h1) sram[aluout[11:2]] <= writedata;\n"
           "    if (suspend === 1'b1) begin $display(\"HALT %0d\", cycles + 1); $finish; end\n"  // the ECALL's own cycle
           "    cycles = cycles + 1;\n"
           "    if (cycles > " << cfg.maxCycles << ") begin $display(\"TIMEOUT\"); $finish; end\n"
           "  end\n"
           "  initial begin\n"
        << annotations(delays, "dut", ", , \"sdf.log\", \"MAXIMUM\"")
        << "    #" << 2.25 * cfg.clockPeriodNs << " reset = 0;\n  end\nendmodule\n";
    std::vector<std::string> args{"-g2012", "-o", (work / "sim.vvp").string(), (work / "tb.v").string()};
    if (gate) args.insert(args.begin(), "-gspecify");
    args.insert(args.end(), sources.begin(), sources.end());
    if (!tool(tools.iverilog, args)) return fail("firmware sim: iverilog " + res.error);
    std::string out;
    if (!tool(tools.vvp, {"-n", (work / "sim.vvp").string()}, &out)) return fail("firmware sim: vvp " + res.error);
    if (out.find("SDF ERROR") != std::string::npos) return fail("firmware sim: Icarus could not read all of the layout's delays (design.sdf)");
    std::stringstream lines(out);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind("UART ", 0) == 0) res.uart += (char)std::atoi(line.c_str() + 5);
        else if (line.rfind("HALT ", 0) == 0) { res.cycles = std::atol(line.c_str() + 5); res.ok = true; }
        else if (line == "TIMEOUT") res.timedOut = true;
    }
    res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!res.ok) res.error = res.timedOut ? "no ECALL within " + std::to_string(cfg.maxCycles) + " cycles" : "simulation ended without ECALL";
    return res;
}

TestbenchResult runTestbench(const TestbenchConfig& cfg, const RtlFlowTools& tools, FlowLog log, const std::atomic<bool>* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    TestbenchResult res;
    const auto finish = [&](const std::string& e) {
        res.error = e;
        res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (log && !e.empty()) log(e, true);
        return res;
    };
    static const std::regex name(R"(^[A-Za-z_][A-Za-z0-9_$]*$)"), path(R"(^[A-Za-z_][A-Za-z0-9_$.]*$)");
    if (!std::regex_match(cfg.top, name)) return finish("testbench: its top module must be a plain Verilog name");
    if (cfg.testbench.empty()) return finish("testbench: no testbench files");
    if (!(cfg.timeLimitNs > 0)) return finish("testbench: the time limit must be > 0");
    if (cfg.passPattern.empty()) return finish("testbench: a pass pattern is required, so that a testbench that says nothing does not pass");
    const bool gate = cfg.rtl.empty(), verilator = cfg.verilator || cfg.coverage;
    if (verilator && gate) return finish("testbench: Verilator runs the RTL: the routed netlist's delays need Icarus");
    if (verilator && tools.verilator.empty()) return finish("testbench: missing Verilator (verilator), which runs the RTL and counts its coverage");
    if (!verilator && (tools.iverilog.empty() || tools.vvp.empty())) return finish("testbench: missing Icarus Verilog (iverilog, vvp)");
    for (const auto& d : cfg.defines)
        if (d.find_first_of(" \n\t;") != std::string::npos) return finish("testbench: define '" + d + "' has a space or separator");
    const fs::path work = fs::absolute(cfg.workDir);
    std::error_code ec;
    fs::create_directories(work, ec);
    const auto lines = [&](const std::string& line) { if (log) log(line, false); };

    std::vector<std::string> sources;
    std::vector<std::pair<std::string, std::string>> delays;  // SDF files, and the instance under the design each is of
    if (gate) {
        const flow::Platform* pdk = flow::findPlatform(cfg.platform);
        if (!pdk) return finish("testbench: unknown platform '" + cfg.platform + "' (known: " + flow::knownPlatforms() + ")");
        if (!pdk->gateSim) return finish("testbench: gate-level simulation is not checked on " + pdk->name);
        if (const std::string m = tools.simMissing(cfg.platform); !m.empty()) return finish("testbench: missing " + m);
        if (!std::regex_match(cfg.dut, path)) return finish("testbench: gate level needs the design's instance path, as tb.dut");
        if (!fs::exists(fs::path(cfg.results) / "6_final.v")) return finish("testbench: no routed netlist in " + cfg.results);
        std::string why;
        try {
            if (!prepareGateSources(*pdk, tools, cfg.results, work, cancel, why, sources, log, delays, cfg.corner)) return finish("testbench: " + why);
        } catch (const std::invalid_argument& e) {
            return finish(std::string("testbench: ") + e.what());
        }
    } else {
        sources = cfg.rtl;
    }
    // A second top module beside the testbench: it records every signal, annotates the layout's delays and ends a run that
    // never finishes on its own
    std::string atRest;
    if (gate) for (const auto& p : cfg.atRest) atRest += "    if (" + cfg.dut + "." + p + " === 1'bz) force " + cfg.dut + "." + p + " = 1'b0;\n";
    std::ofstream(work / "harness.v") << "`timescale 1ns/1ps\nmodule openvlsi_harness;\n  initial begin\n"
                                         "    $dumpfile(\"dump.vcd\");\n    $dumpvars(0, " << cfg.top << ");\n"
                                      << annotations(delays, cfg.dut, "") << atRest
                                      << "    #" << cfg.timeLimitNs << " $display(\"OPENVLSI_TIME_LIMIT\");\n    $finish;\n  end\nendmodule\n"
                                      << (verilator ? "bind " + cfg.top + " openvlsi_harness openvlsi_harness();\n" : "");  // it takes one top module
    std::vector<std::string> args{"-g2012", "-s", cfg.top, "-s", "openvlsi_harness", "-o", (work / "sim.vvp").string()};
    fs::path built;  // tens of megabytes for one run; make cannot work under a path with a space, which a workspace may have
    struct Remove { fs::path& dir; ~Remove() { std::error_code ignored; if (!dir.empty()) fs::remove_all(dir, ignored); } } removeBuilt{built};
    if (verilator) {
        std::string made = (fs::temp_directory_path() / "openvlsi-verilator-XXXXXX").string();
        if (!mkdtemp(made.data())) return finish("testbench: cannot make a directory in " + fs::temp_directory_path().string());
        built = made;
        args = {"--binary", "--timing", "--trace-vcd", "--timescale", "1ns/1ps", "-Wno-fatal", "-Wno-lint", "-Wno-style", "-Wno-BADVLTPRAGMA", "-j", "0", "--top-module", cfg.top, "--Mdir", built.string(), "-o", "sim"};
    }
    if (cfg.coverage) args.insert(args.begin(), "--coverage");
    if (gate) args.insert(args.begin(), "-gspecify");
    for (const auto& d : cfg.defines) args.push_back("-D" + d);
    args.push_back((work / "harness.v").string());
    const auto theirs = [&](const std::string& f) {  // a macro's model that the gate level brings itself
        return gate && std::any_of(sources.begin(), sources.end(), [&](const std::string& s) { return fs::path(s).filename() == fs::path(f).filename() && f.find("/platforms/") != std::string::npos; });
    };
    std::copy_if(cfg.testbench.begin(), cfg.testbench.end(), std::back_inserter(args), [&](const std::string& f) { return !theirs(f); });
    args.insert(args.end(), sources.begin(), sources.end());
    std::string why;
    if (!run(tools, work, verilator ? tools.verilator : tools.iverilog, args, cancel, why, nullptr, lines)) return finish("the testbench or design does not compile: " + why);
    res.ran = true;
    std::string out;
    const bool ended = verilator ? run(tools, work, (built / "sim").string(), {}, cancel, why, &out, lines) : run(tools, work, tools.vvp, {"-n", (work / "sim.vvp").string()}, cancel, why, &out, lines);
    std::smatch broken;  // a failed assertion stops Verilator's program
    if (verilator && std::regex_search(out, broken, std::regex(R"(%Error: (\S+): Assertion failed in ([^:\s]+))"))) return finish("the assertion " + broken[2].str() + " failed (" + fs::path(broken[1].str()).filename().string() + ")");
    if (!ended) return finish((verilator ? "Verilator's simulation: " : "vvp: ") + why);
    res.output = out;
    res.vcd = (work / "dump.vcd").string();
    if (out.find("SDF ERROR") != std::string::npos) return finish("Icarus could not read all of the layout's delays (design.sdf): the run says nothing about its timing");
    if (out.find("OPENVLSI_TIME_LIMIT") != std::string::npos) return finish("it reached the time limit of " + std::to_string(cfg.timeLimitNs) + " ns without finishing");
    static const std::regex bad(R"((^|\n)\s*(FATAL|FAIL|ERROR)\b)");
    if (std::regex_search(out, bad)) return finish("the testbench reported a failure");
    if (out.find(cfg.passPattern) == std::string::npos) return finish("it finished without printing '" + cfg.passPattern + "'");
    res.passed = true;
    return finish("");
}

}  // namespace acutesim::compute::orchestration
