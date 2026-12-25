// The digital flow's commands: its tools and platforms, and its runs: RTL to GDS through ORFS (flow/rtl_flow.h), waited
// for or in the background. A run is a directory, implementation/<design>/run.N beside the workspace: run.json is its
// record (written whole, by the run alone), flow.log what its tools printed, the rest ORFS's own work tree. Everything
// read back comes from those files, so runs survive the app. flow_report reads ORFS's per-stage metrics files and the
// decks' reports; what is not there is an error in that stage's entry.
#include "cmd/registry.h"
#include "cmd/run_record.h"
#include "flow/liberty.h"
#include "flow/rtl_flow.h"
#include "flow/search.h"
#include "flow/subprocess.h"
#include "oadb/oadb.h"
#include "sim/ade.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#endif

namespace cmd {

namespace {

namespace fs = std::filesystem;
using namespace acutesim::compute::orchestration;

constexpr const char* kStages[] = {"synth", "floorplan", "place", "cts", "route", "finish", "drc", "lvs"};
constexpr int kDrc = 6, kLvs = 7;

const QJsonObject kRun = param("string", "a run: <design>/run.N");

double now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
std::string s(const QJsonObject& a, const char* key) { return a[key].toString().toStdString(); }
QString q(const std::string& text) { return QString::fromStdString(text); }

fs::path root(Context& c) { return fs::absolute(fs::path(c.workspace.file()).parent_path() / "implementation"); }
fs::path runPath(Context& c, const QJsonObject& a) {
    static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
    if (!name.match(a["run"].toString()).hasMatch()) throw std::invalid_argument("a run is named <design>/run.N");
    const fs::path d = root(c) / s(a, "run");
    if (!fs::is_directory(d)) throw std::invalid_argument("no run " + s(a, "run"));
    return d;
}
sim::Jobs& jobs(Context& c) {
    if (!c.jobs) c.jobs = std::make_shared<sim::Jobs>();
    return *c.jobs;
}

bool processAlive(qint64 pid) {
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!h) return false;
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

bool writeRecord(const fs::path& dir, const QJsonObject& rec) {
    const fs::path tmp = dir / "run.json.tmp";
    {
        std::ofstream f(tmp);
        f << QJsonDocument(rec).toJson().toStdString();
        if (!f.flush()) return false;
    }
    std::error_code ec;
    fs::rename(tmp, dir / "run.json", ec);  // readers in any process see the old record or the new one
    return !ec;
}

// A run's record. One still "running" whose process is gone was interrupted: its tools may have died with it or not.
// ponytail: a pid reused by another process keeps such a run "running"; a heartbeat would close that
QJsonObject readRecord(const fs::path& dir) {
    std::ifstream f(dir / "run.json");
    if (!f) throw std::runtime_error("no record in " + dir.string());
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject() || !doc.object()["state"].isString() || !doc.object()["stages"].isArray())
        throw std::runtime_error("malformed record in " + dir.string());
    QJsonObject rec = doc.object();
    if (rec["state"] == "running" && !processAlive(rec["pid"].toInteger())) {
        rec["state"] = "interrupted";
        rec["error"] = "the process running it (" + QString::number(rec["pid"].toInteger()) + ") is gone";
        QJsonArray stages = rec["stages"].toArray();
        for (int i = 0; i < stages.size(); ++i)
            if (auto st = stages[i].toObject(); st["state"] == "running") {
                st["state"] = "interrupted";
                stages[i] = st;
            }
        rec["stages"] = stages;
    }
    return rec;
}

QJsonObject readJson(const fs::path& file) {
    std::ifstream f(file);
    const QJsonObject o = QJsonDocument::fromJson(QByteArray::fromStdString(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()))).object();
    if (o.isEmpty()) throw std::runtime_error("no readable record " + file.string());
    return o;
}

// The record as the commands show it: elapsed seconds in place of start and end times
QJsonObject shown(const QJsonObject& rec) {
    const double t = now();
    QJsonObject out = rec;
    out.remove("pid");
    auto elapsed = [t](const QJsonObject& o) { return (o.contains("finished") ? o["finished"].toDouble() : t) - o["started"].toDouble(); };
    QJsonArray stages;
    for (const auto& v : rec["stages"].toArray()) {
        QJsonObject st = v.toObject();
        if (st.contains("started") && st["state"] != "interrupted") st["elapsed_s"] = elapsed(st);
        st.remove("started");
        st.remove("finished");
        stages.append(st);
    }
    out["stages"] = stages;
    if (rec["state"] != "interrupted") out["elapsed_s"] = elapsed(rec);
    return out;
}

// The last n lines of what the run's tools printed
QJsonArray logTail(const fs::path& file, int n) {
    QJsonArray out;
    std::ifstream f(file, std::ios::binary | std::ios::ate);
    if (!f || n == 0) return out;
    constexpr std::streamoff kWindow = 1 << 16;  // ponytail: lines beyond the file's last 64 KiB are not reachable here
    const std::streamoff size = f.tellg(), from = std::max<std::streamoff>(0, size - kWindow);
    f.seekg(from);
    std::string text(static_cast<size_t>(size - from), '\0');
    f.read(text.data(), size - from);
    QStringList lines = QString::fromUtf8(text).split('\n');
    if (from > 0) lines.removeFirst();  // cut mid-line
    if (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();
    for (qsizetype i = std::max<qsizetype>(0, lines.size() - n); i < lines.size(); ++i) out.append(lines[i]);
    return out;
}

QJsonObject report(const fs::path& dir, const QJsonObject& rec);

// Runs the flow and keeps the record: which stage (ORFS's numbered steps, grouped), each one's times, how it ended. On
// any thread: it touches the run's directory only, never the workspace.
void execute(const fs::path& dir, QJsonObject rec, const RtlFlowConfig& cfg, const RtlFlowTools& tools, const std::atomic<bool>* cancel) {
    std::ofstream log(dir / "flow.log", std::ios::app);
    QJsonArray stages = rec["stages"].toArray();
    int current = -1;
    auto patch = [&](int i, const QString& state, double t, const char* time) {
        QJsonObject st = stages[i].toObject();
        st["state"] = state;
        st[time] = t;
        stages[i] = st;
    };
    auto save = [&] {
        rec["stages"] = stages;
        rec["stage"] = current < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(kStages[current]);
        writeRecord(dir, rec);  // not written: the record on disk lags until the next one is (the log still says what happens)
    };
    auto enter = [&](int next) {
        if (next <= current) return;
        const double t = now();
        if (current >= 0) patch(current, "done", t, "finished");
        for (int i = current + 1; i < next; ++i)
            if (stages[i].toObject()["state"] == "pending") patch(i, "skipped", t, "finished");
        current = next;
        patch(current, "running", t, "started");
        save();
    };
    QString error;
    try {
        const RtlFlowResult r = runRtlToGds(cfg, tools,
            [&](const std::string& line, bool) { log << line << std::endl; },
            [&](const std::string& stage, double) {
                if (stage == "synthesis") enter(0);
                else if (stage == "DRC") enter(kDrc);
                else if (stage == "LVS") enter(kLvs);
                else if (stage[0] >= '1' && stage[0] <= '6') enter(stage[0] - '1');
            },
            cancel);
        error = q(r.error);
    } catch (const std::exception& e) {
        error = e.what();
    }
    const bool stopped = !error.isEmpty() && cancel && cancel->load();
    const double t = now();
    if (current >= 0) patch(current, error.isEmpty() ? "done" : stopped ? "stopped" : "failed", t, "finished");
    if (error.isEmpty())
        for (int i = current + 1; i < stages.size(); ++i)
            if (stages[i].toObject()["state"] == "pending") patch(i, "skipped", t, "finished");
    rec["state"] = error.isEmpty() ? "done" : stopped ? "stopped" : "failed";
    rec["finished"] = t;
    if (!error.isEmpty()) rec["error"] = error;
    current = -1;
    if (error.isEmpty()) {  // the verdict is kept with the run: reading a large one's reports takes seconds, too long for a list
        rec["stages"] = stages;
        try {
            const QJsonValue clean = report(dir, rec)["clean"];
            rec["clean"] = clean;
        } catch (const std::exception& e) {
            log << "Whether the run is clean is not known: " << e.what() << std::endl;
        }
    }
    save();
}

// One stage's metrics file from ORFS: each wanted key (<prefix>__<key>) scaled into out; what is missing goes in errors
struct Metric { const char* name; const char* key; double scale; };
void readMetrics(const fs::path& file, const QString& prefix, std::initializer_list<Metric> wanted, const flow::Platform& pdk,
                 QJsonObject& out, QStringList& errors) {
    std::ifstream f(file);
    if (!f) {
        errors.append("no report: " + q(file.string()));
        return;
    }
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    QJsonParseError pe;
    const QJsonObject m = QJsonDocument::fromJson(QByteArray::fromStdString(text), &pe).object();
    if (pe.error != QJsonParseError::NoError) {
        errors.append("malformed report: " + q(file.string()) + ": " + pe.errorString());
        return;
    }
    const QJsonValue unit = m["run__flow__platform__time_units"];
    if (unit.isString() && unit != q(pdk.timeUnit))
        errors.append(q(file.string()) + " is in " + unit.toString() + ", the platform says " + q(pdk.timeUnit));
    for (const Metric& w : wanted) {
        const QString key = prefix + "__" + w.key;
        if (m[key].isDouble()) out[w.name] = m[key].toDouble() * w.scale;
        else errors.append(q(file.string()) + " has no number for " + key);
    }
}

// flow_report's entry per stage and whether the run is clean, with every reason it is not
QJsonObject report(const fs::path& dir, const QJsonObject& rec) {
    const std::string design = rec["design"].toString().toStdString(), platform = rec["platform"].toString().toStdString();
    const flow::Platform* pdk = flow::findPlatform(platform);
    if (!pdk) throw std::runtime_error("the run's platform '" + platform + "' is not known (known: " + flow::knownPlatforms() + ")");
    const fs::path tail = fs::path(platform) / design / "base", logs = dir / "logs" / tail, reports = dir / "reports" / tail,
                   results = dir / "results" / tail;
    const double t = pdk->nsPerTimeUnit;
    QJsonArray entries;
    QJsonArray notClean;
    if (rec["state"] != "done") notClean.append("the run is " + rec["state"].toString());
    const QJsonArray recorded = rec["stages"].toArray();
    auto add = [&](int stage, QJsonObject metrics, const QStringList& errors) {
        QJsonObject e{{"stage", kStages[stage]}, {"state", recorded[stage].toObject()["state"]}, {"metrics", metrics}};
        if (!errors.isEmpty()) {
            e["error"] = errors.join("; ");
            notClean.append(QString(kStages[stage]) + ": " + errors.join("; "));
        }
        entries.append(e);
    };
    auto physical = [&](const char* file, const char* prefix, QJsonObject& m, QStringList& errors) {
        readMetrics(logs / file, prefix, {{"instances", "design__instance__count", 1}, {"area_um2", "design__instance__area", 1},
                                          {"die_area_um2", "design__die__area", 1}, {"core_area_um2", "design__core__area", 1},
                                          {"utilization", "design__instance__utilization", 1},
                                          {"setup_slack_ns", "timing__setup__ws", t}, {"tns_ns", "timing__setup__tns", t},
                                          {"hold_slack_ns", "timing__hold__ws", t}, {"power_w", "power__total", 1},
                                          {"power_internal_w", "power__internal__total", 1},
                                          {"power_switching_w", "power__switching__total", 1},
                                          {"power_leakage_w", "power__leakage__total", 1}},
                    *pdk, m, errors);
        if (m.value("setup_slack_ns").isDouble()) m["wns_ns"] = std::min(0.0, m.value("setup_slack_ns").toDouble());
    };
    {
        QJsonObject m;
        QStringList errors;
        readMetrics(logs / "1_synth.json", "synth", {{"instances", "design__instance__count", 1}, {"area_um2", "design__instance__area", 1}},
                    *pdk, m, errors);
        add(0, m, errors);
    }
    for (const auto& [stage, file, prefix] : {std::tuple{1, "2_1_floorplan.json", "floorplan"}, {2, "3_5_place_dp.json", "detailedplace"},
                                              {3, "4_1_cts.json", "cts"}}) {
        QJsonObject m;
        QStringList errors;
        physical(file, prefix, m, errors);
        add(stage, m, errors);
    }
    {
        QJsonObject m;
        QStringList errors;
        physical("5_1_grt.json", "globalroute", m, errors);
        readMetrics(logs / "5_2_route.json", "detailedroute", {{"drc_errors", "route__drc_errors", 1}, {"antenna_nets", "antenna__violating__nets", 1},
                                                               {"wirelength_um", "route__wirelength", 1}, {"vias", "route__vias", 1}},
                    *pdk, m, errors);
        if (m.value("drc_errors").toDouble() > 0) notClean.append(QString::number(m.value("drc_errors").toDouble()) + " routing DRC errors");
        if (m.value("antenna_nets").toDouble() > 0) notClean.append(QString::number(m.value("antenna_nets").toDouble()) + " nets violate antenna rules");
        add(4, m, errors);
    }
    {
        QJsonObject m;
        QStringList errors;
        physical("6_report.json", "finish", m, errors);
        const fs::path gds = results / "6_final.gds";
        if (fs::exists(gds)) m["gds"] = q(gds.string());
        else errors.append("no GDS: " + q(gds.string()));
        if (m.value("wns_ns").toDouble() < 0) notClean.append("setup timing not met: WNS " + QString::number(m.value("wns_ns").toDouble()) + " ns");
        if (m.value("hold_slack_ns").toDouble() < 0) notClean.append("hold timing not met: slack " + QString::number(m.value("hold_slack_ns").toDouble()) + " ns");
        add(5, m, errors);
    }
    {
        QJsonObject m;
        QStringList errors;
        const DRCResult drc = readDrcReport((reports / "6_drc.lyrdb").string());
        for (const auto& e : drc.errors) errors.append(q(e));
        if (drc.success) {
            QJsonObject rules;
            for (const auto& v : drc.violations) rules[q(v.ruleName)] = v.count;
            m["violations"] = drc.totalViolations;
            m["rules"] = rules;
            if (drc.totalViolations > 0) notClean.append(QString::number(drc.totalViolations) + " DRC violations");
        }
        add(kDrc, m, errors);
    }
    {
        QJsonObject m;
        QStringList errors;
        if (pdk->lvsDeck.empty()) {
            errors.append(q(pdk->noLvs));
        } else {
            LVSResult lvs = readLvsReport((results / "6_lvs.lvsdb").string());
            std::ifstream said(logs / "6_lvs.log");
            for (const auto& pin : flow::loosePins(std::string((std::istreambuf_iterator<char>(said)), std::istreambuf_iterator<char>())))
                lvs.matched = false, ++lvs.mismatchCount, lvs.errors.push_back("the pin " + pin + " is on metal that reaches nothing");
            for (const auto& e : lvs.errors) errors.append(q(e));
            if (lvs.success) m = {{"matched", lvs.matched}, {"mismatches", lvs.mismatchCount}, {"devices_layout", lvs.deviceCountLayout},
                                  {"devices_schematic", lvs.deviceCountSchematic}, {"nets_layout", lvs.netCountLayout},
                                  {"nets_schematic", lvs.netCountSchematic}};
            if (lvs.success) {
                try {
                    const int erc = ercViolations((results / "6_lvs.lvsdb").string());
                    m["erc_violations"] = erc;
                    if (erc > 0) notClean.append(QString::number(erc) + " electrical rule violations");
                } catch (const std::exception& e) {
                    errors.append(q(e.what()));
                }
            }
        }
        add(kLvs, m, errors);
    }
    return {{"run", rec["run"]}, {"design", rec["design"]}, {"platform", rec["platform"]}, {"state", rec["state"]}, {"stages", entries},
            {"clean", notClean.isEmpty()}, {"not_clean", notClean}};
}

// flow_run's parameters as a run's configuration; throws what is wrong with them before anything starts
RtlFlowConfig configOf(const fs::path& root, const QJsonObject& a, const RtlFlowTools& tools) {
    RtlFlowConfig cfg;
    const QJsonObject settings = a["settings"].toObject();
    for (auto it = settings.begin(); it != settings.end(); ++it) {
        if (!it.value().isString() && !it.value().isDouble()) throw std::invalid_argument("flow setting " + it.key().toStdString() + " must be a string or number");
        cfg.settings[it.key().toStdString()] = it.value().toVariant().toString().toStdString();
    }
    cfg.design = s(a, "design");
    cfg.top = s(a, "top");
    cfg.platform = s(a, "platform");
    cfg.clockPeriodNs = a["clock_period_ns"].toDouble();
    if (a.contains("clock_port")) cfg.clockPort = s(a, "clock_port");
    if (a.contains("core_utilization")) cfg.coreUtilization = a["core_utilization"].toDouble();
    cfg.scanChains = a["scan_chains"].toInt();
    cfg.clockGating = a["clock_gating"].toBool();
    const QJsonObject grid = a["power_grid"].toObject();
    for (auto it = grid.begin(); it != grid.end(); ++it) {
        const QJsonObject x = it.value().toObject();
        for (const QString& k : x.keys())
            if ((k != "width_um" && k != "pitch_um" && k != "offset_um") || !x[k].isDouble()) throw std::invalid_argument("power_grid is, by layer, {width_um, pitch_um, offset_um}");
        cfg.powerGrid[it.key().toStdString()] = {x["width_um"].toDouble(), x["pitch_um"].toDouble(), x["offset_um"].toDouble()};
    }
    cfg.block = a["block"].toBool();
    for (const auto& v : a["macros"].toArray()) {
        const QJsonObject m = v.toObject();
        if (!m["x_um"].isDouble() || !m["y_um"].isDouble()) throw std::invalid_argument("a macro's place needs instance, x_um and y_um");
        cfg.macros.push_back({s(m, "instance"), m["x_um"].toDouble(), m["y_um"].toDouble(), m.contains("orient") ? s(m, "orient") : "R0"});
    }
    if (const QJsonArray die = a["die_um"].toArray(); !die.isEmpty()) {
        if (die.size() != 2) throw std::invalid_argument("die_um is a width and a height");
        cfg.dieWidth = die[0].toDouble(), cfg.dieHeight = die[1].toDouble();
        cfg.settings.erase("DIE_AREA"), cfg.settings.erase("CORE_AREA");  // a run's own, changed by hand
    }
    if (a.contains("core_margin_um")) cfg.coreMargin = a["core_margin_um"].toDouble();
    for (const auto& v : a["blocks"].toArray()) {
        static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
        const std::string run = v.toString().toStdString();
        if (!name.match(v.toString()).hasMatch() || !fs::is_directory(root / run)) throw std::invalid_argument("no implementation run '" + run + "' to place as a block");
        const QJsonObject rec = readRecord(root / run);
        if (s(rec, "platform") != cfg.platform) throw std::invalid_argument("the block " + run + " is on " + s(rec, "platform") + ", not " + cfg.platform);
        if (!rec["block"].toBool()) throw std::invalid_argument(run + " was not built as a block: run it again with block");
        // a parent compares a block by its pins alone, so what is wrong inside it would go unseen
        const QJsonObject its = report(root / run, rec);
        if (!its["clean"].toBool()) throw std::invalid_argument("the block " + run + " is not clean (" + its["not_clean"].toArray()[0].toString().toStdString() + ")");
        cfg.blocks.push_back({s(rec, "top"), fs::absolute(root / run / "results" / cfg.platform / s(rec, "design") / "base").string()});
    }
    for (const auto& v : a["verilog"].toArray()) cfg.verilog.push_back(v.toString().toStdString());
    cfg.workDir = (root / "x").string();  // as the run's will be, for the check (it gets its name once the design's is known good)
    if (const std::string e = rtlFlowConfigError(cfg, tools); !e.empty()) throw std::invalid_argument(e);
    return cfg;
}

// A run about to start: its directory and its record in it
struct Run {
    fs::path dir;
    QJsonObject rec;
    RtlFlowConfig cfg;
};
Run newRun(const fs::path& root, const QJsonObject& a, RtlFlowConfig cfg) {
    const flow::Platform& pdk = *flow::findPlatform(cfg.platform);
    const auto [dir, n] = numberedDirectory(root / cfg.design, "run.");
    cfg.workDir = dir.string();
    QJsonArray stages, verilog;
    for (int i = 0; i < (int)std::size(kStages); ++i) {
        QJsonObject st{{"name", kStages[i]}, {"state", "pending"}};
        if (i == kLvs && pdk.lvsDeck.empty()) st = {{"name", kStages[i]}, {"state", "unavailable"}, {"note", q(pdk.noLvs)}};
        stages.append(st);
    }
    for (const auto& v : cfg.verilog) verilog.append(q(v));
    const QJsonObject rec{{"run", q(cfg.design + "/run." + std::to_string(n))}, {"design", q(cfg.design)}, {"top", q(cfg.top)},
                          {"platform", q(cfg.platform)}, {"verilog", verilog}, {"clock_period_ns", cfg.clockPeriodNs},
                          {"clock_port", q(cfg.clockPort)}, {"core_utilization", cfg.coreUtilization}, {"settings", a["settings"].toObject()}, {"scan_chains", cfg.scanChains}, {"clock_gating", cfg.clockGating}, {"power_grid", a["power_grid"].toObject()}, {"macros", a["macros"].toArray()}, {"die_um", a["die_um"].toArray()}, {"core_margin_um", cfg.coreMargin}, {"block", cfg.block}, {"blocks", a["blocks"].toArray()}, {"dir", q(dir.string())},
                          {"state", "running"}, {"stage", QJsonValue(QJsonValue::Null)}, {"stages", stages},
                          {"pid", QCoreApplication::applicationPid()}, {"started", now()}};
    if (!writeRecord(dir, rec)) throw std::runtime_error("cannot write the run's record in " + dir.string());
    return {dir, rec, cfg};
}

// An exploration: one design at every combination of the values given, each an ordinary run. Its record, <design>/explore.N/run.json,
// lists the points: the values, the run, how it went.
constexpr size_t kMostPoints = 64, kMostChosenFrom = 4096;  // built all; or chosen from, with a budget of runs

// a with a point's values in place: the clock and the utilization are flow_run's own parameters, the rest ORFS variables
QJsonObject atPoint(QJsonObject a, const QJsonObject& values) {
    QJsonObject settings = a["settings"].toObject();
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (it.key() == "clock_period_ns" || it.key() == "core_utilization") {
            if (!it.value().isDouble()) throw std::invalid_argument(it.key().toStdString() + "'s values are numbers");
            a[it.key()] = it.value();
        } else {
            settings[it.key()] = it.value();
        }
    }
    a["settings"] = settings;
    return a;
}

std::vector<QJsonObject> grid(const QJsonObject& sweep, size_t most = kMostPoints) {
    std::vector<QJsonObject> points{{}};
    for (auto it = sweep.begin(); it != sweep.end(); ++it) {
        const QJsonArray values = it.value().toArray();
        if (values.isEmpty()) throw std::invalid_argument("sweep " + it.key().toStdString() + " needs a list of values");
        std::vector<QJsonObject> more;
        for (const QJsonObject& p : points)
            for (const auto& v : values) {
                QJsonObject one = p;
                one[it.key()] = v;
                more.push_back(one);
            }
        points = std::move(more);
        if (points.size() > most) throw std::invalid_argument("the sweep has over " + std::to_string(most) + " points: fewer values, " + (most == kMostPoints ? "or a budget of runs to choose among them (runs)" : "or several explorations"));
    }
    if (sweep.isEmpty()) throw std::invalid_argument("sweep names at least one setting and its values");
    return points;
}

QJsonObject comparison(const fs::path& root, const QJsonObject& rec);

// Runs the points, `parallel` at a time, each tool chain on its share of the machine
void explore(const fs::path& root, const fs::path& dir, QJsonObject rec, const QJsonObject& a, const RtlFlowTools& tools, int parallel, const std::atomic<bool>* cancel) {
    std::mutex m;
    std::ofstream log(dir / "flow.log", std::ios::app);
    const auto patch = [&](int k, const QJsonObject& more) {
        std::lock_guard<std::mutex> lock(m);
        QJsonArray points = rec["points"].toArray();
        QJsonObject p = points[k].toObject();
        for (auto it = more.begin(); it != more.end(); ++it) p[it.key()] = it.value();
        points[k] = p;
        rec["points"] = points;
        writeRecord(dir, rec);
        log << p["run"].toString().toStdString() << " " << QJsonDocument(p["values"].toObject()).toJson(QJsonDocument::Compact).toStdString() << " " << p["state"].toString().toStdString()
            << (p["error"].isString() ? ": " + p["error"].toString().toStdString() : "") << std::endl;
    };
    std::atomic<int> next{0};
    const int count = int(rec["points"].toArray().size());
    // With a budget, the points are chosen one at a time, each knowing what the finished ones gave; the record holds those chosen
    const QJsonArray space = a["points"].toArray();
    const int budget = a.contains("runs") ? std::min(a["runs"].toInt(), int(space.size())) : count;
    std::vector<std::vector<double>> where;
    std::vector<size_t> chosen;
    std::mutex choosing;
    if (a.contains("runs")) {
        const QJsonObject sweep = a["sweep"].toObject();
        for (const auto& p : space) {
            std::vector<double> at;
            for (auto it = sweep.begin(); it != sweep.end(); ++it) {
                const QJsonArray values = it.value().toArray();
                int index = 0;
                while (index < values.size() && values[index] != p.toObject()[it.key()]) ++index;
                at.push_back(values.size() > 1 ? double(index) / double(values.size() - 1) : 0.5);
            }
            where.push_back(at);
        }
    }
    const auto choose = [&] {  // the next run's point, put in the record: its place there
        std::lock_guard<std::mutex> one(choosing);
        std::vector<flow::TriedPoint> tried;
        QJsonObject so_far;
        {
            std::lock_guard<std::mutex> lock(m);
            so_far = rec;
        }
        const QJsonArray known = comparison(root, so_far)["points"].toArray();
        for (int j = 0; j < known.size(); ++j) {
            const QJsonObject p = known[j].toObject();
            flow::TriedPoint t{chosen[size_t(j)], p["state"] != "pending" && p["state"] != "running", p["passes"].toBool(), {}};
            if (p["energy_pj"].isDouble()) t.costs = {p["shortest_period_ns"].toDouble(), p["die_area_um2"].toDouble(), p["energy_pj"].toDouble()};
            tried.push_back(std::move(t));
        }
        chosen.push_back(flow::nextPoint(where, tried, size_t(std::max(parallel, budget / 4))));
        std::lock_guard<std::mutex> lock(m);
        QJsonArray points = rec["points"].toArray();
        points.append(QJsonObject{{"values", space[int(chosen.back())]}, {"state", "pending"}});
        rec["points"] = points;
        writeRecord(dir, rec);
        return int(points.size()) - 1;
    };
    std::vector<std::thread> workers;
    for (int w = 0; w < std::min(parallel, budget); ++w)
        workers.emplace_back([&] {
            for (int k; (k = next++) < budget;) {
                if (cancel && *cancel) return where.empty() ? patch(k, {{"state", "stopped"}}) : void();
                if (!where.empty()) k = choose();
                try {
                    const QJsonObject args = atPoint(a, where.empty() ? space[k].toObject() : [&] { std::lock_guard<std::mutex> one(choosing); return space[int(chosen[size_t(k)])].toObject(); }());
                    RtlFlowConfig cfg = configOf(root, args, tools);
                    cfg.threads = std::max(1, (int(std::thread::hardware_concurrency()) - 2) / parallel);
                    const Run run = newRun(root, args, cfg);
                    patch(k, {{"run", run.rec["run"]}, {"state", "running"}});
                    execute(run.dir, run.rec, run.cfg, tools, cancel);
                    const QJsonObject done = readRecord(run.dir);
                    QJsonObject more{{"state", done["state"]}};
                    if (done["error"].isString()) more["error"] = done["error"];
                    patch(k, more);
                } catch (const std::exception& e) {
                    patch(k, {{"state", "failed"}, {"error", e.what()}});
                }
            }
        });
    for (auto& w : workers) w.join();
    QJsonArray points = rec["points"].toArray();
    for (int k = 0; k < points.size(); ++k)
        if (QJsonObject p = points[k].toObject(); p["state"] == "pending") {
            p["state"] = "stopped";
            points[k] = p;
        }
    rec["points"] = points;
    rec["state"] = cancel && *cancel ? "stopped" : "done";
    rec["finished"] = now();
    writeRecord(dir, rec);
}

// An exploration's points side by side, from each run's own report. A point passes when its timing is met, its DRC is clean and its LVS, where the
// platform has a deck, matches; of those, `best` names the fastest, the smallest and the one of least energy a cycle, and `front` says that no
// other passing point is as good in all three (power follows the clock, so points at different clocks are compared by energy).
QJsonObject comparison(const fs::path& root, const QJsonObject& rec) {
    struct Cost {
        int point;
        double value[3];  // the shortest period (ns), die area (um2: what a chip costs), energy a cycle (pJ)
    };
    std::vector<Cost> passing;
    QJsonArray points = rec["points"].toArray();
    for (int k = 0; k < points.size(); ++k) {
        QJsonObject p = points[k].toObject();
        p["passes"] = false;
        try {
            if (!p["run"].isString()) continue;
            const fs::path dir = root / p["run"].toString().toStdString();
            const QJsonObject run = readRecord(dir);
            p["state"] = run["state"];
            if (run["state"] == "running") p["stage"] = run["stage"];
            if (run["state"] == "done") {
                const QJsonObject rep = report(dir, run);
                std::map<QString, QJsonObject> of;
                for (const auto& st : rep["stages"].toArray()) of[st.toObject()["stage"].toString()] = st.toObject()["metrics"].toObject();
                const QJsonObject& finish = of["finish"];
                for (const char* key : {"setup_slack_ns", "hold_slack_ns", "area_um2", "die_area_um2", "utilization", "power_w"})
                    if (!finish[key].isDouble()) throw std::runtime_error(std::string("its report has no ") + key);
                    else p[key] = finish[key];
                p["wirelength_um"] = of["route"]["wirelength_um"];
                p["drc_violations"] = of["drc"]["violations"];
                p["lvs"] = !of["lvs"].contains("matched") ? "not checked" : of["lvs"]["matched"].toBool() ? "matched" : "does not match";
                const double clock = run["clock_period_ns"].toDouble(), shortest = clock - finish["setup_slack_ns"].toDouble();
                p["clock_period_ns"] = clock;
                p["shortest_period_ns"] = shortest;
                p["fmax_mhz"] = 1e3 / shortest;
                p["energy_pj"] = finish["power_w"].toDouble() * clock * 1e3;
                const bool deck = !flow::findPlatform(run["platform"].toString().toStdString())->lvsDeck.empty();
                p["passes"] = finish["setup_slack_ns"].toDouble() >= 0 && finish["hold_slack_ns"].toDouble() >= 0 && of["drc"]["violations"].isDouble() && of["drc"]["violations"].toDouble() == 0 &&
                              (deck ? p["lvs"] == "matched" : true);
                p["not_clean"] = rep["not_clean"];
                if (p["passes"].toBool()) passing.push_back({k, {shortest, finish["die_area_um2"].toDouble(), p["energy_pj"].toDouble()}});
            }
        } catch (const std::exception& e) {
            p["error"] = e.what();
        }
        points[k] = p;
    }
    QJsonObject best;
    const char* names[] = {"fastest", "smallest", "least_energy"};
    for (int m = 0; m < 3 && !passing.empty(); ++m)
        best[names[m]] = points[std::min_element(passing.begin(), passing.end(), [m](const Cost& a, const Cost& b) { return a.value[m] < b.value[m]; })->point].toObject()["run"];
    for (const Cost& c : passing) {
        const bool beaten = std::any_of(passing.begin(), passing.end(), [&](const Cost& o) {
            bool better = false;
            for (int m = 0; m < 3; ++m) {
                if (o.value[m] > c.value[m]) return false;
                better = better || o.value[m] < c.value[m];
            }
            return better;
        });
        QJsonObject p = points[c.point].toObject();
        p["front"] = !beaten;
        points[c.point] = p;
    }
    QJsonObject out = rec;
    out.remove("pid");
    if (out["state"] == "running" && !processAlive(rec["pid"].toInteger())) out["state"] = "interrupted";
    out["points"] = points;
    out["best"] = best;
    return out;
}

// A tool's version line, or why there is none
void addVersion(QJsonObject& entry, const std::string& exe, const std::vector<std::string>& args) {
    acutesim::orchestration::Subprocess p(exe, args);
    p.setTimeout(std::chrono::seconds(10));
    const auto r = p.run();
    const QStringList lines = q(r.stdout_output + r.stderr_output).split('\n', Qt::SkipEmptyParts);
    if (r.exit_code == 0 && !lines.isEmpty()) entry["version"] = lines.first().trimmed();
    else entry["version_error"] = r.timed_out ? QString("timed out") : "exit " + QString::number(r.exit_code);
}

}  // namespace

void addFlowCommands(Registry& r) {
    r.add({"flow_tools", "Returns each tool a flow run needs: found or missing, its path and version, and the variable that overrides it.",
           object({}),
           [](Context&, const QJsonObject&) {
               const RtlFlowTools tools = RtlFlowTools::detect();
               const std::map<std::string, std::pair<const char*, std::vector<std::string>>> how = {
                   {"gmake", {"MAKE_EXE", {"--version"}}}, {"yosys", {"YOSYS_EXE", {"-V"}}},
                   {"openroad", {"OPENROAD_EXE", {"-version"}}}, {"klayout", {"KLAYOUT_CMD", {"-v"}}},
                   {"OpenROAD-flow-scripts", {"ORFS_FLOW_HOME", {}}}};
               QJsonArray out;
               for (const auto& [name, path] : tools.flowTools()) {
                   const auto& [env, args] = how.at(name);
                   QJsonObject e{{"name", q(name)}, {"found", !path.empty()}, {"path", q(path)}, {"override", env}};
                   if (const char* set = std::getenv(env)) e["override_value"] = set;
                   if (!path.empty() && !args.empty()) addVersion(e, path, args);
                   if (!path.empty() && args.empty()) addVersion(e, "git", {"-C", path, "rev-parse", "--short", "HEAD"});
                   out.append(e);
               }
               return QJsonValue(out);
           },
           true});
    r.add({"flow_platforms", "Returns the known flow platforms: for each whether it can run here, what is missing, its decks, time unit and timing corners.",
           object({}),
           [](Context&, const QJsonObject&) {
               const RtlFlowTools tools = RtlFlowTools::detect();
               QJsonArray out;
               for (const flow::Platform* each : flow::platforms()) {
                   const flow::Platform& p = *each;
                   QJsonArray missing;
                   for (const auto& [name, path] : tools.flowTools())
                       if (path.empty()) missing.append(q(name));
                   if (!tools.flowDir.empty())
                       for (const auto& f : flow::missingFiles(p, tools.flowDir)) missing.append(q(f));
                   QJsonArray corners;
                   for (const auto& [name, files] : p.corners) corners.append(q(name));
                   QJsonObject e{{"name", q(p.name)}, {"usable", missing.isEmpty()}, {"missing", missing}, {"time_unit", q(p.timeUnit)},
                                 {"drc_deck", q(p.drcDeck)}, {"corners", corners}};
                   if (p.lvsDeck.empty()) {
                       e["lvs_deck"] = QJsonValue(QJsonValue::Null);
                       e["lvs_note"] = q(p.noLvs);
                   } else {
                       e["lvs_deck"] = q(p.lvsDeck);
                   }
                   out.append(e);
               }
               return QJsonValue(out);
           },
           true});
    r.add({"flow_run", "Runs Verilog to GDS on a platform (ORFS, then its DRC and LVS decks) as a new run under implementation/. Waits and "
                       "returns the run's status, or with wait false starts it in the background and returns its status at once (poll flow_status).",
           object({{"design", param("string", "the run's design name: letters, digits, _")},
                   {"verilog", QJsonObject{{"type", "array"}, {"description", "the Verilog sources: absolute paths"},
                                           {"items", QJsonObject{{"type", "string"}}}}},
                   {"top", param("string", "the top module")},
                   {"platform", param("string", "a platform of flow_platforms")},
                   {"clock_period_ns", param("number", "the clock's period in ns, on every platform")}},
                  {{"clock_port", param("string", "the clock's port (default clk)")},
                   {"core_utilization", param("number", "percent of the core the cells fill, within (0, 100) (default 40)")},
                   {"scan_chains", param("integer", "above 0: scan registers in this many chains, for manufacturing test (dft_patterns)")},
                   {"die_um", QJsonObject{{"type", "array"}, {"description", "the die's width and height, in place of core_utilization"}, {"items", QJsonObject{{"type", "number"}}}}},
                   {"core_margin_um", param("number", "with die_um: from the die's edge to the cells' rows (default 20)")},
                   {"macros", QJsonObject{{"type", "array"}, {"description", "[{instance, x_um, y_um, orient}]: memories and blocks placed by hand, each by its lower left corner, orient R0, R180, MX or MY (flow_floorplan gives a run's); the flow places the others"},
                                          {"items", QJsonObject{{"type", "object"}}}}},
                   {"power_grid", param("object", "the power grid's straps, by layer, where they are to differ from the platform's: {\"TopMetal1\": {\"width_um\": 5, \"pitch_um\": 40}}, offset_um the first one's place. Wider and closer straps "
                                                  "lose less voltage (power_analyze) and leave less room for wires")},
                   {"clock_gating", param("boolean", "true: registers that share an enable, four or more, get a gated clock instead of a multiplexer each: less power, as their clock stands still while nothing changes")},
                   {"block", param("boolean", "true: a block for other runs to place (their blocks): its wires, grid and fill leave the top metals to the chip, and its outline and its timing at every corner are kept")},
                   {"blocks", QJsonObject{{"type", "array"}, {"description", "finished, clean runs built as blocks, <design>/run.N: each is placed whole wherever the Verilog has an instance of its top module"}, {"items", QJsonObject{{"type", "string"}}}}},
                   {"settings", param("object", "more ORFS variables, as PLACE_DENSITY or CORE_ASPECT_RATIO: strings")},
                   {"wait", param("boolean", "wait for the run (default true)")}}),
           [](Context& c, const QJsonObject& a) {
               const RtlFlowTools tools = RtlFlowTools::detect();
               const RtlFlowConfig cfg = configOf(root(c), a, tools);
               const Run run = newRun(root(c), a, cfg);
               if (!a.contains("wait") || a["wait"].toBool()) {
                   execute(run.dir, run.rec, run.cfg, tools, nullptr);
                   return QJsonValue(shown(readRecord(run.dir)));
               }
               jobs(c).start(run.dir.string(), [run, tools](const std::atomic<bool>& cancel) { execute(run.dir, run.rec, run.cfg, tools, &cancel); });
               return QJsonValue(shown(run.rec));
           },
           true});
    r.add({"flow_floorplan", "A run's floorplan: its die and core in um, each macro's instance, cell, place, size and pins (each over the macro's width and height, 0 to 1, as it is unturned), and the area its standard cells take. Change it and give it to flow_run (die_um, macros).",
           object({{"run", param("string", "an implementation run past its floorplan: <design>/run.N")}}),
           [](Context& c, const QJsonObject& a) {
               static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
               const fs::path dir = root(c) / s(a, "run");
               if (!name.match(a["run"].toString()).hasMatch() || !fs::is_directory(dir)) throw std::invalid_argument("no implementation run '" + s(a, "run") + "'");
               const QJsonObject rec = readRecord(dir);
               const fs::path db = fs::absolute(dir) / "results" / s(rec, "platform") / s(rec, "design") / "base" / "2_floorplan.odb";
               if (!fs::exists(db)) throw std::runtime_error("this run has no floorplan yet");
               const RtlFlowTools tools = RtlFlowTools::detect();
               if (tools.openroad.empty()) throw std::runtime_error("OpenROAD is needed");
               const fs::path script = fs::temp_directory_path() / ("openvlsi-floorplan-" + std::to_string(QCoreApplication::applicationPid()) + ".tcl");
               std::ofstream(script) << "read_db {" << db.string() << "}\n" << R"TCL(set b [ord::get_db_block]
set u [expr { double([$b getDbUnitsPerMicron]) }]
proc box { what r } { global u; puts "$what\t[expr { [$r xMin] / $u }]\t[expr { [$r yMin] / $u }]\t[expr { [$r xMax] / $u }]\t[expr { [$r yMax] / $u }]" }
box die [$b getDieArea]
box core [$b getCoreArea]
# where a macro's signals go in and out, over its width and height as it is drawn unturned
proc macro_pins { m } {
  set pins {}
  foreach t [$m getMTerms] {
    if { [$t getSigType] eq "POWER" || [$t getSigType] eq "GROUND" } { continue }
    set r [$t getBBox]
    lappend pins [format "%.4f,%.4f" [expr { ([$r xMin] + [$r xMax]) / 2.0 / [$m getWidth] }] [expr { ([$r yMin] + [$r yMax]) / 2.0 / [$m getHeight] }]]
  }
  puts "pins\t[join $pins { }]"
}
set cells 0
foreach i [$b getInsts] {
  set m [$i getMaster]
  if { [$m isBlock] } { macro_pins $m; box "macro\t[string map {"\\" ""} [$i getName]]\t[$m getName]\t[$i getOrient]" [$i getBBox] } elseif { [$m isCore] } { set cells [expr { $cells + [$m getWidth] / $u * [$m getHeight] / $u }] }
}
puts "cells\t$cells"
)TCL";
               acutesim::orchestration::Subprocess p(tools.openroad, {"-no_init", "-no_splash", "-exit", script.string()});
               p.setTimeout(std::chrono::seconds(60));
               const auto r = p.run();
               std::error_code ignored;
               fs::remove(script, ignored);
               const auto box = [](const QStringList& v, int at) { return QJsonArray{v[at].toDouble(), v[at + 1].toDouble(), v[at + 2].toDouble(), v[at + 3].toDouble()}; };
               QJsonObject out{{"run", a["run"]}};
               QJsonArray macros, pins;
               for (const QString& line : q(r.stdout_output).split('\n')) {
                   const QStringList v = line.split('\t');
                   if (v.size() == 5 && (v[0] == "die" || v[0] == "core")) out[v[0] + "_um"] = box(v, 1);
                   if (v.size() == 2 && v[0] == "pins") {
                       pins = {};
                       for (const QString& at : v[1].split(' ', Qt::SkipEmptyParts)) pins.append(QJsonArray{at.section(',', 0, 0).toDouble(), at.section(',', 1).toDouble()});
                   }
                   if (v.size() == 8 && v[0] == "macro") macros.append(QJsonObject{{"pins", pins}, {"instance", v[1]}, {"cell", v[2]}, {"orient", v[3]}, {"x_um", v[4].toDouble()}, {"y_um", v[5].toDouble()}, {"width_um", v[6].toDouble() - v[4].toDouble()}, {"height_um", v[7].toDouble() - v[5].toDouble()}});
                   if (v.size() == 2 && v[0] == "cells") out["cell_area_um2"] = v[1].toDouble();
               }
               if (r.exit_code != 0 || !out.contains("die_um") || !out.contains("cell_area_um2")) throw std::runtime_error("OpenROAD does not read the floorplan: " + (r.stdout_output + r.stderr_output).substr(0, 300));
               out["macros"] = macros;
               return QJsonValue(out);
           },
           true});
    r.add({"flow_eco", "Changes a finished run's layout a little (an engineering change order), as a new run: cells swapped for others with the same pins, buffers put in, an input moved to another net, or timing "
                       "repaired to a margin. Placement stays where it is but for what no longer fits; routing, fill, sign-off, DRC and LVS run again. The original is untouched. Names are the routed "
                       "netlist's, as timing_analyze gives them. Check a change that should not alter the function with formal_equivalence.",
           object({{"run", param("string", "the run to change: <design>/run.N")}},
                  {{"swap", QJsonObject{{"type", "array"}, {"description", "[{instance, cell}]: another size or threshold"}, {"items", QJsonObject{{"type", "object"}}}}},
                   {"buffer", QJsonObject{{"type", "array"}, {"description", "[{cell, net}]: a buffer after the net's driver, or [{cell, pin}]: before one pin, as _123_/A"}, {"items", QJsonObject{{"type", "object"}}}}},
                   {"connect", QJsonObject{{"type", "array"}, {"description", "[{pin, net}]: an input pin moved to another net, which changes what the chip does"}, {"items", QJsonObject{{"type", "object"}}}}},
                   {"setup_margin_ns", param("number", "repair timing until setup is met with this to spare, at the corner the flow closes timing at")},
                   {"hold_margin_ns", param("number", "the same for hold")},
                   {"wait", param("boolean", "wait for the run (default true)")}}),
           [](Context& c, const QJsonObject& a) {
               static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
               if (!name.match(a["run"].toString()).hasMatch() || !fs::is_directory(root(c) / s(a, "run"))) throw std::invalid_argument("no implementation run '" + s(a, "run") + "' to change");
               const QJsonObject parent = readRecord(root(c) / s(a, "run"));
               if (parent["state"] != "done") throw std::invalid_argument("the run to change is " + s(parent, "state") + ", not done");
               const RtlFlowTools tools = RtlFlowTools::detect();
               RtlFlowConfig cfg = configOf(root(c), parent, tools);
               acutesim::compute::orchestration::Eco eco;
               eco.from = fs::absolute(root(c) / s(a, "run")).string();
               const auto each = [&](const char* list, std::initializer_list<const char*> allowed, const std::function<void(const QJsonObject&)>& take) {
                   for (const auto& v : a[list].toArray()) {
                       const QJsonObject o = v.toObject();
                       for (const auto& k : o.keys())
                           if (std::none_of(allowed.begin(), allowed.end(), [&](const char* x) { return k == x; }) || !o[k].isString()) throw std::invalid_argument(std::string(list) + " has no " + k.toStdString() + ", or it is not a string");
                       take(o);
                   }
               };
               each("swap", {"instance", "cell"}, [&](const QJsonObject& o) { eco.swaps.push_back({s(o, "instance"), s(o, "cell")}); });
               each("buffer", {"cell", "net", "pin"}, [&](const QJsonObject& o) { eco.buffers.push_back({s(o, "cell"), s(o, "net"), s(o, "pin")}); });
               each("connect", {"pin", "net"}, [&](const QJsonObject& o) { eco.connects.push_back({s(o, "pin"), s(o, "net")}); });
               eco.repair = a.contains("setup_margin_ns") || a.contains("hold_margin_ns");
               eco.setupMargin = a["setup_margin_ns"].toDouble(), eco.holdMargin = a["hold_margin_ns"].toDouble();
               cfg.eco = eco;
               if (const std::string e = rtlFlowConfigError(cfg, tools); !e.empty()) throw std::invalid_argument(e);
               Run run = newRun(root(c), parent, cfg);
               QJsonObject changes;
               for (const char* k : {"swap", "buffer", "connect", "setup_margin_ns", "hold_margin_ns"}) if (a.contains(k)) changes[k] = a[k];
               run.rec["eco_of"] = a["run"], run.rec["eco"] = changes;
               writeRecord(run.dir, run.rec);
               if (!a.contains("wait") || a["wait"].toBool()) {
                   execute(run.dir, run.rec, run.cfg, tools, nullptr);
                   return QJsonValue(shown(readRecord(run.dir)));
               }
               jobs(c).start(run.dir.string(), [run, tools](const std::atomic<bool>& cancel) { execute(run.dir, run.rec, run.cfg, tools, &cancel); });
               return QJsonValue(shown(run.rec));
           },
           true});
    r.add({"flow_cell_alternatives", "The library cells a cell of a run could be swapped for (flow_eco): the same pins and function by their Liberty, smallest first, each with its area.",
           object({{"run", param("string", "an implementation run: <design>/run.N")}, {"cell", param("string", "a cell of its library, as sg13g2_nand2_1")}}),
           [](Context& c, const QJsonObject& a) {
               static const QRegularExpression name("^[A-Za-z0-9_]+/run\\.[0-9]+$");
               if (!name.match(a["run"].toString()).hasMatch() || !fs::is_directory(root(c) / s(a, "run"))) throw std::invalid_argument("no implementation run '" + s(a, "run") + "'");
               const flow::Platform* pdk = flow::findPlatform(s(readRecord(root(c) / s(a, "run")), "platform"));
               if (!pdk) throw std::runtime_error("the run's platform is not known");
               std::vector<std::string> files;
               for (const auto& f : flow::libertyFor(*pdk, "")) files.push_back(flow::platformFile(*pdk, RtlFlowTools::detect().flowDir, f));
               struct Cell { double area; std::string does; };
               std::map<std::string, Cell> cells;
               for (const auto& [cell, group] : flow::libertyCells(files)) {
                   std::string does;  // what its pins are and do, and what it holds
                   for (const auto& g : group.groups) {
                       if (g.type == "pin" || g.type == "bus") {
                           does += g.arg + ":";
                           for (const char* key : {"direction", "function", "three_state", "clock"})
                               if (const auto it = g.attrs.find(key); it != g.attrs.end()) does += it->second + ",";
                       } else if (g.type == "ff" || g.type == "latch" || g.type == "statetable" || g.type == "test_cell") {
                           does += g.type + "(" + g.arg + ")";
                           for (const auto& [key, value] : g.attrs) does += key + "=" + value + ",";
                       }
                       does += ";";
                   }
                   const auto area = group.attrs.find("area");
                   cells[cell] = {area == group.attrs.end() ? 0 : std::atof(area->second.c_str()), does};
               }
               const auto own = cells.find(s(a, "cell"));
               if (own == cells.end()) throw std::invalid_argument("the run's libraries have no cell " + s(a, "cell"));
               std::vector<std::pair<double, std::string>> same;
               for (const auto& [cell, x] : cells) if (cell != own->first && x.does == own->second.does) same.push_back({x.area, cell});
               std::sort(same.begin(), same.end());
               QJsonArray out;
               for (const auto& [area, cell] : same) out.append(QJsonObject{{"cell", q(cell)}, {"area_um2", area}});
               return QJsonValue(QJsonObject{{"cell", a["cell"]}, {"area_um2", own->second.area}, {"alternatives", out}});
           },
           true});
    r.add({"flow_explore", "Builds one design at every combination of the values in sweep, several runs at once, each an ordinary run (design-space exploration, as Cerebrus's). "
                           "Returns the finished comparison (flow_explore_report), or with wait false starts it in the background and returns its record.",
           object({{"design", param("string", "the runs' design name: letters, digits, _")},
                   {"verilog", QJsonObject{{"type", "array"}, {"description", "the Verilog sources: absolute paths"}, {"items", QJsonObject{{"type", "string"}}}}},
                   {"top", param("string", "the top module")},
                   {"platform", param("string", "a platform of flow_platforms")},
                   {"clock_period_ns", param("number", "the clock's period in ns, where the sweep does not name it")},
                   {"sweep", param("object", "a list of values per setting: clock_period_ns, core_utilization, or an ORFS variable as PLACE_DENSITY or ABC_AREA; at most 64 combinations, or 4096 with runs")}},
                  {{"clock_port", param("string", "the clock's port (default clk)")},
                   {"core_utilization", param("number", "as flow_run's (default 40)")},
                   {"scan_chains", param("integer", "as flow_run's")},
                   {"block", param("boolean", "as flow_run's")},
                   {"blocks", QJsonObject{{"type", "array"}, {"description", "as flow_run's"}, {"items", QJsonObject{{"type", "string"}}}}},
                   {"settings", param("object", "ORFS variables every run has")},
                   {"runs", param("integer", "a budget: only this many of the combinations are built, chosen one after another by what the finished ones gave: first apart, then towards the best trades of speed, area and energy")},
                   {"parallel", param("integer", "runs at once (default 3): each gets its share of the cores")},
                   {"wait", param("boolean", "wait for them all (default true)")}}),
           [](Context& c, const QJsonObject& given) {
               QJsonObject a = given;
               const bool search = a.contains("runs");
               if (search && a["runs"].toInt() < 1) throw std::invalid_argument("runs is at least 1");
               const std::vector<QJsonObject> points = grid(a["sweep"].toObject(), search ? kMostChosenFrom : kMostPoints);
               const int parallel = a["parallel"].toInt(3);
               if (parallel < 1) throw std::invalid_argument("parallel is at least 1");
               const RtlFlowTools tools = RtlFlowTools::detect();
               QJsonArray list, records;
               for (const QJsonObject& p : points) {  // every point is checked before any starts
                   configOf(root(c), atPoint(a, p), tools);
                   list.append(p);
                   if (!search) records.append(QJsonObject{{"values", p}, {"state", "pending"}});
               }
               a["points"] = list;
               const auto [dir, n] = numberedDirectory(root(c) / s(a, "design"), "explore.");
               const QJsonObject rec{{"run", a["design"].toString() + "/explore." + QString::number(n)}, {"kind", "explore"}, {"design", a["design"]}, {"platform", a["platform"]}, {"sweep", a["sweep"]}, {"runs", search ? QJsonValue(std::min(a["runs"].toInt(), int(points.size()))) : QJsonValue()},
                                     {"points", records}, {"state", "running"}, {"pid", QCoreApplication::applicationPid()}, {"started", now()}};
               if (!writeRecord(dir, rec)) throw std::runtime_error("cannot write the exploration's record in " + dir.string());
               if (a["wait"].toBool(true)) {
                   explore(root(c), dir, rec, a, tools, parallel, nullptr);
                   return QJsonValue(comparison(root(c), readJson(dir / "run.json")));
               }
               jobs(c).start(dir.string(), [root = root(c), dir = dir, rec, a, tools, parallel](const std::atomic<bool>& cancel) { explore(root, dir, rec, a, tools, parallel, &cancel); });
               return QJsonValue(rec);
           },
           true});
    r.add({"flow_explore_report", "An exploration's points side by side: each one's values, run, state, and from its report the shortest clock period and top frequency, slacks, cell and die area, power, "
                                  "energy a cycle, DRC and LVS; whether it passes; `front` where no other passing point is as good in speed, die area and energy; and the best of each.",
           object({{"explore", param("string", "an exploration: <design>/explore.N")}}),
           [](Context& c, const QJsonObject& a) {
               static const QRegularExpression name("^[A-Za-z0-9_]+/explore\\.[0-9]+$");
               if (!name.match(a["explore"].toString()).hasMatch()) throw std::invalid_argument("an exploration is named <design>/explore.N");
               const fs::path dir = root(c) / s(a, "explore");
               if (!fs::is_directory(dir)) throw std::invalid_argument("no exploration " + s(a, "explore"));
               return QJsonValue(comparison(root(c), readJson(dir / "run.json")));
           },
           true});
    r.add({"flow_explore_list", "The explorations on disk, per design oldest first: each one's name, platform, sweep and state.", object({}),
           [](Context& c, const QJsonObject&) {
               std::vector<std::pair<std::string, int>> found;
               if (fs::is_directory(root(c)))
                   for (const auto& d : fs::directory_iterator(root(c)))
                       if (d.is_directory())
                           for (const auto& e : fs::directory_iterator(d.path()))
                               if (const std::string n = e.path().filename().string(); n.rfind("explore.", 0) == 0) found.emplace_back(d.path().filename().string(), std::atoi(n.c_str() + 8));
               std::sort(found.begin(), found.end());
               QJsonArray out;
               for (const auto& [design, n] : found) {
                   const QJsonObject rec = readJson(root(c) / design / ("explore." + std::to_string(n)) / "run.json");
                   const bool gone = rec["state"] == "running" && !processAlive(rec["pid"].toInteger());
                   out.append(QJsonObject{{"explore", q(design + "/explore." + std::to_string(n))}, {"platform", rec["platform"]}, {"sweep", rec["sweep"]}, {"state", gone ? QJsonValue("interrupted") : rec["state"]},
                                          {"points", rec["points"].toArray().size()}});
               }
               return QJsonValue(out);
           },
           true});
    r.add({"flow_status", "Returns a run's state (running, done, failed, stopped, interrupted), current stage, each stage's state and elapsed seconds, and its log's tail.",
           object({{"run", kRun}}, {{"tail", param("integer", "log lines to return (default 30)")}}),
           [](Context& c, const QJsonObject& a) {
               const int tail = a.contains("tail") ? a["tail"].toInt() : 30;
               if (tail < 0) throw std::invalid_argument("tail: a number of lines, 0 or more");
               const fs::path dir = runPath(c, a);
               QJsonObject out = shown(readRecord(dir));
               out["log_tail"] = logTail(dir / "flow.log", tail);
               return QJsonValue(out);
           },
           true});
    r.add({"flow_stop", "Stops a background run this session started, killing its tools' process group; the run ends as stopped (poll flow_status).",
           object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const fs::path dir = runPath(c, a);
               const QJsonObject rec = readRecord(dir);
               if (rec["state"] != "running") throw std::invalid_argument(s(a, "run") + " is not running (" + rec["state"].toString().toStdString() + ")");
               // ponytail: the cancel flag lives in the process running it; stopping another process's run needs a request on disk
               if (rec["pid"].toInteger() != QCoreApplication::applicationPid() || !jobs(c).cancel(dir.string()))
                   throw std::invalid_argument(s(a, "run") + " runs in process " + std::to_string(rec["pid"].toInteger()) + ", in the foreground or elsewhere: stop it there");
               return QJsonValue(QJsonObject{{"run", a["run"]}, {"state", "stopping"}});
           },
           true});
    r.add({"flow_list", "Lists the runs on disk, per design oldest first: each one's run, design, platform and state (or why its record cannot be read), and whether a finished one is clean (runs made before this was kept do not say).",
           object({}, {{"design", param("string", "only this design's runs")}}),
           [](Context& c, const QJsonObject& a) {
               std::vector<std::pair<std::string, int>> runs;
               if (fs::is_directory(root(c)))
                   for (const auto& d : fs::directory_iterator(root(c))) {
                       const std::string design = d.path().filename().string();
                       if (!d.is_directory() || (a.contains("design") && design != s(a, "design"))) continue;
                       for (const auto& e : fs::directory_iterator(d.path())) {
                           const std::string name = e.path().filename().string();
                           if (e.is_directory() && name.rfind("run.", 0) == 0) runs.emplace_back(design, std::atoi(name.c_str() + 4));
                       }
                   }
               std::sort(runs.begin(), runs.end());
               QJsonArray out;
               for (const auto& [design, n] : runs) {
                   const QString run = q(design + "/run." + std::to_string(n));
                   try {
                       const QJsonObject rec = shown(readRecord(root(c) / design / ("run." + std::to_string(n))));
                       QJsonObject e{{"run", run}, {"design", rec["design"]}, {"platform", rec["platform"]}, {"state", rec["state"]}};
                       if (rec.contains("elapsed_s")) e["elapsed_s"] = rec["elapsed_s"];
                       if (rec["clean"].isBool()) e["clean"] = rec["clean"].toBool();
                       out.append(e);
                   } catch (const std::exception& err) {
                       out.append(QJsonObject{{"run", run}, {"error", err.what()}});
                   }
               }
               return QJsonValue(out);
           },
           true});
    r.add({"flow_import_layout", "Brings a run's final GDS into a library of its own (<design>_run<N>, in the run's directory) with the platform's layer colours; "
                                 "returns the library and the top cell. A run already imported returns the same.",
           object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const fs::path dir = runPath(c, a);
               const QJsonObject rec = readRecord(dir);
               const std::string design = rec["design"].toString().toStdString(), platform = rec["platform"].toString().toStdString();
               const flow::Platform* pdk = flow::findPlatform(platform);
               if (!pdk) throw std::runtime_error("the run's platform '" + platform + "' is not known");
               const fs::path gds = dir / "results" / platform / design / "base" / "6_final.gds";
               if (!fs::exists(gds)) throw std::runtime_error("this run has no final GDS (" + gds.string() + ")");
               const std::string number = dir.filename().string().substr(4);
               const std::string library = design + "_run" + number;
               const QJsonObject out{{"library", q(library)}, {"cell", rec["top"]}, {"view", "layout"}};
               const auto known = c.workspace.libraries();
               if (std::find(known.begin(), known.end(), library) != known.end()) {
                   for (const auto& cell : c.workspace.library(library).cells())
                       if (cell == s(rec, "top")) return QJsonValue(out);
                   throw std::runtime_error("library " + library + " exists and does not hold " + s(rec, "top"));
               }
               const fs::path file = dir / "layout.oalib";
               oadb::Library& l = fs::exists(file) ? (c.workspace.defineLibrary(library, file.string()), c.workspace.library(library))
                                                   : c.workspace.createLibrary(library, file.string());
               const std::string tool = RtlFlowTools::detect().flowDir;
               const std::string lyp = pdk->layerProperties.empty() || tool.empty() ? std::string() : flow::platformFile(*pdk, tool, pdk->layerProperties);
               bool imported = false;
               for (const auto& cell : l.cells()) imported = imported || cell == s(rec, "top");
               if (!imported) {
                   const QJsonObject done = importGds(l, gds.string(), lyp);
                   if (!done["tops"].toArray().contains(rec["top"])) throw std::runtime_error("the GDS's top cells are not the run's top " + s(rec, "top"));
               }
               if (!pdk->tech.empty()) l.setLibraryProp("tech", "\"" + pdk->tech + "\"");
               return QJsonValue(out);
           }});
    r.add({"flow_report", "Returns each stage's metrics from its reports (instances, area, utilization as a fraction, slack, WNS and TNS in ns, power in W, "
                          "routing, DRC and LVS counts); a missing report is an error in that stage's entry. clean is true only with every stage reported "
                          "and passing, and not_clean says why it is not.",
           object({{"run", kRun}}),
           [](Context& c, const QJsonObject& a) {
               const fs::path dir = runPath(c, a);
               return QJsonValue(report(dir, readRecord(dir)));
           },
           true});
}

}  // namespace cmd
