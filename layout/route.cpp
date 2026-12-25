// A maze router for cells a person would route by hand. Wires' centres lie on a fine grid over every metal. For the net at hand, each metal has the
// places its wire would come too close to something, and each via the places its cuts or enclosures would; the shortest way from what is
// joined so far to what is not is found by A*, and drawn. Other nets' wires may be crossed at a price that grows each time: those are taken up
// and routed again, until none is crossed. Then what a net's own shapes would break among themselves is mended: slivers between them are filled, and
// a piece of metal below the least area is made longer.
//
// ponytail: rectangles only (a polygon is cut into them), clearances square at corners, and a grid that
// covers the cell: at 50 nm on four metals, 200 by 200 um is 64 million places.
#include "layout/route.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <numeric>
#include <queue>
#include <set>
#include <stdexcept>

namespace layout {

namespace {

using Piece = Metal;

int64_t gap(int64_t a0, int64_t a1, int64_t b0, int64_t b1) { return std::max<int64_t>({0, b0 - a1, a0 - b1}); }
bool touching(const Rect& a, const Rect& b) { return !gap(a.x0, a.x1, b.x0, b.x1) && !gap(a.y0, a.y1, b.y0, b.y1); }

struct Via { Rect lower, upper, around; std::vector<Rect> cuts; };  // about its centre; around: all its cuts
Via viaOf(const Tech& tech, int via, int across) {
    const auto shapes = viaShapes(tech, via, 0, 0, across, across);
    const auto box = [](const oadb::LayoutShape& s) { return Rect{s.points[0].x, s.points[0].y, s.points[2].x, s.points[2].y}; };
    Via out{box(shapes[shapes.size() - 2]), box(shapes.back()), {INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN}, {}};
    for (size_t k = 0; k + 2 < shapes.size(); ++k) {
        const Rect c = box(shapes[k]);
        out.cuts.push_back(c);
        out.around = {std::min(out.around.x0, c.x0), std::min(out.around.y0, c.y0), std::max(out.around.x1, c.x1), std::max(out.around.y1, c.y1)};
    }
    return out;
}
Rect shifted(const Rect& r, int64_t x, int64_t y) { return {r.x0 + x, r.y0 + y, r.x1 + x, r.y1 + y}; }

struct Router {
    Router(const Tech& t, const RouteOptions& o) : tech(t), options(o), unit(wireStep(t)), step(o.step ? o.step : unit) {}
    const Tech& tech;
    const RouteOptions& options;
    const int64_t unit;                     // the lengths here are so many of these
    int64_t step;
    std::vector<Piece> fixed;
    std::vector<std::string> names;
    std::vector<Via> vias;                  // of one cut, by index
    struct Spot { int via; int64_t x, y; };
    std::vector<std::vector<Spot>> spots;   // by net: where its vias are
    std::vector<std::vector<Piece>> runs;   // and its wires as routed, before they were mended
    int metals = 0;
    int64_t x0 = 0, y0 = 0;
    int nx = 0, ny = 0;
    std::vector<std::vector<Piece>> wires;  // by net: what has been drawn for it
    std::vector<double> length;
    std::vector<int> viaCount, history;
    bool settled = false;                   // every net but the one at hand stays
    int partner = -1;                       // the net that is to have the mirror image of the one at hand
    int64_t axis2 = 0;                      // twice the x they mirror about
    std::vector<size_t> needed;             // by net: how many of its groups must be joined; the rest are shields, which may be left out
    std::vector<std::set<size_t>> leftOut;  // by net: those that were
    std::vector<std::vector<std::vector<int>>> groups;  // by net: its terminals as already joined, each group's pieces in fixed
    std::vector<std::vector<std::pair<int, Rect>>> banned;      // by net: a metal, and centres its wires and vias there may not have
    // for the net at hand: 0 free, up to 254 another net's wire (1 more for each time it was moved), kNever
    static constexpr uint8_t kNever = 255;
    std::vector<uint8_t> wireBlock, viaBlock;
    std::vector<int32_t> of;        // place -> the group it is in, or -1
    std::vector<uint8_t> askew;     // place in a group -> how far from the middle of its shape, in the process's grid
    std::vector<float> cost;
    std::vector<int8_t> from;       // the way it was reached: 0 to 3 along x and y, 4 from below, 5 from above
    std::vector<uint32_t> seen;
    uint32_t round = 0;

    size_t place(int m, int x, int y) const { return (size_t(m) * size_t(ny) + size_t(y)) * size_t(nx) + size_t(x); }
    int64_t widthOn(int m) const { return tech.metals[size_t(m)].minWidth; }  // as routed; widen comes after
    // ponytail: whatever the length beside it, which decks ask about
    int64_t space(int m, const Rect& a, const Rect& b) const {
        const TechMetal& metal = tech.metals[size_t(m)];
        const auto wide = [&](const Rect& r) { return metal.wideOver && std::min(r.x1 - r.x0, r.y1 - r.y0) > metal.wideOver; };
        return wide(a) || wide(b) ? std::max(metal.minSpace, metal.wideSpace) : metal.minSpace;
    }
    bool tooClose(const Piece& a, const Piece& b) const {
        if (a.cut != b.cut || a.index != b.index) return false;
        const int64_t s = a.cut ? tech.vias[size_t(a.index)].space : space(a.index, a.r, b.r);
        return gap(a.r.x0, a.r.x1, b.r.x0, b.r.x1) < s && gap(a.r.y0, a.r.y1, b.r.y0, b.r.y1) < s;
    }

    Piece mirrored(Piece p) const { return p.r = {axis2 - p.r.x1, p.r.y0, axis2 - p.r.x0, p.r.y1}, p; }

    // Every place whose centre lies strictly inside a rectangle
    void fill(std::vector<uint8_t>& map, int level, const Rect& r, uint8_t value) const {
        const auto low = [&](int64_t v, int64_t o) { return int((v - o) >= 0 ? (v - o) / step + 1 : 0); };
        const auto high = [&](int64_t v, int64_t o, int n) { return std::min(n - 1, int((v - o) > 0 ? (v - o - 1) / step : -1)); };
        const int ax = low(r.x0, x0), bx = high(r.x1, x0, nx), ay = low(r.y0, y0), by = high(r.y1, y0, ny);
        for (int y = ay; y <= by; ++y)
            for (int x = ax; x <= bx; ++x) {
                uint8_t& at = map[place(level, x, y)];
                at = std::max(at, value);
            }
    }

    void block(int net) {
        std::fill(wireBlock.begin(), wireBlock.end(), 0);
        std::fill(viaBlock.begin(), viaBlock.end(), 0);
        const auto one = [&](const Piece& p, uint8_t value) {
            if (p.cut) {  // cuts keep apart whoever's they are
                if (p.index >= metals - 1) return;
                const Rect& c = vias[size_t(p.index)].around;
                const int64_t s = tech.vias[size_t(p.index)].space;
                fill(viaBlock, p.index, {p.r.x0 - s - c.x1, p.r.y0 - s - c.y1, p.r.x1 + s - c.x0, p.r.y1 + s - c.y0}, value);
                return;
            }
            if (p.net == net || p.index >= metals) return;
            const int64_t half = widthOn(p.index) / 2, s = space(p.index, p.r, {-half, -half, half, half}) + half;
            fill(wireBlock, p.index, {p.r.x0 - s, p.r.y0 - s, p.r.x1 + s, p.r.y1 + s}, value);
            for (const int v : {p.index - 1, p.index}) {  // the via that has this metal above, and the one that has it below
                if (v < 0 || v >= metals - 1) continue;
                const Rect& e = v == p.index ? vias[size_t(v)].lower : vias[size_t(v)].upper;
                const int64_t s2 = space(p.index, p.r, e);
                fill(viaBlock, v, {p.r.x0 - s2 - e.x1, p.r.y0 - s2 - e.y1, p.r.x1 + s2 - e.x0, p.r.y1 + s2 - e.y0}, value);
            }
        };
        for (const Piece& p : fixed) one(p, kNever);
        if (partner >= 0) {  // and what its mirror image must keep clear of, the wire itself on the other side of the axis too
            for (const Piece& p : fixed)
                if (p.net != partner) {
                    Piece other = mirrored(p);
                    other.net = -1;
                    one(other, kNever);
                }
            const int64_t top = y0 + int64_t(ny) * step;
            const auto near = [&](std::vector<uint8_t>& map, int level, int64_t apart) { fill(map, level, {(axis2 - apart) / 2 - 1, y0 - 1, (axis2 + apart) / 2 + 1, top + 1}, kNever); };
            for (int m = 0; m < metals; ++m) near(wireBlock, m, widthOn(m) + tech.metals[size_t(m)].minSpace);
            for (int v = 0; v + 1 < metals; ++v)
                near(viaBlock, v, std::max({vias[size_t(v)].lower.x1 - vias[size_t(v)].lower.x0 + tech.metals[size_t(v)].minSpace, vias[size_t(v)].upper.x1 - vias[size_t(v)].upper.x0 + tech.metals[size_t(v) + 1].minSpace, tech.vias[size_t(v)].cut + tech.vias[size_t(v)].space}));
        }
        for (size_t n = 0; n < wires.size(); ++n)
            for (const Piece& p : wires[n]) one(p, int(n) == net || settled ? kNever : uint8_t(std::min(254, 1 + history[n])));  // (its own cuts)
        for (const auto& [m, r] : banned[size_t(net)]) {
            const Rect about{r.x0 - 1, r.y0 - 1, r.x1 + 1, r.y1 + 1};  // the places on its edge too
            fill(wireBlock, m, about, kNever);
            for (const int v : {m - 1, m})
                if (v >= 0 && v < metals - 1) fill(viaBlock, v, about, kNever);
        }
    }

    // Joins all of a net's groups. False: some of it cannot be reached
    bool join(int net) {
        block(net);
        std::fill(of.begin(), of.end(), -1);
        std::vector<int> parent(groups[size_t(net)].size());
        std::iota(parent.begin(), parent.end(), 0);
        const std::function<int(int)> root = [&](int g) { return parent[size_t(g)] == g ? g : parent[size_t(g)] = root(parent[size_t(g)]); };
        std::vector<std::vector<size_t>> places(parent.size());
        std::vector<Rect> bounds(parent.size(), {INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN});
        const auto grow = [&](Rect& b, int64_t x, int64_t y) { b = {std::min(b.x0, x), std::min(b.y0, y), std::max(b.x1, x), std::max(b.y1, y)}; };
        for (size_t g = 0; g < parent.size(); ++g)
            for (const int k : groups[size_t(net)][g]) {
                const Piece& p = fixed[size_t(k)];
                if (p.cut || p.index >= metals) continue;
                for (int y = int(std::max<int64_t>(0, (p.r.y0 - y0 + step - 1) / step)); y < ny && y0 + y * step <= p.r.y1; ++y)
                    for (int x = int(std::max<int64_t>(0, (p.r.x0 - x0 + step - 1) / step)); x < nx && x0 + x * step <= p.r.x1; ++x) {
                        const size_t at = place(p.index, x, y);
                        if (of[at] >= 0) continue;
                        of[at] = int(g);
                        const auto aside = [&](int64_t c, int64_t a, int64_t b) { return std::abs(2 * c - a - b) / 2; };
                        askew[at] = uint8_t(std::min<int64_t>(255, std::min(aside(x0 + x * step, p.r.x0, p.r.x1), aside(y0 + y * step, p.r.y0, p.r.y1)) / tech.grid));
                        places[g].push_back(at);
                        grow(bounds[g], x0 + x * step, y0 + y * step);
                    }
            }
        leftOut[size_t(net)].clear();
        const size_t must = std::min(parent.size(), needed[size_t(net)]);
        for (size_t g = 0; g < places.size(); ++g) {
            if (!places[g].empty()) continue;
            if (g < must) return false;  // a terminal between the grid's lines
            leftOut[size_t(net)].insert(g), parent[g] = 0;
        }
        const size_t layer = size_t(nx) * size_t(ny);
        const float viaCost = float(16 * unit), crossing = 6;
        for (;;) {
            // from the group nearest nothing in particular: the first, as it has grown
            const int here = root(0);
            Rect aim{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
            bool left = false;
            for (size_t g = 0; g < parent.size(); ++g)
                if (root(int(g)) != here) left = true, grow(aim, bounds[g].x0, bounds[g].y0), grow(aim, bounds[g].x1, bounds[g].y1);
            if (!left) return true;
            if (!++round) std::fill(seen.begin(), seen.end(), 0), round = 1;
            using Entry = std::pair<float, size_t>;
            std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
            const auto ahead = [&](size_t at) {
                const int64_t x = x0 + int64_t(at % layer % size_t(nx)) * step, y = y0 + int64_t(at % layer / size_t(nx)) * step;
                return float(gap(x, x, aim.x0, aim.x1) + gap(y, y, aim.y0, aim.y1));
            };
            for (size_t g = 0; g < parent.size(); ++g)
                if (root(int(g)) == here)
                    for (const size_t at : places[g]) seen[at] = round, cost[at] = float(askew[at]) * float(tech.grid), from[at] = -1, queue.push({cost[at] + ahead(at), at});
            size_t found = SIZE_MAX;
            size_t steps = 0;
            while (!queue.empty()) {
                const auto [estimate, at] = queue.top();
                queue.pop();
                if (estimate > cost[at] + ahead(at) + 0.5f) continue;
                if (of[at] >= 0 && root(of[at]) != here) {
                    found = at;
                    break;
                }
                if (!(++steps & 0xffff) && options.cancel && *options.cancel) throw std::runtime_error("stopped");
                const int m = int(at / layer), y = int(at % layer / size_t(nx)), x = int(at % layer % size_t(nx));
                const auto go = [&](size_t to, float price, int8_t way) {
                    const float c = cost[at] + price + (of[to] >= 0 && root(of[to]) != here ? float(askew[to]) * float(tech.grid) : 0.f);
                    if (seen[to] == round && cost[to] <= c) return;
                    seen[to] = round, cost[to] = c, from[to] = way;
                    queue.push({c + ahead(to), to});
                };
                // along the metal: 2 and 4 run along x, 3 and 5 along y, by habit; the first, among the devices, is the dear one
                if (wireBlock[at] != kNever) {
                    const bool alongX = m % 2 == 1;
                    const float across = float(step) * (m == 0 ? 2.f : alongX ? 1.f : 2.f), up = float(step) * (m == 0 ? 2.f : alongX ? 2.f : 1.f);
                    const auto side = [&](int tx, int ty, float price, int8_t way) {
                        if (tx < 0 || ty < 0 || tx >= nx || ty >= ny) return;
                        const size_t to = place(m, tx, ty);
                        if (wireBlock[to] != kNever) go(to, price * (wireBlock[to] ? crossing * float(wireBlock[to]) : 1.f), way);
                    };
                    side(x + 1, y, across, 0), side(x - 1, y, across, 1), side(x, y + 1, up, 2), side(x, y - 1, up, 3);
                }
                const auto change = [&](int via, int to, int8_t way) {
                    const uint8_t b = viaBlock[place(via, x, y)];
                    if (b != kNever) go(place(to, x, y), viaCost * (b ? 2.f * float(b) + 1.f : 1.f), way);
                };
                if (m + 1 < metals) change(m, m + 1, 4);
                if (m > 0) change(m - 1, m - 1, 5);
            }
            if (found == SIZE_MAX) {
                for (size_t g = 0; g < must; ++g)
                    if (root(int(g)) != here) return false;
                for (size_t g = must; g < parent.size(); ++g)
                    if (root(int(g)) != here) leftOut[size_t(net)].insert(g);
                return true;
            }
            // back along the way, as straight runs and vias
            const int joined = root(of[found]);
            std::vector<size_t> way{found};
            while (from[way.back()] >= 0) {
                const size_t at = way.back();
                switch (from[at]) {
                case 0: way.push_back(at - 1); break;
                case 1: way.push_back(at + 1); break;
                case 2: way.push_back(at - size_t(nx)); break;
                case 3: way.push_back(at + size_t(nx)); break;
                case 4: way.push_back(at - layer); break;
                default: way.push_back(at + layer); break;
                }
            }
            const auto spot = [&](size_t at) { return std::pair{x0 + int64_t(at % layer % size_t(nx)) * step, y0 + int64_t(at % layer / size_t(nx)) * step}; };
            for (size_t k = 0; k + 1 < way.size();) {
                const int m = int(way[k] / layer), next = int(way[k + 1] / layer);
                const auto [ax, ay] = spot(way[k]);
                if (m != next) {
                    const int v = std::min(m, next);
                    const Via& s = vias[size_t(v)];
                    const auto put = [&](bool cut, int index, const Rect& r) { wires[size_t(net)].push_back({cut, index, {ax + r.x0, ay + r.y0, ax + r.x1, ay + r.y1}, net}); };
                    for (const Rect& c : s.cuts) put(true, v, c);
                    put(false, v, s.lower), put(false, v + 1, s.upper);
                    spots[size_t(net)].push_back({v, ax, ay});
                    ++viaCount[size_t(net)];
                    ++k;
                    continue;
                }
                const auto stride = int64_t(way[k + 1]) - int64_t(way[k]);
                size_t end = k + 1;
                while (end + 1 < way.size() && int64_t(way[end + 1]) - int64_t(way[end]) == stride && way[end + 1] / layer == way[end] / layer) ++end;
                const auto [bx, by] = spot(way[end]);
                const int64_t half = widthOn(m) / 2;
                wires[size_t(net)].push_back({false, m, {std::min(ax, bx) - half, std::min(ay, by) - half, std::max(ax, bx) + half, std::max(ay, by) + half}, net});
                runs[size_t(net)].push_back(wires[size_t(net)].back());
                length[size_t(net)] += double(std::abs(ax - bx) + std::abs(ay - by));
                k = end;
            }
            for (const size_t at : way) {
                if (of[at] >= 0) continue;
                of[at] = here, askew[at] = 0;
                places[size_t(here)].push_back(at);
                const auto [x, y] = spot(at);
                grow(bounds[size_t(here)], x, y);
            }
            parent[size_t(joined)] = here;
            block(net);  // its new cuts
        }
    }

    double area(std::vector<Rect> rs) const {  // of their union
        std::vector<int64_t> xs;
        for (const Rect& r : rs) xs.push_back(r.x0), xs.push_back(r.x1);
        std::sort(xs.begin(), xs.end());
        xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
        std::sort(rs.begin(), rs.end(), [](const Rect& a, const Rect& b) { return a.y0 < b.y0; });
        double sum = 0;
        for (size_t k = 0; k + 1 < xs.size(); ++k) {
            int64_t covered = 0, to = INT64_MIN;
            for (const Rect& r : rs)
                if (r.x0 <= xs[k] && r.x1 >= xs[k + 1]) covered += std::max<int64_t>(0, r.y1 - std::max(r.y0, to)), to = std::max(to, r.y1);
            sum += double(covered) * double(xs[k + 1] - xs[k]);
        }
        return sum;
    }

    bool clear(const Piece& p, bool ofWires) const {
        for (const Piece& o : fixed)
            if (o.net != p.net && tooClose(p, o)) return false;
        for (size_t n = 0; ofWires && n < wires.size(); ++n)
            if (int(n) != p.net)
                for (const Piece& o : wires[n])
                    if (tooClose(p, o)) return false;
        return true;
    }

    // A net's wires as wide as asked, and its vias of as many cuts as that fits, wherever there is room beside what is there by now
    void widen(int net, int64_t width) {
        const std::vector<Piece> asRouted = wires[size_t(net)];
        std::vector<Piece> made = runs[size_t(net)];
        const auto fits = [&](const Piece& p) {
            if (!clear(p, true)) return false;
            return !p.cut || std::none_of(made.begin(), made.end(), [&](const Piece& o) { return tooClose(p, o); });
        };
        for (const Piece& run : runs[size_t(net)]) {
            const bool alongX = run.r.x1 - run.r.x0 >= run.r.y1 - run.r.y0;
            const int64_t from = alongX ? run.r.x0 : run.r.y0, to = alongX ? run.r.x1 : run.r.y1, has = widthOn(run.index);
            const int64_t kStretch = 20 * unit;  // each piece of this length by itself
            for (int64_t at = from, end = from; at < to; at = end) {
                end = to - at < 2 * kStretch ? to : at + kStretch;  // what is left over goes with the last: a sliver of its own would be too narrow
                for (int64_t w = width; w > has; w -= 2 * unit) {
                    const int64_t more = (w - has) / 2 / tech.grid * tech.grid;
                    const Piece p{false, run.index, alongX ? Rect{at, run.r.y0 - more, end, run.r.y1 + more} : Rect{run.r.x0 - more, at, run.r.x1 + more, end}, net};
                    if (!fits(p)) continue;
                    made.push_back(p);
                    break;
                }
            }
        }
        for (const Spot& s : spots[size_t(net)]) {
            const TechVia& t = tech.vias[size_t(s.via)];
            for (int across = std::max(1, int((width + t.space) / (t.cut + t.space))); across >= 1; --across) {
                const Via v = viaOf(tech, s.via, across);
                std::vector<Piece> all{{false, t.lower, shifted(v.lower, s.x, s.y), net}, {false, t.upper, shifted(v.upper, s.x, s.y), net}};
                for (const Rect& c : v.cuts) all.push_back({true, s.via, shifted(c, s.x, s.y), net});
                if (across > 1 && !std::all_of(all.begin(), all.end(), fits)) continue;
                made.insert(made.end(), all.begin(), all.end());
                break;
            }
        }
        const auto wasBanned = banned[size_t(net)];
        wires[size_t(net)] = made;
        if (!mend(net)) wires[size_t(net)] = asRouted, banned[size_t(net)] = wasBanned;
    }

    // What the net's own shapes would break among themselves. False: somewhere there is no room to mend it, and it is banned there
    bool mend(int net) {
        for (int round_ = 0; round_ < 6; ++round_) {
            if (!closeGaps(net)) return false;
            const size_t had = wires[size_t(net)].size();
            if (!lengthen(net)) return false;
            if (wires[size_t(net)].size() == had) return true;
        }
        return false;
    }

    bool closeGaps(int net) {
        std::vector<Piece>& own = wires[size_t(net)];
        // Two of its shapes closer than the metal's space, apart or in a notch, or joined by less than a wire's width: one is drawn out along itself until they face
        // each other by that width, and what is between two that do is filled
        std::vector<std::vector<Rect>> on(static_cast<size_t>(metals));  // by metal, its own first
        std::vector<size_t> drawn(on.size(), 0);
        for (const Piece& p : own) if (!p.cut) on[size_t(p.index)].push_back(p.r);
        for (size_t m = 0; m < on.size(); ++m) drawn[m] = on[m].size();
        for (const Piece& p : fixed) if (!p.cut && p.net == net && p.index < metals) on[size_t(p.index)].push_back(p.r);
        for (int m = 0; m < metals; ++m) {
            std::vector<Rect>& all = on[size_t(m)];
            const int64_t w = tech.metals[size_t(m)].minWidth;
            const size_t before = all.size();
            const auto covered = [&](const Rect& f) {
                std::vector<Rect> over;
                for (const Rect& r : all)
                    if (const Rect i{std::max(r.x0, f.x0), std::max(r.y0, f.y0), std::min(r.x1, f.x1), std::min(r.y1, f.y1)}; i.x0 < i.x1 && i.y0 < i.y1) over.push_back(i);
                return !over.empty() && area(over) >= double(f.x1 - f.x0) * double(f.y1 - f.y0);
            };
            const auto room = [&](const Rect& f, bool ofWires) { return clear({false, m, f, net}, ofWires); };
            const auto ban = [&](const Rect& r, const Rect& s) {  // the centres of the drawn one of the two, near the other
                const int64_t half = widthOn(m) / 2;
                Rect c{r.x0 + half, r.y0 + half, r.x1 - half, r.y1 - half};
                c = {std::max(c.x0, s.x0 - w - step), std::max(c.y0, s.y0 - w - step), std::min(c.x1, s.x1 + w + step), std::min(c.y1, s.y1 + w + step)};
                if (c.x0 > c.x1) c.x0 = c.x1 = (r.x0 + r.x1) / 2;
                if (c.y0 > c.y1) c.y0 = c.y1 = (r.y0 + r.y1) / 2;
                banned[size_t(net)].push_back({m, {c.x0 - step / 2, c.y0 - step / 2, c.x1 + step / 2, c.y1 + step / 2}});
            };
            for (size_t a = 0; a < all.size(); ++a) {
                if (a >= drawn[size_t(m)] && a < before) continue;  // two that were there before are not this router's
                for (size_t b = 0; b < all.size(); ++b) {
                    if (b == a || (b < a && a < before)) continue;  // (one added since is held to all)
                    const Rect r = all[a], s = all[b];
                    // how far they overlap each way (below 0: how far apart)
                    const int64_t ox = std::min(r.x1, s.x1) - std::max(r.x0, s.x0), oy = std::min(r.y1, s.y1) - std::max(r.y0, s.y0), least = space(m, r, s);
                    if (-ox >= least || -oy >= least || (ox >= 0 && oy >= 0 && std::hypot(double(ox), double(oy)) >= double(w))) continue;
                    if (ox > 0 || oy > 0) {  // is there metal between them, or around where they meet, by now?
                        const Rect f{std::min(std::max(r.x0, s.x0), std::min(r.x1, s.x1)), std::min(std::max(r.y0, s.y0), std::min(r.y1, s.y1)), std::max(std::max(r.x0, s.x0), std::min(r.x1, s.x1)), std::max(std::max(r.y0, s.y0), std::min(r.y1, s.y1))};
                        if ((ox < 0 || oy < 0) && f.x0 < f.x1 && f.y0 < f.y1 && covered(f) && std::max(ox, oy) >= w) continue;
                    }
                    if (all.size() > before + 200) return ban(a < before ? r : s, a < before ? s : r), false;
                    std::vector<Rect> ways;
                    if (ox >= w || oy >= w) {
                        ways.push_back({std::min(std::max(r.x0, s.x0), std::min(r.x1, s.x1)), std::min(std::max(r.y0, s.y0), std::min(r.y1, s.y1)), std::max(std::max(r.x0, s.x0), std::min(r.x1, s.x1)), std::max(std::max(r.y0, s.y0), std::min(r.y1, s.y1))});
                    } else {
                        const auto outX = [&](const Rect& p, const Rect& to) {  // p's edge nearest `to`, drawn out along x until a wire's width faces it
                            Rect f = p;
                            if (p.y0 + p.y1 < to.y0 + to.y1) f.y0 = std::max(p.y0, p.y1 - w);
                            else f.y1 = std::min(p.y1, p.y0 + w);
                            if (p.x0 + p.x1 < to.x0 + to.x1) f.x1 = std::max(p.x1, to.x0 + w);
                            else f.x0 = std::min(p.x0, to.x1 - w);
                            return f;
                        };
                        const auto turned = [](const Rect& p) { return Rect{p.y0, p.x0, p.y1, p.x1}; };
                        ways = {outX(r, s), outX(s, r), turned(outX(turned(r), turned(s))), turned(outX(turned(s), turned(r)))};
                    }
                    const Rect* best = nullptr;
                    for (const bool ofWires : {true, false})
                        for (const Rect& f : ways)
                            if (!best && (ofWires || !settled) && room(f, ofWires) && !covered(f)) best = &f;
                    if (!best) {
                        if (std::any_of(ways.begin(), ways.end(), covered)) continue;
                        return ban(a < drawn[size_t(m)] ? r : s, a < drawn[size_t(m)] ? s : r), false;
                    }
                    const Rect f = *best;
                    all.push_back(f);
                    own.push_back({false, m, f, net});
                }
            }
        }
        return true;
    }

    // A piece of metal below the least area: longer, one way or another, where there is room
    bool lengthen(int net) {
        std::vector<Piece>& own = wires[size_t(net)];
        bool whole = true;
        for (int m = 0; m < metals; ++m) {
            std::vector<Piece*> all;
            for (Piece& p : own) if (!p.cut && p.index == m) all.push_back(&p);
            const size_t drawn = all.size();
            for (Piece& p : fixed) if (!p.cut && p.index == m && p.net == net) all.push_back(&p);
            std::vector<size_t> parent(all.size());
            std::iota(parent.begin(), parent.end(), 0);
            const std::function<size_t(size_t)> root = [&](size_t k) { return parent[k] == k ? k : parent[k] = root(parent[k]); };
            for (size_t a = 0; a < all.size(); ++a)
                for (size_t b = a + 1; b < all.size(); ++b)
                    if (touching(all[a]->r, all[b]->r)) parent[root(a)] = root(b);
            std::map<size_t, std::vector<size_t>> pieces;
            for (size_t k = 0; k < drawn; ++k) pieces[root(k)].push_back(k);
            std::vector<Piece> more;
            for (const auto& [r, members] : pieces) {
                std::vector<Rect> rs;
                for (size_t k = 0; k < all.size(); ++k) if (root(k) == r) rs.push_back(all[k]->r);
                const double least = double(tech.metals[size_t(m)].minArea), lack = least - area(rs);
                if (lack <= 0) continue;
                const Rect& big = all[*std::max_element(members.begin(), members.end(), [&](size_t a, size_t b) { return area({all[a]->r}) < area({all[b]->r}); })]->r;
                Piece best{false, m, big, net};
                bool done = false;
                for (const bool wires_ : {true, false})
                    for (int64_t beyond = 0; beyond <= 12 * unit && !done; beyond += unit)  // what it covers already does not count
                    for (const bool alongX : {big.x1 - big.x0 >= big.y1 - big.y0, big.x1 - big.x0 < big.y1 - big.y0})
                        for (const double share : {0.5, 0.0, 1.0, 0.25, 0.75}) {
                            if (done) break;
                            const int64_t across = alongX ? big.y1 - big.y0 : big.x1 - big.x0, more_ = (int64_t(lack / double(across)) / tech.grid + 2) * tech.grid + beyond, one = int64_t(double(more_) * share) / tech.grid * tech.grid;
                            Piece p{false, m, big, net};
                            if (alongX) p.r.x0 -= one, p.r.x1 += more_ - one;
                            else p.r.y0 -= one, p.r.y1 += more_ - one;
                            std::vector<Rect> with = rs;
                            with.push_back(p.r);
                            if ((wires_ || !settled) && area(with) >= least && clear(p, wires_)) best = p, done = true;
                        }
                if (done) more.push_back(best);
                else banned[size_t(net)].push_back({m, {(big.x0 + big.x1) / 2 - step / 2, (big.y0 + big.y1) / 2 - step / 2, (big.x0 + big.x1) / 2 + step / 2, (big.y0 + big.y1) / 2 + step / 2}}), whole = false;
            }
            own.insert(own.end(), more.begin(), more.end());
        }
        return whole;
    }
};

}  // namespace

RouteResult route(oadb::Workspace& ws, const std::string& library, const Tech& tech, const std::string& cell, const std::string& view, const RouteOptions& options) {
    Router r(tech, options);
    const std::vector<NetTerminal> terminals = terminalsOf(ws, library, tech, cell, view);
    if (terminals.empty()) throw std::invalid_argument(cell + "/" + view + " has no terminals to join");
    if (options.top < 0 || options.top >= int(tech.metals.size())) throw std::invalid_argument("no such metal to stay below");
    if (r.step < tech.grid || r.step % tech.grid) throw std::invalid_argument("the step is a multiple of the process's grid, " + std::to_string(tech.grid));
    r.fixed = metalOf(ws, tech, library, cell, view);

    // What is joined already, through the cells' own metal, and whose it is
    std::map<std::string, int> numbered;
    int highest = options.top;
    for (const NetTerminal& t : terminals) {
        if (numbered.emplace(t.net, int(r.names.size())).second) r.names.push_back(t.net);
        highest = std::max(highest, t.metal);
    }
    const size_t nets = r.names.size();
    std::vector<Rect> extent(nets, {INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN});
    Rect all{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
    const auto grow = [](Rect& b, const Rect& p) { b = {std::min(b.x0, p.x0), std::min(b.y0, p.y0), std::max(b.x1, p.x1), std::max(b.y1, p.y1)}; };
    const auto regroup = [&](bool pins) {  // each net's terminals as joined by now, with its pins or its devices alone
        const std::vector<size_t> joined = joinedMetal(tech, r.fixed);
        std::map<size_t, int> netOf;              // a joined piece -> its net
        std::vector<std::set<size_t>> own(nets);  // net -> its joined pieces that hold a terminal
        for (const NetTerminal& t : terminals) {
            const int net = numbered.at(t.net);
            bool found = false;
            for (size_t k = 0; k < r.fixed.size(); ++k)
                if (!r.fixed[k].cut && r.fixed[k].index == t.metal && touching(r.fixed[k].r, t.r)) {
                    const auto [at, first] = netOf.emplace(joined[k], net);
                    if (!first && at->second != net) throw std::invalid_argument("nets " + r.names[size_t(at->second)] + " and " + t.net + " are shorted already (layout_connectivity)");
                    if (pins || !t.pin) own[size_t(net)].insert(joined[k]);
                    found = true;
                }
            if (!found) throw std::runtime_error("a terminal of " + t.net + " has no metal under it");
        }
        for (size_t k = 0; k < r.fixed.size(); ++k)
            if (const auto at = netOf.find(joined[k]); at != netOf.end()) r.fixed[k].net = at->second;
        r.groups.assign(nets, {});
        for (size_t n = 0; n < nets; ++n)
            for (const size_t piece : own[n]) {
                r.groups[n].emplace_back();
                for (size_t k = 0; k < r.fixed.size(); ++k)
                    if (joined[k] == piece) r.groups[n].back().push_back(int(k)), grow(extent[n], r.fixed[k].r);
            }
    };
    regroup(true);
    r.wires.resize(nets), r.length.assign(nets, 0), r.viaCount.assign(nets, 0), r.history.assign(nets, 0), r.banned.resize(nets), r.spots.resize(nets), r.runs.resize(nets), r.needed.assign(nets, SIZE_MAX), r.leftOut.resize(nets);
    for (const Piece& p : r.fixed) grow(all, p.r);
    for (const auto& n : options.nets)
        if (!numbered.count(n)) throw std::invalid_argument("the layout has no net " + n);
    for (const auto& [n, w] : options.widths) {
        if (!numbered.count(n)) throw std::invalid_argument("the layout has no net " + n);
        if (w <= 0 || w % (2 * tech.grid)) throw std::invalid_argument("the width of " + n + " is a multiple of " + std::to_string(2 * tech.grid) + " database units");
    }

    r.metals = highest + 1;
    for (int v = 0; v + 1 < r.metals; ++v) r.vias.push_back(viaOf(tech, v, 1));
    const int64_t kAround = 60 * r.unit;
    r.x0 = (all.x0 - kAround) / r.step * r.step, r.y0 = (all.y0 - kAround) / r.step * r.step;
    const int64_t wide = (all.x1 + kAround - r.x0) / r.step + 1, high = (all.y1 + kAround - r.y0) / r.step + 1;
    const double places = double(wide) * double(high) * r.metals;
    constexpr double kMost = 1e8;  // at 16 bytes each, 1.6 GB
    if (places > kMost) throw std::invalid_argument("the cell is too large for this router at a step of " + std::to_string(r.step) + " database units: " + std::to_string(int64_t(places / 1e6)) + " million places (100 at most); give a larger step, or a lower top metal");
    r.nx = int(wide), r.ny = int(high);
    const size_t total = size_t(wide) * size_t(high) * size_t(r.metals);
    r.wireBlock.resize(total), r.viaBlock.resize(total), r.of.resize(total), r.askew.resize(total), r.cost.resize(total), r.from.resize(total), r.seen.assign(total, 0);

    // Two nets whose devices mirror each other's, first of all: one is joined where its image has room too, and the other gets the image
    const auto lift = [&](int n) { r.wires[size_t(n)].clear(), r.spots[size_t(n)].clear(), r.runs[size_t(n)].clear(), r.length[size_t(n)] = 0, r.viaCount[size_t(n)] = 0; };
    std::vector<std::vector<Piece>> kept(nets);
    std::vector<double> keptLength(nets, 0);
    std::vector<int> keptVias(nets, 0), mirrors(nets, -1);
    const QJsonValue axis = QJsonDocument::fromJson(QByteArray::fromStdString(ws.library(library).prop(cell, view, "connectivity").value_or("{}"))).object()["twice_axis"];
    if (axis.isDouble()) {
        r.axis2 = int64_t(axis.toDouble());
        const auto asked = [&](int n) { return options.nets.empty() || std::find(options.nets.begin(), options.nets.end(), r.names[size_t(n)]) != options.nets.end(); };
        const auto near = [&](int64_t a, int64_t b) { return std::abs(a - b) <= 2 * tech.grid; };  // two rows' axes may differ by the grid
        const auto images = [&](int a, int b, bool pins) {
            size_t of[2] = {0, 0};
            for (const NetTerminal& t : terminals) {
                const int n = numbered.at(t.net);
                if ((t.pin && !pins) || (n != a && n != b)) continue;
                ++of[n == b];
                if (std::none_of(terminals.begin(), terminals.end(), [&](const NetTerminal& u) {
                        return (pins || !u.pin) && numbered.at(u.net) == (n == a ? b : a) && u.metal == t.metal && near(u.r.x0, r.axis2 - t.r.x1) && near(u.r.x1, r.axis2 - t.r.x0) && near(u.r.y0, t.r.y0) && near(u.r.y1, t.r.y1);
                    })) return false;
            }
            return of[0] > 0 && of[0] == of[1];
        };
        for (const bool pins : {true, false}) {  // whole, or but for the pins
        regroup(pins);
        for (int a = 0; a < int(nets); ++a)
            for (int b = a + 1; b < int(nets); ++b) {
                if (mirrors[size_t(a)] >= 0 || mirrors[size_t(b)] >= 0 || !asked(a) || !asked(b) || r.groups[size_t(a)].size() < 2 || !images(a, b, pins)) continue;
                r.partner = b;
                for (int t = 0; t < 12 && mirrors[size_t(a)] < 0; ++t) {
                    lift(a);
                    if (!r.join(a)) break;
                    if (!r.mend(a)) continue;  // banned there: another way
                    std::vector<Piece> image;
                    for (const Piece& p : r.wires[size_t(a)]) image.push_back(r.mirrored(p)), image.back().net = b;
                    if (!std::all_of(image.begin(), image.end(), [&](const Piece& p) { return r.clear(p, true); })) break;
                    kept[size_t(a)] = r.wires[size_t(a)], kept[size_t(b)] = image;
                    keptLength[size_t(a)] = keptLength[size_t(b)] = r.length[size_t(a)], keptVias[size_t(a)] = keptVias[size_t(b)] = r.viaCount[size_t(a)];
                    mirrors[size_t(a)] = b, mirrors[size_t(b)] = a;
                }
                r.partner = -1;
                lift(a), r.banned[size_t(a)].clear();
                if (mirrors[size_t(a)] < 0) continue;
                for (const int n : {a, b}) r.fixed.insert(r.fixed.end(), kept[size_t(n)].begin(), kept[size_t(n)].end());
                regroup(pins);
            }
        }
        regroup(true);
    }

    // The quiet ones, early while there is room: each whole, then a wire of its shield's net along either side, which the rest of that net's routing joins to it
    std::vector<double> shielded(nets, 0);
    std::vector<std::vector<Piece>> guards(nets);  // by the shield's net
    std::vector<std::vector<int>> guarded(nets);   // and whose each is
    for (const auto& [quiet, ground] : options.shields) {
        if (!numbered.count(quiet) || !numbered.count(ground)) throw std::invalid_argument("the layout has no net " + (numbered.count(quiet) ? ground : quiet));
        if (quiet == ground) throw std::invalid_argument(quiet + " cannot shield itself");
        const int n = numbered.at(quiet), g = numbered.at(ground);
        bool whole = r.groups[size_t(n)].size() < 2;
        for (int t = 0; t < 12 && !whole; ++t) {
            lift(n);
            if (!r.join(n)) break;
            whole = r.mend(n);
        }
        if (!whole) lift(n);
        r.banned[size_t(n)].clear();
        r.fixed.insert(r.fixed.end(), r.wires[size_t(n)].begin(), r.wires[size_t(n)].end());
        kept[size_t(n)].insert(kept[size_t(n)].end(), r.wires[size_t(n)].begin(), r.wires[size_t(n)].end());
        keptLength[size_t(n)] += r.length[size_t(n)], keptVias[size_t(n)] += r.viaCount[size_t(n)];
        lift(n);
        for (const Piece& p : std::vector<Piece>(kept[size_t(n)])) {
            const bool alongX = p.r.x1 - p.r.x0 >= p.r.y1 - p.r.y0;
            const int64_t from = alongX ? p.r.x0 : p.r.y0, to = alongX ? p.r.x1 : p.r.y1, edge[2] = {alongX ? p.r.y0 : p.r.x0, alongX ? p.r.y1 : p.r.x1};
            if (p.cut || to - from < 20 * r.unit) continue;
            const int64_t w = tech.metals[size_t(p.index)].minWidth, s = r.space(p.index, p.r, p.r);
            for (const bool far : {false, true}) {
                const int64_t a = far ? edge[1] + s : edge[0] - s - w, b = a + w;
                const auto stretch = [&](int64_t x, int64_t y) { return Piece{false, p.index, alongX ? Rect{x, a, y, b} : Rect{a, x, b, y}, g}; };
                for (int64_t at = from; at < to;) {  // as far as there is room, by half microns
                    int64_t end = at;
                    while (end < to && r.clear(stretch(end, std::min(to, end + 10 * r.unit)), false)) end = std::min(to, end + 10 * r.unit);
                    if (end - at >= 20 * r.unit) guards[size_t(g)].push_back(stretch(at, end)), guarded[size_t(g)].push_back(n);
                    at = end == at ? at + 10 * r.unit : end + 10 * r.unit;
                }
            }
        }
    }
    regroup(true);
    for (size_t g = 0; g < nets; ++g) r.needed[g] = r.groups[g].size();
    for (size_t g = 0; g < nets; ++g)
        for (const Piece& p : guards[g]) r.groups[g].push_back({int(r.fixed.size())}), r.fixed.push_back(p), grow(extent[g], p.r);

    // The short ones first
    std::vector<int> waiting;
    for (size_t n = 0; n < nets; ++n)
        if (r.groups[n].size() > 1 && (options.nets.empty() || std::find(options.nets.begin(), options.nets.end(), r.names[n]) != options.nets.end())) waiting.push_back(int(n));
    const std::vector<int> wanted = waiting;
    const auto reach = [&](int n) { return extent[size_t(n)].x1 - extent[size_t(n)].x0 + extent[size_t(n)].y1 - extent[size_t(n)].y0; };
    std::stable_sort(waiting.begin(), waiting.end(), [&](int a, int b) { return reach(a) < reach(b); });
    std::set<int> failed;
    size_t tries = 0;
    while (!waiting.empty()) {
        if (options.cancel && *options.cancel) throw std::runtime_error("stopped");
        const int n = waiting.front();
        waiting.erase(waiting.begin());
        lift(n);
        if (++tries > 40 * wanted.size() || !r.join(n)) {
            lift(n);
            failed.insert(n);
            continue;
        }
        if (!r.mend(n)) {  // another way, clear of where it could not be mended
            lift(n);
            waiting.insert(waiting.begin(), n);
            continue;
        }
        for (const int o : wanted)  // those in its way are taken up
            if (o != n && !r.wires[size_t(o)].empty() && std::any_of(r.wires[size_t(n)].begin(), r.wires[size_t(n)].end(), [&](const Piece& p) { return std::any_of(r.wires[size_t(o)].begin(), r.wires[size_t(o)].end(), [&](const Piece& x) { return r.tooClose(p, x); }); })) {
                lift(o);
                ++r.history[size_t(o)];
                waiting.push_back(o);
            }
    }

    // Those that ran out of tries, or of places they had not been banned from: afresh, round all the others as they now are
    r.settled = true;
    for (const int n : std::vector<int>(failed.begin(), failed.end())) {
        r.banned[size_t(n)].clear();
        for (int t = 0; t < 12; ++t) {
            lift(n);
            if (!r.join(n)) break;
            if (r.mend(n)) {
                failed.erase(n);
                break;
            }
        }
        if (failed.count(n)) lift(n);
    }

    for (const int n : wanted)
        if (const auto w = options.widths.find(r.names[size_t(n)]); w != options.widths.end() && !failed.count(n)) r.widen(n, w->second);

    for (size_t g = 0; g < nets; ++g) {  // what was not reached is not drawn
        std::vector<Piece> reached;
        for (size_t k = 0; k < guards[g].size() && !failed.count(int(g)); ++k) {
            if (r.leftOut[g].count(r.needed[g] + k)) continue;
            reached.push_back(guards[g][k]);
            shielded[size_t(guarded[g][k])] += double(std::max(guards[g][k].r.x1 - guards[g][k].r.x0, guards[g][k].r.y1 - guards[g][k].r.y0));
        }
        guards[g] = reached;
    }

    RouteResult out;
    for (int n = 0; n < int(nets); ++n) {
        if (failed.count(n)) {
            out.failed.push_back(r.names[size_t(n)]);
            continue;
        }
        const bool image = mirrors[size_t(n)] >= 0 && !failed.count(mirrors[size_t(n)]);
        if (kept[size_t(n)].empty() && guards[size_t(n)].empty() && std::find(wanted.begin(), wanted.end(), n) == wanted.end()) continue;
        RoutedNet one{r.names[size_t(n)], (r.length[size_t(n)] + keptLength[size_t(n)]) * tech.metersPerDbu * 1e6, r.viaCount[size_t(n)] + keptVias[size_t(n)], {}, image ? r.names[size_t(mirrors[size_t(n)])] : std::string()};
        one.shielded = shielded[size_t(n)] * tech.metersPerDbu * 1e6;
        std::vector<Piece> pieces = kept[size_t(n)];
        pieces.insert(pieces.end(), guards[size_t(n)].begin(), guards[size_t(n)].end());
        pieces.insert(pieces.end(), r.wires[size_t(n)].begin(), r.wires[size_t(n)].end());
        for (const Piece& p : pieces) one.shapes.push_back(rectShape({p.cut ? tech.vias[size_t(p.index)].cutLayer : tech.metals[size_t(p.index)].layer, 0}, p.r));
        out.nets.push_back(std::move(one));
    }
    // What the grid had no way for, a finer one may: the whole cell again, and the better of the two
    if (!out.failed.empty() && r.step / 2 >= 5 * tech.grid && r.step / 2 % tech.grid == 0 && places * 4 <= kMost) {
        RouteOptions finer = options;
        finer.step = r.step / 2;
        RouteResult again = route(ws, library, tech, cell, view, finer);
        if (again.failed.size() < out.failed.size()) return again;
    }
    return out;
}

}  // namespace layout
