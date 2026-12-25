#include "sch/schematic.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <tuple>
#include <numeric>
#include <set>

namespace sch {

oadb::Point transform(const std::string& o, oadb::Point p) {
    auto r90 = [](oadb::Point q) { return oadb::Point{-q.y, q.x}; };
    if (o == "R0") return p;
    if (o == "R90") return r90(p);
    if (o == "R180") return {-p.x, -p.y};
    if (o == "R270") return {p.y, -p.x};
    if (o == "MY") return {-p.x, p.y};
    if (o == "MX") return {p.x, -p.y};
    if (o == "MYR90") return r90({-p.x, p.y});
    if (o == "MXR90") return r90({p.x, -p.y});
    throw oadb::Error("sch: orientation '" + o + "' is not one of R0 R90 R180 R270 MX MY MXR90 MYR90");
}

namespace {

bool onSegment(oadb::Point p, oadb::Point a, oadb::Point b) {
    // collinear and inside the bounding box; exact in integers
    const __int128 cross = (__int128)(b.x - a.x) * (p.y - a.y) - (__int128)(b.y - a.y) * (p.x - a.x);
    return cross == 0 && std::min(a.x, b.x) <= p.x && p.x <= std::max(a.x, b.x) && std::min(a.y, b.y) <= p.y &&
           p.y <= std::max(a.y, b.y);
}

bool onWire(oadb::Point p, const oadb::Wire& w) {
    for (size_t k = 1; k < w.points.size(); ++k)
        if (onSegment(p, w.points[k - 1], w.points[k])) return true;
    return false;
}

std::string at(oadb::Point p) { return "(" + std::to_string(p.x) + ", " + std::to_string(p.y) + ")"; }

struct UnionFind {
    std::vector<int> up;
    explicit UnionFind(int n) : up(n) { std::iota(up.begin(), up.end(), 0); }
    int find(int x) { return up[x] == x ? x : up[x] = find(up[x]); }
    void join(int a, int b) { up[find(a)] = find(b); }
};

}  // namespace

std::vector<std::string> bits(const std::string& name) {
    constexpr size_t kMost = 65536;
    std::vector<std::string> out;
    const auto wrong = [&](const std::string& why) { return oadb::Error("sch: '" + name + "' is no name for a bus: " + why); };
    const auto number = [&](const std::string& t) {
        if (t.empty() || t.size() > 6 || !std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); })) throw wrong("'" + t + "' is no index");
        return std::stoi(t);
    };
    std::vector<std::string> parts{""};  // at its commas
    int depth = 0;
    for (const char c : name) {
        depth += c == '<' ? 1 : c == '>' ? -1 : 0;
        if (depth < 0 || depth > 1) throw wrong("its < and > do not pair");
        if (c == ',' && !depth) parts.push_back("");
        else parts.back() += c;
    }
    if (depth) throw wrong("its < and > do not pair");
    for (std::string p : parts) {
        int times = 1;
        if (p.rfind("<*", 0) == 0) {
            const size_t end = p.find('>');
            times = number(p.substr(2, end - 2));
            p = p.substr(end + 1);
            if (times < 1) throw wrong("a name is repeated once or more");
        }
        if (p.empty() || p[0] == '<') throw wrong("a part of it has no name");
        // d<7:0>, d<7:0:2>, d<3>; in square brackets a range alone, as [ and ] stand in Verilog's own names
        const size_t open = p.find('<') != std::string::npos ? p.find('<') : p.rfind('['), colon = open == std::string::npos ? open : p.find(':', open);
        std::vector<std::string> these;
        const bool square = open != std::string::npos && p[open] == '[';
        if (open == std::string::npos || (square && (p.back() != ']' || colon == std::string::npos))) {
            these = {p};
        } else {
            const std::string base = p.substr(0, open), end(1, p.back());
            if (end != (square ? "]" : ">")) throw wrong("something follows its index");
            std::vector<std::string> index{""};
            for (const char c : p.substr(open + 1, p.size() - open - 2))
                if (c == ':') index.push_back("");
                else index.back() += c;
            if (index.size() > 3) throw wrong("an index is first:last, or first:last:step");
            const int first = number(index[0]), last = index.size() > 1 ? number(index[1]) : first, step = index.size() > 2 ? number(index[2]) : 1;
            if (step < 1) throw wrong("a step is one or more");
            for (int k = first; first <= last ? k <= last : k >= last; k += first <= last ? step : -step) {
                these.push_back(base + p[open] + std::to_string(k) + end);
                if (these.size() > kMost) throw wrong("it is too wide");
            }
        }
        if (out.size() + these.size() * size_t(times) > kMost) throw wrong("it is too wide");
        for (int k = 0; k < times; ++k) out.insert(out.end(), these.begin(), these.end());
    }
    return out;
}

std::vector<oadb::Instance> instances(oadb::Library& lib, const std::string& cell, const std::string& view) {
    std::vector<oadb::Instance> out;
    std::set<std::string> taken;
    for (const auto& i : lib.instances(cell, view))
        for (const auto& n : bits(i.name)) {
            out.push_back(i);
            out.back().name = n;
            if (!taken.insert(n).second) throw oadb::Error("sch: " + cell + "/" + view + " has two instances " + n);
        }
    return out;
}

std::vector<oadb::Pin> pins(oadb::Library& lib, const std::string& cell, const std::string& view) {
    std::vector<oadb::Pin> out;
    for (const auto& p : lib.pins(cell, view))
        for (const auto& n : bits(p.name)) {
            out.push_back(p);
            out.back().name = n;
        }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    for (size_t k = 1; k < out.size(); ++k)
        if (out[k].name == out[k - 1].name) throw oadb::Error("sch: " + cell + "/" + view + " has two pins " + out[k].name);
    return out;
}

Connectivity extract(oadb::Workspace& ws, const std::string& libName, const std::string& cell, const std::string& view) {
    Connectivity c;
    oadb::Library& lib = ws.library(libName);
    if (lib.viewType(cell, view) != "schematic") throw oadb::Error("sch: " + cell + "/" + view + " is not a schematic");
    const auto wires = lib.wires(cell, view);
    const auto labels = lib.labels(cell, view);
    const auto ports = lib.pins(cell, view);
    const auto asBits = [&](const std::string& name) {  // a name nobody can read is an error, and one net
        try {
            return bits(name);
        } catch (const oadb::Error& e) {
            c.errors.push_back(e.what());
            return std::vector<std::string>{name};
        }
    };
    try {
        instances(lib, cell, view), sch::pins(lib, cell, view);  // no two of a name
    } catch (const oadb::Error& e) {
        c.errors.push_back(e.what());
    }

    // Items: the wires, then every pin (each instance's, placed, then the schematic's own)
    struct PinItem { Terminal t; oadb::Point at; std::vector<std::string> of, bits; };  // of: the instances, an array's each
    std::vector<PinItem> pins;
    for (const auto& i : lib.instances(cell, view)) {
        std::vector<oadb::Pin> mp;
        try {
            if (ws.library(i.lib).viewType(i.cell, i.view) != "symbol")
                throw oadb::Error(i.lib + "/" + i.cell + "/" + i.view + " is not a symbol");
            mp = ws.library(i.lib).pins(i.cell, i.view);
        } catch (const oadb::Error& e) {
            c.errors.push_back("instance " + i.name + ": master " + i.lib + "/" + i.cell + "/" + i.view + ": " + e.what());
            continue;
        }
        const std::vector<std::string> of = asBits(i.name);
        for (const auto& p : mp) pins.push_back({{i.name, p.name}, place(i, p.at), of, asBits(p.name)});
    }
    for (const auto& p : ports) pins.push_back({{"", p.name}, p.at, {""}, asBits(p.name)});
    const int W = (int)wires.size(), N = W + (int)pins.size();

    // What touches what
    // ponytail: every end against every wire and pin, O(n^2); a spatial index when schematics reach thousands of wires
    std::vector<std::vector<int>> touches((size_t)N);
    const auto touch = [&](int a, int b) { touches[(size_t)a].push_back(b), touches[(size_t)b].push_back(a); };
    std::vector<std::array<bool, 2>> endUsed(W, {false, false});
    for (int a = 0; a < W; ++a)
        for (int e = 0; e < 2; ++e) {
            const oadb::Point p = e ? wires[a].points.back() : wires[a].points.front();
            for (int b = 0; b < W; ++b)
                if (b != a && onWire(p, wires[b])) { touch(a, b); endUsed[a][e] = true; }  // an end on b: joined
            for (size_t k = 0; k < pins.size(); ++k)
                if (pins[k].at == p) { touch(a, W + (int)k); endUsed[a][e] = true; }
        }
    for (size_t k = 0; k < pins.size(); ++k)
        for (size_t m = k + 1; m < pins.size(); ++m)
            if (pins[k].at == pins[m].at) touch(W + (int)k, W + (int)m);

    // Names: labels on the item they touch; schematic pins by their own name
    std::map<int, std::set<std::string>> names;
    std::vector<bool> labelled(W, false);
    std::vector<std::pair<int64_t, int>> labelItems;  // a label's id and the item it names
    for (const auto& l : labels) {
        int item = -1;
        for (int a = 0; a < W && item < 0; ++a) if (onWire(l.at, wires[a])) item = a;
        for (size_t k = 0; k < pins.size() && item < 0; ++k) if (pins[k].at == l.at) item = W + (int)k;
        if (item < 0) { c.errors.push_back("label " + l.name + " at " + at(l.at) + " is on no wire or pin"); continue; }
        names[item].insert(l.name);
        labelItems.emplace_back(l.id, item);
        if (item < W) labelled[item] = true;
    }
    for (int a = 0; a < W; ++a)  // a labelled stub connects by name: its free end is not dangling
        for (int e = 0; e < 2; ++e)
            if (!endUsed[a][e] && !labelled[a]) c.warnings.push_back("dangling wire end at " + at(e ? wires[a].points.back() : wires[a].points.front()));
    for (size_t k = 0; k < pins.size(); ++k)
        if (pins[k].t.instance.empty()) names[W + (int)k].insert(pins[k].t.pin);

    // Bundles: what is drawn together, from the widest name on. A name with only some of a bus's bits is a tap: it stays apart, and joins by name
    std::map<int, std::set<std::string>> itemBits;
    for (const auto& [item, ns] : names)
        for (const auto& n : ns)
            for (auto& b : asBits(n)) itemBits[item].insert(std::move(b));
    std::vector<int> order;
    for (const auto& [item, bs] : itemBits) order.push_back(item);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return itemBits[a].size() > itemBits[b].size(); });
    for (int item = 0; item < N; ++item) if (!itemBits.count(item)) order.push_back(item);
    std::vector<int> bundle((size_t)N, -1);
    std::vector<std::vector<int>> members;
    for (const int from : order) {
        if (bundle[(size_t)from] >= 0) continue;
        const int g = (int)members.size();
        members.push_back({from});
        bundle[(size_t)from] = g;
        const std::set<std::string> own = itemBits.count(from) ? itemBits[from] : std::set<std::string>{};
        for (size_t k = 0; k < members[(size_t)g].size(); ++k)
            for (const int next : touches[(size_t)members[(size_t)g][k]]) {
                if (bundle[(size_t)next] >= 0) continue;
                if (const auto o = itemBits.find(next); o != itemBits.end() && o->second.size() < own.size() && std::includes(own.begin(), own.end(), o->second.begin(), o->second.end())) continue;
                bundle[(size_t)next] = g;
                members[(size_t)g].push_back(next);
            }
    }

    // Each bundle's wires, as many as its name has, or else its widest pin; the same bit's name anywhere is the same net
    struct Bundle { size_t width = 1; int first = 0; std::set<std::string> names; oadb::Point at{}; bool placed = false; };
    std::vector<Bundle> bundles(members.size());
    std::map<std::string, int> byName;
    int nodes = 0;
    for (size_t g = 0; g < members.size(); ++g) {
        Bundle& b = bundles[g];
        size_t widest = 1;
        for (const int item : members[g]) {
            if (const auto ns = names.find(item); ns != names.end()) b.names.insert(ns->second.begin(), ns->second.end());
            const auto least = [&](oadb::Point p) { if (!b.placed || p < b.at) b.at = p, b.placed = true; };
            if (item < W) for (const auto& p : wires[(size_t)item].points) least(p);
            else least(pins[(size_t)(item - W)].at), widest = std::max(widest, pins[(size_t)(item - W)].of.size() * pins[(size_t)(item - W)].bits.size());
        }
        b.width = b.names.empty() ? widest : 1;
        for (const auto& n : b.names) b.width = std::max(b.width, asBits(n).size());
        b.first = nodes;
        nodes += (int)b.width;
    }
    UnionFind uf(nodes);
    std::map<int, std::set<std::string>> nodeNames;
    for (const Bundle& b : bundles)
        for (const auto& n : b.names) {
            const std::vector<std::string> own = asBits(n);
            if (own.size() != b.width) {
                c.errors.push_back("one wire is named " + *b.names.begin() + " and " + (n == *b.names.begin() ? *b.names.rbegin() : n) + ", which are not of one width (at " + at(b.at) + ")");
                continue;
            }
            for (size_t k = 0; k < own.size(); ++k) {
                nodeNames[b.first + (int)k].insert(own[k]);
                if (const auto [it, fresh] = byName.emplace(own[k], b.first + (int)k); !fresh) uf.join(b.first + (int)k, it->second);
            }
        }

    // Nets, by their least point: a stable order for unnamed ones
    std::map<int, std::set<std::string>> groupNames;
    std::map<int, std::vector<Terminal>> groupTerms;
    std::map<int, std::tuple<oadb::Point, size_t, int>> groupAt;  // a point, then which bit of which bundle
    for (const auto& [node, ns] : nodeNames) groupNames[uf.find(node)].insert(ns.begin(), ns.end());
    for (size_t g = 0; g < bundles.size(); ++g)
        for (size_t k = 0; k < bundles[g].width; ++k) {
            const std::tuple<oadb::Point, size_t, int> here{bundles[g].at, k, (int)g};
            const auto [it, fresh] = groupAt.emplace(uf.find(bundles[g].first + (int)k), here);
            if (!fresh && here < it->second) it->second = here;
        }
    for (size_t k = 0; k < pins.size(); ++k) {
        const PinItem& p = pins[k];
        const Bundle& b = bundles[(size_t)bundle[(size_t)W + k]];
        const size_t each = p.bits.size(), all = p.of.size() * each;
        if (b.width != all && b.width != each) {
            // a name of the wrong width has said so already for the schematic's own pins
            if (!p.t.instance.empty())
                c.errors.push_back("instance " + p.t.instance + " pin " + p.t.pin + " is " + std::to_string(all) + " wide, and its wire" + (b.names.empty() ? "" : " " + *b.names.begin()) + " " + std::to_string(b.width));
            continue;
        }
        for (size_t i = 0; i < p.of.size(); ++i)
            for (size_t j = 0; j < each; ++j) groupTerms[uf.find(b.first + int(b.width == all ? i * each + j : j))].push_back({p.of[i], p.bits[j]});
    }
    std::vector<std::pair<std::tuple<oadb::Point, size_t, int>, int>> unnamed;
    std::map<int, std::string> netName;
    for (const auto& [g, p] : groupAt) {
        const auto ns = groupNames.find(g);
        if (ns == groupNames.end()) { unnamed.push_back({p, g}); continue; }
        if (ns->second.size() > 1) {
            std::string all;
            for (const auto& n : ns->second) all += (all.empty() ? "" : ", ") + n;
            c.errors.push_back("short: one net is named " + all);
        }
        netName[g] = *ns->second.begin();
    }
    std::sort(unnamed.begin(), unnamed.end());
    int serial = 0;
    std::map<int, std::string> bundleName;  // of an unnamed one
    for (const auto& [p, g] : unnamed) {
        const auto& [point, bit, of] = p;
        const size_t width = bundles[(size_t)of].width;
        std::string& n = bundleName[of];
        if (n.empty()) {
            do n = "net" + std::to_string(++serial); while (byName.count(n) || byName.count(n + "<0>"));
        }
        netName[g] = width == 1 ? n : n + "<" + std::to_string(width - 1 - bit) + ">";
    }
    const auto called = [&](int item) {  // a wire's name: its net's, or its bus's as it is written
        const int g = bundle[(size_t)item];
        const Bundle& b = bundles[(size_t)g];
        if (b.width == 1) return netName[uf.find(b.first)];
        return b.names.empty() ? bundleName[g] + "<" + std::to_string(b.width - 1) + ":0>" : *b.names.begin();
    };

    for (const auto& [g, name] : netName) {
        Net net{name, !name.empty() && name.back() == '!', groupTerms[g]};
        std::sort(net.terminals.begin(), net.terminals.end(),
                  [](const Terminal& a, const Terminal& b) { return std::tie(a.instance, a.pin) < std::tie(b.instance, b.pin); });
        const bool named = groupNames.count(g) > 0;
        if (net.terminals.empty() && !named) c.warnings.push_back("wires at " + at(std::get<0>(groupAt[g])) + " connect to nothing");
        if (net.terminals.size() == 1 && !named && !net.terminals[0].instance.empty())
            c.warnings.push_back("instance " + net.terminals[0].instance + " pin " + net.terminals[0].pin + " is not connected");
        for (const auto& t : net.terminals) if (!t.instance.empty()) c.instanceNets[t.instance][t.pin] = name;
        c.nets.push_back(std::move(net));
    }
    std::sort(c.nets.begin(), c.nets.end(), [](const Net& a, const Net& b) { return a.name < b.name; });
    for (int a = 0; a < W; ++a) c.wireNets[wires[a].id] = called(a);
    for (const auto& [id, item] : labelItems) c.labelNets[id] = called(item);

    // the cell's symbol must show the schematic's pins
    for (const auto& v : lib.views(cell)) {
        if (v.type != "symbol") continue;
        std::set<std::pair<std::string, std::string>> sp, cp;
        for (const auto& p : lib.pins(cell, v.name)) for (const auto& n : asBits(p.name)) sp.insert({n, p.direction});
        for (const auto& p : ports) for (const auto& n : asBits(p.name)) cp.insert({n, p.direction});
        if (sp != cp) c.warnings.push_back("the pins of " + cell + "/" + v.name + " differ from the schematic's (name or direction)");
    }
    std::vector<std::string> once;  // an unreadable name is met more than once
    for (auto& e : c.errors) if (std::find(once.begin(), once.end(), e) == once.end()) once.push_back(std::move(e));
    c.errors = std::move(once);
    return c;
}

void generateSymbol(oadb::Library& lib, const std::string& cell, const std::string& from, const std::string& to) {
    if (const std::string t = lib.viewType(cell, from); t != "schematic" && t != "veriloga") throw oadb::Error("sch: " + cell + "/" + from + " is not a schematic or a veriloga view");
    const auto ports = lib.pins(cell, from);
    if (ports.empty()) throw oadb::Error("sch: " + cell + "/" + from + " has no pins to make a symbol from");
    std::vector<oadb::Pin> left, right, top;
    for (const auto& p : ports) (p.direction == "input" ? left : p.direction == "output" ? right : top).push_back(p);
    // ponytail: a fixed 100-unit pitch and width; the symbol editor restyles it
    const int64_t G = 100;
    const int64_t rows = (int64_t)std::max(left.size(), right.size());
    const int64_t width = std::max<int64_t>(4, 2 * (int64_t)top.size() + 2) * G, height = (2 * std::max<int64_t>(rows, 1) + 2) * G;
    lib.change("generate " + cell + "/" + to + " from " + from, [&] {
        lib.createView(cell, to, "symbol");
        lib.addShape(cell, to, {0, "rect", "device", {{0, 0}, {width, height}}, ""});
        auto side = [&](const std::vector<oadb::Pin>& ps, const char* justify, auto pinAt, auto stubEnd, auto textAt) {
            for (size_t k = 0; k < ps.size(); ++k) {
                const oadb::Point p = pinAt((int64_t)k), e = stubEnd((int64_t)k);
                lib.addShape(cell, to, {0, "line", "pin", {p, e}, ""});
                lib.addShape(cell, to, {0, "label", "pin", {textAt((int64_t)k)}, ps[k].name, justify});
                lib.addPin(cell, to, {0, ps[k].name, ps[k].direction, p});
            }
        };
        side(left, "centerLeft", [&](int64_t k) { return oadb::Point{-G, height - (2 * k + 2) * G}; },
             [&](int64_t k) { return oadb::Point{0, height - (2 * k + 2) * G}; },
             [&](int64_t k) { return oadb::Point{G / 4, height - (2 * k + 2) * G}; });
        side(right, "centerRight", [&](int64_t k) { return oadb::Point{width + G, height - (2 * k + 2) * G}; },
             [&](int64_t k) { return oadb::Point{width, height - (2 * k + 2) * G}; },
             [&](int64_t k) { return oadb::Point{width - G / 4, height - (2 * k + 2) * G}; });
        side(top, "upperCenter", [&](int64_t k) { return oadb::Point{(2 * k + 2) * G, height + G}; },
             [&](int64_t k) { return oadb::Point{(2 * k + 2) * G, height}; },
             [&](int64_t k) { return oadb::Point{(2 * k + 2) * G, height - G / 4}; });
        lib.addShape(cell, to, {0, "label", "annotate", {{0, height + 2 * G}}, "[@instanceName]", "lowerLeft"});
        lib.addShape(cell, to, {0, "label", "annotate", {{width / 2, height / 2}}, "[@cellName]", "centerCenter"});
    });
}

}  // namespace sch
