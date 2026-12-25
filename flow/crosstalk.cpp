#include "flow/crosstalk.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace flow {

namespace {
// a library's slew is from 20 to 80 % of the supply
constexpr double kSlewPart = 0.6, kFastest = 1e-3, kHoldsLow = 0.4, kHoldsHigh = 0.5;

std::string plain(std::string name) {  // SPEF escapes what is not a letter, digit or _
    name.erase(std::remove(name.begin(), name.end(), '\\'), name.end());
    return name;
}
std::vector<std::string> split(std::string_view line) {
    std::vector<std::string> out;
    for (size_t i = 0; i < line.size();) {
        while (i < line.size() && std::isspace((unsigned char)line[i])) ++i;
        const size_t from = i;
        while (i < line.size() && !std::isspace((unsigned char)line[i])) ++i;
        if (i > from) out.emplace_back(line.substr(from, i - from));
    }
    return out;
}
// every line of text from `at` to `end`
void eachLine(const std::string& text, size_t at, size_t end, const std::function<void(std::string_view, size_t)>& f) {
    while (at < end) {
        size_t next = text.find('\n', at);
        if (next == std::string::npos || next > end) next = end;
        f(std::string_view(text).substr(at, next - at), at);
        at = next + 1;
    }
}
struct Window { double from, to; };
// two windows of one clock meet: some whole number of periods brings them together
bool meet(const Window& a, const Window& b, double period) {
    if (!(period > 0)) return true;
    return std::ceil((a.from - b.to) / period - 1e-9) <= std::floor((a.to - b.from) / period + 1e-9);
}
double ramp(double slew) { return std::max(slew, kFastest) / kSlewPart; }
Window window(const Switching& s, bool rise) {  // from when it starts to when it ends
    const double* t = rise ? s.rise : s.fall;
    const double half = ramp((rise ? s.riseSlew : s.fallSlew)[1]) / 2;
    return {t[0] - half, t[1] + half};
}
const Switching* find(const std::map<std::string, Switching>& at, const std::string& name) {
    const auto it = at.find(name);
    return it == at.end() ? nullptr : &it->second;
}
}  // namespace

double CoupledNet::total() const {
    double c = ground;
    for (const auto& [net, cc] : coupling) c += cc;
    return c;
}

Spef readSpef(const std::string& file) {
    Spef s;
    {
        std::ifstream in(file);
        std::stringstream all;
        all << in.rdbuf();
        s.text = all.str();
    }
    double cap = 0, res = 0;
    std::map<std::string, std::string> names;  // *12 -> its name
    std::map<std::string, int> netOf;          // a net's name, and each pin on it (*12:A, *12), to the net
    bool map = false;
    size_t started = std::string::npos;
    const auto expand = [&](const std::string& word) { const auto it = names.find(word); return it == names.end() ? plain(word) : it->second; };
    eachLine(s.text, 0, s.text.size(), [&](std::string_view line, size_t at) {
        if (line.empty()) return;
        const auto w = split(line);
        if (w.empty()) return;
        if (w[0] == "*C_UNIT" && w.size() == 3) cap = std::stod(w[1]) * (w[2] == "PF" ? 1 : w[2] == "FF" ? 1e-3 : 0);
        else if (w[0] == "*R_UNIT" && w.size() == 3) res = std::stod(w[1]) * (w[2] == "OHM" ? 1 : w[2] == "KOHM" ? 1e3 : 0);
        else if (w[0] == "*NAME_MAP") map = true;
        else if (w[0] == "*D_NET" && w.size() >= 3) {
            map = false;
            started = at;
            s.nets.push_back({expand(w[1]), 0, 0, {}});
            netOf[w[1]] = (int)s.nets.size() - 1;
        } else if (w[0] == "*END" && started != std::string::npos) {
            s.sections.push_back({started, at + line.size()});
            started = std::string::npos;
        } else if ((w[0] == "*I" || w[0] == "*P") && started != std::string::npos && w.size() >= 2) {
            netOf[w[1]] = (int)s.nets.size() - 1;
        } else if (map && w.size() == 2 && w[0][0] == '*') {
            names[w[0]] = plain(w[1]);
        }
    });
    if (!(cap > 0) || !(res > 0)) throw std::runtime_error("the SPEF gives no units it can be read in: " + file);
    if (s.nets.empty() || s.nets.size() != s.sections.size()) throw std::runtime_error("the SPEF has no nets, or one with no end: " + file);
    const auto owner = [&](const std::string& node) {  // a pin is known by its *I or *P; *12:3 is a node of net *12
        if (const auto it = netOf.find(node); it != netOf.end()) return it->second;
        const auto it = netOf.find(node.substr(0, node.rfind(':')));
        return it == netOf.end() ? -1 : it->second;
    };
    for (size_t n = 0; n < s.nets.size(); ++n) {
        CoupledNet& net = s.nets[n];
        char part = 0;
        eachLine(s.text, s.sections[n].first, s.sections[n].second, [&](std::string_view line, size_t) {
            if (line.rfind("*CAP", 0) == 0) part = 'C';
            else if (line.rfind("*RES", 0) == 0) part = 'R';
            else if (line.rfind("*CONN", 0) == 0) part = 0;
            else if (part && !line.empty() && std::isdigit((unsigned char)line[0])) {
                const auto w = split(line);
                if (part == 'R' && w.size() == 4) net.resistance += std::stod(w[3]) * res;
                else if (part == 'C' && w.size() == 3) net.ground += std::stod(w[2]) * cap;
                else if (part == 'C' && w.size() == 4) {
                    const int a = owner(w[1]), b = owner(w[2]), other = a == (int)n ? b : a;
                    const double c = std::stod(w[3]) * cap;
                    if (other < 0) throw std::runtime_error("the SPEF couples " + net.name + " to a node of no net: " + std::string(line));
                    if (c <= 0) return;
                    if (other == (int)n) return;  // to itself: no neighbour
                    const auto have = std::find_if(net.coupling.begin(), net.coupling.end(), [&](const auto& x) { return x.first == other; });
                    if (have == net.coupling.end()) net.coupling.push_back({other, c});
                    else have->second += c;
                } else throw std::runtime_error("the SPEF's line does not read: " + std::string(line));
            }
        });
    }
    return s;
}

void writeSpef(const Spef& s, const std::vector<double>& by, std::ostream& out) {
    out.precision(9);
    size_t done = 0;
    for (size_t n = 0; n < s.nets.size(); ++n) {
        out << s.text.substr(done, s.sections[n].first - done);
        bool caps = false;
        eachLine(s.text, s.sections[n].first, s.sections[n].second, [&](std::string_view line, size_t) {
            if (line.rfind("*D_NET", 0) == 0) {
                const auto w = split(line);
                out << w[0] << " " << w[1] << " " << std::stod(w[2]) * by[n] << "\n";
                return;
            }
            if (!line.empty() && line[0] == '*') caps = line.rfind("*CAP", 0) == 0;
            else if (caps && !line.empty()) {
                const size_t last = line.find_last_of(" \t", line.find_last_not_of(" \t"));
                out << line.substr(0, last + 1) << std::stod(std::string(line.substr(last + 1))) * by[n] << "\n";
                return;
            }
            out << line << "\n";
        });
        done = std::min(s.sections[n].second + 1, s.text.size());
    }
    out << s.text.substr(done);
}

Factors factors(const Spef& s, const std::map<std::string, Switching>& at, double period, bool windows) {
    Factors f{std::vector<double>(s.nets.size(), 1), std::vector<double>(s.nets.size(), 1)};
    for (size_t n = 0; n < s.nets.size(); ++n) {
        const CoupledNet& net = s.nets[n];
        const double total = net.total();
        const Switching* v = find(at, net.name);
        if (!v || !v->switches || !(total > 0)) continue;
        double late = 1, early = 1;
        for (const bool rise : {true, false}) {
            double most = net.ground, least = net.ground;
            const Window mine = window(*v, rise);
            const double* slew = rise ? v->riseSlew : v->fallSlew;
            for (const auto& [other, c] : net.coupling) {
                const Switching* a = find(at, s.nets[other].name);
                // what the neighbour covers while this net gets half way, d = (t/2) / its own ramp, for a neighbour going `up`; 0 when it cannot
                const auto part = [&](bool up, double ownRamp) {
                    if (!a) return 1.0;  // nothing known of it: the worst
                    if (!a->switches) return 0.0;
                    if (windows && !a->anytime && !v->anytime && !meet(mine, window(*a, up), period)) return 0.0;
                    return std::min(1.0, ownRamp / 2 / ramp((up ? a->riseSlew : a->fallSlew)[0]));
                };
                most += c * (1 + 2 * part(!rise, ramp(slew[1])));
                least += c * (1 - 2 * part(rise, ramp(slew[1])));
            }
            late = std::max(late, most / total);
            early = std::min(early, std::max(0.0, least / total));  // ponytail: below 0 it would eat into the pins' capacitance, which is not in the SPEF
        }
        f.late[n] = late;
        f.early[n] = early;
    }
    return f;
}

std::vector<Bump> bumps(const Spef& s, const std::map<std::string, Switching>& at, double period) {
    std::vector<Bump> out;
    for (size_t n = 0; n < s.nets.size(); ++n) {
        const CoupledNet& net = s.nets[n];
        const Switching* v = find(at, net.name);
        if (!v || !(v->low > 0) || !(v->high > 0) || net.coupling.empty()) continue;
        Bump worst{(int)n, 0, {}};
        for (const bool rise : {true, false}) {  // neighbours that rise lift a low net
            const double r = (rise ? kHoldsLow * v->low : kHoldsHigh * v->high) + net.resistance / 2, tau = r * (net.total() + v->pins) * 1e-3;  // ohm pF to ns
            struct One { double peak; Window w; int net; bool anytime; };
            std::vector<One> all;
            for (const auto& [other, c] : net.coupling) {
                const Switching* a = find(at, s.nets[other].name);
                if (a && !a->switches) continue;
                const double t = a ? ramp((rise ? a->riseSlew : a->fallSlew)[0]) : ramp(kFastest);
                all.push_back({r * c * 1e-3 / t * (1 - std::exp(-t / tau)), a ? window(*a, rise) : Window{0, 0}, other, !a || a->anytime});
            }
            // those that can switch together: at the start of some window, every window that holds it
            for (const auto& first : all) {
                double sum = 0;
                std::vector<std::pair<double, int>> from;
                for (const auto& o : all)
                    if (first.anytime || o.anytime || meet({first.w.from, first.w.from}, o.w, period)) sum += o.peak, from.push_back({-o.peak, o.net});
                if (sum <= worst.peak) continue;
                std::sort(from.begin(), from.end());
                worst.peak = sum;
                worst.from.clear();
                for (const auto& x : from) worst.from.push_back(x.second);
            }
        }
        if (worst.peak > 0) out.push_back(std::move(worst));
    }
    std::sort(out.begin(), out.end(), [](const Bump& a, const Bump& b) { return a.peak > b.peak; });
    return out;
}

}  // namespace flow
