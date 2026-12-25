// The test pattern engine (dft/atpg) against exhaustive truth: small scan circuits where every input and state can be tried, so that each fault is
// known to be testable or not. What the engine calls untestable must be, what it says a pattern shows must be shown, and nothing testable may be missed.
#include "dft/atpg.h"

#include <QJsonArray>
#include <QJsonObject>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <unistd.h>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}

static const char* kLiberty = R"~(library (tiny) {
  cell (INV) { pin (A) { direction : input; } pin (Y) { direction : output; function : "!A"; } }
  cell (NAND2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Y) { direction : output; function : "!(A*B)"; } }
  cell (NOR2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Y) { direction : output; function : "!(A+B)"; } }
  cell (XOR2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Y) { direction : output; function : "A^B"; } }
  cell (AOI21) { pin (A) { direction : input; } pin (B) { direction : input; } pin (C) { direction : input; } pin (Y) { direction : output; function : "!((A*B)+C)"; } }
  cell (MUX2) { pin (A) { direction : input; } pin (B) { direction : input; } pin (S) { direction : input; } pin (Y) { direction : output; function : "(A*!S)+(B*S)"; } }
  cell (RAM) { pin (A) { direction : input; } pin (B) { direction : input; } pin (Q) { direction : output; } }
  cell (BUF) { pin (A) { direction : input; } pin (Y) { direction : output; function : "A"; } }
  cell (CGT) { clock_gating_integrated_cell : "latch_posedge_precontrol"; statetable ("CK EN TE", "on") { table : "L L L : - : L, L H - : - : H, L - H : - : H, H - - : - : N"; }
    pin (CK) { direction : input; clock_gate_clock_pin : true; } pin (EN) { direction : input; clock_gate_enable_pin : true; } pin (TE) { direction : input; clock_gate_test_pin : true; }
    pin (GCK) { direction : output; clock_gate_out_pin : true; state_function : "CK * on"; } }
  cell (DFF) { ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; } pin (CK) { direction : input; } pin (D) { direction : input; } pin (Q) { direction : output; function : "IQ"; } }
  cell (SDFFR) { ff (IQ, IQN) { clocked_on : "CK"; next_state : "(SE*SI)+(!SE*D)"; clear : "!RN"; }
    pin (CK) { direction : input; } pin (D) { direction : input; } pin (SE) { direction : input; } pin (SI) { direction : input; } pin (RN) { direction : input; }
    pin (Q) { direction : output; function : "IQ"; } pin (QN) { direction : output; function : "IQN"; }
    test_cell () { pin (Q) { signal_type : test_scan_out; } pin (SI) { signal_type : test_scan_in; } pin (SE) { signal_type : test_scan_enable; } } }
}
)~";

// A netlist as Yosys's JSON writes it, built by hand
struct Builder {
    QJsonObject ports, cells, names;
    int bits = 2;
    int bit(const QString& name) {
        names[name] = QJsonObject{{"bits", QJsonArray{bits}}};
        return bits++;
    }
    int input(const QString& name) {
        const int b = bit(name);
        ports[name] = QJsonObject{{"direction", "input"}, {"bits", QJsonArray{b}}};
        return b;
    }
    void output(const QString& name, int b) {
        ports[name] = QJsonObject{{"direction", "output"}, {"bits", QJsonArray{b}}};
        names[name] = QJsonObject{{"bits", QJsonArray{b}}};
    }
    void cell(const QString& type, const QString& name, std::initializer_list<std::pair<const char*, int>> in, std::initializer_list<std::pair<const char*, int>> out) {
        QJsonObject c, d;
        for (const auto& [p, b] : in) c[p] = QJsonArray{b}, d[p] = "input";
        for (const auto& [p, b] : out) c[p] = QJsonArray{b}, d[p] = "output";
        cells[name] = QJsonObject{{"type", type}, {"connections", c}, {"port_directions", d}};
    }
    QJsonObject json() const { return {{"modules", QJsonObject{{"top", QJsonObject{{"ports", ports}, {"cells", cells}, {"netnames", names}}}}}}; }
};

// Random logic between a few inputs and registers, with some of it redundant on purpose
static Builder randomDesign(unsigned seed, int inputs, int registers, int gates, bool memory = false, bool gated = false) {
    std::mt19937 r(seed);
    Builder b;
    const int clk = b.input("clk"), se = b.input("se"), si = b.input("si"), rn = b.input("rst_n");
    std::vector<int> nets, q, d;
    for (int k = 0; k < inputs; ++k) nets.push_back(b.input("a" + QString::number(k)));
    for (int k = 0; k < registers; ++k) q.push_back(b.bit("q" + QString::number(k))), nets.push_back(q.back());
    const int seb = b.bit("se_b"), se2 = b.bit("se2");  // the scan enable through two inverters
    b.cell("INV", "se_inv1", {{"A", se}}, {{"Y", seb}});
    b.cell("INV", "se_inv2", {{"A", seb}}, {{"Y", se2}});
    const auto any = [&] { return nets[r() % nets.size()]; };
    if (memory) {
        const int m = b.bit("memory");
        b.cell("RAM", "ram", {{"A", any()}, {"B", any()}}, {{"Q", m}});
        nets.push_back(m);
        nets.push_back(m);
    }
    for (int k = 0; k < gates; ++k) {
        const QString name = "g" + QString::number(k);
        const int y = b.bit("n" + QString::number(k));
        const int one = any();
        switch (r() % 6) {
        case 0: b.cell("INV", name, {{"A", one}}, {{"Y", y}}); break;
        case 1: b.cell("NAND2", name, {{"A", one}, {"B", any()}}, {{"Y", y}}); break;
        case 2: b.cell("NOR2", name, {{"A", one}, {"B", any()}}, {{"Y", y}}); break;
        case 3: b.cell("XOR2", name, {{"A", one}, {"B", any()}}, {{"Y", y}}); break;
        case 4: b.cell("AOI21", name, {{"A", one}, {"B", any()}, {"C", any()}}, {{"Y", y}}); break;
        default: b.cell("MUX2", name, {{"A", one}, {"B", any()}, {"S", any()}}, {{"Y", y}}); break;
        }
        nets.push_back(y);
    }
    int scan = si, clock2 = clk;
    if (gated) {  // the first two registers behind a clock gate that the scan enable opens, and a buffer
        const int g = b.bit("gck"), h = b.bit("gck2");
        b.cell("CGT", "cg", {{"CK", clk}, {"EN", any()}, {"TE", se2}}, {{"GCK", g}});
        b.cell("BUF", "cgbuf", {{"A", g}}, {{"Y", h}});
        clock2 = h;
    }
    for (int k = 0; k < registers; ++k) {
        // every other register passes its inverse on: the chain keeps count
        const int qn = b.bit("qn" + QString::number(k));
        b.cell("SDFFR", "r" + QString::number(k), {{"CK", k < 2 ? clock2 : clk}, {"D", nets[nets.size() - 1 - size_t(k)]}, {"SE", se2}, {"SI", scan}, {"RN", rn}}, {{"Q", q[size_t(k)]}, {"QN", qn}});
        scan = k % 2 ? qn : q[size_t(k)];
    }
    b.output("so", scan);
    b.output("y", nets[nets.size() - 1 - size_t(registers)]);
    return b;
}

// The solver's question answered by trying every input: a binary AIGER file read and evaluated here
static dft::Options::Answer bruteForce(const std::string& aig) {
    dft::Options::Answer out;
    unsigned m, i, l, o, a;
    int at = 0;
    if (std::sscanf(aig.c_str(), "aig %u %u %u %u %u\n%n", &m, &i, &l, &o, &a, &at) != 5 || m != i + a || l || o != 1 || i > 16) return out;
    const unsigned output = unsigned(std::stoul(aig.substr(size_t(at))));
    size_t p = aig.find('\n', size_t(at)) + 1;
    std::vector<std::pair<unsigned, unsigned>> ands;
    const auto number = [&] {
        unsigned v = 0;
        for (int s = 0;; s += 7) {
            const unsigned char c = (unsigned char)aig.at(p++);
            v |= unsigned(c & 127) << s;
            if (!(c & 128)) return v;
        }
    };
    for (unsigned k = 0; k < a; ++k) {
        const unsigned lhs = 2 * (i + k + 1), hi = lhs - number(), lo = hi - number();
        ands.push_back({hi, lo});
    }
    for (unsigned bits = 0; bits < (1u << i); ++bits) {
        std::vector<bool> v(m + 1, false);
        for (unsigned k = 0; k < i; ++k) v[k + 1] = bits >> k & 1;
        const auto of = [&](unsigned lit) { return v[lit / 2] != bool(lit & 1); };
        for (unsigned k = 0; k < a; ++k) v[i + k + 1] = of(ands[k].first) && of(ands[k].second);
        if (!of(output)) continue;
        out.state = dft::Options::Answer::yes;
        for (unsigned k = 0; k < i; ++k) out.inputs.push_back(v[k + 1]);
        return out;
    }
    out.state = dft::Options::Answer::no;
    return out;
}

// What the registers take after launch and capture when one place of the circuit is slow, by the definition and with nothing of dft's but the gates' truth tables: at the
// second clock the net (or the one gate input reading it) stays at its old value if that is the one it is slow to leave. -1: not known (a memory's output)
static std::vector<int> captured(const dft::Circuit& c, const std::vector<int>& inputs, const std::vector<int>& state, const dft::Fault* slow) {
    std::vector<int> before(c.nets.size(), -1), now(c.nets.size(), -1);
    const auto gate = [](const dft::Gate& g, const std::vector<int>& in) {  // known when every value of the unknown inputs gives the same
        int seen = -2;
        for (unsigned b = 0; b < (1u << in.size()); ++b) {
            bool fits = true;
            for (size_t k = 0; k < in.size(); ++k) fits = fits && (in[k] < 0 || in[k] == int(b >> k & 1));
            if (!fits) continue;
            const int v = g.function->table[b];
            seen = seen == -2 || seen == v ? v : -1;
            if (seen == -1) return -1;
        }
        return seen;
    };
    const auto late = [&](int n) {
        const int from = slow->stuck, a = before[size_t(n)], b = now[size_t(n)];
        return b == from ? b : a == from ? from : a < 0 || b < 0 ? -1 : b;
    };
    const auto clock = [&](std::vector<int>& v, const std::vector<int>& q, bool faulty) {
        for (size_t k = 0; k < c.inputs.size(); ++k) v[size_t(c.inputs[k])] = inputs[k];
        for (size_t k = 0; k < c.registers.size(); ++k) v[size_t(c.registers[k].q)] = q[k];
        if (faulty && slow->gate < 0 && c.driver[size_t(slow->net)] < 0) v[size_t(slow->net)] = late(slow->net);
        for (size_t g = 0; g < c.gates.size(); ++g) {
            std::vector<int> in;
            for (size_t k = 0; k < c.gates[g].in.size(); ++k)
                in.push_back(faulty && slow->gate == int(g) && slow->input == int(k) ? late(c.gates[g].in[k]) : v[size_t(c.gates[g].in[k])]);
            const int out = c.gates[g].out;
            v[size_t(out)] = gate(c.gates[g], in);
            if (faulty && slow->gate < 0 && slow->net == out) v[size_t(out)] = late(out);
        }
        std::vector<int> next;
        for (const auto& r : c.registers) next.push_back(v[size_t(r.next)]);
        return next;
    };
    const std::vector<int> launched = clock(before, state, false);
    return clock(now, launched, slow != nullptr);
}

// What a tester sees, outputs then registers, with one net shorted to another that pulls it to a value, by the definition: the net takes the value where the other has it
static std::vector<int> seenWith(const dft::Circuit& c, const std::vector<int>& inputs, const std::vector<int>& state, const dft::Fault* bridge) {
    std::vector<int> v(c.nets.size(), -1);
    const auto run = [&](int pulled) {  // pulled: what the net is, or -2
        const auto put = [&](int n, int value) { v[size_t(n)] = pulled != -2 && n == bridge->net ? pulled : value; };
        for (size_t k = 0; k < c.inputs.size(); ++k) put(c.inputs[k], inputs[k]);
        for (size_t k = 0; k < c.registers.size(); ++k) put(c.registers[k].q, state[k]);
        for (const auto& g : c.gates) {
            int seen = -2;
            const auto at = [&](size_t k) {  // what a register holds inside stays, whatever pulls at its output's wire
                for (size_t q = 0; g.pins[k] == "what it holds" && q < c.registers.size(); ++q)
                    if (c.registers[q].q == g.in[k]) return state[q];
                return v[size_t(g.in[k])];
            };
            for (unsigned b = 0; b < (1u << g.in.size()); ++b) {
                bool fits = true;
                for (size_t k = 0; k < g.in.size(); ++k) fits = fits && (at(k) < 0 || at(k) == int(b >> k & 1));
                if (fits) seen = seen == -2 || seen == int(g.function->table[b]) ? int(g.function->table[b]) : -1;
                if (seen == -1) break;
            }
            put(g.out, seen);
        }
    };
    run(-2);
    if (bridge) {
        const int own = v[size_t(bridge->net)], other = v[size_t(bridge->other)], to = bridge->stuck;
        run(other == to || own == to ? to : other < 0 || own < 0 ? -1 : own);
    }
    std::vector<int> out;
    for (const int n : c.outputs) out.push_back(v[size_t(n)]);
    for (const auto& r : c.registers) out.push_back(v[size_t(r.next)]);
    return out;
}

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("dft" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string lib = (dir / "tiny.lib").string();
    std::ofstream(lib) << kLiberty;

    // a cell function compiled gives its truth table back
    const dft::Function f = dft::compile(4, [](unsigned b) { return ((b & 1) && (b & 2)) != ((b & 4) || (b & 8)); });
    check(f.table.size() == 16 && f.program.size() < 12, "a function compiles to a few choices (" + std::to_string(f.program.size()) + ")");

    // a register behind a clock gate keeps what it has while the gate is off, takes its data when it is on, and has no fault on what is no pin of it
    {
        const Builder b = randomDesign(7, 4, 4, 14, false, true);
        const dft::Circuit c = dft::readCircuit(b.json(), "top", {lib}, "clk", "se");
        bool right = c.clockGates.size() == 1 && c.clockGates[0].test == "TE";
        int kept = 0, taken = 0;
        const auto gate = std::find_if(c.gates.begin(), c.gates.end(), [](const dft::Gate& g) { return g.instance == "cg"; });
        const auto data = std::find_if(c.gates.begin(), c.gates.end(), [](const dft::Gate& g) { return g.instance == "r0" && g.pin == "next"; });
        right = right && gate != c.gates.end() && data != c.gates.end();
        const auto pin = [&](const char* name) { return size_t(std::find(data->pins.begin(), data->pins.end(), name) - data->pins.begin()); };
        for (unsigned bits = 0; right && bits < data->function->table.size(); ++bits) {
            const auto is = [&](size_t p) { return bool(bits >> p & 1); };
            if (is(pin("SE")) || !is(pin("RN"))) continue;
            const bool on = is(pin("clock on"));
            right = data->function->table[bits] == is(on ? pin("D") : pin("what it holds"));
            ++(on ? taken : kept);
        }
        for (const auto& f : dft::faultsOf(c)) right = right && nameOf(c, f).find("clock on") == std::string::npos && nameOf(c, f).find("what it holds") == std::string::npos;
        check(right && kept && taken, "a register behind a clock gate and a buffer: " + std::to_string(kept) + " states kept, " + std::to_string(taken) + " taken");
    }

    int asked = 0, shadowed = 0;
    int testable = 0, untestable = 0, wrong = 0, missed = 0, unseen = 0, faults = 0, patterns = 0, chain = 0;
    for (unsigned seed = 1; seed <= 90; ++seed) {
        const Builder b = randomDesign(seed, 4, 4, 14, seed % 3 == 0, seed % 4 == 0);
        const dft::Circuit c = dft::readCircuit(b.json(), "top", {lib}, "clk", "se");
        dft::Options o;
        o.randomBlocks = seed % 2 ? 1 : 0;  // half of them by the search alone
        o.seed = seed;
        if (seed > 40) {  // the solver's questions: all that the search does not find at once
            o.backtracks = 0;
            o.solve = [&](const std::vector<std::string>& problems) {
                std::vector<dft::Options::Answer> answers;
                for (const auto& x : problems) answers.push_back(bruteForce(x)), ++asked;
                return answers;
            };
        }
        const dft::Result r = dft::generate(c, o);
        // every pattern there is: 4 inputs, scan in, 4 registers, the scan enable and reset held
        std::vector<dft::Pattern> all;
        for (unsigned bits = 0; bits < 512; ++bits) {
            dft::Pattern p;
            unsigned at = 0;
            for (const int n : c.inputs) p.inputs.push_back(c.held.count(n) ? int8_t(c.held.at(n)) : n == c.clock ? int8_t(0) : int8_t(bits >> at++ & 1));
            for (size_t k = 0; k < c.registers.size(); ++k) p.state.push_back(int8_t(bits >> at++ & 1));
            all.push_back(p);
        }
        std::vector<dft::Fault> truth = r.faults;
        for (auto& x : truth) x.state = dft::Fault::open;
        dft::simulate(c, all, truth);
        for (size_t k = 0; k < truth.size(); ++k) {
            const bool can = truth[k].state == dft::Fault::detected;
            ++faults;
            if (r.faults[k].state == dft::Fault::chain) { ++chain; continue; }
            ++(can ? testable : untestable);
            wrong += r.faults[k].state == dft::Fault::untestable && can;
            missed += (can && r.faults[k].state != dft::Fault::detected) || (!can && r.faults[k].state != dft::Fault::untestable);
            shadowed += !can && dft::behindMemory(c, r.faults[k]);
            unseen += r.faults[k].state == dft::Fault::detected && !can;
        }
        patterns += int(r.patterns.size());
        check(c.chains.size() == 1 && c.chains[0].registers.size() == 4, "seed " + std::to_string(seed) + ": one chain of four") ;
        if (g_fail) break;
    }
    check(untestable > 20 && testable > 1000, "the circuits have faults of both kinds: " + std::to_string(testable) + " testable, " + std::to_string(untestable) + " not, " + std::to_string(chain) + " on the scan path, " + std::to_string(patterns) + " patterns");
    check(asked > 300 && shadowed > 50, "and the solver was asked about " + std::to_string(asked) + " of them; " + std::to_string(shadowed) + " lie behind a memory");
    check(wrong == 0, "none called untestable can be shown (" + std::to_string(wrong) + ")");
    check(missed == 0, "none that can be shown is missed (" + std::to_string(missed) + ")");
    check(unseen == 0, "none is said to be shown that cannot be (" + std::to_string(unseen) + ")");

    // Slow nets: the same generator on the circuit unrolled over two clocks, held to every pattern there is and to the definition
    int slowFaults = 0, shownSlow = 0, falsely = 0, overlooked = 0, badly = 0, slowPatterns = 0;
    for (unsigned seed = 1; seed <= 45 && !g_fail; ++seed) {
        const Builder b = randomDesign(seed, 4, 4, 14, seed % 3 == 0, seed % 4 == 0);
        const dft::Circuit c = dft::readCircuit(b.json(), "top", {lib}, "clk", "se");
        const dft::AtSpeed two = dft::atSpeed(c);
        dft::Options o;
        o.randomBlocks = seed % 2 ? 1 : 0;
        o.seed = seed, o.faults = two.faults;
        o.solve = [&](const std::vector<std::string>& problems) {
            std::vector<dft::Options::Answer> answers;
            for (const auto& x : problems) answers.push_back(bruteForce(x));
            return answers;
        };
        const dft::Result r = dft::generate(two.circuit, o);
        slowPatterns += int(r.patterns.size());
        for (const auto& p : r.patterns) {  // what it expects of a good chip
            const std::vector<int> took = captured(c, {p.inputs.begin(), p.inputs.begin() + long(c.inputs.size())}, {p.state.begin(), p.state.end()}, nullptr);
            badly += took != std::vector<int>(p.capture.begin(), p.capture.end());
        }
        std::vector<char> can(r.faults.size(), 0);
        for (unsigned bits = 0; bits < 512; ++bits) {
            std::vector<int> in, state;
            unsigned at = 0;
            for (const int n : c.inputs) in.push_back(c.held.count(n) ? c.held.at(n) : n == c.clock ? 0 : int(bits >> at++ & 1));
            for (size_t k = 0; k < c.registers.size(); ++k) state.push_back(int(bits >> at++ & 1));
            const std::vector<int> good = captured(c, in, state, nullptr);
            for (size_t k = 0; k < r.faults.size(); ++k) {
                if (can[k]) continue;
                const std::vector<int> bad = captured(c, in, state, &two.sites[k]);
                for (size_t q = 0; q < good.size(); ++q) can[k] = can[k] || (good[q] >= 0 && bad[q] >= 0 && good[q] != bad[q]);
            }
        }
        for (size_t k = 0; k < r.faults.size(); ++k) {
            ++slowFaults, shownSlow += can[k];
            falsely += r.faults[k].state == dft::Fault::detected && !can[k];
            overlooked += can[k] && r.faults[k].state != dft::Fault::detected;
            badly += !can[k] && r.faults[k].state != dft::Fault::untestable;
        }
    }
    check(slowFaults > 1500 && shownSlow > 600 && shownSlow < slowFaults, std::to_string(slowFaults) + " slow rises and falls, " + std::to_string(shownSlow) + " of which some pattern shows, with " + std::to_string(slowPatterns) + " patterns");
    check(!falsely && !overlooked && !badly, "each is shown exactly when it can be, by the definition (" + std::to_string(falsely) + ", " + std::to_string(overlooked) + ", " + std::to_string(badly) + ")");

    // Two nets shorted: every pair there is in small circuits, held to every pattern there is and to the definition
    int shorts = 0, shownShorts = 0, looped = 0, left = 0, wrongly = 0;
    for (unsigned seed = 1; seed <= 45 && !g_fail; ++seed) {
        const Builder b = randomDesign(seed, 4, 4, 14, seed % 3 == 0, seed % 4 == 0);
        const dft::Circuit c = dft::readCircuit(b.json(), "top", {lib}, "clk", "se");
        std::mt19937 r(seed);
        std::vector<std::pair<int, int>> pairs;
        for (int k = 0; k < 12; ++k) pairs.push_back({int(r() % c.nets.size()), int(r() % c.nets.size())});
        const dft::Bridged two = dft::bridges(c, pairs);
        looped += two.loops, left += int(2 * two.later.size());
        dft::Options o;
        o.randomBlocks = seed % 2 ? 1 : 0;
        o.seed = seed, o.faults = two.faults;
        o.solve = [&](const std::vector<std::string>& problems) {
            std::vector<dft::Options::Answer> answers;
            for (const auto& x : problems) answers.push_back(bruteForce(x));
            return answers;
        };
        if (two.faults.empty()) continue;
        const dft::Result got = dft::generate(two.circuit, o);
        for (const auto& p : got.patterns) {
            std::vector<int> wanted(p.outputs.begin(), p.outputs.end());
            wanted.insert(wanted.end(), p.capture.begin(), p.capture.end());
            wrongly += seenWith(c, {p.inputs.begin(), p.inputs.begin() + long(c.inputs.size())}, {p.state.begin(), p.state.end()}, nullptr) != wanted;
        }
        for (size_t k = 0; k < got.faults.size(); ++k) {
            bool can = false;
            for (unsigned bits = 0; bits < 512 && !can; ++bits) {
                std::vector<int> in, state;
                unsigned at = 0;
                for (const int n : c.inputs) in.push_back(c.held.count(n) ? c.held.at(n) : n == c.clock ? 0 : int(bits >> at++ & 1));
                for (size_t q = 0; q < c.registers.size(); ++q) state.push_back(int(bits >> at++ & 1));
                const std::vector<int> good = seenWith(c, in, state, nullptr), bad = seenWith(c, in, state, &two.sites[k]);
                for (size_t q = 0; q < good.size(); ++q) can = can || (good[q] >= 0 && bad[q] >= 0 && good[q] != bad[q]);
            }
            ++shorts, shownShorts += can;
            wrongly += (got.faults[k].state == dft::Fault::detected) != can || (!can && got.faults[k].state != dft::Fault::untestable);
        }
    }
    check(shorts > 400 && shownShorts > 200 && shownShorts < shorts && looped > 50, std::to_string(shorts) + " shorts between two nets, " + std::to_string(shownShorts) + " of which some pattern shows; " + std::to_string(looped) + " more feed themselves, " + std::to_string(left) + " are for another circuit");
    check(!wrongly, "each is shown exactly when it can be, by the definition (" + std::to_string(wrongly) + ")");

    // As a tester reads it (tools/stil_play.py runs such files on a chip): a load per pattern, one before and after for the chain, the resets', and the last capture; a ! per inversion
    {
        int inverting = 0;
        bool right = true;
        for (unsigned seed = 1; seed <= 12; ++seed) {
            const dft::Circuit c = dft::readCircuit(randomDesign(seed, 4, 4, 14, seed % 3 == 0, false).json(), "top", {lib}, "clk", "se");
            dft::Pattern p;
            for (const int n : c.inputs) p.inputs.push_back(c.held.count(n) ? c.held.at(n) : 0);
            p.state = {1, 0, 1, 1};
            dft::expect(c, p);
            const std::string t = dft::stil(c, {p}, "top");
            const auto& ch = c.chains[0];
            const size_t from = t.find("ScanCells"), cells = t.find(';', from), call = t.find("Call", t.find("pattern 0")), data = t.find(" = ", call) + 3;
            bool flip = false;
            size_t k = 0;
            std::string wanted(4, '?');  // read back from the cells' list
            for (size_t at = from; at < cells && k < 4; ++at) {
                if (t[at] == '!') flip = !flip, ++inverting;
                if (t[at] == '"') wanted[3 - k] = char('0' + (p.state[size_t(ch.registers[k])] ^ int(flip))), at = t.find('"', at + 1), ++k;
            }
            size_t calls = 0;
            for (size_t at = 0; (at = t.find("Call ", at)) != std::string::npos; ++at) ++calls;
            const bool resets = t.find("the resets") != std::string::npos;
            right = right && t.substr(data, 4) == wanted && calls == size_t(resets ? 5 : 4) && t.rfind("STIL 1.0;", 0) == 0;
        }
        check(right && inverting > 0, "the STIL loads each register through the chain's " + std::to_string(inverting) + " inversions");
    }

    // what is refused
    const auto refused = [&](const std::function<void(Builder&)>& change, const char* why) {
        Builder b = randomDesign(1, 4, 4, 14);
        change(b);
        try {
            dft::readCircuit(b.json(), "top", {lib}, "clk", "se");
        } catch (const std::exception& e) {
            return std::string(e.what()).find(why) != std::string::npos;
        }
        return false;
    };
    check(refused([](Builder& b) { b.cell("DFF", "plain", {{"CK", 2}, {"D", 6}}, {{"Q", b.bit("z")}}); }, "no scan input"), "a register off the chain is refused");
    check(refused([](Builder& b) { b.cell("MYSTERY", "m", {{"A", 6}}, {{"Y", b.bit("z")}}); }, "none of the Liberty files"), "a cell the libraries do not know is refused");
    check(refused([](Builder& b) { const int x = b.bit("x"), y = b.bit("yy"); b.cell("INV", "l1", {{"A", x}}, {{"Y", y}}); b.cell("INV", "l2", {{"A", y}}, {{"Y", x}}); }, "loop"), "a loop is refused");
    check(refused([](Builder& b) { QJsonObject c = b.cells["r1"].toObject(), j = c["connections"].toObject(); j["CK"] = QJsonArray{6}; c["connections"] = j; b.cells["r1"] = c; }, "not on the one edge"), "a register on another clock is refused");
    check(refused([](Builder& b) { QJsonObject c = b.cells["r2"].toObject(), j = c["connections"].toObject(); j["SI"] = QJsonArray{6}; c["connections"] = j; b.cells["r2"] = c; b.ports.remove("so"); }, "reaches no output"), "a chain with no way out is refused");

    fs::remove_all(dir);
    std::printf(g_fail ? "FAILED (%d)\n" : "OK\n", g_fail);
    return g_fail ? 1 : 0;
}
