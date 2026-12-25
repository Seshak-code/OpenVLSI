// The workspace's jobs in one list, whoever started them (this app, a script, an agent): every kind of run keeps a directory with a record
// and what its tools printed, so this reads those and needs no register of its own.
#include "cmd/registry.h"
#include "oadb/oadb.h"
#include "sim/ade.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#endif

namespace cmd {

namespace {

namespace fs = std::filesystem;

struct Found {
    fs::path dir, record;
    fs::file_time_type touched;
};

fs::path base(Context& c) { return fs::absolute(fs::path(c.workspace.file()).parent_path()); }

bool alive(qint64 pid) {
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!h) return false;
    const bool yes = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return yes;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

// Every run directory: <root>/<name>/<run>, and an ADE history's <root>/<library>/<cell>/<view>/<history>
std::vector<Found> runs(const fs::path& ws) {
    std::vector<Found> out;
    const auto look = [&](const fs::path& root, int depth, const char* record) {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            if (it.depth() < depth) continue;
            it.disable_recursion_pending();  // a run's own tree holds thousands of files
            const auto touched = fs::last_write_time(it->path() / record, ec);
            if (!ec) out.push_back({it->path(), it->path() / record, touched});
            ec.clear();
        }
    };
    for (const char* root : {"implementation", "verification", "testing", "characterization", "formal", "patterns"}) look(ws / root, 1, "run.json");
    look(ws / "simulation", 3, "history.json");
    look(ws / "simulation", 3, "run.json");
    std::sort(out.begin(), out.end(), [](const Found& a, const Found& b) { return a.touched > b.touched; });
    return out;
}

const char* logOf(const std::string& root) {
    return root == "implementation" ? "flow.log" : root == "verification" ? "deck.log" : root == "testing" ? "sim.log" : root == "characterization" ? "characterize.log" : root == "formal" ? "formal.log" : root == "patterns" ? "patterns.log" : root == "simulation" ? "high_sigma.log" : "";
}

double seconds(const QJsonValue& v) {  // a time as the records keep it: seconds since 1970, or ADE's ISO date
    return v.isString() ? QDateTime::fromString(v.toString(), Qt::ISODate).toMSecsSinceEpoch() / 1e3 : v.toDouble();
}

QJsonObject job(const fs::path& ws, const Found& f) {
    const fs::path relative = fs::relative(f.dir, ws);
    const std::string root = relative.begin()->string();
    QJsonObject out{{"job", QString::fromStdString(relative.generic_string())}};
    std::ifstream in(f.record);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
    const QJsonObject rec = doc.object();
    QString state = rec["state"].toString(rec["status"].toString());
    if (state.isEmpty()) {
        out["state"] = "unreadable";
        out["kind"] = QString::fromStdString(root);
        return out;
    }
    if (state == "running" && rec.contains("pid") && !alive(rec["pid"].toInteger())) state = "interrupted";
    const QString kind = rec["kind"].toString();
    out["state"] = state;
    if (root == "implementation" && kind == "explore") {
        out["kind"] = "Exploration";
        out["name"] = rec["design"].toString() + " on " + rec["platform"].toString();
        const QJsonArray points = rec["points"].toArray();
        const int over = int(std::count_if(points.begin(), points.end(), [](const QJsonValue& p) { return p.toObject()["state"] != "pending" && p.toObject()["state"] != "running"; }));
        out[state == "running" ? "stage" : "result"] = QString::number(over) + " of " + QString::number(points.size()) + " runs";
    } else if (root == "implementation") {
        out["kind"] = "Implementation";
        out["name"] = rec["design"].toString() + " on " + rec["platform"].toString();
        for (const auto& v : rec["stages"].toArray())
            if (v.toObject()["state"] == "running") out["stage"] = v.toObject()["name"];
    } else if (root == "verification") {
        out["kind"] = kind.toUpper();
        out["name"] = rec["library"].toString() + "/" + rec["cell"].toString();
        if (rec.contains("violations")) out["result"] = QString::number(rec["violations"].toInt()) + " violations";
        if (rec.contains("matched")) out["result"] = rec["matched"].toBool() ? "matched" : "does not match";
    } else if (root == "testing") {
        out["kind"] = "Test";
        out["name"] = rec["name"];
        if (rec.contains("passed")) out["result"] = rec["passed"].toBool() ? "passed" : "failed";
    } else if (root == "formal") {
        out["kind"] = kind == "equivalence" ? "Equivalence" : "Properties";
        out["name"] = rec["design"];
        if (rec.contains("equivalent")) out["result"] = rec["equivalent"].toBool() ? "equivalent" : rec["differ_count"].toInt() ? "differs" : "undecided";
        if (rec.contains("passed")) out["result"] = rec["passed"].toBool() ? "passed" : "failed";
        if (state == "running") out["stage"] = rec["stage"];
    } else if (root == "patterns") {
        out["kind"] = "Test patterns";
        out["name"] = rec["flow_run"];
        if (rec.contains("fault_coverage")) out["result"] = QString("%1 % coverage, %2 patterns").arg(rec["fault_coverage"].toDouble() * 100, 0, 'f', 1).arg(rec["patterns"].toInt());
        if (state == "running") out["stage"] = rec["stage"];
    } else if (root == "characterization") {
        out["kind"] = "Characterization";
        out["name"] = rec["library"].toString() + "/" + rec["cell"].toString();
        if (state == "running") out["stage"] = rec["stage"];
    } else if (kind == "high_sigma") {
        out["kind"] = "High sigma";
        out["name"] = QString::fromStdString((++++relative.begin())->string()) + " " + rec["output"].toString();
        if (rec.contains("probability")) out["result"] = QString("fails %1 of samples, %2 sigma").arg(rec["probability"].toDouble(), 0, 'g', 3).arg(rec["sigma"].toDouble(), 0, 'f', 2);
        if (state == "running") out["stage"] = rec["stage"];
    } else {
        out["kind"] = "Simulation";
        out["name"] = QString::fromStdString((++relative.begin())->string()) + "/" + QString::fromStdString((++++relative.begin())->string()) + " " + rec["name"].toString();
        int done = 0;
        const QJsonArray points = rec["points"].toArray();
        for (const auto& p : points) {
            const QString s = p.toObject()["status"].toString();
            done += s != "pending" && s != "running";
        }
        out["stage"] = QString::number(done) + " of " + QString::number(points.size()) + " points";
    }
    if (rec["error"].isString() && !rec["error"].toString().isEmpty()) out["error"] = rec["error"];
    const double started = seconds(rec["started"]);
    if (started > 0) {
        out["started"] = started;
        if (rec.contains("finished") || state == "running") out["elapsed_s"] = (rec.contains("finished") ? seconds(rec["finished"]) : QDateTime::currentMSecsSinceEpoch() / 1e3) - started;
    }
    out["log"] = *logOf(root) && fs::exists(f.dir / logOf(root));
    return out;
}

fs::path directory(Context& c, const QString& id) {
    static const QRegularExpression name("^(implementation|verification|testing|characterization|formal|patterns|simulation)(/[A-Za-z0-9_][A-Za-z0-9_.]*)+$");
    if (!name.match(id).hasMatch() || id.contains("..")) throw std::invalid_argument("a job is named as jobs_list does, not '" + id.toStdString() + "'");
    const fs::path dir = base(c) / id.toStdString();
    if (!fs::is_directory(dir)) throw std::invalid_argument("no job " + id.toStdString());
    return dir;
}

}  // namespace

void addJobCommands(Registry& r) {
    r.add({"job_stop", "Stops a job this session started in the background, killing its tools; it ends as stopped (jobs_list).",
           object({{"job", param("string", "a job, as jobs_list names it: implementation/gcd/run.1")}}),
           [](Context& c, const QJsonObject& a) {
               const fs::path dir = directory(c, a["job"].toString());
               const QJsonObject j = job(base(c), {dir, dir / (fs::exists(dir / "history.json") ? "history.json" : "run.json"), {}});
               if (j["state"] != "running") throw std::invalid_argument(a["job"].toString().toStdString() + " is not running (" + j["state"].toString().toStdString() + ")");
               // ponytail: the cancel flag lives in the process running it; stopping another process's job needs a request on disk
               if (!c.jobs || !c.jobs->cancel(dir.string())) throw std::invalid_argument(a["job"].toString().toStdString() + " was started by another process, or in the foreground: stop it there");
               return QJsonValue(QJsonObject{{"job", a["job"]}, {"state", "stopping"}});
           },
           true});
    r.add({"jobs_list", "The workspace's jobs, the latest first, whoever started them: implementation, DRC, LVS, tests, characterization and ADE runs. Each one's kind, what "
                        "it is on, its state (running, done, failed, stopped, interrupted when its process is gone), stage, result, seconds and whether it has a log.",
           object({}, {{"running", param("boolean", "only those running (default false)")}, {"limit", param("integer", "at most this many (default 50)")}}),
           [](Context& c, const QJsonObject& a) {
               const int limit = a["limit"].toInt(50);
               if (limit < 1) throw std::invalid_argument("limit is at least 1");
               QJsonArray out;
               for (const Found& f : runs(base(c))) {
                   if (out.size() >= limit) break;
                   const QJsonObject j = job(base(c), f);
                   if (!a["running"].toBool(false) || j["state"] == "running") out.append(j);
               }
               return QJsonValue(out);
           },
           true});
    r.add({"job_log", "What a job's tools have printed, as it grows: the text from a byte offset on, and the offset to ask from next. Without one, the log's last 64 KiB.",
           object({{"job", param("string", "a job, as jobs_list names it: implementation/gcd/run.1")}}, {{"from", param("integer", "the offset the last call returned as next")}}),
           [](Context& c, const QJsonObject& a) {
               const QString id = a["job"].toString();
               const fs::path dir = directory(c, id);
               const std::string log = logOf(id.section('/', 0, 0).toStdString());
               if (log.empty() || fs::exists(dir / "history.json")) throw std::invalid_argument("an ADE run keeps no log of its own: its points do (ade_history_get)");
               std::ifstream f(dir / log, std::ios::binary | std::ios::ate);
               if (!f) return QJsonValue(QJsonObject{{"text", ""}, {"next", 0}});  // it has printed nothing yet
               constexpr qint64 kMost = 1 << 16;
               const qint64 size = f.tellg();
               qint64 from = a.contains("from") ? a["from"].toInteger() : size - kMost;
               if (from > size) from = 0;  // written anew
               from = std::max<qint64>(0, from);
               std::string text(size_t(std::min(size - from, a.contains("from") ? 16 * kMost : kMost)), '\0');
               f.seekg(from);
               f.read(text.data(), std::streamsize(text.size()));
               // whole lines only, unless one line is all there is: a character cut in two would be lost
               if (const size_t end = text.rfind('\n'); end != std::string::npos) text.resize(end + 1);
               if (!a.contains("from") && from > 0) {
                   const size_t start = text.find('\n');
                   if (start != std::string::npos) {
                       text.erase(0, start + 1);
                       from += qint64(start) + 1;
                   }
               }
               return QJsonValue(QJsonObject{{"text", QString::fromUtf8(text)}, {"next", from + qint64(text.size())}});
           },
           true});
}

}  // namespace cmd
