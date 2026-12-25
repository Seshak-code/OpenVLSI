// Formal verification with the synthesis tool's own provers (Yosys and its ABC): no testbench, every input.
//
// formal_equivalence (Conformal's job): a netlist against the RTL it came from. Registers are matched by name and cut, so what is left is the
// logic between them: a point per output and per register input, compared whatever its inputs (ABC's SAT sweeping). Points that remain are
// tried again with the RTL's x values matching anything, and with the registers that did not match (a state machine synthesis encoded anew)
// followed from reset by property-directed reachability. Memory macros and other black boxes must see the same inputs on both sides.
//
// formal_prove (Jasper's job): the assert and cover statements in the RTL, each proven for ever, or broken with a waveform, by the same
// reachability engine from the state a reset leaves. An assertion whose condition never happens is vacuous, not proven.
//
// ponytail: one clock for what is followed through time; assertions are Verilog's (inside always blocks, or continuous), as Yosys's own reader
// takes them: no SystemVerilog sequences.
#include "cmd/registry.h"
#include "cmd/run_record.h"
#include "flow/rtl_flow.h"
#include "flow/subprocess.h"
#include "oadb/oadb.h"
#include "sim/ade.h"

#include <QCoreApplication>
#include <QJsonArray>

#include <algorithm>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>

namespace cmd {

namespace {

namespace fs = std::filesystem;
using acutesim::compute::orchestration::RtlFlowTools;

std::string s(const QJsonObject& a, const char* k) { return a[k].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }
fs::path base(Context& c) { return fs::absolute(fs::path(c.workspace.file()).parent_path()); }
std::string slurp(const fs::path& f) {
    std::ifstream in(f, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
QJsonObject readJson(const fs::path& f) { return QJsonDocument::fromJson(QByteArray::fromStdString(slurp(f))).object(); }
void identifier(const std::string& name, const char* what) {
    static const std::regex good("[A-Za-z_][A-Za-z0-9_$]*");
    if (!std::regex_match(name, good)) throw std::invalid_argument(std::string(what) + " is not a plain identifier: '" + name + "'");
}

// Yosys and ABC in a run's directory, on scripts written there (named files stay for a look)
struct Provers {
    std::string yosys, abc;
    RunRecord& job;
    std::chrono::seconds limit;

    std::string run(const std::string& exe, const std::vector<std::string>& args, int* exit) const {
        acutesim::orchestration::Subprocess p(exe, args);
        p.setWorkingDirectory(job.dir.string());
        p.setTimeout(limit + std::chrono::seconds(60));
        p.setCancelFlag(job.cancel);
        const auto r = p.run();
        if (job.stopped()) throw std::runtime_error("stopped");
        if (r.timed_out) throw std::runtime_error(fs::path(exe).filename().string() + " passed its time limit");
        *exit = r.exit_code;
        return r.stdout_output + r.stderr_output;
    }
    void script(const std::string& name, const std::string& text) const {
        std::ofstream(job.dir / (name + ".ys")) << text;
        int exit = 0;
        const std::string out = run(yosys, {"-q", "-l", name + ".log", name + ".ys"}, &exit);
        if (exit == 0) return;
        std::string why = out;
        if (const size_t at = why.rfind("ERROR:"); at != std::string::npos) why = why.substr(at);
        throw std::runtime_error("Yosys, " + name + ": " + why.substr(0, 600));
    }
    std::string aig(const std::string& commands) const {
        int exit = 0;
        return run(abc, {"-c", commands}, &exit);
    }
};
Provers provers(RunRecord& job, int seconds) {
    const std::string yosys = RtlFlowTools::detect().yosys;
    if (yosys.empty()) throw std::runtime_error("Yosys is needed (flow_tools says where it is looked for)");
    const fs::path abc = fs::path(yosys).parent_path() / "yosys-abc";
    if (!fs::exists(abc)) throw std::runtime_error("yosys-abc is needed beside " + yosys);
    return {yosys, abc.string(), job, std::chrono::seconds(seconds)};
}

std::string quoted(const std::string& file) {
    if (file.find_first_of("\"\n\\") != std::string::npos) throw std::invalid_argument("a file's name has a character Yosys would read: " + file);
    return "\"" + file + "\"";
}
std::vector<std::string> sources(const QJsonArray& list) {
    std::vector<std::string> out;
    for (const auto& v : list) {
        const std::string f = v.toString().toStdString();
        if (!fs::path(f).is_absolute() || !fs::is_regular_file(f)) throw std::invalid_argument("no source file at the absolute path '" + f + "'");
        quoted(f);
        out.push_back(f);
    }
    if (out.empty()) throw std::invalid_argument("Verilog sources are required");
    return out;
}

// The clock and reset: as given ("rst_n" active low is "!rst_n"), else the top's input of a usual name; "" none
struct Control {
    std::string clock, reset;
    bool resetHigh = true;
    std::string simulate(const std::string& module = "") const {  // the state two reset cycles leave, as the initial one; what they leave unknown stays any value
        if (reset.empty() || clock.empty()) return "";
        return "sim -clock " + clock + (resetHigh ? " -reset " : " -resetn ") + reset + " -rstlen 2 -n 2 -w " + module + "\n";
    }
    QJsonValue shown() const { return reset.empty() ? QJsonValue() : q((resetHigh ? "" : "!") + reset); }
};
Control control(const Provers& p, const std::string& read, const std::string& top, const QJsonObject& a, const std::string& clock) {
    p.script("ports", read + "hierarchy -check -top " + top + "\ntee -q -o ports.txt select -list " + top + "/i:*\n");
    std::set<std::string> inputs;
    std::istringstream in(slurp(p.job.dir / "ports.txt"));
    for (std::string line; std::getline(in, line);) inputs.insert(line.substr(line.find('/') + 1));
    Control out;
    const auto known = [&](const std::string& name, const char* what) {
        identifier(name, what);
        if (!inputs.count(name)) throw std::invalid_argument(top + " has no input " + name + " (its " + what + ")");
        return name;
    };
    static const std::regex clockName("^(i_)?(clk|clock)(_i)?$", std::regex::icase), resetName("^(i_)?(a?rst|a?reset|rst_a|rst_s)(_?(n|b|ni|bi))?(_i)?$", std::regex::icase), low("(n|b|ni|bi)(_i)?$", std::regex::icase);
    if (!clock.empty()) out.clock = known(clock, "clock");
    if (a.contains("reset")) {
        std::string r = s(a, "reset");
        if (!r.empty() && r[0] == '!') out.resetHigh = false, r.erase(0, 1);
        if (!r.empty()) out.reset = known(r, "reset");
    }
    for (const auto& name : inputs) {
        if (out.clock.empty() && std::regex_match(name, clockName)) out.clock = name;
        if (!a.contains("reset") && out.reset.empty() && std::regex_match(name, resetName)) out.reset = name, out.resetHigh = !std::regex_search(name, low);
    }
    return out;
}

// ── AIGER, the binary form: its output lines are text, and all that is needed here ──
struct Aiger {
    std::string rest;                // the gates and what follows
    std::vector<long> head;          // M I L O A [B C ...]
    std::vector<std::string> lines;  // latches, outputs, constraints, in that order
    explicit Aiger(const fs::path& f) {
        const std::string text = slurp(f);
        size_t at = text.find('\n');
        if (text.rfind("aig ", 0) != 0 || at == std::string::npos) throw std::runtime_error("no AIGER file " + f.string());
        std::istringstream h(text.substr(4, at - 4));
        for (long v; h >> v;) head.push_back(v);
        if (head.size() < 5) throw std::runtime_error("malformed AIGER file " + f.string());
        const long n = head[2] + head[3] + (head.size() > 5 ? head[5] : 0) + (head.size() > 6 ? head[6] : 0);
        ++at;
        for (long k = 0; k < n; ++k) {
            const size_t e = text.find('\n', at);
            if (e == std::string::npos) throw std::runtime_error("truncated AIGER file " + f.string());
            lines.push_back(text.substr(at, e - at));
            at = e + 1;
        }
        rest = text.substr(at);
    }
    size_t outputs() const { return size_t(head[3]); }
    long output(size_t k) const { return std::stol(lines[size_t(head[2]) + k]); }  // a literal: 0 never, 1 always
    // output k alone, true where it is false here: what the prover looks for
    void only(size_t k, const fs::path& f) const {
        std::ofstream o(f, std::ios::binary);
        const long constraints = head.size() > 6 ? head[6] : 0;
        o << "aig " << head[0] << " " << head[1] << " " << head[2] << " 1 " << head[4];
        if (constraints) o << " 0 " << constraints;
        o << "\n";
        for (long l = 0; l < head[2]; ++l) o << lines[size_t(l)] << "\n";
        o << (output(k) ^ 1) << "\n";
        for (size_t l = lines.size() - size_t(constraints); l < lines.size(); ++l) o << lines[l] << "\n";
        o << rest;
    }
};
std::map<size_t, std::string> outputNames(const fs::path& map) {  // write_aiger -map's
    std::map<size_t, std::string> out;
    std::ifstream in(map);
    for (std::string kind, name; in >> kind;) {
        size_t index = 0, bit = 0;
        std::string line;
        std::getline(in, line);
        std::istringstream l(line);
        if (kind == "output" && l >> index >> bit >> name) out[index] = name + (bit ? "[" + std::to_string(bit) + "]" : "");
    }
    return out;
}

// property-directed reachability on a file with one output: proven it never rises, or reached (with a witness), or neither in the time
struct Reached { enum { proven, reached, unknown } state; int frames; };
Reached reach(const Provers& p, const std::string& file, const std::string& witness = "") {
    const std::string out = p.aig("read_aiger " + file + "; fold; strash; pdr -T " + std::to_string(p.limit.count()) + "; print_status" + (witness.empty() ? "" : "; write_cex -a " + witness));
    static const std::regex status("Status = *(-?[0-9]+) *Frames = *(-?[0-9]+)"), at("asserted in frame ([0-9]+)");
    std::smatch m;
    if (!std::regex_search(out, m, status)) throw std::runtime_error("ABC gave no status on " + file + ": " + out.substr(out.size() > 300 ? out.size() - 300 : 0));
    const int code = std::stoi(m[1]);
    int frames = std::stoi(m[2]);
    if (std::regex_search(out, m, at)) frames = std::stoi(m[1]);
    return {code == 1 ? Reached::proven : code == 0 ? Reached::reached : Reached::unknown, frames};
}

// A netlist (RTLIL, flat) with its clock gates taken out: a register clocked through one is a register on the clock itself that loads while the gate's enable is on, as the
// RTL has it. gate: its cell and ports, as flow::Platform::clockGate names them. Throws when a gated clock goes to anything else.
std::string withoutClockGates(const std::string& rtlil, const std::string& gate) {
    static const std::regex named("(\\w+) (\\w+):(\\w+):(\\w+)(?: (\\w+))?");
    std::smatch ports;
    if (!std::regex_match(gate, ports, named)) throw std::logic_error("a clock gate is cell enable:clock:gated and perhaps a test pin, not " + gate);
    struct Block { std::string kind; std::vector<std::string> lines; };
    const auto signal = [](const Block& b, const std::string& port) {
        const std::string start = "    connect \\" + port + " ";
        for (const auto& l : b.lines) if (l.rfind(start, 0) == 0) return l.substr(start.size());
        return std::string();
    };
    std::vector<Block> all;  // a cell each, and what is between
    std::istringstream in(rtlil);
    bool cell = false;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("  cell ", 0) == 0) all.push_back({line.substr(7, line.find(' ', 7) - 7), {}}), cell = true;
        else if (!cell && (all.empty() || !all.back().kind.empty())) all.push_back({"", {}});
        all.back().lines.push_back(line);
        if (cell && line == "  end") cell = false, all.push_back({"", {}});
    }
    std::map<std::string, std::pair<std::string, std::string>> gated;  // a gated clock -> (enable, clock)
    for (const Block& b : all)
        if (b.kind == "\\" + ports[1].str() && ports[5].matched && signal(b, ports[5]) != "1'0") throw std::runtime_error("a clock gate's test pin is not at 0 in the mission mode: " + signal(b, ports[5]));
        else if (b.kind == "\\" + ports[1].str()) gated[signal(b, ports[4])] = {signal(b, ports[2]), signal(b, ports[3])};
    if (gated.empty()) return rtlil;
    std::string out;
    for (Block& b : all) {
        if (b.kind == "\\" + ports[1].str()) continue;
        if (!b.kind.empty())
            for (const auto& l : b.lines) {
                const size_t at = l.rfind(' ');
                if (l.rfind("    connect ", 0) != 0 || at == std::string::npos || !gated.count(l.substr(at + 1))) continue;
                const auto [enable, clock] = gated.at(l.substr(at + 1));
                static const std::regex plain("\\$_DFF_P_"), reset("\\$_DFF_P([NP][01])_");
                std::smatch m;
                std::string kind;
                if (l.rfind("    connect \\C ", 0) == 0 && std::regex_match(b.kind, plain)) kind = "$_DFFE_PP_";
                else if (l.rfind("    connect \\C ", 0) == 0 && std::regex_match(b.kind, m, reset)) kind = "$_DFFE_P" + m[1].str() + "P_";
                else throw std::runtime_error("a gated clock goes to a " + b.kind + ", not only to registers on its rising edge: not compared yet");
                std::vector<std::string> lines;
                for (const auto& x : b.lines) {
                    if (x.rfind("  cell ", 0) == 0) lines.push_back("  cell " + kind + x.substr(7 + b.kind.size()));
                    else if (x == l) lines.push_back("    connect \\C " + clock), lines.push_back("    connect \\E " + enable);
                    else lines.push_back(x);
                }
                b.lines = lines;
                break;
            }
        for (const auto& l : b.lines) out += l + "\n";
    }
    return out;
}

// ── Equivalence ──
QJsonObject equivalence(const QJsonObject& a, RunRecord& job) {
    const Provers p = provers(job, a["timeout_s"].toInt(30));
    const std::string top = s(a, "top");
    identifier(top, "the top module");
    std::string gold = "read_verilog -sv", gate;
    for (const auto& f : sources(a["verilog"].toArray())) gold += " " + quoted(f);
    gold += "\n";
    for (const auto& f : a["liberty"].toArray()) gate += "read_liberty -ignore_miss_func " + quoted(f.toString().toStdString()) + "\n";
    std::set<std::string> boxes;
    for (const auto& f : a["macros"].toArray()) {
        const std::string file = f.toString().toStdString(), text = slurp(file);
        gate += "read_liberty -lib " + quoted(file) + "\n";
        static const std::regex cell("\\bcell\\s*\\(\\s*\"?([A-Za-z_][A-Za-z0-9_$]*)\"?\\s*\\)");
        for (std::sregex_iterator it(text.begin(), text.end(), cell), end; it != end; ++it)
            if (boxes.insert((*it)[1]).second) gold += "delete =" + (*it)[1].str() + "\n";  // the RTL's own, whole or empty, gives way to the box the netlist has: the same pins on both sides
        gold += "read_liberty -lib " + quoted(file) + "\n";
    }
    const std::string clockGate = s(a, "clock_gate");
    static const std::regex gateAndPorts("[A-Za-z_]\\w* [A-Za-z_]\\w*:[A-Za-z_]\\w*:[A-Za-z_]\\w*( [A-Za-z_]\\w*)?");
    if (!clockGate.empty() && !std::regex_match(clockGate, gateAndPorts)) throw std::invalid_argument("clock_gate is a cell and its ports, as CG EN:CK:GCK");
    if (!clockGate.empty()) {  // a box: its Liberty gives it no function
        const size_t space = clockGate.find(' ');
        const size_t test = clockGate.find(' ', space + 1);
        const std::string ports = clockGate.substr(space + 1, test == std::string::npos ? test : test - space - 1), in = ports.substr(0, ports.rfind(':')) + (test == std::string::npos ? "" : ":" + clockGate.substr(test + 1));
        std::ofstream(job.dir / "clock_gate.v") << "module " << clockGate.substr(0, space) << "(input " << std::regex_replace(in, std::regex(":"), ", input ") << ", output " << ports.substr(ports.rfind(':') + 1) << "); endmodule\n";
        gate += "read_verilog -lib clock_gate.v\n";
    }
    const std::string netlist = s(a, "netlist");
    if (!fs::is_regular_file(netlist)) throw std::invalid_argument("no netlist " + netlist);
    gate += "read_verilog -sv " + quoted(netlist) + "\n";
    job.stage("reading the RTL");
    const Control c = control(p, gold, top, a, s(a, "clock"));
    std::string open;  // a macro's pins become the design's own: what goes in is compared, what comes out is any value, the same on both sides
    for (const auto& b : boxes) open += "expose -evert t:" + b + "\n";
    p.script("gold", gold + "hierarchy -check -top " + top + "\nproc; flatten; memory; opt_expr; opt_clean\nsplitnets -ports; opt_clean\nwrite_rtlil gold.il\n");
    job.stage("reading the netlist");
    std::string tied;  // inputs only the netlist has, held as the mission mode holds them (a scan enable at 0)
    const QJsonObject tie = a["tie"].toObject();
    for (auto it = tie.begin(); it != tie.end(); ++it) {
        identifier(it.key().toStdString(), "a tied input");
        if (it.value().toInt(-1) != 0 && it.value().toInt(-1) != 1) throw std::invalid_argument("tie." + it.key().toStdString() + " is 0 or 1");
        tied += "delete -input w:" + it.key().toStdString() + "\nconnect -nounset -set " + it.key().toStdString() + " 1'" + std::to_string(it.value().toInt()) + "\n";
    }
    p.script("gate", gate + "hierarchy -check -top " + top + "\nflatten\n" + tied + "opt_expr; opt_dff -nodffe -nosdff; opt_expr; opt_clean\nsplitnets -ports; opt_clean\nwrite_rtlil gate.il\n");
    if (!clockGate.empty()) {
        const std::string plain = withoutClockGates(slurp(job.dir / "gate.il"), clockGate);
        std::ofstream(job.dir / "gate.il") << plain;
    }

    const std::string tail = "\nhierarchy -top miter\nopt_clean\n";
    const auto toAig = [&](const std::string& name) {
        return "setundef -undriven -anyseq\nopt_clean\nmemory_map\ntechmap; dffunmap; simplemap\nsetundef -undriven -anyseq\naigmap\nopt_clean\nwrite_aiger -zinit -no-startoffset -I -O -map " + name + ".aim " + name + ".aig\n";
    };
    // Followed through time: every register on the one clock's rising edge (then a step is a cycle), and one that nothing sets starts at some
    // value, the same for good. Only a value the RTL itself says is x may be anything the netlist likes.
    const std::string oneClock = "dffunmap\nselect -assert-none t:$_DFF_N_ t:$dff r:CLK_POLARITY=0 %i t:$dlatch\nselect -assert-none t:$dff t:$_DFF_P_ %u" +
                                 (c.clock.empty() ? std::string() : " w:in_" + c.clock + " %co1:+[CLK,C] %d") + "\nformalff -clk2ff -ff2anyinit\n";
    std::set<std::string> recoded;
    for (const auto& r : a["recoded"].toArray()) recoded.insert(r.toString().toStdString());
    struct Outcome {
        size_t points = 0, matched = 0;
        std::vector<std::string> differ, unknown;  // the points not proven
    };
    const auto compare = [&](const std::string& tag, const std::set<std::string>& apart, size_t most) {  // most: over this many points left, not worth going on
        // a register whose encoding differs takes another name on one side, and so is not matched
        std::string text = slurp(job.dir / "gate.il");
        for (const auto& r : apart)
            for (const std::string& from : {"\\" + r + "[", "\\" + r + " ", "\\" + r + "\n"}) {
                const std::string to = "\\" + r + ".recoded" + from.back();
                for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) text.replace(at, from.size(), to);
            }
        std::ofstream(job.dir / (tag + "gate.il")) << text;
        const std::string head = "read_rtlil gold.il\nrename " + top + " gold\nread_rtlil " + tag + "gate.il\nrename " + top + " gate\ndffunmap -ce-only\nexpose -shared -dff -evert-dff gold gate\n" + open + "opt_clean\n" + c.simulate("gold") + c.simulate("gate") + "async2sync; dffunmap; opt_clean\n";
        try {
            p.script(tag + "cut", head + "miter -equiv -flatten -make_outcmp gold gate miter" + tail + "delete miter/w:trigger\n" + toAig(tag + "cut"));
        } catch (const std::runtime_error& e) {
            // a pin of a register (or memory) that only one side has: .r and .v are an asynchronous reset and the value it gives
            static const std::regex lone("No matching port in (gold|gate) module was found for \\\\(\\S+)!");
            std::smatch m;
            const std::string why = e.what();
            if (!std::regex_search(why, m, lone)) throw;
            Outcome out;
            out.points = 1;
            out.differ.push_back(m[2].str() + (m[1] == "gate" ? " (only the RTL has it)" : " (only the netlist has it)"));
            return out;
        }
        p.aig("read_aiger " + tag + "cut.aig; comb; &get; &fraig -C 100000; &put; write_aiger " + tag + "swept.aig");
        const Aiger cut(job.dir / (tag + "cut.aig")), swept(job.dir / (tag + "swept.aig"));
        Outcome out;
        out.points = cut.outputs();
        std::istringstream cutLog(slurp(job.dir / (tag + "cut.log")));
        for (std::string line; std::getline(cutLog, line);) out.matched += line.rfind("New module port: gold/", 0) == 0 && line.size() > 2 && line.compare(line.size() - 2, 2, ".q") == 0;
        const auto names = outputNames(job.dir / (tag + "cut.aim"));
        std::vector<std::string> left;
        for (size_t k = 0; k < out.points; ++k)
            if (swept.output(k) != 1) {  // every output says its two sides are equal: 1 is always
                if (!names.count(k)) throw std::runtime_error("comparison point " + std::to_string(k) + " has no name (" + (job.dir / (tag + "cut.aim")).string() + ")");
                left.push_back(names.at(k));
            }
        if (left.size() > most) out.unknown = left;
        if (left.empty() || left.size() > most) return out;
        job.stage(std::to_string(left.size()) + " of " + std::to_string(out.points) + " points need following through time");
        p.script(tag + "time", head + "miter -equiv -ignore_gold_x -flatten -make_outcmp gold gate miter" + tail + "delete miter/w:trigger\n" + oneClock + "xprop -assume-def-inputs -formal\nformalff -anyinit2ff\n" + toAig(tag + "time"));
        const Aiger all(job.dir / (tag + "time.aig"));
        std::map<std::string, size_t> at;
        for (const auto& [k, name] : outputNames(job.dir / (tag + "time.aim"))) at[name] = k;
        std::vector<int> state(left.size(), Reached::unknown);
        const auto until = std::chrono::steady_clock::now() + 10 * p.limit;  // for all of them: what is not reached by then is undecided
        inParallel(left.size(), [&](size_t k) {
            if (std::chrono::steady_clock::now() > until || !at.count(left[k])) return;  // folded into another point: that one answers, and this stays unknown
            const std::string file = tag + "point" + std::to_string(k) + ".aig";
            all.only(at.at(left[k]), job.dir / file);
            state[k] = reach(p, file).state;
            fs::remove(job.dir / file);
        });
        for (size_t k = 0; k < left.size(); ++k)
            if (state[k] != Reached::proven) (state[k] == Reached::reached ? out.differ : out.unknown).push_back(left[k].rfind("cmp_", 0) == 0 ? left[k].substr(4) : left[k]);
        return out;
    };
    job.stage("comparing");
    Outcome found = compare("", recoded, SIZE_MAX);
    if (!found.differ.empty()) {
        // A state machine encoded anew has registers of the same name that hold something else. First those with another number of bits on the two
        // sides, then the small ones, are not matched but followed from reset. Whatever is then proven is proven: this only decides what is matched.
        std::map<std::string, size_t> width[2];
        for (const int side : {0, 1}) {
            static const std::regex wire("^  wire [^\n]*\\\\(\\S+)\\[[0-9]+\\]$");
            std::istringstream in(slurp(job.dir / (side ? "gate.il" : "gold.il")));
            std::smatch m;
            for (std::string line; std::getline(in, line);)
                if (line.rfind("  wire", 0) == 0 && std::regex_match(line, m, wire)) ++width[side][m[1]];
        }
        std::set<std::string> other, small;
        static const std::regex next("^(.*?)(\\[[0-9]+\\])?\\.d(\\[[0-9]+\\])?$");
        for (const auto& point : found.differ) {
            std::smatch m;
            if (!std::regex_match(point, m, next)) continue;
            const std::string name = m[1];
            if (width[0][name] != width[1][name]) other.insert(name);
            else if (width[1][name] <= 8) small.insert(name);
        }
        for (const auto& more : {other, small}) {
            if (more.empty() || more.size() > 8 || (found.differ.empty() && found.unknown.empty())) continue;
            std::set<std::string> apart = recoded;
            apart.insert(more.begin(), more.end());
            job.stage("again, " + std::to_string(more.size()) + (more.size() == 1 ? " register" : " registers") + " followed from reset");
            const Outcome again = compare("again_", apart, std::max<size_t>(16, 2 * (found.differ.size() + found.unknown.size())));
            if (again.differ.size() + again.unknown.size() < found.differ.size() + found.unknown.size()) found = again, recoded = apart;
        }
    }
    const auto list = [](std::vector<std::string> v) {
        std::sort(v.begin(), v.end());
        QJsonArray out;
        for (size_t k = 0; k < std::min<size_t>(v.size(), 100); ++k) out.append(q(v[k]));
        return out;
    };
    QJsonArray apart;
    for (const auto& r : recoded) apart.append(q(r));
    return {{"equivalent", found.differ.empty() && found.unknown.empty()}, {"points", qint64(found.points)}, {"registers_matched", qint64(found.matched)}, {"registers_followed", apart},
            {"differ", list(found.differ)}, {"differ_count", qint64(found.differ.size())}, {"undecided", list(found.unknown)}, {"undecided_count", qint64(found.unknown.size())}, {"clock", q(c.clock)}, {"reset", c.shown()}};
}

// ── Properties ──
QJsonObject properties(const QJsonObject& a, RunRecord& job) {
    const Provers p = provers(job, a["timeout_s"].toInt(60));
    const std::string top = s(a, "top");
    identifier(top, "the top module");
    std::string read = "read_verilog -formal -sv";
    for (const auto& f : sources(a["verilog"].toArray())) read += " " + quoted(f);
    read += "\n";
    job.stage("reading the design");
    const Control c = control(p, read, top, a, s(a, "clock"));
    if (c.clock.empty()) throw std::invalid_argument(top + " has no input named as a clock: give clock");
    // Each property is sampled by a register at the clock (async2sync's). The reset has run through those too: they begin empty again.
    p.script("design", read + "hierarchy -check -top " + top + "\nproc; flatten; cutpoint -blackbox; memory; opt_clean; async2sync; chformal -lower; opt_clean\n" + c.simulate() +
                 "select -set sampled t:$assert t:$assume %u t:$cover %u %ci1:+[EN] a:init %i\nsetattr -set init 1'0 @sampled\nwrite_rtlil design.il\n");

    // The properties, given plain names to choose them by
    struct Property {
        std::string cell, name, source, kind;  // kind: assert or cover
        QString state;
        int cycles = 0;
        std::string waves;
        double seconds = 0;
    };
    std::vector<Property> all;
    std::istringstream in(slurp(job.dir / "design.il"));
    std::ofstream named(job.dir / "named.il");
    std::string source, hierarchy;
    static const std::regex cell("^  cell \\$(assert|cover|live|fair) (\\S+)$"), attribute("^  attribute \\\\(src|hdlname) \"(.*)\"$");
    for (std::string line; std::getline(in, line);) {
        std::smatch m;
        if (std::regex_match(line, m, attribute)) {
            (m[1] == "src" ? source : hierarchy) = m[2];
        } else if (std::regex_match(line, m, cell)) {
            if (m[1] == "live" || m[1] == "fair") throw std::invalid_argument("the property at " + source + " is about something that happens eventually: only assert, assume and cover of a state are proven");
            Property x{"\\openvlsi_property_" + std::to_string(all.size() + 1), m[2], source.substr(0, source.find('|')), m[1]};
            line = "  cell $" + m[1].str() + " " + x.cell;
            const size_t slash = x.source.rfind('/');
            const std::string where = slash == std::string::npos ? x.source : x.source.substr(slash + 1);
            if (!hierarchy.empty()) x.name = "\\" + std::regex_replace(hierarchy, std::regex(" "), ".");
            x.name = x.name[0] == '\\' ? x.name.substr(1) : x.kind + " at " + where.substr(0, where.find('.', where.find(':')));
            all.push_back(x);
        } else if (line.rfind("  attribute", 0) != 0) {
            source.clear();
            hierarchy.clear();
        }
        named << line << "\n";
    }
    named.close();
    if (all.empty()) throw std::invalid_argument(top + " asserts nothing: write assert (condition); or cover (condition); in the RTL, under `ifdef FORMAL");
    if (a.contains("properties")) {
        std::set<std::string> wanted;
        for (const auto& v : a["properties"].toArray()) wanted.insert(v.toString().toStdString());
        std::vector<Property> some;
        for (const auto& x : all)
            if (wanted.erase(x.name)) some.push_back(x);
        if (!wanted.empty()) throw std::invalid_argument("no property " + *wanted.begin());
        all = some;
    }
    // a cover is reached when its denial breaks; an assertion's own condition is checked for ever happening at all
    std::ofstream(job.dir / "cover.v") << "(* techmap_celltype = \"$cover\" *) module cover_denied (input A, input EN); \\$assert _TECHMAP_REPLACE_ (.A(~A), .EN(EN)); endmodule\n";
    std::ofstream(job.dir / "enable.v") << "(* techmap_celltype = \"$assert\" *) module enable_denied (input A, input EN); \\$cover _TECHMAP_REPLACE_ (.A(EN), .EN(1'b1)); endmodule\n";
    job.stage("proving " + std::to_string(all.size()) + (all.size() == 1 ? " property" : " properties"));
    std::mutex m;
    inParallel(all.size(), [&](size_t k) {
        Property& x = all[k];
        const auto t0 = std::chrono::steady_clock::now();
        const std::string n = "p" + std::to_string(k + 1);
        const auto model = [&](const std::string& name, const std::string& map) {
            p.script(name, "read_rtlil named.il\nselect -set all t:$assert t:$cover\nselect -set others @all c:" + x.cell.substr(1) + " %d\ndelete @others\n" + map +
                               "delete -output\nsetundef -undriven -anyseq\nmemory_map\ndffunmap\nopt_clean\n"
                               "select -assert-none t:$_DFF_N_ t:$dff r:CLK_POLARITY=0 %i t:$dlatch\nselect -assert-none t:$dff t:$_DFF_P_ %u w:" + c.clock + " %co1:+[CLK,C] %d\n"
                               "techmap; dffunmap; simplemap\nsetundef -undriven -anyseq\nopt_clean\nwrite_rtlil " + name + ".il\naigmap\nopt_clean\nwrite_aiger -I -B -zinit -no-startoffset -map " + name + ".aim " + name + ".aig\n");
        };
        try {
            model(n, x.kind == "cover" ? "techmap -map cover.v\n" : "");
            const Reached r = reach(p, n + ".aig", n + ".aiw");
            x.cycles = r.frames;
            if (r.state == Reached::reached) {
                // the witness replayed on the design: a second opinion, and the waveform
                p.script(n + "w", "read_rtlil " + n + ".il\nsim -clock " + c.clock + " -hdlname -timescale 1ns -summary " + n + ".json -vcd " + n + ".vcd -r " + n + ".aiw -map " + n + ".aim\n");
                if (readJson(job.dir / (n + ".json"))["assertions"].toArray().isEmpty()) throw std::runtime_error("the prover's trace does not break it when replayed (" + n + ".vcd)");
                x.waves = n + ".vcd";
                x.state = x.kind == "cover" ? "covered" : "fails";
            } else if (r.state == Reached::proven) {
                x.state = x.kind == "cover" ? "unreachable" : "proven";
                if (x.kind == "assert") {
                    model(n + "e", "techmap -map enable.v\ntechmap -map cover.v\n");
                    if (reach(p, n + "e.aig").state == Reached::proven) x.state = "vacuous";
                }
            } else {
                x.state = "undecided";
            }
        } catch (const std::exception& e) {
            if (job.stopped()) throw;
            throw std::runtime_error(x.name + ": " + e.what());
        }
        x.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::lock_guard<std::mutex> lock(m);
        job.say(x.name + ": " + x.state.toStdString());
    });
    QJsonArray list;
    bool good = true;
    for (const Property& x : all) {
        QJsonObject o{{"name", q(x.name)}, {"kind", q(x.kind)}, {"source", q(x.source)}, {"state", x.state}, {"cycles", x.cycles}, {"seconds", x.seconds}};
        if (!x.waves.empty()) o["vcd"] = q((job.dir / x.waves).string());
        good = good && (x.state == "proven" || x.state == "covered");
        list.append(o);
    }
    return {{"passed", good}, {"properties", list}, {"clock", q(c.clock)}, {"reset", c.shown()}};
}

fs::path runPath(Context& c, const QJsonObject& a) {
    static const std::regex name("^[A-Za-z0-9_]+/(equivalence|properties)\\.[0-9]+$");
    const std::string run = s(a, "run");
    if (!std::regex_match(run, name)) throw std::invalid_argument("a formal run is named <design>/equivalence.N or <design>/properties.N");
    const fs::path d = base(c) / "formal" / run;
    if (!fs::is_directory(d)) throw std::invalid_argument("no formal run " + run);
    return d;
}

using Work = QJsonObject (*)(const QJsonObject&, RunRecord&);
QJsonValue start(Context& c, const std::string& design, const char* kind, const QJsonObject& a, Work work) {
    static const std::regex good("[A-Za-z0-9_]+");
    if (!std::regex_match(design, good)) throw std::invalid_argument("the design's name may use only letters, digits and _");
    const auto [dir, n] = numberedDirectory(base(c) / "formal" / design, std::string(kind) + ".");
    RunRecord job{dir, "formal.log", QJsonObject{{"run", q(design + "/" + kind + "." + std::to_string(n))}, {"kind", kind}, {"design", q(design)}, {"top", a["top"]}, {"verilog", a["verilog"]}, {"netlist", a["netlist"]},
                                                 {"state", "running"}, {"stage", "starting"}, {"pid", QCoreApplication::applicationPid()}, {"started", RunRecord::now()}}};
    job.write();
    const auto run = [a, work](RunRecord& j) {
        try {
            const QJsonObject result = work(a, j);
            for (auto it = result.begin(); it != result.end(); ++it) j.rec[it.key()] = it.value();
            j.finish("done");
        } catch (const std::exception& e) {
            j.finish(j.stopped() ? "stopped" : "failed", j.stopped() ? "" : e.what());
        }
    };
    if (a["wait"].toBool(true)) {
        run(job);
        if (job.rec["state"] != "done") throw std::runtime_error(job.rec["error"].toString().toStdString());
        return job.rec;
    }
    if (!c.jobs) c.jobs = std::make_shared<sim::Jobs>();
    c.jobs->start(dir.string(), [run, job](const std::atomic<bool>& cancel) mutable {
        job.cancel = &cancel;
        run(job);
    });
    return job.rec;
}

}  // namespace

void addFormalCommands(Registry& r) {
    const QJsonObject files{{"type", "array"}, {"description", "the Verilog sources: absolute paths"}, {"items", QJsonObject{{"type", "string"}}}};
    const QJsonObject paths{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}};
    const auto described = [&](const char* text) { QJsonObject o = paths; o["description"] = text; return o; };
    const QJsonObject wait = param("boolean", "wait for the result (default true); false starts it in the background (jobs_list, formal_result, job_stop)");
    const QJsonObject reset = param("string", "the reset input, !name when active low (default: one of a usual name); \"\" none: any starting state");
    r.add({"formal_equivalence", "Proves that a netlist does what its RTL says, for every input and without a testbench (Conformal's job): an implementation run's routed netlist against its sources, or "
                                 "any two given. Returns whether they are equivalent, how many points were compared, and the outputs and registers (name.d: its next state) that differ or are undecided.",
           object({}, {{"flow_run", param("string", "an implementation run: <design>/run.N")}, {"netlist", param("string", "the netlist, in place of the run's (one edited by hand, say): an absolute path")},
                       {"verilog", files}, {"top", param("string", "the top module, without a run")}, {"liberty", described("the netlist's cells, without a run: Liberty files")},
                       {"macros", described("black boxes both sides place, as memories: their Liberty files")}, {"clock", param("string", "the clock input (default the run's, or one of a usual name)")}, {"reset", reset},
                       {"recoded", described("registers synthesis encoded anew, as ctrl.state (found by themselves when small)")},
                       {"clock_gate", param("string", "the clock gate the netlist has and its ports, as CG EN:CK:GCK, and a test pin after a space where it has one (a run built with clock_gating: done by itself)")},
                       {"tie", QJsonObject{{"type", "object"}, {"description", "inputs only the netlist has, and the value each is held at, as {\"scan_enable_0\": 0} (a run with scan chains: done by itself)"}}},
                       {"timeout_s", param("integer", "per point that needs following through time (default 30)")}, {"wait", wait}}),
           [](Context& c, const QJsonObject& given) {
               QJsonObject a = given;
               std::string design = s(a, "top");
               if (a.contains("flow_run")) {
                   static const std::regex name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
                   const std::string run = s(a, "flow_run");
                   if (!std::regex_match(run, name)) throw std::invalid_argument("an implementation run is named <design>/run.N");
                   const fs::path dir = base(c) / "implementation" / run;
                   const QJsonObject rec = readJson(dir / "run.json");
                   if (rec.isEmpty()) throw std::invalid_argument("no implementation run " + run);
                   for (const char* k : {"verilog", "top", "liberty"})
                       if (a.contains(k)) throw std::invalid_argument(std::string(k) + " comes from the run");
                   design = s(rec, "design");
                   const flow::Platform* pdk = flow::findPlatform(s(rec, "platform"));
                   const std::string flowDir = RtlFlowTools::detect().flowDir;
                   if (!pdk || flowDir.empty()) throw std::runtime_error("the run's platform " + s(rec, "platform") + " is not here");
                   const fs::path routed = dir / "results" / s(rec, "platform") / design / "base" / "6_final.v";
                   if (!a.contains("netlist") && !fs::exists(routed)) throw std::invalid_argument(run + " has no routed netlist (" + s(rec, "state") + ")");
                   if (!a.contains("netlist")) a["netlist"] = q(routed.string());
                   QJsonArray liberty, macros = a["macros"].toArray();
                   for (const auto& f : pdk->liberty) liberty.append(q(flow::platformFile(*pdk, flowDir, f)));
                   // its memories and its blocks
                   for (const auto& f : flow::macrosOf(*pdk, (dir / "results" / s(rec, "platform") / design / "base").string()).liberty) macros.append(q(f));
                   a["liberty"] = liberty;
                   if (rec["clock_gating"].toBool()) a["clock_gate"] = q(rec["scan_chains"].toInt() > 0 ? pdk->scanClockGate : pdk->clockGate);
                   a["macros"] = macros;
                   a["top"] = rec["top"];
                   a["verilog"] = rec["verilog"];
                   if (!a.contains("clock")) a["clock"] = rec["clock_port"];
                   if (const int chains = rec["scan_chains"].toInt(); chains > 0 && !a.contains("tie")) {
                       QJsonObject tie{{"scan_enable_0", 0}};
                       for (int k = 0; k < chains; ++k) tie["scan_in_" + QString::number(k)] = 0;
                       a["tie"] = tie;
                   }
               }
               for (const char* k : {"top", "verilog", "netlist", "liberty"})
                   if (!a.contains(k)) throw std::invalid_argument(std::string("give flow_run, or verilog, top, netlist and liberty (no ") + k + ")");
               return start(c, design, "equivalence", a, equivalence);
           },
           true});
    r.add({"formal_prove", "Proves the assert statements in a design's RTL for every input and for ever, or breaks them with a waveform, and finds a way to each cover statement (Jasper's job). They are read "
                           "with FORMAL defined. Each property comes back proven, fails, vacuous (its condition never happens), covered, unreachable, or undecided in the time given.",
           object({}, {{"design", param("string", "a digital design (rtl_design_set): its sources and top")}, {"verilog", files}, {"top", param("string", "the top module")},
                       {"clock", param("string", "the clock input (default: one of a usual name)")}, {"reset", reset}, {"properties", described("only these, by name (default all)")},
                       {"timeout_s", param("integer", "per property (default 60)")}, {"wait", wait}}),
           [](Context& c, const QJsonObject& given) {
               QJsonObject a = given;
               std::string name = s(a, "top");
               if (a.contains("design")) {
                   name = s(a, "design");
                   static const std::regex good("[A-Za-z0-9_]+");
                   const QJsonObject d = std::regex_match(name, good) ? readJson(base(c) / "rtl" / (name + ".json")) : QJsonObject();
                   if (d.isEmpty()) throw std::invalid_argument("no design " + name);
                   if (!a.contains("verilog")) a["verilog"] = d["verilog"];
                   if (!a.contains("top")) a["top"] = d["top"];
                   if (!a.contains("clock") && d.contains("clock_port")) a["clock"] = d["clock_port"];
               }
               if (!a.contains("verilog") || !a.contains("top")) throw std::invalid_argument("give a design, or verilog and top");
               return start(c, name, "properties", a, properties);
           },
           true});
    r.add({"formal_result", "A formal run's record: its state and, once done, what formal_equivalence or formal_prove returned.", object({{"run", param("string", "<design>/equivalence.N or <design>/properties.N")}}),
           [](Context& c, const QJsonObject& a) { return QJsonValue(readJson(runPath(c, a) / "run.json")); }, true});
    r.add({"formal_list", "The formal runs on disk, per design: each one's run, kind, state and outcome.", object({}),
           [](Context& c, const QJsonObject&) {
               QJsonArray out;
               const fs::path root = base(c) / "formal";
               if (!fs::is_directory(root)) return QJsonValue(out);
               std::vector<fs::path> runs;
               for (const auto& d : fs::directory_iterator(root))
                   if (d.is_directory())
                       for (const auto& e : fs::directory_iterator(d.path()))
                           if (fs::exists(e.path() / "run.json")) runs.push_back(e.path());
               std::sort(runs.begin(), runs.end(), [](const fs::path& x, const fs::path& y) {
                   const auto key = [](const fs::path& p) { const std::string n = p.filename().string(); return std::tuple(p.parent_path().string(), n.substr(0, n.find('.')), std::atoi(n.c_str() + n.find('.') + 1)); };
                   return key(x) < key(y);
               });
               for (const auto& f : runs) {
                   const QJsonObject rec = readJson(f / "run.json");
                   QJsonObject o;
                   for (const char* k : {"run", "kind", "design", "state", "error", "equivalent", "passed"})
                       if (rec.contains(k)) o[k] = rec[k];
                   out.append(o);
               }
               return QJsonValue(out);
           },
           true});
}

}  // namespace cmd
