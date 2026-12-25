#include "flow/coverage.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace flow {

// Verilator's __024 is an escaped name's $
static std::string plain(const std::string& name) {
    std::string out;
    for (size_t i = 0; i < name.size(); ++i) {
        if (name.compare(i, 3, "__0") == 0 && i + 4 < name.size() && std::isxdigit((unsigned char)name[i + 3]) && std::isxdigit((unsigned char)name[i + 4]))
            out += (char)std::strtol(name.substr(i + 3, 2).c_str(), nullptr, 16), i += 4;
        else out += name[i];
    }
    return out;
}

std::vector<CoverPoint> readCoverage(const std::vector<std::string>& files) {
    std::map<std::tuple<std::string, std::string, int, int, std::string, std::string>, CoverPoint> all;
    for (const auto& path : files) {
        std::ifstream f(path);
        std::string line;
        if (!f || !std::getline(f, line) || line.rfind("# SystemC::Coverage", 0) != 0) throw std::runtime_error(path + " is not Verilator's coverage");
        while (std::getline(f, line)) {  // C '\1key\2value\1key\2value' count
            const size_t end = line.rfind("' ");
            if (line.rfind("C '", 0) != 0 || end == std::string::npos) continue;
            CoverPoint p;
            std::istringstream fields(line.substr(3, end - 3));
            for (std::string one; std::getline(fields, one, '\1');) {
                const size_t eq = one.find('\2');
                if (eq == std::string::npos) continue;
                const std::string key = one.substr(0, eq), value = one.substr(eq + 1);
                if (key == "t") p.kind = value;
                else if (key == "f") p.file = value;
                else if (key == "l") p.line = std::atoi(value.c_str());
                else if (key == "n") p.column = std::atoi(value.c_str());
                else if (key == "o") p.what = plain(value);
                else if (key == "S") p.lines = value;
                else if (key == "page") p.module = plain(value.substr(value.find('/') + 1));
            }
            p.hits = std::atof(line.c_str() + end + 2);
            const auto [at, fresh] = all.try_emplace({p.file, p.kind, p.line, p.column, p.what, p.module}, p);
            if (!fresh) at->second.hits += p.hits;
        }
    }
    std::vector<CoverPoint> out;
    for (auto& [key, p] : all) out.push_back(std::move(p));
    // Verilator does not count a state that only the reset enters: one that a counted change goes to (st::ANY->IDLE[reset]) or leaves was reached
    for (auto& state : out) {
        if (state.kind != "fsm_state" || state.hits > 0) continue;
        const size_t at = state.what.find("::");
        if (at == std::string::npos) continue;
        const std::string machine = state.what.substr(0, at + 2), name = state.what.substr(at + 2);
        for (const auto& arc : out) {
            if (arc.kind != "fsm_arc" || arc.hits <= 0 || arc.file != state.file || arc.what.rfind(machine, 0) != 0) continue;
            const std::string change = arc.what.substr(at + 2, arc.what.find('[', at) - at - 2);  // to its [reset], if it says so
            const size_t to = change.find("->");
            if (to != std::string::npos && (change.substr(0, to) == name || change.substr(to + 2) == name)) state.hits += arc.hits;
        }
    }
    return out;
}

std::vector<CoverMiss> coverMisses(const std::vector<CoverPoint>& points) {
    std::vector<CoverMiss> out;
    struct Signal { std::set<int> rise, fall; bool bits = false; };  // the bits that never did
    std::map<std::tuple<std::string, int, std::string, std::string>, Signal> quiet;
    for (const auto& p : points) {
        if (p.hits > 0) continue;
        const size_t colon = p.what.rfind(':');
        if (p.kind != "toggle" || colon == std::string::npos) {
            const size_t states = p.what.find("::");  // tb.dut.st::RUN, tb.dut.st::RUN->DONE
            if (p.kind == "user" || (p.kind.rfind("fsm", 0) == 0 && states != std::string::npos)) {
                out.push_back({p.kind, p.file, p.module, p.kind == "user" ? p.what + " never happens" : p.what.substr(0, states) + (p.kind == "fsm_arc" ? " never goes " : " is never ") + p.what.substr(states + 2), p.line});
                continue;
            }
            // an if and its else are branches, those of a chain of else ifs lines (Verilator's choice)
            const std::string said = p.kind != "branch" && p.kind != "line" ? p.what : p.what == "if" || p.what == "elsif" ? "the condition is never true" : p.what == "else" ? "the condition is never false" : "never runs";
            out.push_back({p.kind, p.file, p.module, said, p.line});
            continue;
        }
        std::string name = p.what.substr(0, colon);
        int bit = 0;
        const size_t open = name.rfind('[');
        const bool indexed = open != std::string::npos && name.back() == ']';
        if (indexed) bit = std::atoi(name.c_str() + open + 1), name.resize(open);
        Signal& s = quiet[{p.file, p.line, p.module, name}];
        s.bits = s.bits || indexed;
        (p.what.compare(colon, std::string::npos, ":0->1") == 0 ? s.rise : s.fall).insert(bit);
    }
    for (const auto& [key, s] : quiet) {
        const auto& [file, line, module, name] = key;
        std::map<int, std::string> how;  // by bit
        for (const int b : s.rise) how[b] = s.fall.count(b) ? "toggles" : "rises";
        for (const int b : s.fall) how.try_emplace(b, "falls");
        for (auto it = how.begin(); it != how.end();) {
            auto last = it;
            for (auto next = std::next(it); next != how.end() && next->first == last->first + 1 && next->second == it->second; ++next) last = next;
            const std::string range = !s.bits ? "" : "[" + (last == it ? "" : std::to_string(last->first) + ":") + std::to_string(it->first) + "]";
            out.push_back({"toggle", file, module, name + range + " never " + it->second, line});
            it = std::next(last);
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const CoverMiss& a, const CoverMiss& b) { return std::tie(a.file, a.line) < std::tie(b.file, b.line); });
    return out;
}

std::map<int, LineHits> coverLines(const std::vector<CoverPoint>& points, const std::string& file) {
    std::map<int, LineHits> out;
    for (const auto& p : points) {
        if (p.file != file || (p.kind != "line" && p.kind != "branch")) continue;
        std::istringstream ranges(p.lines);
        for (std::string r; std::getline(ranges, r, ',');) {
            const size_t dash = r.find('-');
            const int first = std::atoi(r.c_str()), last = dash == std::string::npos ? first : std::atoi(r.c_str() + dash + 1);
            for (int l = first; l > 0 && l <= last; ++l) {
                const auto [at, fresh] = out.try_emplace(l, LineHits{p.hits, p.hits});
                if (!fresh) at->second.least = std::min(at->second.least, p.hits), at->second.most = std::max(at->second.most, p.hits);
            }
        }
    }
    return out;
}

}  // namespace flow
