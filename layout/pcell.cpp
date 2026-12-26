#include "layout/pcell.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace layout {

oadb::LayoutShape rectShape(const LayerKey& layer, const Rect& r) {
    oadb::LayoutShape s;
    s.layer = layer.first;
    s.datatype = layer.second;
    s.kind = "polygon";
    s.points = {{r.x0, r.y0}, {r.x1, r.y0}, {r.x1, r.y1}, {r.x0, r.y1}, {r.x0, r.y0}};
    return s;
}

namespace {

// What the kit says of planar devices, or why nothing can be drawn
const DeviceRules& planarOf(const Tech& t) {
    if (!t.planar) throw std::invalid_argument("the kit " + t.kit + " does not say how a planar device is drawn (devices.planar)");
    return *t.planar;
}
const Tie& tieOf(const Tech& t, bool ntap) {
    if (!t.tie[ntap]) throw std::invalid_argument("the kit " + t.kit + " has no tie of the " + (ntap ? "well" : "substrate") + " (devices.ties)");
    return *t.tie[ntap];
}
std::string nm(const Tech& t, int64_t v) {
    std::ostringstream o;
    o << double(v) * t.metersPerDbu * 1e9 << " nm";
    return o.str();
}
std::string offGrid(const Tech& t) { return " must be on the " + nm(t, t.grid) + " grid"; }
// The layers that lie over a box and beyond it
void cover(Generated& g, const std::vector<Cover>& covers, const Rect& box) {
    for (const Cover& c : covers) g.shapes.push_back(rectShape(c.layer, {box.x0 - c.x, box.y0 - c.y, box.x1 + c.x, box.y1 + c.y}));
}

int64_t floorToGrid(int64_t v, int64_t grid) { return (v >= 0 ? v : v - grid + 1) / grid * grid; }
int64_t ceilToGrid(int64_t v, int64_t grid) { return floorToGrid(v + grid - 1, grid); }

}  // namespace

std::vector<oadb::LayoutShape> viaShapes(const Tech& t, int via, int64_t x, int64_t y, int cols, int rows) {
    if (via < 0 || via >= (int)t.vias.size()) throw std::invalid_argument("no such via in " + t.name);
    if (cols < 1 || rows < 1) throw std::invalid_argument("a via needs at least one cut each way");
    const TechVia& v = t.vias[via];
    // Past 3 by 3 cuts, the rows take the array's space (V3.b1 and its kind need it one way only)
    const int64_t rowSpace = cols > 3 && rows > 3 && v.arraySpace ? std::max(v.space, v.arraySpace) : v.space;
    const int64_t w = cols * v.cut + (cols - 1) * v.space, h = rows * v.cut + (rows - 1) * rowSpace;
    const int64_t x0 = floorToGrid(x - w / 2, t.grid), y0 = floorToGrid(y - h / 2, t.grid);
    std::vector<oadb::LayoutShape> out;
    for (int c = 0; c < cols; ++c)
        for (int r = 0; r < rows; ++r) {
            const int64_t cx = x0 + c * (v.cut + v.space), cy = y0 + r * (v.cut + rowSpace);
            out.push_back(rectShape(v.cutLayer, {cx, cy, cx + v.cut, cy + v.cut}));
        }
    // The lower metal's endcaps along x, the upper's along y: as routes usually run on alternating directions. Grown to
    // the metal's minimum width, not its minimum area: a via lands on a wire, and the wire carries the area.
    const auto metal = [&](int m, int64_t ex, int64_t ey) {
        const TechMetal& tm = t.metals[m];
        const int64_t gx = ceilToGrid(std::max<int64_t>(0, tm.minWidth - w - 2 * ex) / 2, t.grid);
        const int64_t gy = ceilToGrid(std::max<int64_t>(0, tm.minWidth - h - 2 * ey) / 2, t.grid);
        out.push_back(rectShape(tm.layer, {x0 - ex - gx, y0 - ey - gy, x0 + w + ex + gx, y0 + h + ey + gy}));
    };
    metal(v.lower, v.endcapLower, v.enclosureLower);
    metal(v.upper, v.enclosureUpper, v.endcapUpper);
    return out;
}

// A gate and its finger, as the process has them
static void checkFinger(const Tech& t, const DeviceRules& f, const DeviceSpec& d, int64_t wf, int64_t l) {
    if (l < d.minL) throw std::invalid_argument("gate length " + nm(t, l) + " is below the process's " + nm(t, d.minL));
    if (wf % t.grid || l % t.grid) throw std::invalid_argument("width per finger and length" + offGrid(t));
    const int64_t least = std::max(d.minW, f.contactSize + 2 * f.activeOverContact);
    if (wf < least) throw std::invalid_argument("a finger of " + nm(t, wf) + " is narrower than its contact and the process allow (" + nm(t, least) + ")");
}

Generated mosCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l, int ng) {
    const DeviceRules& f = planarOf(t);
    if (ng < 1) throw std::invalid_argument("a transistor needs at least one finger");
    if (w % ng) throw std::invalid_argument("width " + nm(t, w) + " does not divide over " + std::to_string(ng) + " fingers");
    const int64_t wf = w / ng;
    checkFinger(t, f, d, wf, l);

    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int64_t pitch = l + 2 * f.contactToGate + f.contactSize;     // one gate and one contact column
    const int64_t firstCont = f.activeOverContact, firstGate = firstCont + f.contactSize + f.contactToGate;
    const int64_t activX1 = firstCont + ng * pitch + f.contactSize + f.activeOverContact;
    add(f.active, {0, 0, activX1, wf});

    // Source and drain columns: contacts up the finger, a Metal1 strip over them, grown downward to its minimum area
    const int rows = (int)std::max<int64_t>(1, (wf - 2 * f.activeOverContact + f.contactSpace) / (f.contactSize + f.contactSpace));
    const int64_t stack = rows * f.contactSize + (rows - 1) * f.contactSpace;
    const int64_t y0 = floorToGrid((wf - stack) / 2, t.grid);
    const int64_t stripWidth = f.contactSize + 2 * f.metalBesideContact;
    const int64_t stripTop = y0 + stack + f.metalOverContact;
    int64_t stripBottom = y0 - f.metalOverContact;
    if ((stripTop - stripBottom) * stripWidth < t.metals[0].minArea) stripBottom = stripTop - ceilToGrid(t.metals[0].minArea / stripWidth + 1, t.grid);

    const int64_t strapTop = std::min(-f.gateBeyondActive, stripBottom - t.metals[0].minSpace);  // the source strap, under the gates' ends and clear of the drains' strips
    const int64_t strapBottom = strapTop - std::max(f.contactSize, t.metals[0].minWidth);
    std::vector<int64_t> columns;
    for (int c = 0; c <= ng; ++c) columns.push_back(firstCont + c * pitch);
    for (size_t c = 0; c < columns.size(); ++c) {
        const int64_t x = columns[c];
        for (int r = 0; r < rows; ++r) {
            const int64_t cy = y0 + r * (f.contactSize + f.contactSpace);
            add(f.contact, {x, cy, x + f.contactSize, cy + f.contactSize});
        }
        const bool source = c % 2 == 0;
        const Rect strip{x - f.metalBesideContact, ng > 1 && source ? strapBottom : stripBottom, x + f.contactSize + f.metalBesideContact, stripTop};
        add(t.metals[0].layer, strip);
        if (ng == 1) g.terminals[source ? "S" : "D"].push_back({0, strip});
    }
    if (ng > 1) {
        const int64_t lastSource = columns[(ng / 2) * 2];
        const Rect strap{columns[0] - f.metalBesideContact, strapBottom, lastSource + f.contactSize + f.metalBesideContact, strapTop};
        add(t.metals[0].layer, strap);
        g.terminals["S"].push_back({0, strap});
        // The drains join on Metal2, over vias at the top of their strips
        const int lastDrain = (ng - 1) / 2 * 2 + 1;
        const TechVia& via = t.vias[0];
        const int64_t viaBottom = stripTop - via.endcapLower - via.cut;
        const int64_t viaX0 = columns[1] + (f.contactSize - via.cut) / 2;
        for (int c = 1; c <= lastDrain; c += 2) {
            const int64_t vx = columns[c] + (f.contactSize - via.cut) / 2;
            add(via.cutLayer, {floorToGrid(vx, t.grid), viaBottom, floorToGrid(vx, t.grid) + via.cut, viaBottom + via.cut});
        }
        Rect m2{floorToGrid(viaX0, t.grid) - via.endcapUpper, viaBottom - via.endcapUpper,
                floorToGrid(columns[lastDrain] + (f.contactSize - via.cut) / 2, t.grid) + via.cut + via.endcapUpper, viaBottom + via.cut + via.endcapUpper};
        const int64_t m2Width = ceilToGrid(t.metals[1].minArea / (m2.y1 - m2.y0) + 1, t.grid);  // M2.d
        if (m2.x1 - m2.x0 < m2Width) {
            const int64_t grow = ceilToGrid((m2Width - (m2.x1 - m2.x0) + 1) / 2, t.grid);
            m2.x0 -= grow;
            m2.x1 += grow;
        }
        add(t.metals[1].layer, m2);
        g.terminals["D"].push_back({1, m2});
    }

    // Gates, with their contacts above the drains' strips by the metal's spacing and off the channel by the gate contact's distance, strapped
    // in the gate's layer
    const int64_t contY = std::max(stripTop + t.metals[0].minSpace + f.metalBesideContact, wf + f.gateContactToActive);
    const int64_t padY0 = contY - f.gateOverContact, padY1 = contY + f.contactSize + f.gateOverContact;
    const int64_t padWidth = f.contactSize + 2 * f.gateOverContact;
    int64_t padLeft = 0, padRight = 0, contLeft = 0, contRight = 0;
    for (int n = 0; n < ng; ++n) {
        const int64_t gx = firstGate + n * pitch;
        add(f.gate, {gx, -f.gateBeyondActive, gx + l, padY0});
        const int64_t cx = floorToGrid(gx + (l - f.contactSize) / 2, t.grid);
        add(f.contact, {cx, contY, cx + f.contactSize, contY + f.contactSize});
        const int64_t px0 = std::min(gx, cx - f.gateOverContact), px1 = std::max(gx + l, cx - f.gateOverContact + padWidth);
        if (n == 0) { padLeft = px0; contLeft = cx; }
        padRight = px1;
        contRight = cx;
    }
    add(f.gate, {padLeft, padY0, padRight, padY1});
    // Wide enough for the minimum area over one contact
    const int64_t metalHeight = f.contactSize + 2 * f.metalBesideContact;
    int64_t mx0 = contLeft - f.metalOverContact, mx1 = contRight + f.contactSize + f.metalOverContact;
    if ((mx1 - mx0) * metalHeight < t.metals[0].minArea) {
        const int64_t more = ceilToGrid((t.metals[0].minArea / metalHeight + 1 - (mx1 - mx0) + 1) / 2, t.grid);
        mx0 -= more;
        mx1 += more;
    }
    const Rect gate{mx0, contY - f.metalBesideContact, mx1, contY + f.contactSize + f.metalBesideContact};
    add(t.metals[0].layer, gate);
    g.terminals["G"].push_back({0, gate});

    cover(g, f.gateContactCovers, {contLeft, contY, contRight + f.contactSize, contY + f.contactSize});
    cover(g, d.covers, {0, 0, activX1, wf});
    return g;
}

// What matched transistors in one diffusion share: the diffusion, a column of contacts and Metal1 at every source and drain, the sources' strap below, a strip of
// field poly past each end, as another gate would etch, and a p-device's implant and well
struct MatchedRow {
    const int64_t pitch, firstGate, width, first;  // from one finger to the next; the first gate's left edge; the diffusion's; the first contacts'
    int64_t stripBottom = 0, stripTop = 0;  // of each column's Metal1
    int64_t column(int c) const { return first + c * pitch; }  // its contacts' left edge: even columns are sources
};
static MatchedRow matchedRow(const Tech& t, Generated& g, const DeviceSpec& d, int64_t wf, int64_t l, int fingers) {
    const DeviceRules& f = planarOf(t);
    checkFinger(t, f, d, wf, l);
    const auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int64_t pitch = l + 2 * f.contactToGate + f.contactSize;
    MatchedRow m{pitch, f.activeOverContact + f.contactSize + f.contactToGate, f.activeOverContact + fingers * pitch + f.contactSize + f.activeOverContact, f.activeOverContact};
    const int rows = (int)std::max<int64_t>(1, (wf - 2 * f.activeOverContact + f.contactSpace) / (f.contactSize + f.contactSpace));
    const int64_t stack = rows * f.contactSize + (rows - 1) * f.contactSpace, y0 = floorToGrid((wf - stack) / 2, t.grid), stripBottom = y0 - f.metalOverContact;
    m.stripBottom = stripBottom, m.stripTop = stripBottom + stack + 2 * f.metalOverContact;
    add(f.active, {0, 0, m.width, wf});
    const int64_t strapTop = std::min(-f.gateBeyondActive, stripBottom - t.metals[0].minSpace);
    // tall enough that a second row, upside down on the same strap, has its gates apart from these
    const int64_t strapBottom = std::min(strapTop - std::max(f.contactSize + 2 * f.metalBesideContact, t.metals[0].minWidth), -2 * f.gateBeyondActive - f.gateSpace - strapTop);
    for (int c = 0; c <= fingers; ++c) {
        for (int r = 0; r < rows; ++r) add(f.contact, {m.column(c), y0 + r * (f.contactSize + f.contactSpace), m.column(c) + f.contactSize, y0 + r * (f.contactSize + f.contactSpace) + f.contactSize});
        add(t.metals[0].layer, {m.column(c) - f.metalBesideContact, c % 2 ? stripBottom : strapBottom, m.column(c) + f.contactSize + f.metalBesideContact, m.stripTop});
    }
    const Rect strap{m.column(0) - f.metalBesideContact, strapBottom, m.column(fingers) + f.contactSize + f.metalBesideContact, strapTop};
    add(t.metals[0].layer, strap);
    g.terminals["S"].push_back({0, strap});
    const int64_t stripHeight = std::max(wf + 2 * f.gateBeyondActive, ceilToGrid(int64_t(f.gateArea) / l + 1, t.grid));
    for (const int64_t x : {-f.gateToActive - l, m.width + f.gateToActive}) add(f.gate, {x, wf + f.gateBeyondActive - stripHeight, x + l, wf + f.gateBeyondActive});
    cover(g, d.covers, {0, 0, m.width, wf});
    return m;
}

// A row of a matched pair, its units (two gates about a drain) belonging to one transistor or the other: everything but the Metal2 rails, whose vias are here
struct PairRow {
    int64_t railX0, railX1;                 // the rails' ends: the same for all four
    int64_t drain[2], gate[2];              // their vias' lower edges, by transistor
    int64_t strapMiddle;                    // of the sources' Metal1
};
static PairRow pairRow(const Tech& t, Generated& g, const DeviceSpec& d, int64_t wf, int64_t l, const std::vector<int>& units, bool traded) {
    const TechVia& via = t.vias[0];
    const TechMetal& m2 = t.metals[1];
    const int64_t rail = via.cut + 2 * via.endcapUpper, railPitch = rail + std::max(m2.minSpace, via.space);
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const DeviceRules& f = planarOf(t);
    const MatchedRow row = matchedRow(t, g, d, wf, l, 2 * (int)units.size());
    const Rect strap = g.terminals["S"].back().second;
    const int64_t pitch = row.pitch, stripTop = row.stripTop;
    if (stripTop - row.stripBottom < railPitch + via.cut + 2 * via.endcapLower)  // both drains' vias on one strip
        throw std::invalid_argument("a finger of " + nm(t, wf) + " is too narrow for a matched pair's two drain rails over it: use fewer, wider fingers");

    // A unit: two gates about a drain, joined in poly above it, one contact; its Metal1 rises to its own gate's rail
    const int64_t contY = std::max(stripTop + t.metals[0].minSpace + f.metalOverContact, wf + f.gateContactToActive);
    const int64_t upper = stripTop - via.endcapLower - via.cut, nearer = std::max(contY + f.contactSize + f.metalOverContact, upper + railPitch);
    PairRow out{0, 0, {}, {}, (strap.y0 + strap.y1) / 2};
    for (int b = 0; b < 2; ++b) {
        const int slot = traded ? !b : b;
        out.drain[b] = upper - slot * railPitch, out.gate[b] = nearer + slot * railPitch;
    }
    int64_t first = INT64_MAX, last = 0;
    for (int unit = 0; unit < (int)units.size(); ++unit) {
        const int b = units[(size_t)unit];
        const int64_t x = row.column(2 * unit + 1), gate = row.firstGate + 2 * unit * pitch, vx = x + floorToGrid((f.contactSize - via.cut) / 2, t.grid);
        for (int n = 0; n < 2; ++n) add(f.gate, {gate + n * pitch, -f.gateBeyondActive, gate + n * pitch + l, contY - f.gateOverContact});
        add(f.gate, {gate, contY - f.gateOverContact, gate + pitch + l, contY + f.contactSize + f.gateOverContact});
        add(f.contact, {x, contY, x + f.contactSize, contY + f.contactSize});
        cover(g, f.gateContactCovers, {x, contY, x + f.contactSize, contY + f.contactSize});
        add(t.metals[0].layer, {x - f.metalBesideContact, contY - f.metalOverContact, x + f.contactSize + f.metalBesideContact, out.gate[b] + via.cut + via.endcapLower});
        add(via.cutLayer, {vx, out.gate[b], vx + via.cut, out.gate[b] + via.cut});
        add(via.cutLayer, {vx, out.drain[b], vx + via.cut, out.drain[b] + via.cut});
        first = std::min(first, vx), last = std::max(last, vx + via.cut);
    }
    out.railX0 = first - via.endcapUpper, out.railX1 = last + via.endcapUpper;
    return out;
}

Generated mosPairCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l, int ng, int rows) {
    const DeviceRules& f = planarOf(t);
    if (rows == 2 && t.metals.size() < 3) throw std::invalid_argument("a matched pair in two rows joins them on a third metal, and " + t.name + " has two");
    if (rows != 1 && rows != 2) throw std::invalid_argument("a matched pair lies in one row or two");
    if (ng < 4 || ng % 4) throw std::invalid_argument("a matched pair needs fingers in fours (ng 4, 8, ...), to lie A B B A about one centre; ng is " + std::to_string(ng));
    if (rows == 2 && ng != 4 && ng % 8) throw std::invalid_argument("a matched pair in two rows needs 4 fingers each, crossed over, or eights (ng 8, 16, ...); ng is " + std::to_string(ng));
    if (w % ng) throw std::invalid_argument("width " + nm(t, w) + " does not divide over " + std::to_string(ng) + " fingers");
    const int64_t wf = w / ng;
    const TechVia& via = t.vias[0];
    const TechMetal& m2 = t.metals[1];
    std::vector<int> units;  // A B B A; in two rows of one unit each, A B
    for (int u = 0; u < ng / rows; ++u) units.push_back(u % 4 == 1 || u % 4 == 2);
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const auto drawRail = [&](const std::string& name, int64_t x0, int64_t x1, int64_t y) {  // y: its vias' lower edge
        const Rect r{x0, y - via.endcapUpper, x1, y + via.cut + via.endcapUpper};
        add(m2.layer, r);
        g.terminals[name].push_back({1, r});
    };
    const PairRow up = pairRow(t, g, d, wf, l, units, false);
    // the four rails are of one length, so each net's load is the other's
    if (rows == 1) {
        for (int b = 0; b < 2; ++b) drawRail(b ? "DB" : "DA", up.railX0, up.railX1, up.drain[b]), drawRail(b ? "GB" : "GA", up.railX0, up.railX1, up.gate[b]);
        return g;
    }
    // The other row, B A A B, upside down below, on the same sources' strap. Its two transistors' rails trade places, so the straps joining the rows are as long for one as for the other
    for (int& b : units) b = !b;
    Generated low;
    const PairRow down = pairRow(t, low, d, wf, l, units, true);
    const int64_t twice = 2 * up.strapMiddle;
    for (oadb::LayoutShape s : low.shapes) {
        for (auto& p : s.points) p.y = twice - p.y;
        g.shapes.push_back(std::move(s));
    }
    // the two rows' implant and well as one
    const int64_t right = 2 * (int64_t)units.size() * (l + 2 * f.contactToGate + f.contactSize) + 2 * f.activeOverContact + f.contactSize;
    for (const Cover& c : d.covers) add(c.layer, {-c.x, twice, right + c.x, 0});
    // A strap a net on Metal3, two on either side: GA and DA left, GB and DB right
    const TechVia& via2 = t.vias[1];
    const TechMetal& m3 = t.metals[2];
    const int64_t wide = std::max(m3.minWidth, via2.cut + 2 * via2.enclosureUpper), next = wide + std::max(m3.minSpace, via2.space), inset = floorToGrid((wide - via2.cut) / 2, t.grid), past = std::max<int64_t>(0, via2.endcapLower - inset);
    const int64_t x0 = up.railX0 - next - wide - past, x1 = up.railX1 + next + wide + past;
    for (int b = 0; b < 2; ++b)
        for (const bool gate : {false, true}) {
            const std::string name = std::string(gate ? "G" : "D") + (b ? "B" : "A");
            const int64_t top = gate ? up.gate[b] : up.drain[b], bottom = twice - (gate ? down.gate[b] : down.drain[b]) - via.cut;
            drawRail(name, x0, x1, top);
            drawRail(name, x0, x1, bottom);
            const int64_t out = gate ? 0 : next, x = b ? up.railX1 + out : up.railX0 - wide - out;
            const Rect strap{x, bottom - via2.endcapUpper, x + wide, top + via2.cut + via2.endcapUpper};
            add(m3.layer, strap);
            g.terminals[name].push_back({2, strap});
            for (const int64_t y : {top, bottom}) add(via2.cutLayer, {x + inset, y, x + inset + via2.cut, y + via2.cut});
        }
    // up, to stand on the line that other transistors' sources' straps do
    const int64_t rise = g.terminals["S"].back().second.y0 - extentOf(g).y0;
    for (auto& s : g.shapes) for (auto& p : s.points) p.y += rise;
    for (auto& [name, on] : g.terminals) for (auto& [metal, r] : on) r.y0 += rise, r.y1 += rise;
    return g;
}

std::vector<int> commonCentroid(const std::vector<int>& count) {
    int middle = -1;
    std::vector<std::pair<double, int>> half;  // where in the half, and whose
    for (int d = 0; d < (int)count.size(); ++d) {
        if (count[(size_t)d] < 1) throw std::invalid_argument("every device needs a unit");
        if (count[(size_t)d] % 2) {
            if (middle >= 0) throw std::invalid_argument("two devices have an odd number of units, and only one can hold the middle: give each twice the fingers");
            middle = d;
        }
        const int n = count[(size_t)d] / 2;
        for (int k = 0; k < n; ++k) half.push_back({(k + 0.5) / n, d});
    }
    std::stable_sort(half.begin(), half.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<int> out;
    for (const auto& [at, d] : half) out.push_back(d);
    if (middle >= 0) out.push_back(middle);
    for (size_t k = half.size(); k-- > 0;) out.push_back(half[k].second);
    return out;
}

Generated mosMirrorCell(const Tech& t, const DeviceSpec& d, int64_t wf, int64_t l, const std::vector<int>& ng) {
    const DeviceRules& f = planarOf(t);
    if (ng.size() < 2) throw std::invalid_argument("a mirror is two transistors or more");
    std::vector<int> units;
    for (const int n : ng) {
        if (n < 2 || n % 2) throw std::invalid_argument("a mirror's transistors need an even number of fingers, for each pair of them to share a drain; one has " + std::to_string(n));
        units.push_back(n / 2);
    }
    const std::vector<int> order = commonCentroid(units);
    const TechVia& via = t.vias[0];
    const TechMetal& m2 = t.metals[1];
    const int64_t railPitch = via.cut + 2 * via.endcapUpper + std::max(m2.minSpace, via.space);
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int fingers = 2 * (int)order.size();
    const MatchedRow row = matchedRow(t, g, d, wf, l, fingers);
    // The gates on one bar of poly above the diffusion, contacted over the sources inside, so the drains' Metal1 passes between
    const int64_t contY = std::max(row.stripTop + t.metals[0].minSpace + f.metalOverContact, wf + f.gateContactToActive), gateVia = contY + f.contactSize + f.metalOverContact;
    for (int n = 0; n < fingers; ++n) add(f.gate, {row.firstGate + n * row.pitch, -f.gateBeyondActive, row.firstGate + n * row.pitch + l, contY - f.gateOverContact});
    add(f.gate, {row.firstGate, contY - f.gateOverContact, row.firstGate + (fingers - 1) * row.pitch + l, contY + f.contactSize + f.gateOverContact});
    const int64_t shift = floorToGrid((f.contactSize - via.cut) / 2, t.grid);
    const Rect across{row.column(1) + shift - via.endcapUpper, 0, row.column(fingers - 1) + shift + via.cut + via.endcapUpper, 0};  // the rails, all of one length
    const auto railAt = [&](const std::string& name, int64_t y) {
        const Rect r{across.x0, y - via.endcapUpper, across.x1, y + via.cut + via.endcapUpper};
        add(m2.layer, r);
        g.terminals[name].push_back({1, r});
    };
    const auto riser = [&](int c, int64_t from, int64_t to) {  // a column's Metal1 up to a rail's via
        add(t.metals[0].layer, {row.column(c) - f.metalBesideContact, from, row.column(c) + f.contactSize + f.metalBesideContact, to + via.cut + via.endcapLower});
        add(via.cutLayer, {row.column(c) + shift, to, row.column(c) + shift + via.cut, to + via.cut});
    };
    for (int c = 2; c < fingers; c += 2) {
        add(f.contact, {row.column(c), contY, row.column(c) + f.contactSize, contY + f.contactSize});
        cover(g, f.gateContactCovers, {row.column(c), contY, row.column(c) + f.contactSize, contY + f.contactSize});
        riser(c, contY - f.metalOverContact, gateVia);
    }
    railAt("G", gateVia);
    for (size_t u = 0; u < order.size(); ++u) riser(2 * (int)u + 1, row.stripTop, gateVia + (order[u] + 1) * railPitch);
    for (size_t n = 0; n < ng.size(); ++n) railAt("D" + std::to_string(n + 1), gateVia + ((int64_t)n + 1) * railPitch);
    return g;
}

static void checkSize(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l) {
    if (w < d.minW) throw std::invalid_argument("width " + nm(t, w) + " is below the process's " + nm(t, d.minW) + " for " + d.name);
    if (l < d.minL) throw std::invalid_argument("length " + nm(t, l) + " is below the process's " + nm(t, d.minL) + " for " + d.name);
    if (w % t.grid || l % t.grid) throw std::invalid_argument("width and length" + offGrid(t));
}

Generated resCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l) {
    const DeviceRules& f = planarOf(t);
    checkSize(t, d, w, l);
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    // The body from y = 0 to l; a head at each end, long enough for its contacts past what marks the body
    const int64_t gap = d.contactGap, head = gap + f.contactSize + f.gateOverContact;
    add(d.strip, {0, -head, w, l + head});
    cover(g, d.body, {0, 0, w, l});
    cover(g, d.covers, {0, -head, w, l + head});

    const int cols = (int)std::max<int64_t>(1, (w - 2 * f.gateOverContact + f.contactSpace) / (f.contactSize + f.contactSpace));
    const int64_t row = cols * f.contactSize + (cols - 1) * f.contactSpace;
    const int64_t x0 = floorToGrid((w - row) / 2, t.grid);
    for (const bool top : {false, true}) {
        const int64_t cy = top ? l + gap : -gap - f.contactSize;
        for (int c = 0; c < cols; ++c) add(f.contact, {x0 + c * (f.contactSize + f.contactSpace), cy, x0 + c * (f.contactSize + f.contactSpace) + f.contactSize, cy + f.contactSize});
        cover(g, f.gateContactCovers, {x0, cy, x0 + row, cy + f.contactSize});
        Rect metal{x0 - f.metalOverContact, cy - f.metalBesideContact, x0 + row + f.metalOverContact, cy + f.contactSize + f.metalBesideContact};
        // Its minimum area, grown away from the body
        const int64_t height = ceilToGrid(t.metals[0].minArea / (metal.x1 - metal.x0) + 1, t.grid);
        if (metal.y1 - metal.y0 < height) (top ? metal.y1 : metal.y0) = top ? metal.y0 + height : metal.y1 - height;
        add(t.metals[0].layer, metal);
        g.terminals[top ? "PLUS" : "MINUS"].push_back({0, metal});
    }
    return g;
}

Generated capCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l) {
    checkSize(t, d, w, l);
    if (d.maxArea > 0 && (double)w * (double)l > d.maxArea) throw std::invalid_argument("a " + d.name + " is at most " + std::to_string((int64_t)std::llround(d.maxArea * t.metersPerDbu * t.metersPerDbu * 1e12)) + " um2");
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const Rect top{0, 0, w, l}, bottom{-d.bottomOverPlate, -d.bottomOverPlate, w + d.bottomOverPlate, l + d.bottomOverPlate};
    add(d.plate, top);
    add(t.metals[(size_t)d.top].layer, top);
    add(t.metals[(size_t)d.bottom].layer, bottom);
    // As many cuts as fit inside the plate, centred
    const int64_t pitch = d.cutSize + d.cutSpace;
    const auto count = [&](int64_t span) { return (int)std::max<int64_t>(1, (span - 2 * d.plateOverCut + d.cutSpace) / pitch); };
    const int cols = count(w), rows = count(l);
    const int64_t x0 = floorToGrid((w - (cols * pitch - d.cutSpace)) / 2, t.grid), y0 = floorToGrid((l - (rows * pitch - d.cutSpace)) / 2, t.grid);
    for (int c = 0; c < cols; ++c)
        for (int r = 0; r < rows; ++r) add(d.cut, {x0 + c * pitch, y0 + r * pitch, x0 + c * pitch + d.cutSize, y0 + r * pitch + d.cutSize});
    g.terminals["PLUS"].push_back({d.top, top});
    g.terminals["MINUS"].push_back({d.bottom, bottom});
    return g;
}

Generated tapCell(const Tech& t, bool ntap) {
    const DeviceRules& f = planarOf(t);
    const Tie& tie = tieOf(t, ntap);
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int64_t width = f.contactSize + 2 * f.activeOverContact, cy = floorToGrid((tie.height - f.contactSize) / 2, t.grid);
    add(tie.active, {0, 0, width, tie.height});
    add(f.contact, {f.activeOverContact, cy, f.activeOverContact + f.contactSize, cy + f.contactSize});
    // Metal enough for its minimum area
    const int64_t across = f.contactSize + 2 * f.metalBesideContact, lack = (t.metals[0].minArea + across - 1) / across - f.contactSize;
    const int64_t beyond = std::max(f.metalOverContact, ceilToGrid((std::max<int64_t>(0, lack) + 1) / 2, t.grid));
    const Rect metal{f.activeOverContact - f.metalBesideContact, cy - beyond, f.activeOverContact + f.contactSize + f.metalBesideContact, cy + f.contactSize + beyond};
    add(t.metals[0].layer, metal);
    cover(g, tie.covers, {0, 0, width, tie.height});
    g.terminals["B"].push_back({0, metal});
    return g;
}

int64_t guardRingWidth(const Tech& t) {
    const DeviceRules& f = planarOf(t);
    return f.contactSize + 2 * f.activeOverContact;
}

Generated guardRing(const Tech& t, bool ntap, const Rect& inner) {
    const DeviceRules& f = planarOf(t);
    const Tie& tie = tieOf(t, ntap);
    const int64_t width = guardRingWidth(t);
    if (inner.x1 - inner.x0 < f.activeSpace || inner.y1 - inner.y0 < f.activeSpace) throw std::invalid_argument("a guard ring needs something to go around");
    if (inner.x0 % t.grid || inner.y0 % t.grid || inner.x1 % t.grid || inner.y1 % t.grid) throw std::invalid_argument("a guard ring's edges" + offGrid(t));
    Generated g;
    // a ring of width w whose inner edge is `out` outside the box, as four strips, the horizontal ones through the corners
    const auto ring = [&](const LayerKey& k, int64_t out, int64_t w) {
        const Rect i{inner.x0 - out, inner.y0 - out, inner.x1 + out, inner.y1 + out};
        std::vector<Rect> four = {{i.x0 - w, i.y0 - w, i.x1 + w, i.y0}, {i.x0 - w, i.y1, i.x1 + w, i.y1 + w}, {i.x0 - w, i.y0, i.x0, i.y1}, {i.x1, i.y0, i.x1 + w, i.y1}};
        for (const Rect& r : four) g.shapes.push_back(rectShape(k, r));
        return four;
    };
    ring(tie.active, 0, width);
    for (const Rect& r : ring(t.metals[0].layer, f.activeOverContact - f.metalBesideContact, f.contactSize + 2 * f.metalBesideContact)) g.terminals["B"].push_back({0, r});
    // contacts at the corners (where they may be), and between them as many as fit, evenly on the grid
    const int64_t c = f.activeOverContact, x0 = inner.x0 - width + c, y0 = inner.y0 - width + c, x1 = inner.x1 + c, y1 = inner.y1 + c;
    const auto along = [&](int64_t from, int64_t to) {
        std::vector<int64_t> at;
        const int64_t n = (to - from) / (f.contactSize + f.contactSpace);
        for (int64_t k = 0; k <= n; ++k) at.push_back(from + floorToGrid((to - from) * k / n, t.grid));
        return at;
    };
    const auto cont = [&](int64_t x, int64_t y) { g.shapes.push_back(rectShape(f.contact, {x, y, x + f.contactSize, y + f.contactSize})); };
    const std::vector<int64_t> across = along(x0, x1);
    for (size_t k = tie.cornerContacts ? 0 : 1; k + (tie.cornerContacts ? 0 : 1) < across.size(); ++k) cont(across[k], y0), cont(across[k], y1);
    const std::vector<int64_t> up = along(y0, y1);
    for (size_t k = 1; k + 1 < up.size(); ++k) cont(x0, up[k]), cont(x1, up[k]);
    for (const Cover& k : tie.covers) {
        if (k.fills) cover(g, {k}, {inner.x0 - width, inner.y0 - width, inner.x1 + width, inner.y1 + width});
        else ring(k.layer, -k.x, width + 2 * k.x);
    }
    return g;
}

CellExtent extentOf(const Generated& g) {
    CellExtent e{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
    for (const auto& s : g.shapes)
        for (const auto& p : s.points) {
            e.x0 = std::min(e.x0, p.x);
            e.y0 = std::min(e.y0, p.y);
            e.x1 = std::max(e.x1, p.x);
            e.y1 = std::max(e.y1, p.y);
        }
    return e;
}

}  // namespace layout
