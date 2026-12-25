// Formal verification (cmd/formal_commands.cpp) on small designs whose answers are known: what is equal must be proven, and every way a netlist or a
// property can be wrong must be found. Skips without Yosys and its ABC.
#include "cmd/registry.h"
#include "flow/rtl_flow.h"
#include "flow/vcd.h"
#include "oadb/oadb.h"
#include "sim/ade.h"

#include <QCoreApplication>
#include <QJsonArray>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <unistd.h>

namespace fs = std::filesystem;

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}

static const char* kLiberty = R"~(library (tiny) {
  time_unit : "1ns"; voltage_unit : "1V"; current_unit : "1mA"; capacitive_load_unit (1, pf); pulling_resistance_unit : "1kohm";
  cell (INV) { pin (A) { direction : input; } pin (Y) { direction : output; function : "!A"; } }
  cell (NAND2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Y) { direction : output; function : "!(A*B)"; } }
  cell (NOR2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Y) { direction : output; function : "!(A+B)"; } }
  cell (XOR2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Y) { direction : output; function : "A^B"; } }
  cell (MUX2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (S) { direction : input; } pin (Y) { direction : output; function : "(A*!S)+(B*S)"; } }
  cell (DFF) { ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; } pin (CK) { direction : input; clock : true; } pin (D) { direction : input; } pin (Q) { direction : output; function : "IQ"; } }
  cell (DFFR) { ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; clear : "!RN"; } pin (CK) { direction : input; clock : true; } pin (D) { direction : input; } pin (RN) { direction : input; } pin (Q) { direction : output; function : "IQ"; } }
  cell (DFFRN) { ff (IQ, IQN) { clocked_on : "!CK"; next_state : "D"; clear : "!RN"; } pin (CK) { direction : input; clock : true; } pin (D) { direction : input; } pin (RN) { direction : input; } pin (Q) { direction : output; function : "IQ"; } }
}
)~";
static const char* kMacro = R"~(library (ram) { cell (RAM2) { pin (CLK) { direction : input; clock : true; } pin (WE) { direction : input; } pin (A0) { direction : input; } pin (A1) { direction : input; } pin (D) { direction : input; } pin (Q) { direction : output; } } }
)~";
// (its wire w1 is another thing than the netlist's w1: a name is only a register's or a port's to be compared by)
// A two-bit up counter with an enable and an asynchronous reset, its bits in a memory's address, and a three-state machine
static const char* kRtl = R"~((* blackbox *) module RAM2 (input CLK, input WE, input A0, input A1, input D, output Q); endmodule
module top (input clk, input rst_n, input en, input d, output [1:0] count, output q, output busy);
  reg [1:0] count;
  wire w1 = count[0] ^ en;
  always @(posedge clk or negedge rst_n) if (!rst_n) count <= 0; else count <= {count[1] ^ (count[0] & en), w1};
  RAM2 ram (.CLK(clk), .WE(en), .A0(count[0]), .A1(count[1]), .D(d), .Q(q));
  reg [1:0] state;
  always @(posedge clk) if (!rst_n) state <= 0; else case (state) 0: if (en) state <= 1; 1: state <= 2; 2: state <= 0; default: state <= 2'bxx; endcase
  assign busy = state == 1;
endmodule
)~";
// The same by hand from the cells, its state machine one-hot (state[0] idle, state[1] busy, state[2] last)
static const std::string kGate = R"~(module top (clk, rst_n, en, d, count, q, busy);
  input clk, rst_n, en, d; output [1:0] count; output q, busy; wire [2:0] state; wire cn, e1, e2, w1, w2, w3, n0, n1, n2, i0, i1, i2, r, b1, b2;
  XOR2 x0 (.A(count[0]), .B(en), .Y(e1));
  NAND2 a0 (.A(count[0]), .B(en), .Y(w1)); INV a1 (.A(w1), .Y(cn));
  XOR2 x1 (.A(count[1]), .B(cn), .Y(e2));
  DFFR c0 (.CK(clk), .D(e1), .RN(rst_n), .Q(count[0]));
  DFFR c1 (.CK(clk), .D(e2), .RN(rst_n), .Q(count[1]));
  RAM2 ram (.CLK(clk), .WE(en), .A0(count[0]), .A1(count[1]), .D(d), .Q(q));
  INV r0 (.A(rst_n), .Y(r));
  INV en0 (.A(en), .Y(n0));
  NAND2 s0 (.A(state[0]), .B(n0), .Y(i0)); INV s1 (.A(state[2]), .Y(i1)); NAND2 s2 (.A(i0), .B(i1), .Y(w2)); NOR2 s3 (.A(w2), .B(r), .Y(w3)); INV s4 (.A(w3), .Y(n1));
  DFF f0 (.CK(clk), .D(n1), .Q(state[0]));
  NAND2 t0 (.A(state[0]), .B(en), .Y(i2)); NOR2 t1 (.A(i2), .B(r), .Y(n2));
  DFF f1 (.CK(clk), .D(n2), .Q(state[1]));
  INV u0 (.A(state[1]), .Y(b1)); NOR2 u1 (.A(b1), .B(r), .Y(b2));
  DFF f2 (.CK(clk), .D(b2), .Q(state[2]));
  assign busy = state[1];
endmodule
)~";

static std::string as_text(const std::map<QString, QString>& m) {
    std::string out;
    for (const auto& [k, v] : m) out += k.toStdString() + "=" + v.toStdString() + " ";
    return out;
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using acutesim::compute::orchestration::RtlFlowTools;
    const std::string yosys = RtlFlowTools::detect().yosys;
    if (yosys.empty() || !fs::exists(fs::path(yosys).parent_path() / "yosys-abc")) {
        std::printf("SKIP: no yosys with yosys-abc\n");
        return 0;
    }
    const fs::path dir = fs::temp_directory_path() / ("formal " + std::to_string(::getpid()));  // a space: Yosys is given relative or quoted names
    fs::create_directories(dir);
    const auto file = [&](const std::string& name, const std::string& text) {
        std::ofstream(dir / name) << text;
        return QString::fromStdString((dir / name).string());
    };
    {
        oadb::Workspace ws = oadb::Workspace::load((dir / "ws.libs").string());
        cmd::Registry registry;
        cmd::addFormalCommands(registry);
        cmd::addJobCommands(registry);
        cmd::Context ctx{ws, ""};
        const auto call = [&](const char* name, const QJsonObject& a) { return registry.call(ctx, name, a); };

        // ── equivalence ──
        const QJsonObject sides{{"verilog", QJsonArray{file("top.v", kRtl)}}, {"top", "top"}, {"liberty", QJsonArray{file("tiny.lib", kLiberty)}}, {"macros", QJsonArray{file("ram.lib", kMacro)}}};
        int made = 0;
        const auto against = [&](const std::string& netlist, const QJsonObject& more = {}) {
            QJsonObject a = sides;
            for (auto it = more.begin(); it != more.end(); ++it) a[it.key()] = it.value();
            a["netlist"] = file("gate" + std::to_string(++made) + ".v", netlist);
            return call("formal_equivalence", a);
        };
        // registers behind clock gates, one of them with a reset; and gates with each other's enables, or a gated clock that is also data
        {
            const QString rtl = file("held.v", "module held(input clk, input rst_n, input a, input b, input d, output reg p, output reg q);\n  always @(posedge clk) if (a) p <= d;\n"
                                               "  always @(posedge clk or negedge rst_n) if (!rst_n) q <= 0; else if (b) q <= !d;\nendmodule\n");
            const auto gated = [&](const std::string& first, const std::string& second, const std::string& more, const char* gate) {
                const QString netlist = file("held_gate.v", "module held(input clk, input rst_n, input a, input b, input d, output p, output q);\n  wire g1, g2, n;\n  CG c1 (.EN(" + first + "), .CK(clk), .GCK(g1));\n  CG c2 (.EN(" + second +
                                                            "), .CK(clk), .GCK(g2));\n  " + more + "\n  DFF f1 (.CK(g1), .D(d), .Q(p));\n  DFFR f2 (.CK(g2), .D(n), .RN(rst_n), .Q(q));\nendmodule\n");
                return call("formal_equivalence", {{"verilog", QJsonArray{rtl}}, {"top", "held"}, {"liberty", sides["liberty"]}, {"netlist", netlist}, {"clock_gate", gate}});
            };
            const char* cg = "CG EN:CK:GCK";
            const cmd::Result good = gated("a", "b", "INV i (.A(d), .Y(n));", cg), crossed = gated("b", "a", "INV i (.A(d), .Y(n));", cg), leaks = gated("a", "b", "NAND2 i (.A(d), .B(g1), .Y(n));", cg);
            check(good.ok && good.value.toObject()["equivalent"].toBool() && crossed.ok && !crossed.value.toObject()["equivalent"].toBool(),
                  "registers behind clock gates are proven against their enables, and not against each other's: " + good.error.toStdString() + crossed.error.toStdString());
            check(!leaks.ok && leaks.error.contains("a gated clock goes to") && !gated("a", "b", "INV i (.A(d), .Y(n));", "CG; exec").ok, "a gated clock that is also data is refused, not guessed at: " + leaks.error.toStdString());
        }
        const cmd::Result same = against(kGate);
        const QJsonObject r = same.value.toObject();
        check(same.ok && r["equivalent"].toBool() && r["registers_matched"].toInt() == 2 && r["registers_followed"].toArray() == QJsonArray{"state"} && r["reset"] == "!rst_n" && r["clock"] == "clk",
              "a hand-made netlist is proven equal: the counter's registers matched, the state machine encoded anew followed from reset: " + same.error.toStdString());
        const auto swap = [&](const std::string& from, const std::string& to) {
            std::string t = kGate;
            const size_t at = t.find(from);
            if (at == std::string::npos) throw std::logic_error("no " + from);
            return t.replace(at, from.size(), to);
        };
        struct Broken { const char* what; std::string netlist; const char* where; };
        const std::vector<Broken> broken = {
            {"a gate of another function", swap("NAND2 a0", "NOR2 a0"), "count[1].d"},
            {"a register on the other clock edge", swap("DFFR c1", "DFFRN c1"), "count[1].c"},
            {"a register that lost its reset", swap("DFFR c1 (.CK(clk), .D(e2), .RN(rst_n)", "DFF c1 (.CK(clk), .D(e2)"), ""},
            {"a memory whose address bits are swapped", swap(".A0(count[0]), .A1(count[1])", ".A0(count[1]), .A1(count[0])"), "ram.A0"},
            {"a memory whose write enable is stuck", swap(".WE(en)", ".WE(1'b1)"), "ram.WE"},
            {"a state machine reset into the wrong state", swap("INV s4 (.A(w3), .Y(n1))", "NOR2 s4 (.A(r), .B(w3), .Y(n1))"), "busy"},
            {"a state machine that skips a state", swap("INV s1 (.A(state[2])", "INV s1 (.A(state[1])"), "busy"},
            {"an output stuck", swap("assign busy = state[1]", "assign busy = 1'b0"), "busy"},
        };
        for (const Broken& b : broken) {
            const cmd::Result x = against(b.netlist);
            QStringList differ;
            for (const auto& d : x.value.toObject()["differ"].toArray()) differ << d.toString();
            check(x.ok && !x.value.toObject()["equivalent"].toBool() && x.value.toObject()["undecided_count"].toInt() == 0 && !differ.isEmpty() && (!*b.where || differ.contains(b.where)),
                  std::string(b.what) + " is found: " + differ.join(", ").toStdString() + x.error.toStdString());
        }
        const cmd::Result loose = against(kGate, {{"reset", ""}});
        check(loose.ok && !loose.value.toObject()["equivalent"].toBool(), "with no reset the two encodings may start apart: not proven " + loose.error.toStdString());
        check(!against(swap("RAM2 ram", "RAM2 other")).value.toObject()["equivalent"].toBool(), "a memory under another name is not taken for the same");
        check(!against("module other (input a); endmodule\n").ok, "a netlist without the top is an error");
        check(!against(kGate, {{"clock", "clock2"}}).ok && !against(kGate, {{"top", "top; shell"}}).ok, "a clock that is no input, a top that is no name");

        // ── properties ──
        const QString props = file("p.sv", R"~(module fifo (input clk, input rst_n, input push, input pop, output full, output empty);
  reg [3:0] count;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) count <= 0;
    else if (push && !full && !(pop && !empty)) count <= count + 1;
    else if (pop && !empty && !(push && !full)) count <= count - 1;
  assign full = count == 8, empty = count == 0;
`ifdef FORMAL
  always @(posedge clk) if (rst_n) begin
    never_over: assert (count <= 8);
    too_strict: assert (count < 5);
    c_full: cover (full);
    c_over: cover (count == 9);
    if (count == 12) impossible: assert (push);
  end
`endif
endmodule
module two (input clk, input rst_n, input a, input b);
  fifo left (.clk(clk), .rst_n(rst_n), .push(a), .pop(b), .full(), .empty());
  reg unset;  // no reset: any value to begin with
  always @(posedge clk) unset <= unset;
  always @(posedge clk) begin
    starts_low: assert (!unset);
  end
endmodule
module assumes (input clk, input rst_n, input a, input b);
  always @(posedge clk) begin assume (a != b); exclusive: assert (!(a && b)); wrong: assert (a); end
endmodule
module clocks (input clk, input other, input a);
  reg x, y; always @(posedge clk) x <= a; always @(posedge other) y <= x;
  always @(posedge clk) crossing: assert (y == x || y != x);
  always @(posedge clk) other_domain: assert (!y);
endmodule
module trivial (input clk, input a); always @(posedge clk) assert (a || !a); endmodule
module nothing (input clk, input a, output b); assign b = a; endmodule
)~");
        const auto prove = [&](const char* top, const QJsonObject& more = {}) {
            QJsonObject a{{"verilog", QJsonArray{props}}, {"top", top}};
            for (auto it = more.begin(); it != more.end(); ++it) a[it.key()] = it.value();
            return call("formal_prove", a);
        };
        const auto states = [](const cmd::Result& x) {
            std::map<QString, QString> out;
            for (const auto& v : x.value.toObject()["properties"].toArray()) out[v.toObject()["name"].toString()] = v.toObject()["state"].toString();
            return out;
        };
        const cmd::Result fifo = prove("fifo");
        const auto f = states(fifo);
        check(f == std::map<QString, QString>{{"never_over", "proven"}, {"too_strict", "fails"}, {"c_full", "covered"}, {"c_over", "unreachable"}, {"impossible", "vacuous"}} && !fifo.value.toObject()["passed"].toBool(),
              "proven for ever, broken, covered, unreachable, vacuous: " + fifo.error.toStdString());
        for (const auto& v : fifo.value.toObject()["properties"].toArray())
            if (v.toObject()["name"] == "too_strict") {
                const flow::Vcd waves = flow::readVcd(v.toObject()["vcd"].toString().toStdString());
                std::set<std::string> values;
                for (const auto& s : waves.vars)
                    if (s.name.find("count") != std::string::npos)
                        for (const auto& c : waves.changes.at(s.code)) values.insert(c.value);
                check(values.count("0101") || values.count("101"), "the waveform that breaks it counts to 5");
            }
        const cmd::Result two = prove("two");
        const auto t = states(two);
        check(t.count("left.never_over") && t.at("left.never_over") == "proven" && t.at("starts_low") == "fails", "a property inside an instance has its path; a register with no reset may start high: " + two.error.toStdString());
        const cmd::Result assumes = prove("assumes");
        const auto as = states(assumes);
        check(as == std::map<QString, QString>{{"exclusive", "proven"}, {"wrong", "fails"}}, "assumptions hold, and only they: " + assumes.error.toStdString() + as_text(as));
        check(states(prove("fifo", {{"properties", QJsonArray{"never_over"}}})) == std::map<QString, QString>{{"never_over", "proven"}} && !prove("fifo", {{"properties", QJsonArray{"no_such"}}}).ok, "only the ones named");
        check(!prove("clocks").ok, "registers on a second clock are refused, not misjudged");
        check(!prove("nothing").ok && !prove("absent").ok, "nothing to prove, no such top");
        const cmd::Result free = prove("fifo", {{"reset", ""}, {"properties", QJsonArray{"never_over"}}});
        check(states(free)["never_over"] == "fails", "with no reset the count may start past 8");

        // ── as jobs ──
        const cmd::Result back = prove("fifo", {{"wait", false}});
        const QJsonObject run{{"run", back.value.toObject()["run"]}};
        QJsonObject rec;
        for (int k = 0; k < 300; ++k) {
            rec = call("formal_result", run).value.toObject();
            if (rec["state"] != "running") break;
            ::usleep(100000);
        }
        check(rec["state"] == "done" && rec["properties"].toArray().size() == 5, "in the background, with its record");
        bool listed = false;
        for (const auto& j : call("jobs_list", {}).value.toArray()) listed = listed || (j.toObject()["job"] == "formal/" + run["run"].toString() && j.toObject()["result"] == "failed" && j.toObject()["kind"] == "Properties");
        check(listed && call("formal_list", {}).value.toArray().size() > 10 && !call("formal_result", {{"run", "../x"}}).ok, "in jobs_list and formal_list");
    }
    fs::remove_all(dir);
    std::printf(g_fail ? "FAILED (%d)\n" : "OK\n", g_fail);
    return g_fail ? 1 : 0;
}
