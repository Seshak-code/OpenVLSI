#include "layout/connectivity.h"

#include "layout/flatten.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>

namespace layout {

namespace {

bool touching(const Rect& a, const Rect& b) { return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1; }

Rect boundsOf(const std::vector<oadb::Point>& points) {
    Rect r{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
    for (const auto& p : points) {
        r.x0 = std::min(r.x0, p.x);
        r.y0 = std::min(r.y0, p.y);
        r.x1 = std::max(r.x1, p.x);
        r.y1 = std::max(r.y1, p.y);
    }
    return r;
}

Rect placed(const oadb::LayoutInstance& i, const Rect& r) {
    const Xform t = Xform::of(i);
    Rect out{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
    for (const auto& [px, py] : {std::pair{r.x0, r.y0}, {r.x1, r.y0}, {r.x1, r.y1}, {r.x0, r.y1}}) {
        double x, y;
        t.apply((double)px, (double)py, x, y);
        out.x0 = std::min(out.x0, (int64_t)std::llround(x));
        out.y0 = std::min(out.y0, (int64_t)std::llround(y));
        out.x1 = std::max(out.x1, (int64_t)std::llround(x));
        out.y1 = std::max(out.y1, (int64_t)std::llround(y));
    }
    return out;
}

// A right-angled polygon as rectangles, slab by slab
void rectangles(const std::vector<std::pair<double, double>>& points, const std::function<void(const Rect&)>& put) {
    std::vector<int64_t> ys;
    struct Edge { int64_t x, y0, y1; };
    std::vector<Edge> edges;
    for (size_t k = 0; k < points.size(); ++k) {
        const auto &a = points[k], &b = points[(k + 1) % points.size()];
        const int64_t ax = std::llround(a.first), ay = std::llround(a.second), bx = std::llround(b.first), by = std::llround(b.second);
        ys.push_back(ay);
        if (ax != bx && ay != by) {  // slanted: its bounding box, all of it
            Rect r{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
            for (const auto& p : points)
                r = {std::min<int64_t>(r.x0, std::llround(p.first)), std::min<int64_t>(r.y0, std::llround(p.second)), std::max<int64_t>(r.x1, std::llround(p.first)), std::max<int64_t>(r.y1, std::llround(p.second))};
            return put(r);
        }
        if (ay != by) edges.push_back({ax, std::min(ay, by), std::max(ay, by)});
    }
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    for (size_t k = 0; k + 1 < ys.size(); ++k) {
        std::vector<int64_t> xs;
        for (const Edge& e : edges)
            if (e.y0 <= ys[k] && e.y1 >= ys[k + 1]) xs.push_back(e.x);
        std::sort(xs.begin(), xs.end());
        for (size_t i = 0; i + 1 < xs.size(); i += 2) put({xs[i], ys[k], xs[i + 1], ys[k + 1]});
    }
}

void collect(oadb::Workspace& ws, const Tech& tech, const std::string& lib, const std::string& cell, const std::string& view, const Xform& at, std::vector<Metal>& out, int depth) {
    if (depth > 32) throw std::runtime_error(cell + " is placed 32 levels deep: does it hold itself?");
    oadb::Library& l = ws.library(lib);
    std::map<LayerKey, int> metal, cut;
    for (size_t m = 0; m < tech.metals.size(); ++m) metal[tech.metals[m].layer] = int(m);
    for (size_t v = 0; v < tech.vias.size(); ++v) cut[tech.vias[v].cutLayer] = int(v);
    const auto put = [&](const oadb::LayoutShape& s, const std::vector<std::pair<double, double>>& own) {
        const auto m = metal.find({s.layer, s.datatype}), v = cut.find({s.layer, s.datatype});
        std::vector<std::pair<double, double>> placed;
        for (const auto& [x, y] : own) placed.emplace_back(), at.apply(x, y, placed.back().first, placed.back().second);
        rectangles(placed, [&](const Rect& r) { out.push_back({m == metal.end(), m == metal.end() ? v->second : m->second, r, -1}); });
    };
    for (const auto& s : l.layoutShapes(cell, view)) {
        if (s.kind == "text" || (!metal.count({s.layer, s.datatype}) && !cut.count({s.layer, s.datatype}))) continue;
        if (s.kind == "path") {
            const std::vector<double> quads = pathQuads(s.points, s.width, s.pathType);
            for (size_t k = 0; k + 8 <= quads.size(); k += 8) put(s, {{quads[k], quads[k + 1]}, {quads[k + 2], quads[k + 3]}, {quads[k + 4], quads[k + 5]}, {quads[k + 6], quads[k + 7]}});
            continue;
        }
        std::vector<std::pair<double, double>> own;
        for (const auto& p : s.points) own.emplace_back(double(p.x), double(p.y));
        if (own.size() > 1 && own.front() == own.back()) own.pop_back();
        put(s, own);
    }
    for (const auto& i : l.layoutInstances(cell, view))
        for (int c = 0; c < std::max(1, i.cols); ++c)
            for (int r = 0; r < std::max(1, i.rows); ++r)
                collect(ws, tech, i.lib.empty() ? lib : i.lib, i.cell, i.view.empty() ? "layout" : i.view, Xform::of(i, c, r).then(at), out, depth + 1);
}

}  // namespace

std::vector<Metal> metalOf(oadb::Workspace& ws, const Tech& tech, const std::string& library, const std::string& cell, const std::string& view) {
    std::vector<Metal> out;
    collect(ws, tech, library, cell, view, Xform{}, out, 0);
    return out;
}

std::vector<size_t> joinedMetal(const Tech& tech, const std::vector<Metal>& metal) {
    std::vector<size_t> parent(metal.size()), order(metal.size());
    std::iota(parent.begin(), parent.end(), 0);
    std::iota(order.begin(), order.end(), 0);
    const std::function<size_t(size_t)> root = [&](size_t k) { return parent[k] == k ? k : parent[k] = root(parent[k]); };
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return metal[a].r.x0 < metal[b].r.x0; });
    const auto lands = [&](const Metal& cut, const Metal& m) { return m.index == tech.vias[size_t(cut.index)].lower || m.index == tech.vias[size_t(cut.index)].upper; };
    for (size_t i = 0; i < order.size(); ++i)
        for (size_t j = i + 1; j < order.size() && metal[order[j]].r.x0 <= metal[order[i]].r.x1; ++j) {
            const Metal &a = metal[order[i]], &b = metal[order[j]];
            const bool meets = a.cut == b.cut ? !a.cut && a.index == b.index : a.cut ? lands(a, b) : lands(b, a);
            if (meets && touching(a.r, b.r)) parent[root(order[i])] = root(order[j]);
        }
    std::vector<size_t> out(metal.size());
    for (size_t k = 0; k < out.size(); ++k) out[k] = root(k);
    return out;
}

bool ConnectivityReport::clean() const {
    if (!shorts.empty()) return false;
    return std::all_of(nets.begin(), nets.end(), [](const NetStatus& n) { return n.groups <= 1; });
}

// A layout's pins: labels on a metal's pin rectangles, read rather than recorded, as pins move. All of a net's that has several
static std::vector<NetTerminal> pinsOf(oadb::Library& lib, const Tech& tech, const std::string& cell, const std::string& view) {
    std::vector<NetTerminal> out;
    std::map<int, int> metalOfLayer;
    for (size_t m = 0; m < tech.metals.size(); ++m) metalOfLayer[tech.metals[m].layer.first] = (int)m;
    const std::vector<oadb::LayoutShape> shapes = lib.layoutShapes(cell, view);
    for (const auto& label : shapes) {
        const auto metal = metalOfLayer.find(label.layer);
        if (label.kind != "text" || label.datatype != tech.textDatatype || metal == metalOfLayer.end() || label.points.empty()) continue;
        const oadb::Point at = label.points[0];
        for (const auto& s : shapes) {
            if (s.kind == "text" || s.layer != label.layer || s.datatype != tech.pinDatatype) continue;
            const Rect r = boundsOf(s.points);
            if (at.x >= r.x0 && at.x <= r.x1 && at.y >= r.y0 && at.y <= r.y1) {
                out.push_back({label.text, metal->second, r, true});
                break;
            }
        }
    }
    return out;
}

std::vector<NetTerminal> terminalsOf(oadb::Workspace& ws, const std::string& library, const Tech& tech, const std::string& cell, const std::string& view) {
    oadb::Library& lib = ws.library(library);
    const auto prop = lib.prop(cell, view, "connectivity");
    if (!prop) throw std::runtime_error(cell + "/" + view + " has no connectivity: it was not generated from a schematic (layout_generate)");
    const QJsonObject con = QJsonDocument::fromJson(QByteArray::fromStdString(*prop)).object();
    std::vector<NetTerminal> terminals;
    const QJsonObject instanceNets = con["instances"].toObject();
    for (const auto& i : lib.layoutInstances(cell, view)) {
        const QJsonObject entry = instanceNets[QString::number(i.id)].toObject();
        if (entry.isEmpty()) continue;  // placed by hand: nothing the schematic says about it
        oadb::Library& of = i.lib.empty() ? lib : ws.library(i.lib);
        const std::string master = i.view.empty() ? "layout" : i.view;
        const auto declared = of.prop(i.cell, master, "terminals");  // a generated device's; a cell's own are its pins
        const QJsonObject masterTerminals = QJsonDocument::fromJson(QByteArray::fromStdString(declared.value_or("{}"))).object();
        const std::vector<NetTerminal> pins = declared ? std::vector<NetTerminal>{} : pinsOf(of, tech, i.cell, master);
        const QJsonObject nets = entry["nets"].toObject();
        for (auto it = nets.begin(); it != nets.end(); ++it) {
            const std::string net = it.value().toString().toStdString();
            for (const auto& v : masterTerminals[it.key()].toArray()) {
                const QJsonArray a = v.toArray();
                terminals.push_back({net, a[0].toInt(), placed(i, {(int64_t)a[1].toDouble(), (int64_t)a[2].toDouble(), (int64_t)a[3].toDouble(), (int64_t)a[4].toDouble()})});
            }
            bool found = declared.has_value();
            for (const NetTerminal& p : pins)
                if (p.net == it.key().toStdString()) terminals.push_back({net, p.metal, placed(i, p.r)}), found = true;
            if (!found) throw std::runtime_error("the layout of " + i.cell + " has no pin " + it.key().toStdString() + " (a label on a metal's pin rectangle)");
        }
    }
    for (const NetTerminal& p : pinsOf(lib, tech, cell, view)) terminals.push_back(p);
    return terminals;
}

ConnectivityReport checkConnectivity(oadb::Workspace& ws, const std::string& library, const Tech& tech, const std::string& cell, const std::string& view) {
    const std::vector<NetTerminal> terminals = terminalsOf(ws, library, tech, cell, view);
    // Joined through any metal: the view's own wiring, and what is inside the cells it places
    std::vector<Metal> metal = metalOf(ws, tech, library, cell, view);
    const size_t drawn = metal.size(), nt = terminals.size();
    for (const auto& t : terminals) metal.push_back({false, t.metal, t.r, -1});
    const std::vector<size_t> joined = joinedMetal(tech, metal);
    const auto find = [&](size_t terminal) { return joined[drawn + terminal]; };

    ConnectivityReport out;
    std::map<std::string, std::map<size_t, std::vector<size_t>>> byNet;
    std::map<size_t, std::set<std::string>> netsOfGroup;
    for (size_t k = 0; k < nt; ++k) {
        byNet[terminals[k].net][find(k)].push_back(k);
        netsOfGroup[find(k)].insert(terminals[k].net);
    }
    for (const auto& [group, names] : netsOfGroup) {
        (void)group;
        if (names.size() > 1)
            for (auto a = names.begin(); std::next(a) != names.end(); ++a) out.shorts.push_back({*a, *std::next(a)});
    }
    for (const auto& [name, groups] : byNet) {
        NetStatus st;
        st.name = name;
        st.groups = (int)groups.size();
        const size_t* previous = nullptr;
        for (const auto& [root, members] : groups) {
            (void)root;
            st.terminals += (int)members.size();
            if (previous) {
                const Rect& a = terminals[*previous].r;
                const Rect& b = terminals[members.front()].r;
                st.flightLines.push_back({(a.x0 + a.x1) / 2, (a.y0 + a.y1) / 2, (b.x0 + b.x1) / 2, (b.y0 + b.y1) / 2});
            }
            previous = &members.front();
        }
        out.nets.push_back(std::move(st));
    }
    return out;
}

}  // namespace layout
