// Test patterns for an implementation run with scan chains (dft/atpg), checked on the routed netlist by another simulator
#include "cmd/registry.h"
#include "cmd/run_record.h"
#include "dft/atpg.h"
#include "flow/crosstalk.h"
#include "flow/rtl_flow.h"
#include "flow/subprocess.h"
#include "oadb/oadb.h"
#include "sim/ade.h"

#include <QCoreApplication>
#include <QJsonArray>

#include <algorithm>
#include <regex>
#include <sstream>

namespace cmd {

namespace {

namespace fs = std::filesystem;
using acutesim::compute::orchestration::RtlFlowTools;

std::string s(const QJsonObject& a, const char* k) { return a[k].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }
fs::path base(Context& c) { return fs::absolute(fs::path(c.workspace.file()).parent_path()); }
QJsonObject readJson(const fs::path& f) {
    std::ifstream in(f, std::ios::binary);
    return QJsonDocument::fromJson(QByteArray::fromStdString(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()))).object();
}

std::string tool(const std::string& exe, const std::vector<std::string>& args, const RunRecord& job, const fs::path& dir) {
    acutesim::orchestration::Subprocess p(exe, args);
    p.setWorkingDirectory(dir.string());
    p.setTimeout(std::chrono::hours(1));
    p.setCancelFlag(job.cancel);
    const auto r = p.run();
    const std::string out = r.stdout_output + r.stderr_output;
    if (job.stopped()) throw std::runtime_error("stopped");
    if (r.timed_out || r.exit_code != 0) throw std::runtime_error(fs::path(exe).filename().string() + (r.timed_out ? " passed an hour" : " failed: " + out.substr(0, 500)));
    return out;
}

QJsonObject patterns(const QJsonObject& a, RunRecord& job) {
    const RtlFlowTools tools = RtlFlowTools::detect();
    if (tools.yosys.empty() || tools.iverilog.empty() || tools.vvp.empty()) throw std::runtime_error("Yosys and Icarus Verilog are needed");
    const std::string top = s(a, "top");
    std::string script, models, boxes;
    std::vector<std::string> liberty;
    for (const auto& f : a["liberty"].toArray()) {
        liberty.push_back(f.toString().toStdString());
        script += "read_liberty -lib \"" + liberty.back() + "\"\n";
        models += "read_liberty -ignore_miss_func \"" + liberty.back() + "\"\n";
    }
    for (const auto& f : a["macros"].toArray()) {  // memories: boxes whose outputs no pattern relies on
        liberty.push_back(f.toString().toStdString());
        script += "read_liberty -lib \"" + liberty.back() + "\"\n";
        boxes += "read_liberty -lib \"" + liberty.back() + "\"\n";
    }
    job.stage("reading the netlist");
    std::ofstream(job.dir / "read.ys") << script << "read_verilog -sv \"" << s(a, "netlist") << "\"\nhierarchy -check -top " << top << "\nwrite_json netlist.json\ndesign -reset\n" << models << "write_verilog -noattr cells.v\ndesign -reset\n" << boxes << (boxes.empty() ? "" : "write_verilog -noattr -blackboxes boxes.v\n");
    std::ofstream(job.dir / "boxes.v") << "\n";  // none, unless Yosys writes them
    tool(tools.yosys, {"-q", "-l", "read.log", "read.ys"}, job, job.dir);
    const dft::Circuit c = dft::readCircuit(readJson(job.dir / "netlist.json"), top, liberty, s(a, "clock"), s(a, "scan_enable"));

    // A clock gate's Liberty gives it no function Yosys could write: its model, open while the clock is low
    std::ofstream gateModels(job.dir / "clock_gates.v");
    gateModels << "\n";
    for (const auto& g : c.clockGates)
        gateModels << "module " << g.cell << "(input " << g.clock << ", input " << g.enable << (g.test.empty() ? "" : ", input " + g.test) << ", output " << g.out << ");\n  reg on;\n  always @* if (!" << g.clock << ") on = " << g.enable
                   << (g.test.empty() ? "" : " | " + g.test) << ";\n  assign " << g.out << " = " << g.clock << " & on;\nendmodule\n";
    gateModels.close();
    dft::Options o;
    o.randomBlocks = a["random_blocks"].toInt(32);
    o.backtracks = a["backtracks"].toInt(200);
    const fs::path abc = fs::path(tools.yosys).parent_path() / "yosys-abc";
    if (!fs::exists(abc)) throw std::runtime_error("yosys-abc is needed beside " + tools.yosys);
    fs::create_directories(job.dir / "solve");
    o.solve = [&](const std::vector<std::string>& problems) {
        std::vector<dft::Options::Answer> answers(problems.size());
        constexpr size_t kBatch = 16;  // a process answers several: most take a millisecond
        inParallel((problems.size() + kBatch - 1) / kBatch, [&](size_t batch) {
            std::string script;
            const size_t from = batch * kBatch, to = std::min(problems.size(), from + kBatch);
            const auto name = [](size_t k, const char* end) { return "f" + std::to_string(k) + end; };
            for (size_t k = from; k < to; ++k) {
                std::ofstream(job.dir / "solve" / name(k, ".aig"), std::ios::binary) << problems[k];
                fs::remove(job.dir / "solve" / name(k, ".cex"));
                script += "echo fault " + std::to_string(k) + "\nread_aiger " + name(k, ".aig") + "\nstrash\ndsat -C 200000\nprint_status\nwrite_cex -n " + name(k, ".cex") + "\n";
            }
            std::ofstream(job.dir / "solve" / ("batch" + std::to_string(batch))) << script;
            std::istringstream said(tool(abc.string(), {"-f", "batch" + std::to_string(batch)}, job, job.dir / "solve"));
            size_t at = to;
            for (std::string line; std::getline(said, line);) {
                if (line.rfind("fault ", 0) == 0) at = size_t(std::atol(line.c_str() + 6));
                if (at >= to || line.rfind("Status = ", 0) != 0) continue;
                const int status = std::atoi(line.c_str() + 9);
                if (status == 1) answers[at].state = dft::Options::Answer::no;
                if (status != 0) continue;
                std::ifstream cex(job.dir / "solve" / name(at, ".cex"));
                for (std::string v; std::getline(cex, v);)
                    if (const size_t e = v.find('='); e != std::string::npos) answers[at].inputs.push_back(v[e + 1] == '1');
                const size_t inputs = size_t(std::stol(problems[at].substr(problems[at].find(' ', 4) + 1)));
                if (answers[at].inputs.size() == inputs) answers[at].state = dft::Options::Answer::yes;
            }
        });
        return answers;
    };
    o.cancel = job.cancel;
    o.say = [&](const std::string& what) { job.stage(what); };
    // Slow nets are stuck-at faults of the circuit unrolled over two clocks; what comes back is cut to the chip's own inputs
    const bool fast = a["faults"] == "transition";
    const double period = fast ? a["period_ns"].toDouble() : 0;
    const bool shorts = a["faults"] == "bridge";
    dft::AtSpeed two = fast ? dft::atSpeed(c) : dft::AtSpeed{};
    QJsonObject bridged;
    std::vector<std::pair<int, int>> later;
    if (shorts) {  // between the nets that run beside each other, by the layout's own coupling: the closest and longest first
        const flow::Spef spef = flow::readSpef(s(a, "spef"));
        std::map<std::string, int> named;
        for (size_t n = 0; n < c.nets.size(); ++n)
            if (!c.internal.count(int(n))) named.emplace(c.nets[n], int(n));
        std::vector<std::tuple<double, int, int>> beside;
        size_t unknown = 0;
        for (size_t n = 0; n < spef.nets.size(); ++n) {
            std::map<int, double> to;
            for (const auto& [other, pf] : spef.nets[n].coupling)
                if (other > int(n)) to[other] += pf;
            for (const auto& [other, pf] : to) {
                const auto x = named.find(spef.nets[n].name), y = named.find(spef.nets[size_t(other)].name);
                if (x == named.end() || y == named.end()) ++unknown;
                else beside.push_back({-pf, x->second, y->second});
            }
        }
        std::sort(beside.begin(), beside.end());
        const size_t all = beside.size(), most = size_t(a["pairs"].toInt(1000));
        if (beside.size() > most) beside.resize(most);
        std::vector<std::pair<int, int>> pairs;
        for (const auto& [pf, x, y] : beside) pairs.push_back({x, y});
        dft::Bridged b = dft::bridges(c, pairs);
        if (b.faults.empty()) throw std::runtime_error("no two nets of the layout run beside each other: nothing to bridge");
        later = b.later;
        two = {std::move(b.circuit), std::move(b.faults), std::move(b.sites)};
        bridged = {{"pairs", qint64(pairs.size())}, {"pairs_beside", qint64(all)}, {"pairs_unknown", qint64(unknown)}, {"loops", b.loops}, {"clock_or_scan", b.carriers}};
    }
    const bool rewritten = fast || shorts;
    const dft::Circuit& where = rewritten ? two.circuit : c;
    o.faults = two.faults;
    dft::Result found = dft::generate(where, o);
    if (fast)
        for (auto& p : found.patterns) p.inputs.resize(c.inputs.size()), p.outputs.assign(c.outputs.size(), -1);  // a tester cannot look at the outputs that fast
    std::vector<std::string> names;
    std::vector<char> hidden;  // behind a memory
    const auto describe = [&](const dft::Circuit& in, const std::vector<dft::Fault>& faults) {
        for (const auto& f : faults) names.push_back(nameOf(in, f)), hidden.push_back(f.state == dft::Fault::untestable && dft::behindMemory(in, f));
    };
    describe(where, found.faults);
    if (shorts) {
        for (auto& p : found.patterns) p.inputs.resize(c.inputs.size());
        // The shorts that would have made a loop beside the others, on circuits of their own: what the patterns so far show of them, and then the search for the rest
        while (!later.empty() && !job.stopped()) {
            dft::Bridged b = dft::bridgesOneWay(c, later);
            later = b.later;
            std::vector<dft::Pattern> had = found.patterns;
            for (auto& p : had) p.inputs.push_back(1), p.inputs.push_back(0);  // the sites' constants
            dft::simulate(b.circuit, had, b.faults, job.cancel);
            o.faults.clear();
            for (const auto& f : b.faults)
                if (f.state == dft::Fault::open) o.faults.push_back(f);
            if (!o.faults.empty()) {
                dft::Result more = dft::generate(b.circuit, o);
                size_t at = 0;
                for (auto& f : b.faults)
                    if (f.state == dft::Fault::open) {
                        f = more.faults[at++];
                        if (f.pattern >= 0) f.pattern += int(found.patterns.size());
                    }
                for (auto& p : more.patterns) p.inputs.resize(c.inputs.size()), found.patterns.push_back(p);
            }
            describe(b.circuit, b.faults);
            found.faults.insert(found.faults.end(), b.faults.begin(), b.faults.end());
            two.sites.insert(two.sites.end(), b.sites.begin(), b.sites.end());
        }
    }
    if (job.stopped()) throw std::runtime_error("stopped");
    fs::remove_all(job.dir / "solve");
    std::map<int, int> count;
    QJsonArray missed;
    int shadowed = 0;
    for (size_t k = 0; k < found.faults.size(); ++k) {
        const dft::Fault& f = found.faults[k];
        ++count[f.state];
        const bool memory = hidden[k];
        shadowed += memory;
        if ((f.state == dft::Fault::aborted || f.state == dft::Fault::open || f.state == dft::Fault::untestable) && missed.size() < 200)
            missed.append(QJsonObject{{"fault", q(names[k])}, {"why", memory ? "no pattern can show it: a memory, whose contents the scan does not set or read, is in its way" : f.state == dft::Fault::untestable ? "no pattern can show it" : "not found in the search allowed"}});
    }
    const double total = double(found.faults.size()), seen = double(count[dft::Fault::detected] + count[dft::Fault::chain]), testable = total - count[dft::Fault::untestable];
    // the coverage as the patterns build it up: what each one adds
    std::vector<int> adds(found.patterns.size(), 0);
    for (const auto& f : found.faults)
        if (f.state == dft::Fault::detected) ++adds[size_t(f.pattern)];
    QJsonArray curve;
    double sum = count[dft::Fault::chain];
    curve.append(sum / total);
    for (const int n : adds) curve.append((sum += n) / total);

    // On the netlist itself, by Icarus: every pattern passes; and with a fault forced on a net, it fails
    const auto simulate = [&](const fs::path& dir, const dft::Fault* fault) {
        fs::create_directories(dir);
        const dft::Bench b = dft::testbench(c, found.patterns, top, fault, period);
        std::ofstream(dir / "patterns.v") << b.verilog;
        std::ofstream(dir / "patterns.mem") << b.patterns;
        tool(tools.iverilog, {"-g2012", "-o", "patterns.vvp", "-s", "openvlsi_patterns", "patterns.v", s(a, "netlist"), (job.dir / "cells.v").string(), (job.dir / "boxes.v").string(), (job.dir / "clock_gates.v").string()}, job, dir);
        return tool(tools.vvp, {"-n", "patterns.vvp"}, job, dir);
    };
    QJsonObject checked;
    if (a["check"].toBool(true)) {
        job.stage("checking " + std::to_string(found.patterns.size()) + " patterns on the netlist in Icarus");
        const std::string said = simulate(job.dir, nullptr);
        if (said.find("PASS ") == std::string::npos) throw std::runtime_error("the patterns do not pass on the good netlist in Icarus: " + said.substr(0, 400));
        std::vector<const dft::Fault*> whole;  // on a net, not on one of its branches; a slow one's place in the chip
        for (size_t k = 0; k < found.faults.size(); ++k) {
            const dft::Fault &f = found.faults[k], &at = rewritten ? two.sites[k] : f;
            if (at.gate < 0 && !c.internal.count(at.net) && (f.state == dft::Fault::detected || f.state == dft::Fault::chain)) whole.push_back(&at);
        }
        const size_t sample = std::min<size_t>(whole.size(), size_t(std::max(0, a["sample"].toInt(24))));
        job.stage("forcing " + std::to_string(sample) + " of the faults in Icarus");
        std::vector<int> caught(sample, 0);
        inParallel(sample, [&](size_t k) {
            const fs::path dir = job.dir / ("fault" + std::to_string(k + 1));
            caught[k] = simulate(dir, whole[k * whole.size() / sample]).find("FAIL ") != std::string::npos;
            fs::remove_all(dir);
        });
        for (size_t k = 0; k < sample; ++k)
            if (!caught[k]) throw std::runtime_error("Icarus does not see " + nameOf(c, *whole[k * whole.size() / sample]) + ", which the patterns are said to show");
        checked = {{"good_netlist", "passes"}, {"faults_forced", qint64(sample)}, {"faults_seen", qint64(sample)}};
    }
    std::ofstream(job.dir / "patterns.stil") << dft::stil(c, found.patterns, top, period);
    size_t longest = 0;
    for (const auto& ch : c.chains) longest = std::max(longest, ch.registers.size());
    const double cycles = double(found.patterns.size() + 1) * double(longest + (fast ? 2 : 1));
    QJsonObject out{{"kind", fast ? "transition" : shorts ? "bridge" : "stuck"}, {"period_ns", fast ? QJsonValue(period) : QJsonValue()}, {"faults", total}, {"detected", count[dft::Fault::detected]}, {"by_chain_test", count[dft::Fault::chain]}, {"untestable", count[dft::Fault::untestable]}, {"untestable_behind_memory", shadowed}, {"undecided", count[dft::Fault::aborted] + count[dft::Fault::open]},
            {"fault_coverage", seen / total}, {"test_coverage", testable > 0 ? seen / testable : 0.0}, {"patterns", qint64(found.patterns.size())}, {"registers", qint64(c.registers.size())}, {"chains", qint64(c.chains.size())},
            {"longest_chain", qint64(longest)}, {"cycles", cycles}, {"not_seen", missed}, {"curve", curve}, {"checked", checked}, {"testbench", q((job.dir / "patterns.v").string())}, {"vectors", q((job.dir / "patterns.mem").string())}, {"stil", q((job.dir / "patterns.stil").string())}};
    if (shorts) out["bridges"] = bridged;
    return out;
}

}  // namespace

void addDftCommands(Registry& r) {
    r.add({"dft_patterns", "Makes the manufacturing test of a run built with scan chains (flow_run's scan): patterns that show its stuck-at faults (Modus's job), or with faults transition its nets too slow for the clock, launched and captured at speed; random ones first, then a search for each fault left that "
                           "finds a pattern or proves there is none. The patterns are then run on the routed netlist by Icarus: they must pass, and must fail with each of a sample of faults forced. Returns the "
                           "coverage, the counts, what is not seen and why, a testbench with its vectors, and the same test as STIL (IEEE 1450), which testers read.",
           object({{"run", param("string", "an implementation run with scan: <design>/run.N")}},
                  {{"faults", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"stuck", "transition", "bridge"}}, {"description", "stuck (default): nets held at 0 or 1. transition: nets slow to rise or to fall, by two clocks "
                                                                                                                     "a period apart after the scan (launch on capture), the inputs held. bridge: two nets that run beside each other in the layout "
                                                                                                                     "shorted together, each pulled to 0 or to 1 by the other"}}},
                   {"pairs", param("integer", "bridge: at most this many pairs, those with the most coupling first (default 1000)")},
                   {"period_ns", param("number", "transition: from launch to capture (default the run's clock period)")}, {"scan_enable", param("string", "the scan enable input (default scan_enable_0, the flow's)")}, {"clock", param("string", "the clock input (default the run's)")},
                   {"random_blocks", param("integer", "at most this many blocks of 64 random patterns (default 32)")}, {"backtracks", param("integer", "how long to search for one fault before it goes to the SAT solver (default 200)")},
                   {"check", param("boolean", "run them on the netlist in Icarus (default true)")}, {"sample", param("integer", "faults to force in that check (default 24)")},
                   {"wait", param("boolean", "wait for the result (default true); false starts it in the background (jobs_list, dft_result, job_stop)")}}),
           [](Context& c, const QJsonObject& given) {
               static const std::regex name("^[A-Za-z0-9_]+/run\\.[0-9]+$"), plain("[A-Za-z_][A-Za-z0-9_]*");
               const std::string run = s(given, "run");
               if (!std::regex_match(run, name)) throw std::invalid_argument("an implementation run is named <design>/run.N");
               const fs::path dir = base(c) / "implementation" / run;
               const QJsonObject rec = readJson(dir / "run.json");
               if (rec.isEmpty()) throw std::invalid_argument("no implementation run " + run);
               const flow::Platform* pdk = flow::findPlatform(s(rec, "platform"));
               const std::string flowDir = RtlFlowTools::detect().flowDir, design = s(rec, "design");
               if (!pdk || flowDir.empty()) throw std::runtime_error("the run's platform " + s(rec, "platform") + " is not here");
               QJsonObject a = given;
               const fs::path netlist = dir / "results" / s(rec, "platform") / design / "base" / "6_final.v";
               if (!fs::exists(netlist)) throw std::invalid_argument(run + " has no routed netlist (" + s(rec, "state") + ")");
               a["netlist"] = q(netlist.string());
               a["top"] = rec["top"];
               if (!a.contains("clock")) a["clock"] = rec["clock_port"];
               if (!a.contains("scan_enable")) a["scan_enable"] = "scan_enable_0";
               for (const char* k : {"clock", "scan_enable"})
                   if (!std::regex_match(s(a, k), plain)) throw std::invalid_argument(std::string(k) + " is an input's plain name");
               a["spef"] = q((dir / "results" / s(rec, "platform") / design / "base" / "6_final.spef").string());
               if (a["faults"] == "bridge" && !fs::exists(s(a, "spef"))) throw std::invalid_argument(run + " has no extracted wiring (6_final.spef): which nets run beside each other is not known");
               if (a.contains("pairs") && a["pairs"].toInt() < 1) throw std::invalid_argument("pairs is at least 1");
               if (!a.contains("period_ns")) a["period_ns"] = rec["clock_period_ns"];
               if (!(a["period_ns"].toDouble() > 0)) throw std::invalid_argument("period_ns is more than 0");
               QJsonArray liberty;
               for (const auto& f : pdk->liberty) liberty.append(q(flow::platformFile(*pdk, flowDir, f)));
               QJsonArray macros;
               // its memories and its blocks
               for (const auto& f : flow::macrosOf(*pdk, (dir / "results" / s(rec, "platform") / design / "base").string()).liberty) macros.append(q(f));
               a["liberty"] = liberty;
               a["macros"] = macros;
               const auto [out, n] = numberedDirectory(base(c) / "patterns" / design, "run.");
               RunRecord job{out, "patterns.log", QJsonObject{{"run", q(design + "/run." + std::to_string(n))}, {"flow_run", given["run"]}, {"design", q(design)}, {"state", "running"}, {"stage", "starting"},
                                                              {"pid", QCoreApplication::applicationPid()}, {"started", RunRecord::now()}}};
               job.write();
               const auto work = [a](RunRecord& j) {
                   try {
                       const QJsonObject result = patterns(a, j);
                       for (auto it = result.begin(); it != result.end(); ++it) j.rec[it.key()] = it.value();
                       j.finish("done");
                   } catch (const std::exception& e) {
                       j.finish(j.stopped() ? "stopped" : "failed", j.stopped() ? "" : e.what());
                   }
               };
               if (a["wait"].toBool(true)) {
                   work(job);
                   if (job.rec["state"] != "done") throw std::runtime_error(s(job.rec, "error"));
                   return QJsonValue(job.rec);
               }
               if (!c.jobs) c.jobs = std::make_shared<sim::Jobs>();
               c.jobs->start(out.string(), [work, job](const std::atomic<bool>& cancel) mutable {
                   job.cancel = &cancel;
                   work(job);
               });
               return QJsonValue(job.rec);
           },
           true});
    r.add({"dft_result", "A pattern run's record: its state and, once done, what dft_patterns returned.", object({{"run", param("string", "<design>/run.N, as dft_patterns and dft_list name it")}}),
           [](Context& c, const QJsonObject& a) {
               static const std::regex name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
               if (!std::regex_match(s(a, "run"), name)) throw std::invalid_argument("a pattern run is named <design>/run.N");
               const QJsonObject rec = readJson(base(c) / "patterns" / s(a, "run") / "run.json");
               if (rec.isEmpty()) throw std::invalid_argument("no pattern run " + s(a, "run"));
               return QJsonValue(rec);
           },
           true});
    r.add({"dft_list", "The pattern runs on disk, per design: each one's run, the implementation run it is for, its state, coverage and number of patterns.", object({}),
           [](Context& c, const QJsonObject&) {
               QJsonArray out;
               const fs::path root = base(c) / "patterns";
               if (!fs::is_directory(root)) return QJsonValue(out);
               std::vector<std::pair<std::string, int>> runs;
               for (const auto& d : fs::directory_iterator(root))
                   if (d.is_directory())
                       for (const auto& e : fs::directory_iterator(d.path()))
                           if (const std::string f = e.path().filename().string(); f.rfind("run.", 0) == 0) runs.emplace_back(d.path().filename().string(), std::atoi(f.c_str() + 4));
               std::sort(runs.begin(), runs.end());
               for (const auto& [design, n] : runs) {
                   const QJsonObject rec = readJson(root / design / ("run." + std::to_string(n)) / "run.json");
                   QJsonObject o;
                   for (const char* k : {"run", "flow_run", "design", "state", "error", "kind", "fault_coverage", "test_coverage", "patterns"})
                       if (rec.contains(k)) o[k] = rec[k];
                   out.append(o);
               }
               return QJsonValue(out);
           },
           true});
}

}  // namespace cmd
