#pragma once
// A background run's record and log, as jobs_list and job_log read them: run.json says its state and stage, the log what it did
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace cmd {

struct RunRecord {
    std::filesystem::path dir;
    std::string logName;
    QJsonObject rec;
    const std::atomic<bool>* cancel = nullptr;

    static double now() { return double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) / 1e3; }
    bool stopped() const { return cancel && *cancel; }
    void write() const {
        std::ofstream(dir / "run.json.tmp") << QJsonDocument(rec).toJson().toStdString();
        std::filesystem::rename(dir / "run.json.tmp", dir / "run.json");
    }
    void say(const std::string& line) const {
        std::ofstream(dir / logName, std::ios::app) << QDateTime::currentDateTime().toString("HH:mm:ss").toStdString() << "  " << line << "\n";
    }
    void stage(const std::string& name) {
        if (stopped()) throw std::runtime_error("stopped");
        rec["stage"] = QString::fromStdString(name);
        write();
        say(name);
    }
    void finish(const std::string& state, const std::string& error = "") {
        rec["state"] = QString::fromStdString(state);
        rec["finished"] = now();
        rec.remove("stage");
        if (!error.empty()) rec["error"] = QString::fromStdString(error);
        write();
        say(error.empty() ? state : state + ": " + error);
    }
};

// A new numbered directory <base>/<prefix>N; another process may take a number too
inline std::pair<std::filesystem::path, int> numberedDirectory(const std::filesystem::path& base, const std::string& prefix) {
    std::filesystem::create_directories(base);
    int n = 0;
    for (const auto& e : std::filesystem::directory_iterator(base)) {
        const std::string name = e.path().filename().string();
        if (name.rfind(prefix, 0) == 0) n = std::max(n, std::atoi(name.c_str() + prefix.size()));
    }
    while (!std::filesystem::create_directory(base / (prefix + std::to_string(++n)))) {}
    return {base / (prefix + std::to_string(n)), n};
}

// work(k) for each k below count, all but two cores' worth at a time; the first exception is thrown once all are done
inline void inParallel(size_t count, const std::function<void(size_t)>& work) {
    std::atomic<size_t> next{0};
    std::vector<std::future<void>> workers;
    for (size_t w = 0; w < std::min(count, size_t(std::max(1, int(std::thread::hardware_concurrency()) - 2))); ++w)
        workers.push_back(std::async(std::launch::async, [&] { for (size_t k; (k = next++) < count;) work(k); }));
    std::exception_ptr failed;
    for (auto& w : workers) try { w.get(); } catch (...) { if (!failed) failed = std::current_exception(); }
    if (failed) std::rethrow_exception(failed);
}

}  // namespace cmd
