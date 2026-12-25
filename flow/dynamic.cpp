#include "flow/dynamic.h"

#include "flow/liberty.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace flow {

namespace {
struct Grid {
    std::string elements;                                      // its resistors and sources, nodes and names prefixed
    std::map<std::string, std::vector<std::string>> sinks;     // instance -> nodes, prefixed
    long nodes = 0, resistors = 0, read = 0;
};
// The grid without the nodes nothing stands on, exactly: a dead end carries no current, a node between two resistors is their sum, and one of three is a triangle.
// `stands`: whether a cell draws from it or puts capacitance on it.
Grid readGrid(const std::string& file, const std::string& prefix, const std::function<bool(const std::string&)>& stands) {
    std::ifstream in(file);
    if (!in) throw std::runtime_error("OpenROAD wrote no grid: " + file);
    Grid g;
    std::unordered_map<std::string, int> index;
    std::vector<std::string> names;
    std::vector<std::vector<std::pair<int, double>>> to;  // conductances
    std::vector<char> kept;
    const auto node = [&](const std::string& n) {
        const auto [it, fresh] = index.try_emplace(n, (int)names.size());
        if (fresh) names.push_back(n), to.emplace_back(), kept.push_back(0);
        return it->second;
    };
    const auto half = [&](int a, int b, double s) {
        for (auto& [other, have] : to[(size_t)a]) if (other == b) { have += s; return; }
        to[(size_t)a].push_back({b, s});
    };
    const auto join = [&](int a, int b, double s) { if (a != b) half(a, b, s), half(b, a, s); };
    std::ostringstream sources;
    std::string sink;
    for (std::string line; std::getline(in, line);) {
        static const std::string label = "* Sink for ";
        if (line.rfind(label, 0) == 0) {
            const size_t slash = line.rfind('/');
            sink = line.substr(label.size(), slash == std::string::npos ? std::string::npos : slash - label.size());
            sink.erase(std::remove(sink.begin(), sink.end(), '\\'), sink.end());
            continue;
        }
        if (line.empty()) continue;
        std::istringstream words(line);
        std::string name, a, b, value, last;
        if (line[0] == 'R' && words >> name >> a >> b >> value) {
            if (const size_t eq = value.find('='); eq != std::string::npos) value = value.substr(eq + 1);
            join(node(a), node(b), 1 / std::max(std::atof(value.c_str()), 1e-6));
        } else if (line[0] == 'V' && words >> name >> a >> b) {
            while (words >> value) last = value;
            kept[(size_t)node(a)] = 1;
            sources << name << prefix << " " << prefix << a << " 0 " << last << "\n";
        } else if (line[0] == 'I' && words >> name >> a >> b) {
            const std::string at = a == "0" ? b : a;
            if (sink.empty()) throw std::runtime_error("the grid has a sink with no name: " + line);
            g.sinks[sink].push_back(prefix + at);
            if (stands(sink)) kept[(size_t)node(at)] = 1;
        }
    }
    if (names.empty() || g.sinks.empty()) throw std::runtime_error("the grid has no wires or feeds nothing: " + file);
    g.read = (long)names.size();
    std::vector<char> gone(names.size(), 0);
    std::vector<int> next;
    for (size_t k = 0; k < names.size(); ++k) if (!kept[k] && to[k].size() <= 3) next.push_back((int)k);
    while (!next.empty()) {
        const int n = next.back();
        next.pop_back();
        if (gone[(size_t)n] || to[(size_t)n].size() > 3) continue;
        const auto around = std::move(to[(size_t)n]);
        gone[(size_t)n] = 1;
        double sum = 0;
        for (const auto& [m, s] : around) {
            sum += s;
            auto& back = to[(size_t)m];
            back.erase(std::remove_if(back.begin(), back.end(), [&](const auto& x) { return x.first == n; }), back.end());
        }
        for (size_t x = 0; x < around.size(); ++x)
            for (size_t y = x + 1; y < around.size(); ++y) join(around[x].first, around[y].first, around[x].second * around[y].second / sum);
        for (const auto& [m, s] : around) if (!kept[(size_t)m] && to[(size_t)m].size() <= 3) next.push_back(m);
    }
    std::ostringstream out;
    out.precision(9);
    for (size_t k = 0; k < names.size(); ++k) {
        if (gone[k]) continue;
        ++g.nodes;
        for (const auto& [m, s] : to[k]) if ((size_t)m > k) out << "R" << g.resistors++ << prefix << " " << prefix << names[k] << " " << prefix << names[(size_t)m] << " " << 1 / s << "\n";
    }
    g.elements = out.str() + sources.str();
    return g;
}

struct Event { double at; bool rising; };  // s

// the changes of a net, a bit of a bus when the recording has it as one
std::vector<Event> eventsOf(const Vcd& v, const std::map<std::string, const VcdSignal*>& signals, const std::string& scope, const std::string& net) {
    const VcdSignal* s = nullptr;
    size_t bit = 0;
    if (const auto it = signals.find(scope + "." + net); it != signals.end()) s = it->second;
    else if (const size_t open = net.rfind('['); open != std::string::npos && net.back() == ']') {
        const auto bus = signals.find(scope + "." + net.substr(0, open));
        if (bus != signals.end()) s = bus->second, bit = (size_t)std::atoi(net.c_str() + open + 1);
    }
    std::vector<Event> out;
    if (!s) return out;
    const auto changes = v.changes.find(s->code);
    if (changes == v.changes.end()) return out;
    char last = 'x';
    for (const auto& c : changes->second) {
        // a value is as long as it needs to be: zeros in front are left out
        const char now = bit < c.value.size() ? c.value[c.value.size() - 1 - bit] : (c.value.empty() || c.value[0] == '1' ? '0' : c.value[0]);
        if ((now == '0' || now == '1') && (last == '0' || last == '1') && now != last) out.push_back({(double)c.time * v.secondsPerUnit, now == '1'});
        last = now;
    }
    return out;
}

// Whether a net starts at 1: its first known value
bool startsHigh(const std::vector<Event>& events) { return !events.empty() && !events.front().rising; }

// a triangular pulse's charge up to t, of the whole 1, centred at `at` and w wide
double pulse(double t, double at, double w) {
    const double u = (t - at) / w + 0.5;  // 0 .. 1 across it
    return u <= 0 ? 0 : u >= 1 ? 1 : u < 0.5 ? 2 * u * u : 1 - 2 * (1 - u) * (1 - u);
}

// The energy of one event, of the arcs its pin has: that whose state holds and, for an output, whose input it was; else what they are on average
double priced(const std::vector<CellEnergy::Arc>& arcs, bool rising, bool output, const std::string& cause, const std::map<std::string, bool>& state, double slew, double load) {
    const auto holds = [&](const CellEnergy::Arc& a) {
        try {
            return logic(a.when, state);
        } catch (const std::out_of_range&) {  // a pin nothing is connected to
            return false;
        }
    };
    const auto of = [&](const CellEnergy::Arc& a) { return (rising ? a.rise : a.fall).at(slew, load); };
    const auto caused = [&](const CellEnergy::Arc& a) { return !output || (" " + a.related + " ").find(" " + cause + " ") != std::string::npos; };
    for (const bool any : {false, true})  // from another input's arc when its own has none
        for (const bool stated : {true, false})
            for (const auto& a : arcs) if ((any || caused(a)) && a.when.empty() != stated && (!stated || holds(a))) return of(a);
    if (!output || arcs.empty()) return 0;
    double sum = 0;
    for (const auto& a : arcs) sum += of(a);
    return sum / (double)arcs.size();
}
}  // namespace

double CellEnergy::Table::at(double slew, double load) const {
    if (values.empty()) return 0;
    if (values.size() != std::max<size_t>(1, slews.size()) * std::max<size_t>(1, loads.size())) return values.front();
    const auto place = [](const std::vector<double>& axis, double x) {  // the interval, and how far along: no further than the table goes
        if (axis.size() < 2) return std::pair<size_t, double>{0, 0.0};
        const size_t i = std::clamp<size_t>(size_t(std::upper_bound(axis.begin(), axis.end(), x) - axis.begin()), 1, axis.size() - 1) - 1;
        return std::pair<size_t, double>{i, std::clamp((x - axis[i]) / (axis[i + 1] - axis[i]), 0.0, 1.0)};
    };
    const auto [i, f] = place(slews, slew);
    const auto [j, g] = place(loads, load);
    const size_t n = std::max<size_t>(1, loads.size()), right = loads.size() > 1 ? 1 : 0, down = slews.size() > 1 ? n : 0, at = i * n + j;
    return (1 - f) * ((1 - g) * values[at] + g * values[at + right]) + f * ((1 - g) * values[at + down] + g * values[at + down + right]);
}

std::map<std::string, std::shared_ptr<const CellEnergy>> readEnergies(const std::vector<std::string>& liberty, const std::set<std::string>& kinds) {
    std::map<std::string, std::shared_ptr<const CellEnergy>> out;
    for (const auto& file : liberty) {
        const std::string text = libertyText(file);
        std::map<std::string, LibGroup> templates;
        double ns = 1, farads = 1e-12, volts = 1;
        const std::string head = text.substr(0, 20000);
        std::smatch m;
        if (std::regex_search(head, m, std::regex(R"(capacitive_load_unit\s*\(\s*([\d.]+)\s*,\s*"?([pf])f)", std::regex::icase))) farads = std::atof(m[1].str().c_str()) * (std::tolower((unsigned char)m[2].str()[0]) == 'p' ? 1e-12 : 1e-15);
        if (std::regex_search(head, m, std::regex(R"(time_unit\s*:\s*"?([\d.]+)\s*(ps|ns))"))) ns = std::atof(m[1].str().c_str()) * (m[2] == "ps" ? 1e-3 : 1);
        if (std::regex_search(head, m, std::regex(R"(voltage_unit\s*:\s*"?([\d.]+)\s*(mV|V))"))) volts = std::atof(m[1].str().c_str()) * (m[2] == "mV" ? 1e-3 : 1);
        const auto each = [&](const std::string& word, const std::function<void(size_t, const std::string&)>& found) {  // word ( name )
            for (size_t at = 0; (at = text.find(word, at)) != std::string::npos; at += word.size()) {
                if (at && (std::isalnum((unsigned char)text[at - 1]) || text[at - 1] == '_')) continue;
                const size_t open = text.find_first_not_of(" \t", at + word.size()), close = open == std::string::npos ? open : text.find(')', open);
                if (close == std::string::npos || text[open] != '(' || close - open > 200) continue;
                std::string name = text.substr(open + 1, close - open - 1);
                name.erase(std::remove_if(name.begin(), name.end(), [](char ch) { return ch == '"' || std::isspace((unsigned char)ch); }), name.end());
                found(at, name);
            }
        };
        each("power_lut_template", [&](size_t at, const std::string& name) { templates[name] = LibReader{text, at}.group(); });
        const auto table = [&](const LibGroup& g) {
            CellEnergy::Table t;
            const auto shape = templates.find(g.arg);
            const auto text_ = [&](const char* key) {
                if (const auto it = g.complex.find(key); it != g.complex.end()) return it->second;
                if (shape != templates.end()) if (const auto it = shape->second.complex.find(key); it != shape->second.complex.end()) return it->second;
                return std::string();
            };
            const auto axis = [&](const char* key, const char* fallback) {
                if (shape != templates.end()) if (const auto it = shape->second.attrs.find(key); it != shape->second.attrs.end()) return it->second;
                return std::string(fallback);
            };
            std::vector<double> first = numbers(text_("index_1")), second = numbers(text_("index_2"));
            if (const auto it = g.complex.find("values"); it != g.complex.end()) t.values = numbers(it->second);
            for (double& v : t.values) v *= farads * volts * volts;
            if (t.values.size() <= 1) return t;
            const bool loadFirst = axis("variable_1", "input_transition_time").find("transition") == std::string::npos;
            if (loadFirst && !second.empty()) {  // the other way about
                std::vector<double> turned(t.values.size());
                if (first.size() * second.size() == turned.size())
                    for (size_t a = 0; a < first.size(); ++a) for (size_t b = 0; b < second.size(); ++b) turned[b * first.size() + a] = t.values[a * second.size() + b];
                t.values = turned;
            }
            t.slews = loadFirst ? second : first, t.loads = loadFirst ? first : second;
            for (double& v : t.slews) v *= ns;
            for (double& v : t.loads) v *= farads;
            return t;
        };
        each("cell", [&](size_t at, const std::string& name) {
            if (!kinds.count(name) || out.count(name)) return;
            auto energy = std::make_shared<CellEnergy>();
            const std::function<void(const LibGroup&, const std::string&)> read = [&](const LibGroup& g, const std::string& pin) {
                for (const auto& p : g.groups) {
                    if (p.type == "pin" || p.type == "bus" || p.type == "bundle") {
                        std::istringstream names(p.arg);  // pin (A, B)
                        for (std::string n; std::getline(names, n, ',');) {
                            n.erase(std::remove_if(n.begin(), n.end(), [](char ch) { return ch == '"' || std::isspace((unsigned char)ch); }), n.end());
                            read(p, n.substr(0, n.find('[')));
                        }
                    } else if (p.type == "internal_power" && !pin.empty()) {
                        CellEnergy::Arc arc;
                        if (const auto it = p.attrs.find("related_pin"); it != p.attrs.end()) arc.related = it->second;
                        if (const auto it = p.attrs.find("when"); it != p.attrs.end()) arc.when = it->second;
                        for (const auto& t : p.groups) {
                            if (t.type == "rise_power" || t.type == "power") arc.rise = table(t);
                            if (t.type == "fall_power" || t.type == "power") arc.fall = table(t);
                        }
                        energy->pins[pin].push_back(std::move(arc));
                    }
                }
            };
            read(LibReader{text, at}.group(), "");
            if (!energy->pins.empty()) out[name] = energy;
        });
    }
    return out;
}

DynamicDeck dynamicDeck(const DynamicConfig& c, const Vcd& v) {
    std::unordered_set<std::string> standing;  // a filler with no transistors stands on nothing
    for (const auto& cell : c.cells) if (cell.capacitance > 0 || cell.internal + cell.switching + cell.leakage > 0) standing.insert(cell.name);
    const auto stands = [&](const std::string& name) { return standing.count(name) > 0; };
    const Grid vdd = readGrid(c.vddGrid, "d_", stands), vss = readGrid(c.vssGrid, "s_", stands);
    std::map<std::string, const VcdSignal*> signals;
    for (const auto& s : v.vars) signals[s.name] = &s;
    std::vector<double> rises;
    for (const auto& e : eventsOf(v, signals, c.scope, c.clock)) if (e.rising) rises.push_back(e.at);
    if (rises.size() < 4) throw std::runtime_error("the recording has too few cycles of the clock " + c.scope + "." + c.clock);
    const double length = (double)v.endTime * v.secondsPerUnit;

    struct Draw { size_t cell; double at, width, fromVdd, intoVss; };  // C
    std::vector<Draw> draws;
    std::map<std::string, std::vector<Event>> nets;  // each once
    const auto net = [&](const std::string& name) -> const std::vector<Event>& {
        const auto [it, fresh] = nets.try_emplace(name);
        if (fresh) it->second = eventsOf(v, signals, c.scope, name);
        return it->second;
    };
    double spent = 0;  // J
    for (size_t k = 0; k < c.cells.size(); ++k) {
        const DynamicCell& cell = c.cells[k];
        if (cell.energy) {
            struct Change { double at; const DynamicPin* pin; bool rising; };
            std::vector<Change> changes;
            std::map<std::string, bool> state;
            std::map<std::string, double> slews;
            size_t outputs = 0;
            for (const auto& p : cell.pins) {
                const auto& events = net(p.net);
                state[p.name] = startsHigh(events);
                if (!p.output) slews[p.name] = p.slew;
                for (const auto& e : events) changes.push_back({e.at, &p, e.rising}), outputs += p.output;
            }
            std::stable_sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) { return a.at != b.at ? a.at < b.at : a.pin->output < b.pin->output; });
            const double load = outputs ? cell.switching * length / c.supply / (double)outputs : 0;  // C, CV/2 of one
            std::string cause;
            for (const auto& e : changes) {
                const auto arcs = cell.energy->pins.find(e.pin->name.substr(0, e.pin->name.find('[')));
                const double inside = arcs == cell.energy->pins.end() ? 0 : priced(arcs->second, e.rising, e.pin->output, cause, state, e.pin->output ? slews[cause] : e.pin->slew, 2 * load / c.supply);
                state[e.pin->name] = e.rising;
                if (!e.pin->output) cause = e.pin->name;
                spent += inside + (e.pin->output ? load * c.supply : 0);
                const double moved = e.pin->output ? 2 * load : 0, q = std::max(0.0, inside) / c.supply;
                // an output's current is about its crossing, as long as its own ramp; what an input sets off inside comes after it, as long as the input's
                const double width = std::max((e.pin->output || e.pin->slew <= 0 ? cell.ramp : kPulse * e.pin->slew) * 1e-9, 2 * c.stepSeconds);
                if (moved > 0 || q > 0) draws.push_back({k, e.at + (e.pin->output ? 0 : width / 2), width, q + (e.rising ? moved : 0), q + (e.rising ? 0 : moved)});
            }
            continue;
        }
        std::vector<std::pair<Event, bool>> events;  // the event, and whether it is an output's
        size_t changes = 0;
        for (const auto& name : cell.outputs)
            for (const auto& e : net(name)) events.push_back({e, true}), ++changes;
        if (!cell.clock.empty())
            for (const auto& e : net(cell.clock)) events.push_back({e, false});
        spent += (cell.internal + cell.switching) * length;
        if (events.empty()) continue;
        const double inside = cell.internal * length / c.supply / (double)events.size(), load = changes ? cell.switching * length / c.supply / (double)changes : 0;
        const double width = std::max(cell.ramp * 1e-9, 2 * c.stepSeconds);
        for (const auto& [e, output] : events) {
            // half of what a load's rise takes is burnt then and half as it falls: all of it leaves VDD on the rise, and enters VSS on the fall
            const double moved = output ? 2 * load : 0;
            draws.push_back({k, e.at, width, std::max(0.0, inside) + (e.rising ? moved : 0), std::max(0.0, inside) + (e.rising ? 0 : moved)});
        }
    }
    if (draws.empty()) throw std::runtime_error("no cell of the design switches in the recording under " + c.scope);

    DynamicDeck d;
    d.power = spent / length;
    std::vector<double> charge(rises.size() - 1, 0);
    for (const auto& x : draws) {
        const auto it = std::upper_bound(rises.begin(), rises.end(), x.at);
        if (it != rises.begin() && it != rises.end()) charge[(size_t)(it - rises.begin()) - 1] += x.fromVdd;
    }
    if (c.cycle >= (long)charge.size()) throw std::runtime_error("the recording has " + std::to_string(charge.size()) + " clock cycles, from 0");
    const size_t busiest = c.cycle >= 0 ? (size_t)c.cycle : size_t(std::max_element(charge.begin(), charge.end()) - charge.begin());
    d.cycle = (long)busiest, d.cycles = (long)charge.size();
    d.cycleCharge = charge[busiest];
    for (const double q : charge) d.averageCharge += q / (double)charge.size();
    // the part of the cycle, from just before its edge, that draws most
    const double lead = std::min(0.2e-9, (rises[busiest + 1] - rises[busiest]) / 2), from = std::max(0.0, rises[busiest] - lead), to = rises[busiest + 1];
    d.start = from, d.stop = to;
    if (to - from > c.windowSeconds) {
        std::vector<std::pair<double, double>> in;
        for (const auto& x : draws) if (x.at >= from && x.at <= to) in.push_back({x.at, x.fromVdd});
        std::sort(in.begin(), in.end());
        double sum = 0, most = -1;
        const double span = c.windowSeconds - 2 * lead;
        for (size_t first = 0, last = 0; first < in.size(); sum -= in[first++].second) {
            while (last < in.size() && in[last].first <= in[first].first + span) sum += in[last++].second;
            if (sum > most) most = sum, d.start = std::max(from, in[first].first - lead);
        }
        d.stop = std::min(to, d.start + c.windowSeconds);
    }
    d.nodes = vdd.nodes + vss.nodes, d.resistors = vdd.resistors + vss.resistors, d.nodesRead = vdd.read + vss.read;
    const size_t steps = (size_t)std::ceil((d.stop - d.start) / c.stepSeconds - 1e-6) + 1;

    // each cell's current from VDD and into VSS, step by step: the charge of the half steps either side, so that none is lost
    std::map<size_t, std::pair<std::vector<double>, std::vector<double>>> currents;
    for (const auto& x : draws) {
        const double at = x.at - d.start, h = c.stepSeconds;
        if (at + x.width / 2 < 0 || at - x.width / 2 > d.stop - d.start) continue;
        ++d.events;
        auto& [from, into] = currents.try_emplace(x.cell, std::vector<double>(steps, 0), std::vector<double>(steps, 0)).first->second;
        const long first = std::max(0L, (long)std::floor((at - x.width / 2) / h - 1)), last = std::min((long)steps - 1, (long)std::ceil((at + x.width / 2) / h + 1));
        for (long s = first; s <= last; ++s) {
            const double part = (pulse(((double)s + 0.5) * h, at, x.width) - pulse(((double)s - 0.5) * h, at, x.width)) / h;
            from[(size_t)s] += part * x.fromVdd, into[(size_t)s] += part * x.intoVss;
        }
    }
    std::vector<double> together(steps, 0);
    for (const auto& [cell, both] : currents)
        for (size_t s = 0; s < steps; ++s) together[s] += both.first[s];
    d.peakCurrent = *std::max_element(together.begin(), together.end());

    std::ostringstream t;
    t.precision(6);
    t << "* the power grid over the recording's busiest clock cycle\n";
    if (c.packageOhm > 0 || c.packageHenry > 0) {
        // every pad of a supply on one node, and the package's resistance and inductance between it and the board
        // ponytail: one lead a supply, and none of the ringing that earlier cycles left; a package's own model, pad by pad, is the upgrade
        for (const auto& [grid, prefix] : {std::pair{&vdd, "d_"}, {&vss, "s_"}}) {
            std::istringstream lines(grid->elements);
            double volts = 0;
            for (std::string line; std::getline(lines, line);) {
                std::istringstream words(line);
                std::string name, node, zero;
                if (!line.empty() && line[0] == 'V' && words >> name >> node >> zero >> volts) t << name << " " << node << " " << prefix << "package 0\n";
                else t << line << "\n";
            }
            t << "Vboard" << prefix << " " << prefix << "board 0 " << volts << "\nRpackage" << prefix << " " << prefix << "board " << prefix << "lead " << std::max(c.packageOhm, 1e-6) << "\nLpackage" << prefix << " " << prefix << "lead " << prefix << "package "
              << std::max(c.packageHenry, 1e-15) << "\n";
        }
    } else {
        t << vdd.elements << vss.elements;
    }
    std::string save = ".save";
    const auto source = [&](const std::string& name, const std::string& a, const std::string& b, const std::vector<double>* i, double still, double share) {
        t << "I" << name << " " << a << " " << b;
        if (!i) {
            t << " " << still * share << "\n";
            return;
        }
        t << " PWL(";
        bool skipped = false;
        for (size_t s = 0; s < steps; ++s) {
            const auto quiet = [&](size_t k) { return k >= steps || (*i)[k] == 0; };
            if (s && s + 1 < steps && quiet(s) && quiet(s - 1) && quiet(s + 1)) {  // inside a flat stretch
                skipped = true;
                continue;
            }
            t << (s ? skipped || s % 8 == 0 ? "\n+ " : " " : "") << (double)s * c.stepSeconds << " " << ((*i)[s] + still) * share;
            skipped = false;
        }
        t << ")\n";
    };
    for (size_t k = 0; k < c.cells.size(); ++k) {
        const DynamicCell& cell = c.cells[k];
        if (!stands(cell.name)) continue;
        const auto up = vdd.sinks.find(cell.name), down = vss.sinks.find(cell.name);
        if (up == vdd.sinks.end() || down == vss.sinks.end()) throw std::runtime_error("the power grid does not feed " + cell.name);
        const auto drawn = currents.find(k);
        const size_t n = std::min(up->second.size(), down->second.size());  // ponytail: a macro's pins paired in order and sharing evenly; its own grid is not in OpenROAD's
        for (size_t p = 0; p < n; ++p) {
            const std::string id = std::to_string(k) + "_" + std::to_string(p), &a = up->second[p], &b = down->second[p];
            const double share = 1.0 / (double)n, still = std::max(0.0, cell.leakage) / c.supply;
            source("d" + id, a, "0", drawn == currents.end() ? nullptr : &drawn->second.first, still, share);
            source("s" + id, "0", b, drawn == currents.end() ? nullptr : &drawn->second.second, still, share);
            if (cell.capacitance > 0) t << "C" << id << " " << a << " " << b << " " << cell.capacitance * share << "\n";
            double x = 0, y = 0;  // ITermNode_Metal1_111371_106436
            const size_t last = a.rfind('_'), before = last == std::string::npos ? last : a.rfind('_', last - 1);
            if (before != std::string::npos) x = std::atof(a.substr(before + 1).c_str()), y = std::atof(a.substr(last + 1).c_str());
            d.places.push_back({cell.name, a, b, x, y});
            save += "\n+ v(" + a + ") v(" + b + ")";
        }
        d.capacitance += cell.capacitance;
    }
    // The step is ours and the grid is linear: neither the corners of the currents nor truncation error need cut it, and one step length is one factorization
    t << save << "\n.options minbreak=1 trtol=1e9\n.tran " << c.stepSeconds << " " << d.stop - d.start << "\n.end\n";
    d.text = t.str();
    return d;
}

}  // namespace flow
