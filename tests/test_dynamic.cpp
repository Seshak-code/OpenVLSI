// test_dynamic: flow/dynamic's deck from two grids and a recording by hand: the busiest cycle, each cell's charge on the right rail with none lost, a net that is a
// bit of a bus, and what it refuses
#include "flow/dynamic.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <tuple>
#include <unistd.h>
#include <vector>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}
static bool near(double a, double b, double rel = 1e-4) { return std::abs(a - b) <= rel * std::abs(b); }

// the charge of each current source in a deck, C: its PWL integrated, or its constant over the run
static std::map<std::string, double> charges(const std::string& deck, double length) {
    std::map<std::string, double> out;
    std::string joined;
    std::istringstream in(deck);
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l[0] == '+' && !lines.empty()) lines.back() += l.substr(1);
        else lines.push_back(l);
    }
    for (std::string l : lines) {
        if (l.empty() || l[0] != 'I') continue;
        for (char& ch : l) if (ch == '(' || ch == ')') ch = ' ';
        std::istringstream w(l);
        std::string name, a, b, kind;
        w >> name >> a >> b >> kind;
        if (kind != "PWL") {
            out[name] = std::atof(kind.c_str()) * length;
            continue;
        }
        double t0 = 0, i0 = 0, t = 0, i = 0, q = 0;
        for (bool first = true; w >> t >> i; first = false, t0 = t, i0 = i) if (!first) q += (t - t0) * (i + i0) / 2;
        out[name] = q;
    }
    return out;
}

// a grid with a node in the middle of a wire (m), a dead end (e), a junction of three (s), and a filler nothing stands on
static const char* kWires = "* Netlist\n* Resistive network\nR0 Node_M5_0_0 Node_m R=1.0e+00\nR1 Node_m ITermNode_Metal1_1000_2000 R=1.0e+00\nR2 ITermNode_Metal1_1000_2000 ITermNode_Metal1_9_9 R=0.4\n"
                            "R3 ITermNode_Metal1_9_9 ITermNode_Metal1_3000_2000 R=0.6\nR4 ITermNode_Metal1_3000_2000 Node_e R=5\nR5 Node_s ITermNode_Metal1_1000_2000 R=1\nR6 Node_s ITermNode_Metal1_3000_2000 R=2\nR7 Node_s Node_M5_0_0 R=3\n";

// the voltages of a resistor network with one node held at 0 and 1 A into another, by Gauss
static std::map<std::string, double> solve(const std::vector<std::tuple<std::string, std::string, double>>& rs, const std::string& held, const std::string& into) {
    std::map<std::string, size_t> at;
    for (const auto& [a, b, r] : rs) for (const auto& n : {a, b}) if (n != held) at.emplace(n, at.size());
    const size_t n = at.size();
    std::vector<std::vector<double>> m(n, std::vector<double>(n + 1, 0));
    for (const auto& [a, b, r] : rs)
        for (const auto& [x, y] : {std::pair{a, b}, {b, a}})
            if (x != held) {
                m[at[x]][at[x]] += 1 / r;
                if (y != held) m[at[x]][at[y]] -= 1 / r;
            }
    m[at.at(into)][n] = 1;
    for (size_t c = 0; c < n; ++c) {
        size_t p = c;
        for (size_t r = c; r < n; ++r) if (std::abs(m[r][c]) > std::abs(m[p][c])) p = r;
        std::swap(m[c], m[p]);
        for (size_t r = 0; r < n; ++r)
            if (r != c) for (double f = m[r][c] / m[c][c], k = 0; k <= (double)n; ++k) m[r][(size_t)k] -= f * m[c][(size_t)k];
    }
    std::map<std::string, double> v;
    for (const auto& [name, k] : at) v[name] = m[k][n] / m[k][k];
    return v;
}
static std::vector<std::tuple<std::string, std::string, double>> resistors(const std::string& text, const std::string& prefix) {
    std::vector<std::tuple<std::string, std::string, double>> out;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        std::istringstream w(l);
        std::string name, a, b, r;
        if (l.empty() || l[0] != 'R' || !(w >> name >> a >> b >> r) || a.rfind(prefix, 0) != 0) continue;
        out.push_back({a.substr(prefix.size()), b.substr(prefix.size()), std::atof(r.substr(r.find('=') == std::string::npos ? 0 : r.find('=') + 1).c_str())});
    }
    return out;
}

int main() {
    const auto dir = std::filesystem::temp_directory_path() / ("dynamic" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto file = [&](const char* name) { return (dir / name).string(); };
    for (const auto& [name, volts] : {std::pair{"vdd.sp", "1.2"}, {"vss.sp", "0"}})
        std::ofstream(file(name)) << kWires << "* Sinks\n"
                                     "* Sink for fill/VDD\nI9 ITermNode_Metal1_9_9 0 DC 0\n* Sink for reg\\[0\\]/VDD\nI0 ITermNode_Metal1_1000_2000 0 DC 1e-6\n* Sink for u2/VDD\nI1 ITermNode_Metal1_3000_2000 0 DC 1e-6\n* Sources\nV0 Node_M5_0_0 0 DC "
                                  << volts << "\n.OP\n.END\n";
    // a 1 ns clock, 6 rises; q is bit 1 of a bus: it rises in cycle 2 and falls in cycle 4; n follows it 0.2 ns later
    flow::Vcd v;
    v.secondsPerUnit = 1e-12;
    v.endTime = 6000;
    v.vars = {{"tb.dut.clk", 1, "!"}, {"tb.dut.n", 1, "#"}, {"tb.dut.q", 4, "$"}};
    for (int k = 0; k < 6; ++k) v.changes["!"].push_back({k * 1000, k ? "1" : "x"}), v.changes["!"].push_back({k * 1000 + 500, "0"});
    v.changes["!"][0].value = "1";
    v.changes["$"] = {{0, "0"}, {3300, "10"}, {5300, "0"}};
    v.changes["#"] = {{0, "0"}, {3500, "1"}, {5500, "0"}};

    flow::DynamicConfig c;
    c.vddGrid = file("vdd.sp"), c.vssGrid = file("vss.sp");
    c.scope = "tb.dut", c.clock = "clk";
    c.stepSeconds = 5e-12;
    c.cells = {{"reg[0]", {"q[1]"}, "clk", 0.05, 12e-6, 6e-6, 1.2e-9, 10e-15}, {"u2", {"n"}, "", 0.1, 0, 12e-6, 0, 5e-15}, {"diode", {}, "", 0, 0, 0, 0, 0}};
    const flow::DynamicDeck d = flow::dynamicDeck(c, v);
    // clk rises at 1, 2, 3, 4, 5 ns: q's rise, at 3.3, is in the third cycle, and its fall draws nothing for its load from VDD
    check(d.cycles == 4 && d.cycle == 2 && near(d.start, 2.8e-9) && near(d.stop, 4e-9), "the busiest cycle is where the loads rise, from just before its edge");
    // reg: 12 uW for 6 ns is 72 fJ, 60 fC, over 11 clock edges (0.5 .. 5.5 ns) and 2 of its output, alike. Its load: 6 uW, 30 fC, over 2 changes: 30 fC, all on the rise
    // the deck: 3 ns rise, 3.3 q, 3.5 fall, 4 rise, half in
    const auto q = charges(d.text, d.stop - d.start);
    const double leak = 1e-9 * 1.2e-9, each = 60e-15 / 13;
    check(q.size() == 4 && near(q.at("Id0_0"), 3.5 * each + 30e-15 + leak, 0.01) && near(q.at("Is0_0"), 3.5 * each + leak, 0.01), "a register's charge: its clock's edges, its output's, its load's on VDD alone as it rises");
    check(near(q.at("Id1_0"), 60e-15, 1e-3) && near(q.at("Is1_0") + 1, 1), "a gate's load, 12 uW for 6 ns over two changes, is drawn from VDD on the rise, and nothing enters VSS before the fall");
    check(near(d.capacitance, 15e-15) && d.places.size() == 2 && d.places[0].cell == "reg[0]" && d.places[0].x == 1000 && d.places[0].y == 2000 && d.places[0].vdd == "d_ITermNode_Metal1_1000_2000", "each cell stands on its own nodes of both grids, where they are");
    const auto whole = resistors(kWires, ""), left = resistors(d.text, "d_");
    bool same = left.size() == 3 && d.nodes == 6 && d.nodesRead == 14;
    for (const char* into : {"ITermNode_Metal1_1000_2000", "ITermNode_Metal1_3000_2000"}) {
        const auto a = solve(whole, "Node_M5_0_0", into), b = solve(left, "Node_M5_0_0", into);
        for (const auto& [n, v] : b) same = same && near(v, a.at(n), 1e-8);
    }
    check(same, "seven nodes a grid become three, the voltages at them as they were: the middle of a wire, a dead end, a junction and an empty filler are gone");
    check(d.text.find("V0s_ s_Node_M5_0_0 0 0") != std::string::npos && d.text.find("C1_0 d_ITermNode_Metal1_3000_2000 s_ITermNode_Metal1_3000_2000 5e-15") != std::string::npos, "the grids' supplies, and the cells' capacitance across them");
    c.windowSeconds = 0.6e-9;
    const flow::DynamicDeck brief = flow::dynamicDeck(c, v);
    check(near(brief.stop - brief.start, 0.6e-9) && brief.start < 3.3e-9 && brief.stop > 3.5e-9, "of a long cycle, only the part that draws most");
    c.windowSeconds = 4e-9;
    c.cycle = 3;
    const flow::DynamicDeck other = flow::dynamicDeck(c, v);
    const auto fall = charges(other.text, other.stop - other.start);
    check(other.cycle == 3 && near(fall.at("Id1_0") + 1, 1), "another cycle, when asked for");

    {   // Each event at its Liberty's price, in the state it happens in: a flip-flop's clock edge with its data still, and one that moves it
        std::ofstream(file("cells.lib")) << "library (l) {\n  time_unit : \"1ns\";\n  voltage_unit : \"1V\";\n  capacitive_load_unit (1,pf);\n"
            "  power_lut_template (byload) {\n    variable_1 : total_output_net_capacitance;\n    variable_2 : input_transition_time;\n    index_1 (\"0.001, 0.002\");\n    index_2 (\"0.1, 0.3\");\n  }\n"
            "  power_lut_template (slew) {\n    variable_1 : input_transition_time;\n    index_1 (\"0.1, 0.3\");\n  }\n"
            "  cell (other) { area : 1; }\n  cell (ff) {\n    pin (CK) {\n      direction : input;\n"
            "      internal_power () { when : \"D*!Q+!D*Q\"; rise_power (scalar) { values (\"0\"); } fall_power (slew) { values (\"0.030, 0.050\"); } }\n"
            "      internal_power () { when : \"D*Q+!D*!Q\"; rise_power (slew) { values (\"0.010, 0.020\"); } fall_power (slew) { values (\"0.012, 0.014\"); } }\n    }\n"
            "    pin (Q) {\n      direction : output;\n      internal_power () { related_pin : \"RN\"; rise_power (scalar) { values (\"9\"); } fall_power (scalar) { values (\"9\"); } }\n"
            "      internal_power () { related_pin : \"CK\"; rise_power (byload) { values (\"0.024, 0.044\", \"0.034, 0.054\"); } fall_power (byload) { values (\"0.025, 0.025\", \"0.025, 0.025\"); } }\n    }\n  }\n}\n";
        const auto priced = flow::readEnergies({file("cells.lib")}, {"ff", "nothing"});
        check(priced.size() == 1 && priced.at("ff")->pins.size() == 2, "the kinds a Liberty describes");
        const auto& rise = priced.at("ff")->pins.at("Q")[1].rise;
        check(near(rise.at(0.2, 1.5e-15), 0.039e-12) && near(rise.at(0.1, 2e-15), 0.034e-12) && near(rise.at(9, 0), 0.044e-12), "a table by load, then slew, read as by slew, then load; between its points, and no further than them");
        // a 1 ns clock. d rises at 2.6 ns, and q with it 0.1 ns after the edge at 3; every other edge finds the data as it was
        flow::Vcd w = v;
        w.vars = {{"tb.dut.clk", 1, "!"}, {"tb.dut.d", 1, "%"}, {"tb.dut.q", 1, "&"}};
        w.changes["%"] = {{0, "0"}, {2600, "1"}};
        w.changes["&"] = {{0, "0"}, {3100, "1"}};
        flow::DynamicConfig e = c;
        e.cycle = -1;
        e.cells = {{"reg[0]", {"q"}, "clk", 0.05, 1, 0.2e-12 / 6e-9 * 6, 0, 10e-15}, {"diode", {}, "", 0, 0, 0, 0, 0}, {"u2", {}, "", 0, 0, 0, 1e-18, 0}};
        e.cells[0].switching = 1.2e-15 / 6e-9;  // one rise into 5/3 fF: C V^2 / 2 = 1.2 fJ
        e.cells[0].pins = {{"CK", "clk", false, 0.2}, {"D", "d", false, 0.05}, {"Q", "q", true, 0.05}};
        e.cells[0].energy = priced.at("ff");
        const flow::DynamicDeck p = flow::dynamicDeck(e, w);
        // in the cycle from 3 ns: the clock's rise costs nothing (its Q's does), Q's rise at a 0.2 ns slew into 1.667 fF 40.67 fJ, and the load C V; the fall at 3.5, with D = Q = 1, 13 fJ,
        // and of the one at 2.5 what comes after the window's start at 2.8: its pulse is 0.5 ns long, 2.5 times the clock's slew, from the edge on
        const auto spent = charges(p.text, p.stop - p.start);
        const double inside = (40.6667e-15 + 13e-15 + 0.32 * 13e-15) / 1.2, load = 5e-15 / 3 * 1.2;
        check(p.cycle == 2 && near(spent.at("Id0_0"), inside + load, 2e-3) && near(spent.at("Is0_0"), inside, 2e-3),
              "the edge that moves it: Q's own price from the clock's slew, its load on VDD: " + std::to_string(spent.at("Id0_0") * 1e15) + " fC, " + std::to_string((inside + load) * 1e15));
        // 5 rises of the clock, 6 falls (the first two states still, D ahead of Q at none of the falls): 4 still rises at 15 fJ, 6 still falls at 13
        check(near(p.power, (4 * 15e-15 + 6 * 13e-15 + 40.6667e-15 + 1.2e-15) / 6e-9, 2e-3), "over the recording: " + std::to_string(p.power * 1e6) + " uW");
    }

    {   // a package: the pads on one node, its resistance and inductance between them and the board, on each supply
        flow::DynamicConfig p = c;
        p.packageOhm = 0.05, p.packageHenry = 1e-9;
        const std::string t = flow::dynamicDeck(p, v).text;
        const auto has = [&](const char* line) { return t.find(line) != std::string::npos; };
        check(has("V0d_ d_Node_M5_0_0 d_package 0\n") && has("Vboardd_ d_board 0 1.2\nRpackaged_ d_board d_lead 0.05\nLpackaged_ d_lead d_package 1e-09\n") && has("Vboards_ s_board 0 0\n") && has("Lpackages_ s_lead s_package 1e-09\n") && !has("V0d_ d_Node_M5_0_0 0"),
              "a package's lead on each supply");
    }
    const auto refused = [&](const std::function<void(flow::DynamicConfig&)>& change) {
        flow::DynamicConfig bad = c;
        change(bad);
        try {
            flow::dynamicDeck(bad, v);
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    check(refused([](auto& x) { x.cycle = 4; }).find("4 clock cycles") != std::string::npos && refused([](auto& x) { x.clock = "ck"; }).find("too few cycles") != std::string::npos &&
              refused([](auto& x) { x.cells[1].name = "u9"; }).find("does not feed u9") != std::string::npos && refused([](auto& x) { x.vddGrid += "x"; }).find("no grid") != std::string::npos,
          "a cycle, a clock, a cell's supply or a grid that is not there is refused");
    std::filesystem::remove_all(dir);
    std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
