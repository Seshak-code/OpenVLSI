#include "flow/dynamic.h"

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

// a triangular pulse's charge up to t, of the whole 1, centred at `at` and w wide
double pulse(double t, double at, double w) {
    const double u = (t - at) / w + 0.5;  // 0 .. 1 across it
    return u <= 0 ? 0 : u >= 1 ? 1 : u < 0.5 ? 2 * u * u : 1 - 2 * (1 - u) * (1 - u);
}
}  // namespace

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
    std::map<std::string, std::vector<Event>> clocks;  // each clock net once
    for (size_t k = 0; k < c.cells.size(); ++k) {
        const DynamicCell& cell = c.cells[k];
        std::vector<std::pair<Event, bool>> events;  // the event, and whether it is an output's
        size_t changes = 0;
        for (const auto& net : cell.outputs)
            for (const auto& e : eventsOf(v, signals, c.scope, net)) events.push_back({e, true}), ++changes;
        if (!cell.clock.empty()) {
            const auto it = clocks.try_emplace(cell.clock, std::vector<Event>()).first;
            if (it->second.empty()) it->second = eventsOf(v, signals, c.scope, cell.clock);
            for (const auto& e : it->second) events.push_back({e, false});
        }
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
    t << "* the power grid over the recording's busiest clock cycle\n" << vdd.elements << vss.elements;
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
