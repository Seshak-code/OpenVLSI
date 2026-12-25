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
#include <unistd.h>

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

int main() {
    const auto dir = std::filesystem::temp_directory_path() / ("dynamic" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const auto file = [&](const char* name) { return (dir / name).string(); };
    for (const auto& [name, volts] : {std::pair{"vdd.sp", "1.2"}, {"vss.sp", "0"}})
        std::ofstream(file(name)) << "* Netlist\n* Resistive network\nR0 Node_M5_0_0 ITermNode_Metal1_1000_2000 R=2.0e+00\nR1 ITermNode_Metal1_1000_2000 ITermNode_Metal1_3000_2000 R=1.0e+00\n* Sinks\n"
                                     "* Sink for reg\\[0\\]/VDD\nI0 ITermNode_Metal1_1000_2000 0 DC 1e-6\n* Sink for u2/VDD\nI1 ITermNode_Metal1_3000_2000 0 DC 1e-6\n* Sources\nV0 Node_M5_0_0 0 DC "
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
    check(d.cycles == 4 && d.cycle == 2 && near(d.start, 2.5e-9) && near(d.stop, 4e-9), "the busiest cycle is where the loads rise, with half a cycle before it");
    // reg: 12 uW for 6 ns is 72 fJ, 60 fC, over 11 clock edges (0.5 .. 5.5 ns) and 2 of its output, alike. Its load: 6 uW, 30 fC, over 2 changes: 30 fC, all on the rise
    // the deck: 2.5 ns fall, 3 rise, 3.3 q, 3.5 fall, 4 rise (half in): the pulse at 2.5 is half in too
    const auto q = charges(d.text, d.stop - d.start);
    const double leak = 1e-9 * 1.5e-9, each = 60e-15 / 13;
    check(q.size() == 4 && near(q.at("Id0_0"), 4 * each + 30e-15 + leak, 0.01) && near(q.at("Is0_0"), 4 * each + leak, 0.01), "a register's charge: its clock's edges, its output's, its load's on VDD alone as it rises");
    check(near(q.at("Id1_0"), 60e-15, 1e-3) && near(q.at("Is1_0") + 1, 1), "a gate's load, 12 uW for 6 ns over two changes, is drawn from VDD on the rise, and nothing enters VSS before the fall");
    check(near(d.capacitance, 15e-15) && d.places.size() == 2 && d.places[0].cell == "reg[0]" && d.places[0].x == 1000 && d.places[0].y == 2000 && d.places[0].vdd == "d_ITermNode_Metal1_1000_2000", "each cell stands on its own nodes of both grids, where they are");
    check(d.text.find("R0d_ d_Node_M5_0_0 d_ITermNode_Metal1_1000_2000 2.0e+00") != std::string::npos && d.text.find("V0s_ s_Node_M5_0_0 0 0") != std::string::npos && d.text.find("C1_0 d_ITermNode_Metal1_3000_2000 s_ITermNode_Metal1_3000_2000 5e-15") != std::string::npos,
          "the grids' wires and supplies, and the cells' capacitance across them");
    c.cycle = 3;
    const flow::DynamicDeck other = flow::dynamicDeck(c, v);
    const auto fall = charges(other.text, other.stop - other.start);
    check(other.cycle == 3 && near(fall.at("Id1_0") + 1, 1), "another cycle, when asked for");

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
