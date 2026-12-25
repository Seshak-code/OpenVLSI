#include "dft/atpg.h"

#include "flow/liberty.h"

#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace dft {

namespace {

std::string str(const QString& s) { return s.toStdString(); }

// work(k, thread) for each k below count, on all but two cores
void inParallel(size_t count, const std::function<void(size_t, size_t)>& work, size_t* threadsUsed = nullptr) {
    const size_t n = std::max<size_t>(1, std::min(count, size_t(std::max(1, int(std::thread::hardware_concurrency()) - 2))));
    if (threadsUsed) *threadsUsed = n;
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < n; ++t)
        threads.emplace_back([&, t] { for (size_t k; (k = next++) < count;) work(k, t); });
    for (auto& t : threads) t.join();
}

// A Liberty file's cells, read when they are asked for
struct Library {
    std::string text;
    std::map<std::string, size_t> at;
    explicit Library(const std::string& file) {
        std::ifstream in(file);
        if (!in) throw std::invalid_argument("cannot read Liberty " + file);
        if (file.size() > 3 && file.compare(file.size() - 3, 3, ".gz") == 0) throw std::invalid_argument("test patterns need plain Liberty files, and " + file + " is compressed");
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        for (size_t p = 0; (p = text.find("cell", p)) != std::string::npos; p += 4) {
            if (p && (std::isalnum((unsigned char)text[p - 1]) || text[p - 1] == '_')) continue;
            size_t q = p + 4;
            while (q < text.size() && std::isspace((unsigned char)text[q])) ++q;
            if (q >= text.size() || text[q] != '(') continue;
            const size_t e = text.find(')', q);
            if (e == std::string::npos) break;
            const std::string name = flow::LibReader::unquote(text.substr(q + 1, e - q - 1));
            if (!name.empty()) at.emplace(name, p);
        }
    }
};

struct Trace { int net; bool inverted; };
// The pins by which a register's data side reads its clock gate, and itself: neither is a pin of the cell, so neither has faults of its own
const char *const kClockOn = "clock on", *const kKept = "what it holds";
bool ownPin(const std::string& pin) { return pin != kClockOn && pin != kKept; }

}  // namespace

Function compile(int inputs, const std::function<bool(unsigned)>& value) {
    Function f;
    f.inputs = inputs;
    f.table.resize(size_t(1) << inputs);
    for (unsigned k = 0; k < f.table.size(); ++k) f.table[k] = value(k);
    std::map<std::vector<bool>, int> known;  // a sub-table -> its choice
    std::function<int(const std::vector<bool>&, int)> build = [&](const std::vector<bool>& t, int input) -> int {
        if (std::all_of(t.begin(), t.end(), [](bool b) { return b; })) return -2;
        if (std::none_of(t.begin(), t.end(), [](bool b) { return b; })) return -1;
        if (const auto it = known.find(t); it != known.end()) return it->second;
        const size_t half = t.size() / 2;  // the highest input splits it
        const std::vector<bool> lo(t.begin(), t.begin() + long(half)), hi(t.begin() + long(half), t.end());
        const int l = build(lo, input - 1), h = lo == hi ? l : build(hi, input - 1);
        if (lo == hi) return known[t] = l;
        f.program.push_back({input, l, h});
        return known[t] = int(f.program.size()) - 1;
    };
    build(f.table, inputs - 1);
    if (f.program.size() > 64) throw std::runtime_error("a cell's function is too large: " + std::to_string(f.program.size()) + " choices");
    return f;
}

Circuit readCircuit(const QJsonObject& json, const std::string& top, const std::vector<std::string>& liberty, const std::string& clockName, const std::string& scanEnableName) {
    const QJsonObject module = json["modules"].toObject()[QString::fromStdString(top)].toObject();
    if (module.isEmpty()) throw std::invalid_argument("the netlist has no module " + top);
    std::vector<Library> libraries;
    for (const auto& f : liberty) libraries.emplace_back(f);
    std::map<std::string, flow::LibGroup> kinds;
    const auto kind = [&](const std::string& type) -> const flow::LibGroup* {
        if (const auto it = kinds.find(type); it != kinds.end()) return &it->second;
        for (const Library& l : libraries)
            if (const auto it = l.at.find(type); it != l.at.end()) {
                flow::LibReader r{l.text, it->second};
                return &kinds.emplace(type, r.group()).first->second;
            }
        return nullptr;
    };
    static std::mutex compiled;  // functions are kept for the process: circuits point at them
    static std::map<std::string, std::unique_ptr<Function>> functions;
    const auto function = [&](const std::string& key, const std::vector<std::string>& names, const std::function<bool(const std::map<std::string, bool>&)>& value) {
        std::lock_guard<std::mutex> lock(compiled);
        std::string whole = key;  // and the pins it is of: one left open is not among them
        for (const auto& n : names) whole += " " + n;
        auto& slot = functions[whole];
        if (!slot) {
            if (names.size() > 10) throw std::runtime_error(key + " has " + std::to_string(names.size()) + " inputs: at most 10");
            slot = std::make_unique<Function>(compile(int(names.size()), [&](unsigned bits) {
                std::map<std::string, bool> of;
                for (size_t k = 0; k < names.size(); ++k) of[names[k]] = bits >> k & 1;
                return value(of);
            }));
        }
        return slot.get();
    };

    Circuit c;
    std::map<int, int> netOf;  // Yosys's bit -> net
    const auto fresh = [&](const std::string& name) {
        c.nets.push_back(name);
        if (!name.empty()) c.internal.insert(int(c.nets.size()) - 1);  // the netlist's have their names given later
        return int(c.nets.size()) - 1;
    };
    int constant[2] = {-1, -1};
    const auto net = [&](const QJsonValue& bit) -> int {
        if (bit.isString()) {
            const QString v = bit.toString();
            if (v != "0" && v != "1") return -1;
            int& n = constant[v == "1"];
            if (n < 0) {
                n = fresh(v == "1" ? "1'b1" : "1'b0");
                Gate g;
                g.instance = g.cell = "constant";
                g.pin = str(v);
                g.function = function(v == "1" ? "constant 1" : "constant 0", {}, [one = v == "1"](const auto&) { return one; });
                g.out = n;
                c.gates.push_back(g);
            }
            return n;
        }
        const auto [it, added] = netOf.emplace(bit.toInt(), 0);
        if (added) it->second = fresh("");
        return it->second;
    };
    const QJsonObject ports = module["ports"].toObject(), names = module["netnames"].toObject();
    for (auto it = names.begin(); it != names.end(); ++it) {
        const QJsonArray bits = it.value().toObject()["bits"].toArray();
        for (int k = 0; k < bits.size(); ++k)
            if (const int n = net(bits[k]); n >= 0 && c.nets[size_t(n)].empty()) c.nets[size_t(n)] = str(it.key()) + (bits.size() > 1 ? "[" + std::to_string(k) + "]" : "");
    }
    for (auto it = ports.begin(); it != ports.end(); ++it) {
        const QJsonObject p = it.value().toObject();
        const QJsonArray bits = p["bits"].toArray();
        const int offset = p["offset"].toInt();
        for (int k = 0; k < bits.size(); ++k) {
            const std::string name = str(it.key()) + (bits.size() > 1 ? "[" + std::to_string(k + offset) + "]" : "");
            const int n = net(bits[k]);
            if (n < 0) continue;
            if (p["direction"] == "input") c.inputs.push_back(n), c.inputName[n] = name;
            else if (p["direction"] == "output") c.outputs.push_back(n), c.outputName[int(c.outputs.size()) - 1] = name;
            else throw std::invalid_argument("port " + name + " goes both ways: not tested yet");
        }
    }

    // The clock gates, and the buffers a gated clock goes through to its registers
    struct Gated { int clock, on; };
    std::map<int, Gated> gatedBy;                 // a gated clock's net
    std::map<int, std::pair<int, bool>> through;  // a buffer's or an inverter's output net -> its input's, and whether it inverts
    {
        const QJsonObject all = module["cells"].toObject();
        for (auto it = all.begin(); it != all.end(); ++it) {
            const QJsonObject cell = it.value().toObject(), joined = cell["connections"].toObject();
            const std::string type = str(cell["type"].toString()), instance = str(it.key());
            const flow::LibGroup* k = kind(type);
            if (!k) continue;
            const auto at = [&](const std::string& pin) -> int {
                const QJsonArray bits = joined[QString::fromStdString(pin)].toArray();
                return bits.isEmpty() ? -1 : net(bits[0]);
            };
            Circuit::ClockGate g{type, "", "", "", ""};
            std::string in, out, does;
            int ins = 0, outs = 0;
            for (const auto& p : k->groups) {
                if (p.type != "pin") continue;
                const auto is = [&](const char* attr) { return p.attrs.count(attr) && p.attrs.at(attr) == "true"; };
                if (is("clock_gate_clock_pin")) g.clock = p.arg;
                if (is("clock_gate_enable_pin")) g.enable = p.arg;
                if (is("clock_gate_test_pin")) g.test = p.arg;
                if (is("clock_gate_out_pin")) g.out = p.arg;
                const std::string direction = p.attrs.count("direction") ? p.attrs.at("direction") : "";
                if (direction == "input") ++ins, in = p.arg;
                if (direction == "output") ++outs, out = p.arg, does = p.attrs.count("function") ? p.attrs.at("function") : "";
            }
            if (k->attrs.count("clock_gating_integrated_cell")) {
                if (k->attrs.at("clock_gating_integrated_cell").rfind("latch_posedge", 0) != 0 || g.clock.empty() || g.enable.empty() || g.out.empty()) throw std::invalid_argument(instance + " (" + type + ") is a clock gate of a kind not tested yet");
                if (at(g.out) < 0) continue;
                Gate on;
                on.instance = instance, on.cell = type, on.pin = g.out;
                on.in = {at(g.enable)}, on.pins = {g.enable};
                if (!g.test.empty() && at(g.test) >= 0) on.in.push_back(at(g.test)), on.pins.push_back(g.test);
                on.function = function(on.in.size() == 2 ? "or" : "same", on.in.size() == 2 ? std::vector<std::string>{"A", "B"} : std::vector<std::string>{"A"}, [](const auto& of) { return std::any_of(of.begin(), of.end(), [](const auto& x) { return x.second; }); });
                on.out = fresh(instance + ".on");
                c.gates.push_back(on);
                gatedBy[at(g.out)] = {at(g.clock), on.out};
                if (std::none_of(c.clockGates.begin(), c.clockGates.end(), [&](const auto& x) { return x.cell == type; })) c.clockGates.push_back(g);
            } else if (ins == 1 && outs == 1 && !does.empty() && at(in) >= 0 && at(out) >= 0) {
                through[at(out)] = {at(in), flow::logic(does, {{in, false}})};
            }
        }
    }

    struct Clocked { int clock; bool rises; int enable; bool enableHigh; struct Reset { int net; bool acts, sets; }; std::vector<Reset> asynchronous; };  // a reset: its net, the level that acts, what it leaves
    std::vector<Clocked> clocked;
    std::string unscanned;
    int unscannedCount = 0;
    const QJsonObject cells = module["cells"].toObject();
    for (auto it = cells.begin(); it != cells.end(); ++it) {
        const std::string instance = str(it.key());
        const QJsonObject cell = it.value().toObject(), joined = cell["connections"].toObject();
        const std::string type = str(cell["type"].toString());
        const flow::LibGroup* k = kind(type);
        const auto at = [&](const std::string& pin) -> int {
            const QJsonArray bits = joined[QString::fromStdString(pin)].toArray();
            return bits.isEmpty() ? -1 : net(bits[0]);
        };
        if (!k) {
            // a cell the libraries do not know is one with no logic (a filler) unless something reads it
            for (auto p = joined.begin(); p != joined.end(); ++p)
                if (cell["port_directions"].toObject()[p.key()] == "output") throw std::invalid_argument("cell " + type + " of " + instance + " is in none of the Liberty files");
            continue;
        }
        const flow::LibGroup *ff = nullptr, *scan = nullptr;
        std::vector<std::string> in, out;
        std::map<std::string, std::string> functionOf;
        bool wide = false;
        for (const auto& g : k->groups) {
            if (g.type == "ff") ff = &g;
            if (g.type == "test_cell") scan = &g;
            if (g.type == "statetable" && k->attrs.count("clock_gating_integrated_cell")) continue;
            if (g.type == "latch" || g.type == "statetable") throw std::invalid_argument(instance + " (" + type + ") is a latch or a clock gate: patterns are for scan registers and gates yet");
            wide = wide || g.type == "bus" || g.type == "bundle";
            if (g.type != "pin") continue;
            const std::string direction = g.attrs.count("direction") ? g.attrs.at("direction") : "";
            if (direction == "input") in.push_back(g.arg);
            if (direction == "output") {
                out.push_back(g.arg);
                if (g.attrs.count("function")) functionOf[g.arg] = g.attrs.at("function");
            }
        }
        if (k->attrs.count("clock_gating_integrated_cell")) continue;  // read above
        if (ff) {
            const auto literal = [&](const char* attr) -> std::pair<std::string, bool> {  // the pin, and the level at which it acts
                if (!ff->attrs.count(attr)) return {"", true};
                static const std::regex one("^[( ]*(!?)[( ]*([A-Za-z_][A-Za-z0-9_]*)[) ]*$");
                std::smatch m;
                const std::string text = ff->attrs.at(attr);
                if (!std::regex_match(text, m, one)) throw std::invalid_argument(type + "'s " + attr + " is " + text + ": one pin only");
                return {m[2], m[1].length() == 0};
            };
            const auto clock = literal("clocked_on"), clear = literal("clear"), preset = literal("preset");
            const size_t comma = ff->arg.find(',');
            const std::string state = flow::LibReader::unquote(ff->arg.substr(0, comma)), inverse = comma == std::string::npos ? "" : flow::LibReader::unquote(ff->arg.substr(comma + 1));
            std::string scanIn, scanEnable;
            if (scan)
                for (const auto& g : scan->groups)
                    if (g.type == "pin" && g.attrs.count("signal_type")) {
                        if (g.attrs.at("signal_type") == "test_scan_in") scanIn = g.arg;
                        if (g.attrs.at("signal_type") == "test_scan_enable") scanEnable = g.arg;
                    }
            if (scanIn.empty() || scanEnable.empty()) {
                if (!unscannedCount++) unscanned = instance + " (" + type + ")";
                continue;
            }
            Register r;
            r.instance = instance;
            Gate next;
            next.instance = instance;
            next.cell = type;
            next.pin = "next";
            std::vector<std::string> pins;
            for (const auto& p : in)
                if (p != clock.first && at(p) >= 0) next.in.push_back(at(p)), pins.push_back(p);
            for (const auto& o : out)
                if (functionOf[o] == state && at(o) >= 0) r.q = at(o);
            if (r.q < 0) r.q = fresh(instance + ".state");
            for (const auto& o : out)
                if (functionOf[o] == inverse && at(o) >= 0) {
                    Gate g;
                    g.instance = instance;
                    g.cell = type;
                    g.pin = o;
                    g.pins = {state};
                    g.function = function("not", {"A"}, [](const auto& of) { return !of.at("A"); });
                    g.in = {r.q};
                    g.out = at(o);
                    c.gates.push_back(g);
                }
            const std::string nextState = ff->attrs.at("next_state");
            if (std::regex_search(nextState, std::regex("\\b" + state + "\\b"))) next.in.push_back(r.q), pins.push_back(state);
            // behind a clock gate, perhaps through buffers: it takes its data while the gate is on, and else what it has
            int source = at(clock.first);
            bool turned = false;
            for (auto b = through.find(source); b != through.end() && !gatedBy.count(source); b = through.find(source)) source = b->second.first, turned = turned != b->second.second;
            const auto gate = gatedBy.find(source);
            if (gate != gatedBy.end()) {
                next.in.push_back(gate->second.on), pins.push_back(kClockOn);
                next.in.push_back(r.q), pins.push_back(kKept);
            }
            next.function = function(type + (gate == gatedBy.end() ? " next" : " next, gated"), pins, [&](const std::map<std::string, bool>& of) {
                if (!clear.first.empty() && of.count(clear.first) && of.at(clear.first) == clear.second) return false;
                if (!preset.first.empty() && of.count(preset.first) && of.at(preset.first) == preset.second) return true;
                if (of.count(kClockOn) && !of.at(kClockOn)) return of.at(kKept);
                return flow::logic(nextState, of);
            });
            next.pins = pins;
            next.out = r.next = fresh(instance + ".next");
            c.gates.push_back(next);
            r.scanIn = at(scanIn);
            r.clockRises = clock.second;
            Clocked w{gate == gatedBy.end() ? at(clock.first) : gate->second.clock, gate == gatedBy.end() ? clock.second : clock.second != turned, at(scanEnable), true, {}};
            if (!preset.first.empty() && at(preset.first) >= 0) w.asynchronous.push_back({at(preset.first), preset.second, true});
            if (!clear.first.empty() && at(clear.first) >= 0) w.asynchronous.push_back({at(clear.first), clear.second, false});  // the clear wins, so it is last
            c.registers.push_back(r);
            clocked.push_back(w);
            continue;
        }
        for (const auto& o : out) {
            const int n = at(o);
            if (n < 0) continue;
            if (!functionOf.count(o)) {
                c.unknown.push_back(n);
                continue;
            }
            Gate g;
            g.instance = instance;
            g.cell = type;
            g.pin = o;
            const std::string& f = functionOf[o];
            for (const auto& p : in)
                if (at(p) >= 0 && std::regex_search(f, std::regex("\\b" + p + "\\b"))) g.in.push_back(at(p)), g.pins.push_back(p);
            g.function = function(type + " " + o, g.pins, [&](const std::map<std::string, bool>& of) { return flow::logic(f, of); });
            g.out = n;
            c.gates.push_back(g);
        }
        const bool memory = wide || std::any_of(out.begin(), out.end(), [&](const auto& o) { return !functionOf.count(o); });
        if (memory)
            for (auto p = joined.begin(); p != joined.end(); ++p)
                if (cell["port_directions"].toObject()[p.key()] == "input")
                    for (const auto& b : p.value().toArray())
                        if (const int n = net(b); n >= 0) c.swallowed.push_back(n);
        if (wide || (out.empty() && in.empty()))  // its buses' outputs are unknown
            for (auto p = joined.begin(); p != joined.end(); ++p)
                if (cell["port_directions"].toObject()[p.key()] == "output")
                    for (const auto& b : p.value().toArray())
                        if (const int n = net(b); n >= 0) c.unknown.push_back(n);
    }
    if (unscannedCount) throw std::invalid_argument(std::to_string(unscannedCount) + " registers have no scan input, " + unscanned + " first: build the design with scan (flow_run's scan)");
    if (c.registers.empty()) throw std::invalid_argument(top + " has no registers");

    // Gates in order
    c.driver.assign(c.nets.size(), -1);
    c.readers.assign(c.nets.size(), {});
    std::vector<int> waits(c.gates.size(), 0), ready, order;
    std::vector<std::vector<int>> read(c.nets.size());
    std::vector<int> drives(c.nets.size(), -1);
    for (size_t g = 0; g < c.gates.size(); ++g) {
        if (drives[size_t(c.gates[g].out)] >= 0) throw std::invalid_argument("net " + c.nets[size_t(c.gates[g].out)] + " has two drivers");
        drives[size_t(c.gates[g].out)] = int(g);
    }
    for (size_t g = 0; g < c.gates.size(); ++g) {
        for (const int n : c.gates[g].in)
            if (drives[size_t(n)] >= 0) ++waits[g], read[size_t(n)].push_back(int(g));
        if (!waits[g]) ready.push_back(int(g));
    }
    while (!ready.empty()) {
        const int g = ready.back();
        ready.pop_back();
        order.push_back(g);
        for (const int r : read[size_t(c.gates[size_t(g)].out)])
            if (!--waits[size_t(r)]) ready.push_back(r);
    }
    if (order.size() != c.gates.size()) throw std::invalid_argument("the logic has a loop through " + c.gates[size_t(std::find_if(waits.begin(), waits.end(), [](int w) { return w > 0; }) - waits.begin())].instance);
    std::vector<int> level(c.nets.size(), 0);
    std::vector<Gate> sorted;
    for (const int g : order) {
        Gate one = c.gates[size_t(g)];
        for (const int n : one.in) one.level = std::max(one.level, level[size_t(n)] + 1);
        level[size_t(one.out)] = one.level;
        sorted.push_back(one);
    }
    std::stable_sort(sorted.begin(), sorted.end(), [](const Gate& a, const Gate& b) { return a.level < b.level; });
    c.gates = std::move(sorted);
    for (size_t g = 0; g < c.gates.size(); ++g) {
        c.driver[size_t(c.gates[g].out)] = int(g);
        for (const int n : c.gates[g].in) c.readers[size_t(n)].push_back(int(g));
    }

    // What carries the clock, the scan enable and the resets: buffers and inverters from a port
    c.shiftPath.assign(c.gates.size(), false);
    const auto trace = [&](int n, bool mark) {
        Trace t{n, false};
        for (int g; (g = c.driver[size_t(t.net)]) >= 0 && c.gates[size_t(g)].in.size() == 1 && !c.gates[size_t(g)].function->program.empty();) {
            if (mark) c.shiftPath[size_t(g)] = true;
            t.inverted ^= c.gates[size_t(g)].function->table[0];
            t.net = c.gates[size_t(g)].in[0];
        }
        return t;
    };
    const auto port = [&](const std::string& name) {
        for (const auto& [n, p] : c.inputName)
            if (p == name) return n;
        throw std::invalid_argument(top + " has no input " + name);
    };
    c.clock = port(clockName);
    c.scanEnable = port(scanEnableName);
    for (size_t k = 0; k < c.registers.size(); ++k) {
        Register& r = c.registers[k];
        const Clocked& w = clocked[k];
        if (w.clock < 0 || w.enable < 0 || r.scanIn < 0) throw std::invalid_argument(r.instance + " has an open clock, scan enable or scan input");
        const Trace clock = trace(w.clock, true), enable = trace(w.enable, true);
        r.clockRises = w.rises != clock.inverted;
        if (clock.net != c.clock || r.clockRises != c.registers[0].clockRises) throw std::invalid_argument(r.instance + " is not on the one edge of " + clockName + " the others are");
        if (enable.net != c.scanEnable || (k && c.scanEnableHigh == enable.inverted)) throw std::invalid_argument(r.instance + "'s scan enable does not come from " + scanEnableName);
        c.scanEnableHigh = !enable.inverted;
        for (size_t a = 0; a < w.asynchronous.size(); ++a) {
            const auto [n, acts, sets] = w.asynchronous[a];
            const Trace t = trace(n, true);
            const int g = c.driver[size_t(t.net)];
            if (g >= 0 && c.gates[size_t(g)].function->program.empty()) {
                if ((c.gates[size_t(g)].function->table[0] != t.inverted) == acts) throw std::invalid_argument(r.instance + " is held in reset");
                continue;
            }
            if (!c.inputName.count(t.net)) throw std::invalid_argument(r.instance + "'s reset is made by logic (" + c.nets[size_t(t.net)] + "): it must come from a port while the chain shifts");
            const bool inactive = acts == t.inverted;
            r.resetsTo = sets;
            if (const auto [at, added] = c.held.emplace(t.net, inactive); !added && at->second != inactive) throw std::invalid_argument("input " + c.inputName.at(t.net) + " resets some registers at 1 and others at 0");
        }
    }
    c.held[c.scanEnable] = !c.scanEnableHigh;

    // The chains
    std::map<int, std::vector<int>> after;  // a net -> the registers whose scan input it is, through buffers
    std::vector<bool> flips(c.registers.size());
    std::set<int> starts;
    std::map<int, int> holder;
    for (size_t k = 0; k < c.registers.size(); ++k) holder[c.registers[k].q] = int(k);
    for (size_t k = 0; k < c.registers.size(); ++k) {
        const Trace t = trace(c.registers[k].scanIn, false);
        after[t.net].push_back(int(k));
        flips[k] = t.inverted;
        if (c.inputName.count(t.net)) starts.insert(t.net);
        else if (!holder.count(t.net)) throw std::invalid_argument(c.registers[k].instance + "'s scan input comes from " + c.nets[size_t(t.net)] + ", neither a port nor another register");
    }
    size_t chained = 0;
    for (const int s : starts) {
        Circuit::Chain chain;
        chain.in = s;
        bool inverted = false;
        for (int at = s; after.count(at);) {
            if (after.at(at).size() != 1) throw std::invalid_argument("the scan chain forks at " + c.nets[size_t(at)]);
            const int r = after.at(at)[0];
            inverted ^= flips[size_t(r)];
            chain.registers.push_back(r);
            chain.inverted.push_back(inverted);
            at = c.registers[size_t(r)].q;
            if (chain.registers.size() > c.registers.size()) throw std::invalid_argument("the scan chain is a ring");
        }
        chained += chain.registers.size();
        for (size_t o = 0; o < c.outputs.size() && chain.out < 0; ++o)
            if (const Trace t = trace(c.outputs[o], false); t.net == c.registers[size_t(chain.registers.back())].q) chain.out = int(o), chain.outInverted = t.inverted;
        if (chain.out < 0) throw std::invalid_argument("the scan chain from " + c.inputName.at(s) + " ends at " + c.registers[size_t(chain.registers.back())].instance + ", which reaches no output");
        c.chains.push_back(chain);
    }
    if (chained != c.registers.size()) throw std::invalid_argument(std::to_string(c.registers.size() - chained) + " registers are on no chain from an input");
    // gates that carry nothing but scan data: every reader is a scan input, or another of them
    std::vector<int> scanPins(c.nets.size(), 0);
    for (const auto& r : c.registers) ++scanPins[size_t(r.scanIn)];
    for (size_t g = c.gates.size(); g-- > 0;) {
        const int o = c.gates[g].out;
        if (c.gates[g].pin == "next" || c.shiftPath[g] || std::find(c.outputs.begin(), c.outputs.end(), o) != c.outputs.end() || c.readers[size_t(o)].empty()) continue;
        int others = 0;
        for (const int r : c.readers[size_t(o)]) others += !c.shiftPath[size_t(r)];
        if (others == scanPins[size_t(o)]) c.shiftPath[g] = true;
    }
    return c;
}

std::vector<Fault> faultsOf(const Circuit& c) {
    std::vector<Fault> out;
    std::vector<int> ports(c.nets.size(), 0);
    for (const int o : c.outputs) ++ports[size_t(o)];
    const auto both = [&](int net, int gate, int input, Fault::State state = Fault::open) {
        for (const bool v : {false, true}) {
            Fault f;
            f.net = net;
            f.gate = gate;
            f.input = input;
            f.stuck = v;
            f.state = state;
            out.push_back(f);
        }
    };
    for (size_t n = 0; n < c.nets.size(); ++n) {
        const int g = c.driver[n];
        const bool constant = g >= 0 && c.gates[size_t(g)].instance == "constant";
        const size_t readers = c.readers[n].size() + size_t(ports[n]);
        if ((g >= 0 && c.gates[size_t(g)].pin == "next") || constant) continue;  // inside a register; no cell drives it
        const bool port = std::find(c.inputs.begin(), c.inputs.end(), int(n)) != c.inputs.end(), register_ = std::any_of(c.registers.begin(), c.registers.end(), [&](const Register& r) { return r.q == int(n); });
        if (g < 0 && !port && !register_) continue;  // a memory's output, or nothing's
        if (!readers && int(n) != c.clock && !(g >= 0 && c.shiftPath[size_t(g)])) continue;
        const bool clockTree = int(n) == c.clock || (g >= 0 && c.shiftPath[size_t(g)] && c.readers[n].empty());
        both(int(n), -1, -1, clockTree ? Fault::chain : Fault::open);
        if (readers > 1)
            for (const int r : std::set<int>(c.readers[n].begin(), c.readers[n].end()))
                for (size_t k = 0; k < c.gates[size_t(r)].in.size(); ++k)
                    if (c.gates[size_t(r)].in[k] == int(n) && ownPin(c.gates[size_t(r)].pins[k])) both(int(n), r, int(k));
    }
    for (const auto& r : c.registers) both(c.clock, c.driver[size_t(r.next)], -2, Fault::chain);  // each clock pin
    return out;
}

namespace {

const Function& siteFunction() {  // of (now, before, 1, 0): now; with the 1 at 0, now AND before; with the 0 at 1, now OR before
    static const Function f = compile(4, [](unsigned b) { const bool now = b & 1, before = b & 2, rises = b & 4, falls = b & 8; return (now && (before || rises)) || (before && falls); });
    return f;
}

void inOrder(Circuit& two) {  // its gates by level, and who drives and reads each net
    std::vector<int> level(two.nets.size(), 0);
    for (Gate& g : two.gates) {
        g.level = 0;
        for (const int n : g.in) g.level = std::max(g.level, level[(size_t)n] + 1);
        level[(size_t)g.out] = g.level;
    }
    std::stable_sort(two.gates.begin(), two.gates.end(), [](const Gate& a, const Gate& b) { return a.level < b.level; });
    two.driver.assign(two.nets.size(), -1);
    two.readers.assign(two.nets.size(), {});
    two.shiftPath.assign(two.gates.size(), false);
    for (size_t k = 0; k < two.gates.size(); ++k) {
        two.driver[(size_t)two.gates[k].out] = (int)k;
        for (const int n : two.gates[k].in)
            if (auto& to = two.readers[(size_t)n]; to.empty() || to.back() != (int)k) to.push_back((int)k);
    }
}

}  // namespace

Bridged bridges(const Circuit& c, const std::vector<std::pair<int, int>>& pairs) {
    std::vector<std::pair<int, int>> pulls;
    for (const auto& [a, b] : pairs) pulls.push_back({a, b}), pulls.push_back({b, a});
    return bridgesOneWay(c, pulls);
}

Bridged bridgesOneWay(const Circuit& c, const std::vector<std::pair<int, int>>& pulls) {
    Bridged out;
    Circuit& two = out.circuit;
    two = c;
    const auto fresh = [&](const std::string& name) { two.nets.push_back(name); return (int)two.nets.size() - 1; };
    const int one = fresh("(1)"), zero = fresh("(0)");
    for (const auto& [n, level] : {std::pair{one, true}, {zero, false}}) two.inputs.push_back(n), two.inputName[n] = two.nets[(size_t)n], two.held[n] = level;

    // what a net leads to, through the gates and the sites added so far
    std::vector<std::vector<int>> to(c.nets.size());
    for (const Gate& g : c.gates)
        for (const int n : g.in) to[(size_t)n].push_back(g.out);
    const auto original = to;
    const auto leads = [](const std::vector<std::vector<int>>& graph, int from, int target) {
        std::vector<char> seen(graph.size(), 0);
        std::vector<int> at{from};
        while (!at.empty()) {
            const int n = at.back();
            at.pop_back();
            if (n == target) return true;
            if (seen[(size_t)n]) continue;
            seen[(size_t)n] = 1;
            at.insert(at.end(), graph[(size_t)n].begin(), graph[(size_t)n].end());
        }
        return false;
    };
    std::vector<char> dark(c.nets.size(), 0);  // nothing of what a pattern sets reaches it: the clock behind a gate
    for (size_t n = 0; n < c.nets.size(); ++n)
        dark[n] = c.driver[n] < 0 && std::find(c.inputs.begin(), c.inputs.end(), int(n)) == c.inputs.end() && std::none_of(c.registers.begin(), c.registers.end(), [&](const Register& r) { return r.q == int(n); });
    for (const Gate& g : c.gates) dark[(size_t)g.out] = !g.in.empty() && std::all_of(g.in.begin(), g.in.end(), [&](int n) { return dark[(size_t)n]; });
    const auto carried = [&](int n) {  // by the chain test, or nothing a pattern sets
        if (dark[(size_t)n]) return true;
        const int d = c.driver[(size_t)n];
        return n == c.clock || c.held.count(n) || c.internal.count(n) || (d >= 0 && c.shiftPath[(size_t)d]);
    };
    std::vector<int> after(c.nets.size());  // a net as its readers see it, behind its sites
    std::iota(after.begin(), after.end(), 0);
    struct Site { int out; Fault at; };
    std::vector<Site> sites;
    for (const auto& [net, other] : pulls) {
        if (net == other || carried(net) || carried(other)) {
            out.carriers += 2;
        } else if (leads(original, net, other)) {
            out.loops += 2;
        } else if (leads(to, net, other)) {
            out.later.push_back({net, other});
        } else {
            to[(size_t)other].push_back(net);
            Gate g;
            g.instance = c.nets[(size_t)net] + "|" + c.nets[(size_t)other], g.pin = "bridge", g.function = &siteFunction();
            g.in = {after[(size_t)net], other, one, zero}, g.pins = {"now", "other", "low", "high"};
            g.out = after[(size_t)net] = fresh(c.nets[(size_t)net]);
            two.gates.push_back(g);
            Fault f;
            f.net = net, f.other = other;
            sites.push_back({g.out, f});
        }
    }
    for (size_t k = 0; k < c.gates.size(); ++k)
        if (!c.shiftPath[k])
            for (size_t i = 0; i < two.gates[k].in.size(); ++i)
                if (ownPin(two.gates[k].pins[i])) two.gates[k].in[i] = after[(size_t)two.gates[k].in[i]];  // what a register holds inside is not its wire
    for (int& n : two.outputs) n = after[(size_t)n];
    for (int& n : two.swallowed) n = after[(size_t)n];
    // drivers first: a site reads what is made before and after it
    std::vector<std::vector<size_t>> reads(two.nets.size());
    std::vector<int> waits(two.gates.size(), 0);
    std::vector<char> made(two.nets.size(), 1);
    for (const Gate& g : two.gates) made[(size_t)g.out] = 0;
    std::vector<size_t> ready;
    for (size_t k = 0; k < two.gates.size(); ++k) {
        for (const int n : two.gates[k].in)
            if (!made[(size_t)n]) ++waits[k], reads[(size_t)n].push_back(k);
        if (!waits[k]) ready.push_back(k);
    }
    std::vector<Gate> ordered;
    for (size_t at = 0; at < ready.size(); ++at) {
        ordered.push_back(two.gates[ready[at]]);
        for (const size_t r : reads[(size_t)two.gates[ready[at]].out])
            if (!--waits[r]) ready.push_back(r);
    }
    if (ordered.size() != two.gates.size()) throw std::logic_error("the bridges make a loop");
    two.gates = std::move(ordered);
    inOrder(two);
    for (const Site& s : sites)
        for (const bool high : {false, true}) {
            Fault f;
            f.net = high ? zero : one, f.gate = two.driver[(size_t)s.out], f.input = high ? 3 : 2, f.stuck = high;
            out.faults.push_back(f);
            out.sites.push_back(s.at);
            out.sites.back().stuck = high;
        }
    return out;
}

AtSpeed atSpeed(const Circuit& c) {
    AtSpeed out;
    Circuit& two = out.circuit;
    const int N = (int)c.nets.size();
    two.nets = c.nets;  // the first clock's, then the second's as their gates give them; behind a site, a net of its own
    for (const auto& n : c.nets) two.nets.push_back(n);
    const auto fresh = [&](const std::string& name) { two.nets.push_back(name); return (int)two.nets.size() - 1; };
    two.inputs = c.inputs, two.inputName = c.inputName, two.held = c.held;
    two.clock = c.clock, two.scanEnable = c.scanEnable, two.scanEnableHigh = c.scanEnableHigh;
    const int one = fresh("(1)"), zero = fresh("(0)");
    for (const auto& [n, level] : {std::pair{one, true}, {zero, false}}) two.inputs.push_back(n), two.inputName[n] = two.nets[(size_t)n], two.held[n] = level;
    static const Function same = compile(1, [](unsigned b) { return b & 1; });

    struct Site { int out; Fault at; };
    std::vector<Site> sites;
    const auto site = [&](int now, int before, const std::string& name, Fault at) {  // the net that is read from there on
        Gate g;
        g.instance = name, g.pin = "slow", g.function = &siteFunction();
        g.in = {now, before, one, zero}, g.pins = {"now", "before", "rises", "falls"};
        g.out = fresh(name);
        two.gates.push_back(g);
        sites.push_back({g.out, at});
        return g.out;
    };
    const auto place = [&](int net, int gate, int input) { Fault f; f.net = net, f.gate = gate, f.input = input; return nameOf(c, f).substr(0, nameOf(c, f).find(" stuck")); };
    std::vector<int> ports((size_t)N, 0), after((size_t)N);  // after: a net at the second clock, behind its site
    for (const int o : c.outputs) ++ports[(size_t)o];
    for (int n = 0; n < N; ++n) after[(size_t)n] = N + n;
    for (const int n : c.inputs) after[(size_t)n] = n;  // the tester holds them
    for (Gate g : c.gates) two.gates.push_back(g);  // the first clock
    const auto stem = [&](int n) {
        const int d = c.driver[(size_t)n];
        const bool shifts = d >= 0 && c.shiftPath[(size_t)d], constant = d >= 0 && c.gates[(size_t)d].in.empty();  // a tie: it never moves
        if (shifts || constant || c.readers[(size_t)n].empty()) return;
        Fault f;
        f.net = n;
        after[(size_t)n] = site(N + n, n, place(n, -1, -1), f);
    };
    for (const auto& r : c.registers) {
        Gate g;
        g.instance = r.instance, g.pin = "held", g.function = &same, g.in = {r.next}, g.pins = {"D"}, g.out = N + r.q;
        two.gates.push_back(g);
        stem(r.q);
    }
    for (size_t k = 0; k < c.gates.size(); ++k) {
        Gate g = c.gates[k];
        const bool data = g.pin == "next";
        const auto r = data ? std::find_if(c.registers.begin(), c.registers.end(), [&](const Register& x) { return x.next == g.out; }) : c.registers.end();
        for (size_t i = 0; i < g.in.size(); ++i) {
            const int n = g.in[i], d = c.driver[(size_t)n];
            g.in[i] = after[(size_t)n];
            const bool register_ = std::any_of(c.registers.begin(), c.registers.end(), [&](const Register& x) { return x.q == n; });
            if (!ownPin(g.pins[i]) || (d < 0 && !register_) || (d >= 0 && (c.shiftPath[(size_t)d] || c.gates[(size_t)d].in.empty())) || c.shiftPath[k]) continue;  // an input, a memory's output, the scan's
            if (c.readers[(size_t)n].size() + (size_t)ports[(size_t)n] < 2 || (data && r != c.registers.end() && r->scanIn == n)) continue;  // one reader: the net's own site; a scan input is not read then
            Fault f;
            f.net = n, f.gate = (int)k, f.input = (int)i;
            g.in[i] = site(after[(size_t)n], n, place(n, (int)k, (int)i), f);
        }
        g.out += N;
        two.gates.push_back(g);
        if (!data) stem(c.gates[k].out);
    }
    for (Register r : c.registers) r.next += N, two.registers.push_back(r);  // loaded before the first clock, seen after the second
    for (const int n : c.unknown) two.unknown.push_back(n), two.unknown.push_back(N + n);
    for (const int n : c.swallowed) two.swallowed.push_back(after[(size_t)n]);

    inOrder(two);
    for (const Site& s : sites)
        for (const bool falls : {false, true}) {
            Fault f;
            f.net = falls ? zero : one, f.gate = two.driver[(size_t)s.out], f.input = falls ? 3 : 2, f.stuck = falls;
            out.faults.push_back(f);
            out.sites.push_back(s.at);
            out.sites.back().stuck = falls;
        }
    return out;
}

std::string nameOf(const Circuit& c, const Fault& f) {
    if (f.gate >= 0 && c.gates[size_t(f.gate)].pin == "slow") return c.gates[size_t(f.gate)].instance + (f.stuck ? " slow to fall" : " slow to rise");
    if (f.gate >= 0 && c.gates[size_t(f.gate)].pin == "bridge") {
        const std::string& both = c.gates[size_t(f.gate)].instance;
        return both.substr(0, both.find('|')) + " pulled to " + (f.stuck ? "1" : "0") + " by " + both.substr(both.find('|') + 1);
    }
    const std::string at = f.stuck ? " stuck at 1" : " stuck at 0";
    if (f.gate >= 0) {
        const Gate& g = c.gates[size_t(f.gate)];
        return g.instance + "/" + (f.input == -2 ? "clock" : g.pins[size_t(f.input)]) + at;
    }
    const int d = c.driver[size_t(f.net)];
    if (d >= 0) return c.gates[size_t(d)].instance + "/" + c.gates[size_t(d)].pin + at;
    if (const auto it = c.inputName.find(f.net); it != c.inputName.end()) return it->second + at;
    for (const auto& r : c.registers)
        if (r.q == f.net) return r.instance + "/Q" + at;
    return c.nets[size_t(f.net)] + at;
}

namespace {

// Three-valued, 64 patterns at a time: a bit set in one, or in zero, or in neither (unknown)
struct Word { uint64_t one = 0, zero = 0; };

inline Word evaluate(const Function& f, const Word* in) {
    if (f.program.empty()) return f.table[0] ? Word{~0ull, 0} : Word{0, ~0ull};
    Word made[64];
    const auto of = [&](int k) { return k == -1 ? Word{0, ~0ull} : k == -2 ? Word{~0ull, 0} : made[k]; };
    for (size_t k = 0; k < f.program.size(); ++k) {
        const auto& p = f.program[k];
        const Word s = in[p.input], l = of(p.low), h = of(p.high);
        made[k] = {(s.one & h.one) | (s.zero & l.one) | (h.one & l.one), (s.one & h.zero) | (s.zero & l.zero) | (h.zero & l.zero)};
    }
    return made[f.program.size() - 1];
}

struct Simulator {
    const Circuit& c;
    std::vector<Word> good;
    std::vector<int> observed;  // nets seen at an output or by a register
    std::vector<bool> seen;
    explicit Simulator(const Circuit& circuit) : c(circuit), good(circuit.nets.size()), seen(circuit.nets.size(), false) {
        for (const int o : c.outputs) seen[size_t(o)] = true;
        for (const auto& r : c.registers) seen[size_t(r.next)] = true;
    }
    // patterns: at most 64
    void run(const std::vector<Pattern>& patterns, size_t from, size_t count) {
        std::fill(good.begin(), good.end(), Word{});
        for (size_t k = 0; k < c.inputs.size(); ++k)
            for (size_t p = 0; p < count; ++p) (patterns[from + p].inputs[k] ? good[size_t(c.inputs[k])].one : good[size_t(c.inputs[k])].zero) |= 1ull << p;
        for (size_t k = 0; k < c.registers.size(); ++k)
            for (size_t p = 0; p < count; ++p) (patterns[from + p].state[k] ? good[size_t(c.registers[k].q)].one : good[size_t(c.registers[k].q)].zero) |= 1ull << p;
        Word in[16];
        for (const Gate& g : c.gates) {
            for (size_t k = 0; k < g.in.size(); ++k) in[k] = good[size_t(g.in[k])];
            good[size_t(g.out)] = evaluate(*g.function, in);
        }
    }
    struct Scratch {
        std::vector<Word> value;
        std::vector<uint32_t> stamp, queued;
        std::vector<std::vector<int>> byLevel;
        uint32_t now = 0;
    };
    Scratch scratch() const {
        Scratch s;
        s.value.resize(c.nets.size());
        s.stamp.assign(c.nets.size(), 0);
        s.queued.assign(c.gates.size(), 0);
        s.byLevel.resize(size_t(c.gates.empty() ? 1 : c.gates.back().level + 1));
        return s;
    }
    // the patterns of the block that show the fault
    uint64_t detects(const Fault& f, Scratch& s, uint64_t block) const {
        ++s.now;
        uint64_t found = 0;
        const Word stuck = f.stuck ? Word{~0ull, 0} : Word{0, ~0ull};
        const auto value = [&](int n) { return s.stamp[size_t(n)] == s.now ? s.value[size_t(n)] : good[size_t(n)]; };
        int first = int(s.byLevel.size()), last = -1;
        const auto change = [&](int n, Word w) {
            const Word g = good[size_t(n)];
            if (w.one == g.one && w.zero == g.zero) return;
            s.value[size_t(n)] = w;
            s.stamp[size_t(n)] = s.now;
            if (seen[size_t(n)]) found |= (g.one & w.zero) | (g.zero & w.one);
            for (const int r : c.readers[size_t(n)])
                if (s.queued[size_t(r)] != s.now) {
                    s.queued[size_t(r)] = s.now;
                    const int l = c.gates[size_t(r)].level;
                    s.byLevel[size_t(l)].push_back(r);
                    first = std::min(first, l);
                    last = std::max(last, l);
                }
        };
        Word in[16];
        if (f.gate < 0) {
            change(f.net, stuck);
        } else {
            const Gate& g = c.gates[size_t(f.gate)];
            for (size_t k = 0; k < g.in.size(); ++k) in[k] = int(k) == f.input ? stuck : good[size_t(g.in[k])];
            change(g.out, evaluate(*g.function, in));
        }
        for (int l = first; l <= last; ++l) {
            for (size_t q = 0; q < s.byLevel[size_t(l)].size(); ++q) {
                const Gate& g = c.gates[size_t(s.byLevel[size_t(l)][q])];
                if (f.gate < 0 && g.out == f.net) continue;  // it stays stuck
                for (size_t k = 0; k < g.in.size(); ++k) in[k] = value(g.in[k]);
                change(g.out, evaluate(*g.function, in));
            }
            s.byLevel[size_t(l)].clear();
        }
        return found & block;
    }
};

// ── PODEM: one pattern, two worlds (the good circuit and the faulty), each net 0, 1 or not yet known ──
struct Podem {
    const Circuit& c;
    const std::vector<int>& distance;  // net -> gates to the nearest place it is seen; large when never
    std::vector<int8_t> good, bad;     // -1 unknown
    std::vector<std::pair<int, std::pair<int8_t, int8_t>>> trail;
    std::vector<int> held;
    Fault f;
    std::vector<bool> settable;
    std::vector<int> free;  // of them, those that bear on the fault: what drives anything it reaches
    std::vector<uint32_t> visited;
    uint32_t stamp = 0;
    std::vector<int> frontier;  // gates with a difference at an input
    std::vector<bool> inFrontier, seen;

    Podem(const Circuit& circuit, const std::vector<int>& d) : c(circuit), distance(d), good(c.nets.size(), -1), bad(c.nets.size(), -1), settable(c.nets.size(), false), visited(c.nets.size(), 0), inFrontier(c.gates.size(), false), seen(c.nets.size(), false) {
        for (const int n : c.inputs) settable[size_t(n)] = !c.held.count(n);
        for (const auto& r : c.registers) settable[size_t(r.q)] = true;
        for (const int o : c.outputs) seen[size_t(o)] = true;
        for (const auto& r : c.registers) seen[size_t(r.next)] = true;
        // constants, and what is held, are known from the start
        for (const Gate& g : c.gates)
            if (g.function->program.empty()) set(g.out, g.function->table[0], g.function->table[0], false);
        for (const auto& [n, v] : c.held) set(n, v, v, false);
    }
    // As the simulator reckons, so that what the search shows, the simulator sees
    static int8_t value(const Function& fn, const int8_t* in) {
        if (fn.program.empty()) return fn.table[0];
        int8_t made[64];
        const auto of = [&](int k) { return k == -1 ? int8_t(0) : k == -2 ? int8_t(1) : made[k]; };
        for (size_t k = 0; k < fn.program.size(); ++k) {
            const auto& p = fn.program[k];
            const int8_t l = of(p.low), h = of(p.high);
            made[k] = in[p.input] == 1 ? h : in[p.input] == 0 ? l : l == h ? l : int8_t(-1);
        }
        return made[fn.program.size() - 1];
    }
    std::pair<int8_t, int8_t> output(int g) const {
        const Gate& gate = c.gates[size_t(g)];
        int8_t a[16], b[16];
        for (size_t k = 0; k < gate.in.size(); ++k) {
            a[k] = good[size_t(gate.in[k])];
            b[k] = f.gate == g && f.input == int(k) ? int8_t(f.stuck) : bad[size_t(gate.in[k])];
        }
        return {value(*gate.function, a), f.gate < 0 && f.net == gate.out ? int8_t(f.stuck) : value(*gate.function, b)};
    }
    void set(int net, int8_t g, int8_t b, bool undo) {  // and all that follows
        std::vector<int> work;
        const auto one = [&](int n, int8_t x, int8_t y) {
            if (good[size_t(n)] == x && bad[size_t(n)] == y) return;
            if (undo) trail.push_back({n, {good[size_t(n)], bad[size_t(n)]}});
            good[size_t(n)] = x;
            bad[size_t(n)] = y;
            for (const int r : c.readers[size_t(n)]) work.push_back(r);
            if (x >= 0 && y >= 0 && x != y)
                for (const int r : c.readers[size_t(n)])
                    if (!inFrontier[size_t(r)]) inFrontier[size_t(r)] = true, frontier.push_back(r);
        };
        one(net, g, b);
        // ponytail: a gate may be looked at more than once in a wide cone; a queue by level is the upgrade for large ones
        for (size_t k = 0; k < work.size(); ++k) {
            const int r = work[k];
            if (c.gates[size_t(r)].function->program.empty()) continue;
            const auto [x, y] = output(r);
            one(c.gates[size_t(r)].out, x, y);
        }
    }
    void undo(size_t to) {
        while (trail.size() > to) {
            const auto& [n, v] = trail.back();
            good[size_t(n)] = v.first;
            bad[size_t(n)] = v.second;
            trail.pop_back();
        }
    }
    bool differs(int n) const { return good[size_t(n)] >= 0 && bad[size_t(n)] >= 0 && good[size_t(n)] != bad[size_t(n)]; }
    bool unsettled(int n) const { return good[size_t(n)] < 0 || bad[size_t(n)] < 0; }
    bool shown() const {
        for (const int o : c.outputs) if (differs(o)) return true;
        for (const auto& r : c.registers) if (differs(r.next)) return true;
        return false;
    }
    // a way of unsettled nets from this one to where it would be seen
    bool open(int n) {
        std::vector<int> stack{n};
        ++stamp;
        while (!stack.empty()) {
            const int at = stack.back();
            stack.pop_back();
            if (visited[size_t(at)] == stamp || !unsettled(at)) continue;
            visited[size_t(at)] = stamp;
            if (seen[size_t(at)]) return true;
            for (const int r : c.readers[size_t(at)]) stack.push_back(c.gates[size_t(r)].out);
        }
        return false;
    }
    // From a wish (this net at this value) back to an input to set
    std::pair<int, int8_t> trace(int n, int8_t want) {
        for (int guard = 0; guard < 100000; ++guard) {
            if (settable[size_t(n)]) return {n, want};
            const int g = c.driver[size_t(n)];
            if (g < 0) return {-1, 0};  // unknown for good: a memory's output
            const Gate& gate = c.gates[size_t(g)];
            int8_t in[16];
            for (size_t k = 0; k < gate.in.size(); ++k) in[k] = good[size_t(gate.in[k])];
            int best = -1;
            int8_t bestValue = 0;
            long bestScore = -1;
            for (size_t k = 0; k < gate.in.size(); ++k) {
                if (!unsettled(gate.in[k])) continue;
                const int d = c.driver[size_t(gate.in[k])];
                if (d < 0 && !settable[size_t(gate.in[k])]) continue;
                const int depth = d < 0 ? 0 : c.gates[size_t(d)].level;
                for (const int8_t v : {int8_t(0), int8_t(1)}) {
                    if (in[k] >= 0 && in[k] != v) continue;
                    const int8_t before = in[k];
                    in[k] = v;
                    const int8_t got = value(*gate.function, in);
                    in[k] = before;
                    if (got >= 0 && got != want) continue;
                    const long score = (got == want ? 1000000 : 0) + 10000 - depth;
                    if (score > bestScore) bestScore = score, best = int(k), bestValue = v;
                }
            }
            if (best < 0) return {-1, 0};
            n = gate.in[size_t(best)];
            want = bestValue;
        }
        return {-1, 0};
    }
    // The next input to set, or none: this way is closed
    std::pair<int, int8_t> next() {
        const int site = f.net;
        const int8_t needed = int8_t(!f.stuck);
        // where the wish leads nowhere but the way is not closed, any input not yet set: only trying them all proves there is no pattern
        const auto any = [&]() -> std::pair<int, int8_t> {
            for (const int n : free)
                if (good[size_t(n)] < 0) return {n, int8_t(0)};
            return {-1, 0};
        };
        if (good[size_t(site)] < 0) {
            const auto t = trace(site, needed);
            return t.first >= 0 ? t : any();
        }
        if (good[size_t(site)] != needed) return {-1, 0};
        // the difference is there: take it on through the gate nearest to an output
        int best = -1;
        const auto consider = [&](int g) {
            const int o = c.gates[size_t(g)].out;
            if (!unsettled(o) || (best >= 0 && distance[size_t(o)] >= distance[size_t(c.gates[size_t(best)].out)])) return;
            bool here = f.gate == g;
            for (const int n : c.gates[size_t(g)].in) here = here || differs(n);
            if (here && open(o)) best = g;
        };
        if (f.gate >= 0) consider(f.gate);
        for (const int g : frontier) consider(g);
        if (best < 0) return {-1, 0};
        const Gate& gate = c.gates[size_t(best)];
        int8_t a[16], b[16];
        for (size_t k = 0; k < gate.in.size(); ++k) {
            a[k] = good[size_t(gate.in[k])];
            b[k] = f.gate == best && f.input == int(k) ? int8_t(f.stuck) : bad[size_t(gate.in[k])];
        }
        std::pair<int, int8_t> fallback{-1, 0};
        for (size_t k = 0; k < gate.in.size(); ++k) {
            if (!unsettled(gate.in[k]) || (f.gate == best && f.input == int(k))) continue;
            for (const int8_t v : {int8_t(0), int8_t(1)}) {
                if (good[size_t(gate.in[k])] >= 0 && good[size_t(gate.in[k])] != v) continue;
                const int8_t oldA = a[k], oldB = b[k];
                a[k] = v;
                if (b[k] < 0) b[k] = v;
                const int8_t x = value(*gate.function, a), y = value(*gate.function, b);
                a[k] = oldA;
                b[k] = oldB;
                if (x >= 0 && y >= 0 && x == y) continue;  // it would stop here
                const auto t = trace(gate.in[k], v);
                if (t.first < 0) continue;
                if (x >= 0 && y >= 0) return t;
                if (fallback.first < 0) fallback = t;
            }
        }
        return fallback.first >= 0 ? fallback : any();
    }
    Fault::State solve(const Fault& fault, int backtracks, Pattern* pattern, const std::atomic<bool>* cancel) {
        f = fault;
        const size_t start = trail.size();
        free.clear();
        ++stamp;
        std::vector<int> ahead{f.gate < 0 ? f.net : c.gates[size_t(f.gate)].out}, behind{f.net};
        std::vector<bool> reached(c.gates.size(), false);
        for (size_t k = 0; k < ahead.size(); ++k)
            for (const int r : c.readers[size_t(ahead[k])])
                if (!reached[size_t(r)]) reached[size_t(r)] = true, ahead.push_back(c.gates[size_t(r)].out);
        if (f.gate >= 0) reached[size_t(f.gate)] = true;
        for (size_t g = 0; g < c.gates.size(); ++g)
            if (reached[g]) behind.insert(behind.end(), c.gates[g].in.begin(), c.gates[g].in.end());
        while (!behind.empty()) {
            const int n = behind.back();
            behind.pop_back();
            if (visited[size_t(n)] == stamp) continue;
            visited[size_t(n)] = stamp;
            if (settable[size_t(n)]) free.push_back(n);
            else if (const int d = c.driver[size_t(n)]; d >= 0) behind.insert(behind.end(), c.gates[size_t(d)].in.begin(), c.gates[size_t(d)].in.end());
        }
        for (const int g : frontier) inFrontier[size_t(g)] = false;
        frontier.clear();
        // the site, stuck in the faulty circuit from the start
        if (f.gate < 0) set(f.net, good[size_t(f.net)], int8_t(f.stuck), true);
        else {
            const auto [x, y] = output(f.gate);
            set(c.gates[size_t(f.gate)].out, x, y, true);
        }
        struct Decision { int net; int8_t value; bool both; size_t mark; };
        std::vector<Decision> decisions;
        Fault::State answer = Fault::aborted;
        for (int tries = 0; tries <= backtracks;) {
            if (cancel && *cancel) break;
            if (shown()) {
                answer = Fault::detected;
                break;
            }
            const auto [n, v] = next();
            if (n >= 0) {
                decisions.push_back({n, v, false, trail.size()});
                set(n, v, f.gate < 0 && f.net == n ? int8_t(f.stuck) : v, true);
                continue;
            }
            // closed: the last choice the other way
            ++tries;
            while (!decisions.empty() && decisions.back().both) undo(decisions.back().mark), decisions.pop_back();
            if (decisions.empty()) {
                answer = Fault::untestable;
                break;
            }
            Decision& d = decisions.back();
            undo(d.mark);
            d.both = true;
            d.value = !d.value;
            set(d.net, d.value, f.gate < 0 && f.net == d.net ? int8_t(f.stuck) : d.value, true);
        }
        if (answer == Fault::detected) {
            pattern->inputs.assign(c.inputs.size(), -1);
            pattern->state.assign(c.registers.size(), -1);
            for (size_t k = 0; k < c.inputs.size(); ++k) pattern->inputs[k] = good[size_t(c.inputs[k])];
            for (size_t k = 0; k < c.registers.size(); ++k) pattern->state[k] = good[size_t(c.registers[k].q)];
        }
        undo(start);
        return answer;
    }
};

// ── A fault as a question for a SAT solver: an and-inverter graph of the good circuit beside the faulty, each net on two rails (it is known to be 1;
// it is known to be 0) so that a memory's unknown outputs show nothing ──
struct Question {
    std::vector<std::pair<int, int>> ands;  // literals: 2 * node + inverted; node 0 is false
    std::map<std::pair<int, int>, int> known;
    int inputs = 0;
    int both(int a, int b) {
        if (a > b) std::swap(a, b);
        if (a == 0 || a == (b ^ 1)) return 0;
        if (a == 1 || a == b) return b;
        const auto [it, fresh] = known.emplace(std::pair{a, b}, 0);
        if (fresh) {
            ands.push_back({a, b});
            it->second = 2 * (inputs + int(ands.size()));
        }
        return it->second;
    }
    int either(int a, int b) { return both(a ^ 1, b ^ 1) ^ 1; }
    struct Rails { int one, zero; };
    Rails choose(Rails s, Rails h, Rails l) {
        const int one = either(both(s.one, h.one), both(s.zero, l.one));
        if (s.zero == (s.one ^ 1) && h.zero == (h.one ^ 1) && l.zero == (l.one ^ 1)) return {one, one ^ 1};
        return {either(one, both(h.one, l.one)), either(either(both(s.one, h.zero), both(s.zero, l.zero)), both(h.zero, l.zero))};
    }
    Rails gate(const Function& f, const Rails* in) {
        if (f.program.empty()) return f.table[0] ? Rails{1, 0} : Rails{0, 1};
        std::vector<Rails> made;
        const auto of = [&](int k) { return k == -1 ? Rails{0, 1} : k == -2 ? Rails{1, 0} : made[size_t(k)]; };
        for (const auto& p : f.program) made.push_back(choose(in[p.input], of(p.high), of(p.low)));
        return made.back();
    }
    std::string file(int output) const {
        std::string out = "aig " + std::to_string(size_t(inputs) + ands.size()) + " " + std::to_string(inputs) + " 0 1 " + std::to_string(ands.size()) + "\n" + std::to_string(output) + "\n";
        const auto number = [&](unsigned v) {
            for (; v >= 128; v >>= 7) out += char(v & 127 | 128);
            out += char(v);
        };
        for (size_t k = 0; k < ands.size(); ++k) {
            const unsigned lhs = unsigned(2 * (size_t(inputs) + k + 1)), hi = unsigned(ands[k].second), lo = unsigned(ands[k].first);
            number(lhs - hi);
            number(hi - lo);
        }
        return out;
    }
};

// What a fault bears on: the gates it reaches, and every net that drives one of them or it
struct Cone {
    std::vector<bool> reached, wanted;
    Cone(const Circuit& c, const Fault& f) : reached(c.gates.size(), false), wanted(c.nets.size(), false) {
        std::vector<int> ahead{f.gate < 0 ? f.net : c.gates[size_t(f.gate)].out}, behind{f.net};
        for (size_t k = 0; k < ahead.size(); ++k)
            for (const int r : c.readers[size_t(ahead[k])])
                if (!reached[size_t(r)]) reached[size_t(r)] = true, ahead.push_back(c.gates[size_t(r)].out);
        if (f.gate >= 0) reached[size_t(f.gate)] = true;
        for (size_t g = 0; g < c.gates.size(); ++g)
            if (reached[g]) behind.insert(behind.end(), c.gates[g].in.begin(), c.gates[g].in.end()), behind.push_back(c.gates[g].out);
        while (!behind.empty()) {
            const int n = behind.back();
            behind.pop_back();
            if (wanted[size_t(n)]) continue;
            wanted[size_t(n)] = true;
            if (const int d = c.driver[size_t(n)]; d >= 0) behind.insert(behind.end(), c.gates[size_t(d)].in.begin(), c.gates[size_t(d)].in.end());
        }
    }
};

// The question for one fault, and the nets its inputs stand for
std::string ask(const Circuit& c, const Fault& f, std::vector<int>* stands) {
    const Cone cone(c, f);
    const auto &reached = cone.reached, &wanted = cone.wanted;
    Question q;
    std::vector<Question::Rails> good(c.nets.size(), {0, 0}), bad;
    const auto free = [&](int n) {
        if (!wanted[size_t(n)]) return;
        stands->push_back(n);
        const int v = 2 * ++q.inputs;
        good[size_t(n)] = {v, v ^ 1};
    };
    for (const int n : c.inputs) {
        if (const auto it = c.held.find(n); it != c.held.end()) good[size_t(n)] = it->second ? Question::Rails{1, 0} : Question::Rails{0, 1};
        else free(n);
    }
    for (const auto& r : c.registers) free(r.q);
    Question::Rails in[16];
    for (const Gate& g : c.gates) {
        if (!wanted[size_t(g.out)]) continue;
        for (size_t k = 0; k < g.in.size(); ++k) in[k] = good[size_t(g.in[k])];
        good[size_t(g.out)] = q.gate(*g.function, in);
    }
    bad = good;
    const Question::Rails stuck = f.stuck ? Question::Rails{1, 0} : Question::Rails{0, 1};
    if (f.gate < 0) bad[size_t(f.net)] = stuck;
    for (size_t g = 0; g < c.gates.size(); ++g) {
        const Gate& gate = c.gates[g];
        if (!reached[g] || (f.gate < 0 && gate.out == f.net)) continue;
        for (size_t k = 0; k < gate.in.size(); ++k) in[k] = f.gate == int(g) && f.input == int(k) ? stuck : bad[size_t(gate.in[k])];
        bad[size_t(gate.out)] = q.gate(*gate.function, in);
    }
    int shown = 0;
    const auto see = [&](int n) {
        if (!wanted[size_t(n)]) return;
        const auto &a = good[size_t(n)], &b = bad[size_t(n)];
        shown = q.either(shown, q.either(q.both(a.one, b.zero), q.both(a.zero, b.one)));
    };
    for (const int o : c.outputs) see(o);
    for (const auto& r : c.registers) see(r.next);
    return q.file(shown);
}

std::vector<int> distances(const Circuit& c) {
    std::vector<int> d(c.nets.size(), 1 << 29);
    for (const int o : c.outputs) d[size_t(o)] = 0;
    for (const auto& r : c.registers) d[size_t(r.next)] = 0;
    for (size_t g = c.gates.size(); g-- > 0;)
        for (const int n : c.gates[g].in) d[size_t(n)] = std::min(d[size_t(n)], d[size_t(c.gates[g].out)] + 1);
    return d;
}

// Every still open fault against a block of patterns; hits[k]: which patterns were some fault's first
size_t sweep(const Circuit& c, Simulator& sim, std::vector<Fault>& faults, const std::vector<Pattern>& patterns, size_t from, size_t count, std::vector<bool>* hits) {
    sim.run(patterns, from, count);
    const uint64_t block = count == 64 ? ~0ull : (1ull << count) - 1;
    std::vector<size_t> open;
    for (size_t k = 0; k < faults.size(); ++k)
        if (faults[k].state == Fault::open) open.push_back(k);
    constexpr size_t kChunk = 256;
    const size_t chunks = (open.size() + kChunk - 1) / kChunk;
    std::vector<std::unique_ptr<Simulator::Scratch>> scratch(std::max(1u, std::thread::hardware_concurrency()));
    std::atomic<size_t> found{0};
    inParallel(chunks, [&](size_t chunk, size_t t) {
        if (!scratch[t]) scratch[t] = std::make_unique<Simulator::Scratch>(sim.scratch());
        for (size_t k = chunk * kChunk; k < std::min(open.size(), (chunk + 1) * kChunk); ++k) {
            Fault& f = faults[open[k]];
            if (const uint64_t d = sim.detects(f, *scratch[t], block)) {
                f.state = Fault::detected;
                f.pattern = int(from) + __builtin_ctzll(d);
                ++found;
            }
        }
    });
    if (hits)
        for (const size_t k : open)
            if (faults[k].state == Fault::detected) (*hits)[size_t(faults[k].pattern)] = true;
    (void)c;
    return found;
}

}  // namespace

bool behindMemory(const Circuit& c, const Fault& f) {
    if (c.unknown.empty()) return false;
    const Cone cone(c, f);
    if (std::any_of(c.unknown.begin(), c.unknown.end(), [&](int n) { return cone.wanted[size_t(n)]; })) return true;
    return std::any_of(c.swallowed.begin(), c.swallowed.end(), [&](int n) { return n == f.net || (c.driver[size_t(n)] >= 0 && cone.reached[size_t(c.driver[size_t(n)])]); });
}

void simulate(const Circuit& c, const std::vector<Pattern>& patterns, std::vector<Fault>& faults, const std::atomic<bool>* cancel) {
    Simulator sim(c);
    for (size_t from = 0; from < patterns.size() && !(cancel && *cancel); from += 64) sweep(c, sim, faults, patterns, from, std::min<size_t>(64, patterns.size() - from), nullptr);
}

void expect(const Circuit& c, Pattern& p) {
    Simulator sim(c);
    sim.run({p}, 0, 1);
    const auto of = [&](int n) { return int8_t(sim.good[size_t(n)].one & 1 ? 1 : sim.good[size_t(n)].zero & 1 ? 0 : -1); };
    p.outputs.clear();
    p.capture.clear();
    for (const int o : c.outputs) p.outputs.push_back(of(o));
    for (const auto& r : c.registers) p.capture.push_back(of(r.next));
}

Result generate(const Circuit& c, const Options& o) {
    Result out;
    out.faults = o.faults.empty() ? faultsOf(c) : o.faults;
    std::mt19937_64 random(o.seed);
    const auto stopped = [&] { return o.cancel && *o.cancel; };
    const auto say = [&](const std::string& what) { if (o.say) o.say(what); };
    const auto fill = [&](Pattern& p) {  // what a pattern leaves open, at random
        p.inputs.resize(c.inputs.size(), -1);
        p.state.resize(c.registers.size(), -1);
        for (size_t k = 0; k < c.inputs.size(); ++k) {
            if (const auto it = c.held.find(c.inputs[k]); it != c.held.end()) p.inputs[k] = it->second;
            else if (p.inputs[k] < 0) p.inputs[k] = c.inputs[k] == c.clock ? 0 : int8_t(random() & 1);
        }
        for (auto& s : p.state)
            if (s < 0) s = int8_t(random() & 1);
    };
    std::vector<Pattern> kept;
    Simulator sim(c);
    const auto use = [&](std::vector<Pattern>& block) {
        std::vector<bool> hits(block.size(), false);
        const size_t n = sweep(c, sim, out.faults, block, 0, block.size(), &hits);
        for (size_t k = 0; k < block.size(); ++k)
            if (hits[k]) kept.push_back(block[k]);
        return n;
    };
    const auto left = [&] { return size_t(std::count_if(out.faults.begin(), out.faults.end(), [](const Fault& f) { return f.state == Fault::open; })); };
    say(std::to_string(out.faults.size()) + " faults; random patterns");
    for (int b = 0; b < o.randomBlocks && !stopped(); ++b) {
        std::vector<Pattern> block(64);
        for (auto& p : block) fill(p);
        const size_t before = left();
        if (use(block) * 200 < before || !left()) break;  // under half a percent of what was left
    }
    say(std::to_string(kept.size()) + " random patterns kept, " + std::to_string(left()) + " faults left to search");
    // Each fault left, on its own; what one pattern finds is tried on the others before they are searched
    const std::vector<int> far = distances(c);
    std::vector<std::unique_ptr<Podem>> searchers(std::max(1u, std::thread::hardware_concurrency()));
    std::vector<size_t> todo;
    size_t searched = 0;
    std::vector<size_t> unsettled;
    while (!stopped()) {
        todo.clear();
        for (size_t k = 0; k < out.faults.size() && todo.size() < 64; ++k)
            if (out.faults[k].state == Fault::open) todo.push_back(k);
        if (todo.empty()) break;
        std::vector<Pattern> found(todo.size());
        std::vector<Fault::State> state(todo.size(), Fault::aborted);
        inParallel(todo.size(), [&](size_t k, size_t t) {
            if (!searchers[t]) searchers[t] = std::make_unique<Podem>(c, far);
            state[k] = searchers[t]->solve(out.faults[todo[k]], o.backtracks, &found[k], o.cancel);
        });
        if (stopped()) break;
        std::vector<Pattern> block;
        for (size_t k = 0; k < todo.size(); ++k) {
            if (state[k] != Fault::detected) {
                out.faults[todo[k]].state = state[k];
                continue;
            }
            fill(found[k]);
            block.push_back(found[k]);
        }
        if (!block.empty()) use(block);
        for (size_t k = 0; k < todo.size(); ++k)  // the simulator does not see what the search claims: neither is believed
            if (state[k] == Fault::detected && out.faults[todo[k]].state == Fault::open) throw std::logic_error("the pattern found for " + nameOf(c, out.faults[todo[k]]) + " does not show it in simulation");
        if ((searched += todo.size()) % 1024 < 64) say(std::to_string(left()) + " faults left");
    }
    // What the search gave up on goes to the solver, which finds a pattern or proves there is none
    while (o.solve && !stopped()) {
        todo.clear();
        for (size_t k = 0; k < out.faults.size() && todo.size() < 256; ++k)
            if (out.faults[k].state == Fault::aborted) todo.push_back(k);
        if (todo.empty()) break;
        say(std::to_string(std::count_if(out.faults.begin(), out.faults.end(), [](const Fault& f) { return f.state == Fault::aborted; })) + " hard faults left for the solver");
        std::vector<std::string> problems(todo.size());
        std::vector<std::vector<int>> stands(todo.size());
        inParallel(todo.size(), [&](size_t k, size_t) { problems[k] = ask(c, out.faults[todo[k]], &stands[k]); });
        const std::vector<Options::Answer> answers = o.solve(problems);
        if (stopped()) break;
        for (auto& f : out.faults)
            if (f.state == Fault::aborted) f.state = Fault::open;  // what one pattern shows is tried on all of them
        std::vector<Pattern> block;
        std::vector<size_t> claimed;
        for (size_t k = 0; k < todo.size(); ++k) {
            Fault& f = out.faults[todo[k]];
            if (answers[k].state == Options::Answer::no) f.state = Fault::untestable;
            if (answers[k].state == Options::Answer::open) unsettled.push_back(todo[k]);
            if (answers[k].state != Options::Answer::yes) continue;
            Pattern p;
            p.inputs.assign(c.inputs.size(), -1);
            p.state.assign(c.registers.size(), -1);
            for (size_t i = 0; i < stands[k].size(); ++i) {
                const int n = stands[k][i];
                if (const auto in = std::find(c.inputs.begin(), c.inputs.end(), n); in != c.inputs.end()) p.inputs[size_t(in - c.inputs.begin())] = answers[k].inputs[i];
                for (size_t r = 0; r < c.registers.size(); ++r)
                    if (c.registers[r].q == n) p.state[r] = answers[k].inputs[i];
            }
            fill(p);
            block.push_back(p);
            claimed.push_back(todo[k]);
        }
        for (size_t from = 0; from < block.size(); from += 64) {
            std::vector<Pattern> part(block.begin() + long(from), block.begin() + long(std::min(block.size(), from + 64)));
            use(part);
        }
        for (const size_t k : claimed)
            if (out.faults[k].state != Fault::detected) throw std::logic_error("the solver's pattern for " + nameOf(c, out.faults[k]) + " does not show it in simulation");
        for (auto& f : out.faults)
            if (f.state == Fault::open) f.state = Fault::aborted;
        for (const size_t k : unsettled)
            if (out.faults[k].state == Fault::aborted) out.faults[k].state = Fault::open;  // asked once: not again
    }
    for (auto& f : out.faults)
        if (f.state == Fault::open) f.state = Fault::aborted;
    // What only the clock, scan enable, reset or scan data path carries, and no capture can show: a chain that does not shift shows it
    for (auto& f : out.faults) {
        if (f.state != Fault::untestable && f.state != Fault::aborted) continue;
        if (f.gate >= 0 && (c.gates[size_t(f.gate)].pin == "slow" || c.gates[size_t(f.gate)].pin == "bridge")) continue;  // the chains shift too slowly to tell, or need not tell a short
        const int d = f.gate < 0 ? c.driver[size_t(f.net)] : -1;
        const bool port = f.net == c.scanEnable || (c.held.count(f.net) > 0) || std::any_of(c.chains.begin(), c.chains.end(), [&](const auto& k) { return k.in == f.net; });
        bool pin = false;  // a register's own scan or reset pin
        if (f.gate >= 0 && c.gates[size_t(f.gate)].pin == "next") {
            const auto r = std::find_if(c.registers.begin(), c.registers.end(), [&](const Register& x) { return x.next == c.gates[size_t(f.gate)].out; });
            const int from = c.driver[size_t(f.net)];
            pin = r->scanIn == f.net || f.net == c.scanEnable || c.held.count(f.net) || (from >= 0 && c.shiftPath[size_t(from)]);
        }
        const bool shift = (d >= 0 && c.shiftPath[size_t(d)]) || port || pin || (f.gate >= 0 && c.shiftPath[size_t(f.gate)]);
        if (!shift) continue;
        f.state = Fault::chain;
    }
    // Fewer patterns: the late ones, made for hard faults, show many easy ones too, so from the last to the first only those that add something stay
    say("compacting " + std::to_string(kept.size()) + " patterns");
    std::reverse(kept.begin(), kept.end());
    std::vector<Fault> again = out.faults;
    for (auto& f : again)
        if (f.state == Fault::detected) f.state = Fault::open;
        else if (f.state == Fault::open) f.state = Fault::aborted;
    std::vector<bool> hits(kept.size(), false);
    for (size_t from = 0; from < kept.size() && !stopped(); from += 64) sweep(c, sim, again, kept, from, std::min<size_t>(64, kept.size() - from), &hits);
    for (size_t k = 0; k < kept.size(); ++k)
        if (hits[k]) out.patterns.push_back(kept[k]);
    for (auto& f : out.faults)
        if (f.state == Fault::detected) f.state = Fault::open;
    simulate(c, out.patterns, out.faults, o.cancel);
    for (auto& p : out.patterns) expect(c, p);
    return out;
}

Bench testbench(const Circuit& c, const std::vector<Pattern>& patterns, const std::string& top, const Fault* fault, double periodNs) {
    const bool fast = periodNs > 0;
    const size_t R = c.registers.size(), I = c.inputs.size(), O = c.outputs.size();
    size_t longest = 0;
    for (const auto& ch : c.chains) longest = std::max(longest, ch.registers.size());
    Bench out;
    // One line a pattern: state, inputs, outputs, capture, each with its last member first (a Verilog vector's highest bit)
    std::ostringstream m;
    const auto bits = [&](const std::vector<int8_t>& v) {
        for (size_t k = v.size(); k-- > 0;) m << (v[k] < 0 ? 'x' : char('0' + v[k]));
    };
    for (const Pattern& p : patterns) bits(p.state), bits(p.inputs), bits(p.outputs), bits(p.capture), m << "\n";
    out.patterns = m.str();
    const auto vector = [](size_t n, const std::function<char(size_t)>& of) {
        std::string s = std::to_string(n) + "'b";
        for (size_t k = n; k-- > 0;) s += of(k);
        return s;
    };
    // where each register is, and how many times what is shifted is inverted on the way in and on the way out
    std::vector<bool> in(R), away(R);
    for (const auto& ch : c.chains)
        for (size_t k = 0; k < ch.registers.size(); ++k) in[size_t(ch.registers[k])] = ch.inverted[k], away[size_t(ch.registers[k])] = ch.inverted.back() != ch.inverted[k] != ch.outInverted;
    std::ostringstream v;
    v << "`timescale 1ns/1ps\n// Scan patterns for " << top << ", by OpenVLSI: " << patterns.size() << " patterns, " << R << " registers in " << c.chains.size() << " chain" << (c.chains.size() == 1 ? "" : "s")
      << "\nmodule openvlsi_patterns;\n  reg [" << I - 1 << ":0] in;\n  reg clock;\n  wire [" << O - 1 << ":0] out;\n  " << top << " dut (";
    const auto connect = [&](size_t n, const std::function<std::string(size_t)>& name, const std::function<std::string(size_t)>& at) {
        // a bus's bits as one port, highest index first
        std::vector<std::pair<std::string, std::map<int, std::string>>> ports;
        for (size_t k = 0; k < n; ++k) {
            const std::string full = name(k);
            const size_t b = full.rfind('[');
            const std::string port = full.substr(0, b);
            auto p = std::find_if(ports.begin(), ports.end(), [&](const auto& x) { return x.first == port; });
            if (p == ports.end()) p = ports.insert(ports.end(), {port, {}});
            p->second[b == std::string::npos ? 0 : std::atoi(full.c_str() + b + 1)] = at(k);
        }
        std::string text;
        for (const auto& [port, of] : ports) {
            text += (text.empty() ? "" : ", ") + std::string(".") + port + "({";
            for (auto it = of.rbegin(); it != of.rend(); ++it) text += (it == of.rbegin() ? "" : ", ") + it->second;
            text += "})";
        }
        return text;
    };
    v << connect(I, [&](size_t k) { return c.inputName.at(c.inputs[k]); }, [&](size_t k) { return c.inputs[k] == c.clock ? std::string("clock") : "in[" + std::to_string(k) + "]"; }) << ",\n    "
      << connect(O, [&](size_t k) { return c.outputName.at(int(k)); }, [&](size_t k) { return "out[" + std::to_string(k) + "]"; }) << ");\n";
    const auto indexOf = [&](int net) { return size_t(std::find(c.inputs.begin(), c.inputs.end(), net) - c.inputs.begin()); };
    const size_t enable = indexOf(c.scanEnable);
    v << "  localparam N = " << patterns.size() << ", R = " << R << ", I = " << I << ", O = " << O << ", LONGEST = " << longest << ";\n"
      << "  localparam [R-1:0] IN = " << vector(R, [&](size_t k) { return in[k] ? '1' : '0'; }) << ", OUT = " << vector(R, [&](size_t k) { return away[k] ? '1' : '0'; }) << ";\n"
      << "  reg [2*R+I+O-1:0] pattern [0:N];\n  reg [R-1:0] state, capture, was;\n  reg [I-1:0] inputs;\n  reg [O-1:0] outputs;\n  integer n, t, k, bad = 0;\n"
      << "  localparam IDLE = 1'b" << (c.registers[0].clockRises ? 0 : 1) << ";\n"
      << "  task wrong(input integer at, input [8*24:1] what); begin bad = bad + 1; " << (fault ? "$display(\"FAIL at once\"); $finish; " : "") << "if (bad <= 10) $display(\"mismatch: %0s %0d, pattern %0d\", what, at, n); end endtask\n"
      << "  task pulse; begin #5 clock = !IDLE; #5 clock = IDLE; end endtask\n";
    const auto inside = [&](int n) {  // a net by its name in the netlist
        const std::string net = c.nets[size_t(n)];
        const size_t b = net.rfind('[');
        const bool bus = b != std::string::npos && (c.inputName.count(n) || std::any_of(c.outputs.begin(), c.outputs.end(), [&](int o) { return o == n; }));
        return "dut." + (bus ? net : "\\" + net + " ");
    };
    const std::string faulty = fault ? inside(fault->net) : "", level = fault ? std::string(" = 1'b") + (fault->stuck ? "1" : "0") : "";
    const bool bridge = fault && fault->other >= 0;
    if (fast) {  // launch and capture a clock period apart: a fault holds its net at the old value over the second, when that is what it is slow to leave
        v << "  localparam real PERIOD = " << periodNs << ";  // ns, from launch to capture\n  reg old;\n  task at_speed; begin\n    #5 ";
        if (fault) v << "old = " << faulty << "; if (old === 1'b" << fault->stuck << ") force " << faulty << " = 1'b" << fault->stuck << ";\n    ";
        v << "clock = !IDLE; #(PERIOD / 2) clock = IDLE; #(PERIOD / 2) clock = !IDLE; #5 clock = IDLE;\n" << (fault ? "    release " + faulty + ";\n" : "") << "  end endtask\n";
    }
    v
      << "  // in goes state, out comes what the registers held: checked against was where that is known\n  task shift; begin\n    in[" << enable << "] = 1'b" << c.scanEnableHigh << ";\n    for (t = 0; t < LONGEST; t = t + 1) begin\n";
    for (const auto& ch : c.chains) {
        const size_t L = ch.registers.size(), pin = indexOf(ch.in);
        // registers of the chain by place, in a small function of the step
        v << "      case (t)\n";
        for (size_t s = 0; s < longest; ++s) {
            v << "        " << s << ": begin ";
            if (longest - 1 - s < L) v << "in[" << pin << "] = state[" << ch.registers[longest - 1 - s] << "] ^ IN[" << ch.registers[longest - 1 - s] << "]; ";
            if (s < L) {
                const int r = ch.registers[L - 1 - s];
                v << "#4 if (was[" << r << "] !== 1'bx && out[" << ch.out << "] !== (was[" << r << "] ^ OUT[" << r << "])) wrong(" << r << ", \"register\"); ";
            }
            v << "end\n";
        }
        v << "      endcase\n";
    }
    v << "      pulse;\n    end\n    in[" << enable << "] = 1'b" << !c.scanEnableHigh << ";\n  end endtask\n  initial begin\n    $readmemb(\"patterns.mem\", pattern, 0, N - 1);\n    n = -1; clock = IDLE; in = 0; was = {R{1'bx}};\n";
    if (fault && !fast && !bridge) v << "    force " << faulty << " = 1'b" << fault->stuck << ";\n";
    for (const auto& [net, level] : c.held) v << "    in[" << indexOf(net) << "] = 1'b" << level << ";\n";
    v << "    // the chains alone: what goes in comes out\n    for (k = 0; k < R; k = k + 1) state[k] = (k / 2) % 2;\n    shift;\n    was = state; state = ~state;\n    shift;\n";
    std::string resets, after;
    for (const auto& [net, level] : c.held)
        if (net != c.scanEnable) resets += "in[" + std::to_string(indexOf(net)) + "] = 1'b" + std::to_string(!level) + "; ", after += "in[" + std::to_string(indexOf(net)) + "] = 1'b" + std::to_string(level) + "; ";
    if (!resets.empty())
        v << "    // the resets: every register they set or clear, from the other value\n    was = state; state = " << vector(R, [&](size_t k) { return c.registers[k].resetsTo == 1 ? '0' : '1'; }) << ";\n    shift;\n    #5 " << resets << "#5 " << after
          << "\n    was = " << vector(R, [&](size_t k) { return c.registers[k].resetsTo < 0 ? '1' : char('0' + c.registers[k].resetsTo); }) << ";\n    state = 0;\n    shift;\n";
    v << "    was = {R{1'bx}};\n    for (n = 0; n < N; n = n + 1) begin\n      {state, inputs, outputs, capture} = pattern[n];\n      shift;\n      in = inputs;\n      #4 " << (bridge ? "if (" + inside(fault->other) + " ===" + level.substr(2) + ") force " + faulty + level + ";\n      #4 " : std::string()) << "for (k = 0; k < O; k = k + 1) if (outputs[k] !== 1'bx && out[k] !== outputs[k]) wrong(k, \"output\");\n"
      << "      " << (fast ? "at_speed" : bridge ? "#5 clock = !IDLE; #1 release " + faulty + "; #4 clock = IDLE" : std::string("pulse")) << ";\n      was = capture;\n    end\n    state = 0;\n    shift;\n    if (bad == 0) $display(\"PASS %0d patterns\", N); else $display(\"FAIL %0d mismatches\", bad);\n    $finish;\n  end\nendmodule\n";
    out.verilog = v.str();
    return out;
}

std::string stil(const Circuit& c, const std::vector<Pattern>& patterns, const std::string& top, double periodNs) {
    size_t longest = 0;
    for (const auto& ch : c.chains) longest = std::max(longest, ch.registers.size());
    std::vector<size_t> pins;  // the inputs but the clock
    for (size_t k = 0; k < c.inputs.size(); ++k)
        if (c.inputs[k] != c.clock) pins.push_back(k);
    const auto quoted = [](const std::string& name) { return "\"" + name + "\""; };
    const auto input = [&](int net) { return quoted(c.inputName.at(net)); };
    const auto output = [&](int k) { return quoted(c.outputName.at(k)); };
    const auto expected = [](int8_t v) { return v < 0 ? 'X' : v ? 'H' : 'L'; };
    const std::string clock = input(c.clock), enable = input(c.scanEnable), idle = c.registers[0].clockRises ? "0" : "1", unseen(c.outputs.size(), 'X');
    std::ostringstream o;
    o << "STIL 1.0;\nHeader {\n  Title \"Scan patterns for " << top << "\";\n  Source \"OpenVLSI\";\n}\nSignals {\n";
    for (const int n : c.inputs) {
        const bool scan = std::any_of(c.chains.begin(), c.chains.end(), [&](const auto& ch) { return ch.in == n; });
        o << "  " << input(n) << " In" << (scan ? " { ScanIn; }\n" : ";\n");
    }
    for (size_t k = 0; k < c.outputs.size(); ++k) {
        const bool scan = std::any_of(c.chains.begin(), c.chains.end(), [&](const auto& ch) { return ch.out == int(k); });
        o << "  " << output(int(k)) << " Out" << (scan ? " { ScanOut; }\n" : ";\n");
    }
    o << "}\nSignalGroups {\n  \"_pi\" = '";
    for (size_t k = 0; k < pins.size(); ++k) o << (k ? " + " : "") << input(c.inputs[pins[k]]);
    o << "';\n  \"_po\" = '";
    for (size_t k = 0; k < c.outputs.size(); ++k) o << (k ? " + " : "") << output(int(k));
    o << "';\n}\nTiming {\n";
    // inputs change at the start of a cycle, outputs are looked at before the clock's edge
    const auto table = [&](const char* name, double period, double look, double lead, double trail) {
        const char *off = c.registers[0].clockRises ? "D" : "U", *on = c.registers[0].clockRises ? "U" : "D";
        o << "  WaveformTable \"" << name << "\" {\n    Period '" << period << "ns';\n    Waveforms {\n      \"_pi\" { 01 { '0ns' D/U; } }\n      " << clock << " { 01 { '0ns' D/U; } P { '0ns' " << off << "; '" << lead << "ns' " << on << "; '" << trail << "ns' " << off
          << "; } }\n      \"_po\" { LHX { '0ns' X; '" << look << "ns' L/H/X; } }\n    }\n  }\n";
    };
    table("scan", 100, 40, 50, 75);
    if (periodNs > 0) table("at_speed", periodNs, periodNs / 8, periodNs / 4, periodNs * 3 / 4);
    o << "}\nScanStructures {\n";
    for (size_t k = 0; k < c.chains.size(); ++k) {
        const auto& ch = c.chains[k];
        o << "  ScanChain \"chain" << k << "\" {\n    ScanLength " << ch.registers.size() << ";\n    ScanIn " << input(ch.in) << ";\n    ScanOut " << output(ch.out) << ";\n    ScanMasterClock " << clock << ";\n    ScanCells";
        bool was = false;  // a ! where what is shifted is inverted on the way
        for (size_t r = 0; r < ch.registers.size(); ++r) {
            o << "\n     " << (ch.inverted[r] != was ? " !" : "") << " " << quoted(c.registers[size_t(ch.registers[r])].instance);
            was = ch.inverted[r];
        }
        o << (ch.outInverted ? "\n      !" : "") << ";\n  }\n";
    }
    o << "}\nPatternBurst \"test\" { PatList { \"patterns\"; } }\nPatternExec { PatternBurst \"test\"; }\nProcedures {\n  \"load_unload\" {\n    W \"scan\";\n    V { " << enable << " = " << c.scanEnableHigh << "; " << clock << " = " << idle << "; \"_po\" = " << unseen
      << "; }\n    Shift { V { " << clock << " = P;";
    for (const auto& ch : c.chains) o << " " << input(ch.in) << " = #; " << output(ch.out) << " = #;";
    o << " } }\n  }\n}\nPattern \"patterns\" {\n  W \"scan\";\n";

    std::vector<int8_t> quiet(c.inputs.size(), 0);  // the inputs while only the chains and resets are tested
    for (size_t k = 0; k < c.inputs.size(); ++k)
        if (const auto it = c.held.find(c.inputs[k]); it != c.held.end()) quiet[k] = it->second;
    const auto vector = [&](const std::vector<int8_t>& in, const std::string& out, const std::string& tick) {
        o << "  V { \"_pi\" = ";
        for (const size_t k : pins) o << char('0' + in[k]);
        o << "; \"_po\" = " << out << "; " << clock << " = " << tick << "; }\n";
    };
    const size_t R = c.registers.size();
    std::vector<int8_t> held(R, -1);  // what the registers hold now, as far as it is known: what the next load finds
    const auto load = [&](const std::vector<int8_t>& state) {
        o << "  Call \"load_unload\" {";
        for (const auto& ch : c.chains) {
            const size_t L = ch.registers.size();
            std::string in(longest - L, '0'), out;  // the last register's first, both ways
            for (size_t k = L; k-- > 0;) {
                const size_t r = size_t(ch.registers[k]);
                in += char('0' + (state[r] ^ int(ch.inverted[k])));
                const bool away = ch.inverted.back() != ch.inverted[k] != ch.outInverted;
                out += expected(held[r] < 0 ? held[r] : int8_t(held[r] ^ int(away)));
            }
            o << " " << input(ch.in) << " = " << in << "; " << output(ch.out) << " = " << out << std::string(longest - L, 'X') << ";";
        }
        o << " }\n";
        held = state;
    };
    const auto each = [&](const std::function<int(size_t)>& of) {
        std::vector<int8_t> v(R);
        for (size_t k = 0; k < R; ++k) v[k] = int8_t(of(k));
        return v;
    };
    vector(quiet, unseen, idle);
    o << "  Ann {* the chains alone: what goes in comes out *}\n";
    load(each([](size_t k) { return int(k / 2 % 2); }));
    load(each([](size_t k) { return int(1 - k / 2 % 2); }));
    std::vector<int8_t> reset = quiet;
    for (size_t k = 0; k < c.inputs.size(); ++k)
        if (c.held.count(c.inputs[k]) && c.inputs[k] != c.scanEnable) reset[k] = !reset[k];
    if (reset != quiet) {
        o << "  Ann {* the resets: every register they set or clear, from the other value *}\n";
        load(each([&](size_t k) { return c.registers[k].resetsTo == 1 ? 0 : 1; }));
        vector(quiet, unseen, idle);
        vector(reset, unseen, idle);
        vector(quiet, unseen, idle);
        held = each([&](size_t k) { return c.registers[k].resetsTo < 0 ? 1 : c.registers[k].resetsTo; });
    }
    for (size_t n = 0; n < patterns.size(); ++n) {
        const Pattern& p = patterns[n];
        o << "  Ann {* pattern " << n << " *}\n";
        load(p.state);
        std::string out;
        for (const int8_t v : p.outputs) out += expected(v);
        if (periodNs > 0) {
            vector(p.inputs, out, idle);
            o << "  W \"at_speed\";\n  V { " << clock << " = P; \"_po\" = " << unseen << "; }\n  V { " << clock << " = P; }\n  W \"scan\";\n";
        } else {
            vector(p.inputs, out, "P");
        }
        held = p.capture;
    }
    o << "  Ann {* what the last one captured *}\n";
    load(std::vector<int8_t>(R, 0));
    o << "}\n";
    return o.str();
}

}  // namespace dft
