#include "sim/veriloga.h"

#include "flow/subprocess.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>
#include <vector>

namespace sim {

namespace fs = std::filesystem;

namespace {
std::string withoutComments(const std::string& t) {
    std::string out;
    for (size_t i = 0; i < t.size();) {
        if (t.compare(i, 2, "//") == 0) while (i < t.size() && t[i] != '\n') ++i;
        else if (t.compare(i, 2, "/*") == 0) {
            const size_t end = t.find("*/", i + 2);
            out += ' ', i = end == std::string::npos ? t.size() : end + 2;
        } else if (t[i] == '"') {
            const size_t end = t.find('"', i + 1), to = end == std::string::npos ? t.size() : end + 1;
            out += t.substr(i, to - i), i = to;
        } else out += t[i++];
    }
    return out;
}
std::vector<std::string> split(const std::string& t, char at) {
    std::vector<std::string> out;
    std::istringstream in(t);
    for (std::string x; std::getline(in, x, at);) {
        x.erase(0, x.find_first_not_of(" \t\r\n"));
        if (!x.empty()) x.erase(x.find_last_not_of(" \t\r\n") + 1);
        out.push_back(x);
    }
    return out;
}
}  // namespace

VerilogA readVerilogA(const std::string& source) {
    const std::string t = withoutComments(source);
    std::smatch m;
    static const std::regex head("\\bmodule\\s+([A-Za-z_][A-Za-z0-9_$]*)\\s*\\(([^)]*)\\)\\s*;");
    if (!std::regex_search(t, m, head)) throw std::runtime_error("no module with ports: module name(a, b, ...);");
    VerilogA out;
    out.module = m[1];
    const std::string body = std::string(m.suffix()).substr(0, std::string(m.suffix()).find("endmodule"));
    if (std::string(m[2]).find('[') != std::string::npos) throw std::runtime_error("module " + out.module + " has a bus among its ports: give each bit a port of its own");
    static const std::regex way("^(input|output|inout)\\b");
    static const std::map<std::string, std::string> named{{"input", "input"}, {"output", "output"}, {"inout", "inputOutput"}};
    std::string direction;  // of a list with the directions in it: (input electrical a, b, output c)
    for (const auto& item : split(m[2], ',')) {
        std::smatch d;
        if (std::regex_search(item, d, way)) direction = named.at(d[1]);
        const size_t from = item.find_last_of(" \t\r\n");
        const std::string name = from == std::string::npos ? item : item.substr(from + 1);
        if (name.empty()) throw std::runtime_error("module " + out.module + " has an empty port");
        out.ports.push_back({name, direction});
    }
    static const std::regex declared("\\b(input|output|inout)\\s+([^;]*);"), parameter("\\bparameter\\s+(?:(?:real|integer|string)\\s+)?([A-Za-z_][A-Za-z0-9_$]*)\\s*=");
    for (std::sregex_iterator it(body.begin(), body.end(), declared), end; it != end; ++it) {
        if ((*it)[2].str().find('[') != std::string::npos) throw std::runtime_error("module " + out.module + " has a bus among its ports: give each bit a port of its own");
        for (const auto& item : split((*it)[2], ',')) {
            const size_t from = item.find_last_of(" \t\r\n");
            for (auto& p : out.ports) if (p.name == (from == std::string::npos ? item : item.substr(from + 1))) p.direction = named.at((*it)[1]);
        }
    }
    for (const auto& p : out.ports) if (p.direction.empty()) throw std::runtime_error("port " + p.name + " of module " + out.module + " is not declared input, output or inout");
    for (std::sregex_iterator it(body.begin(), body.end(), parameter), end; it != end; ++it) out.parameters.push_back((*it)[1]);
    return out;
}

std::string findOpenVaf() {
    if (const char* given = std::getenv("OPENVAF"); given && *given) return fs::exists(given) ? given : "";
    std::vector<std::string> dirs;
    if (const char* path = std::getenv("PATH")) dirs = split(path, ':');
    if (const char* home = std::getenv("HOME")) dirs.push_back(std::string(home) + "/eda/bin");
    for (const auto& d : dirs)
        for (const char* name : {"openvaf-r", "openvaf"})
            if (std::error_code ec; !d.empty() && fs::is_regular_file(fs::path(d) / name, ec)) return (fs::path(d) / name).string();
    return "";
}

namespace {
// besides: what else the result depends on (the text of what it includes)
std::string compiled(const std::string& source, const std::string& dir, const std::string& module, const std::string& include, const std::string& besides) {
    const std::string compiler = findOpenVaf();
    if (compiler.empty()) throw std::runtime_error("OpenVAF, which compiles Verilog-A, is not here: put openvaf-r on the PATH or in ~/eda/bin, or name it in OPENVAF");
    uint64_t hash = 1469598103934665603u;  // FNV-1a: a name for the text
    for (const unsigned char c : source + "\n" + compiler + besides) hash = (hash ^ c) * 1099511628211u;
    char name[32];
    std::snprintf(name, sizeof name, "_%016llx", (unsigned long long)hash);
    fs::create_directories(dir);
    const fs::path base = fs::canonical(dir) / (module + name), osdi = base.string() + ".osdi";
    if (fs::exists(osdi)) return osdi.string();
    const std::string mine = base.string() + "." + std::to_string(::getpid());  // two at once: each its own, then moved into place
    std::ofstream(mine + ".va") << source;
    std::vector<std::string> args{mine + ".va", "-o", mine + ".osdi"};
    if (!include.empty()) args.insert(args.end(), {"-I", include});
    acutesim::orchestration::Subprocess p(compiler, args);
    p.setWorkingDirectory(dir);
    p.setTimeout(std::chrono::minutes(5));
    const auto r = p.run();
    std::error_code ec;
    fs::rename(mine + ".va", base.string() + ".va", ec);
    if (r.exit_code != 0 || !fs::exists(mine + ".osdi")) {
        std::string said = r.stderr_output + r.stdout_output;
        for (const auto& [was, now] : {std::pair{mine + ".va:", std::string("line ")}, {fs::path(mine + ".va").filename().string(), module}})
            for (size_t at; (at = said.find(was)) != std::string::npos;) said.replace(at, was.size(), now);
        throw std::runtime_error(said.empty() ? "OpenVAF stopped with exit " + std::to_string(r.exit_code) : said.substr(0, 4000));
    }
    fs::rename(mine + ".osdi", osdi);
    return osdi.string();
}
std::string slurp(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + file.string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
}  // namespace

std::string compileVerilogA(const std::string& source, const std::string& dir) {
    if (findOpenVaf().empty()) return compiled(source, dir, "", "", "");  // says so
    return compiled(source, dir, readVerilogA(source).module, "", "");
}

std::string compileVerilogAFile(const std::string& file, const std::string& dir) {
    const fs::path at = fs::absolute(file), folder = at.parent_path();
    std::set<fs::path> beside;  // ponytail: every small file beside it counts as included; a changed one that is not costs one compilation
    for (const auto& e : fs::recursive_directory_iterator(folder))
        if (static const std::set<std::string> kinds{".va", ".vams", ".inc", ".include", ".h", ".vh"}; e.is_regular_file() && kinds.count(e.path().extension().string())) beside.insert(e.path());
    std::string besides;
    for (const auto& f : beside) besides += f.filename().string() + "\n" + slurp(f);
    return compiled(slurp(at), dir, at.stem().string(), folder.string(), besides);
}

}  // namespace sim
