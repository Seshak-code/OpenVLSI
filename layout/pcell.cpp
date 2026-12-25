#include "layout/pcell.h"

#include <algorithm>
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

// SG13G2 front end, from sg13g2_maximal.lydrc
const LayerKey kActiv{1, 0}, kGatPoly{5, 0}, kCont{6, 0}, kMetal1{8, 0}, kPsd{14, 0}, kNwell{31, 0};
constexpr int64_t kContSize = 160;      // Cnt.a
constexpr int64_t kActivSpace = 210;    // Act.b
constexpr int64_t kContSpace = 180;     // Cnt.b
constexpr int64_t kActivOverCont = 70;  // Cnt.c
constexpr int64_t kContToGate = 110;    // Cnt.f
constexpr int64_t kGateEndcap = 180;    // Gat.c
constexpr int64_t kPolyOverCont = 70;   // Cnt.d
constexpr int64_t kContOnPolyToActiv = 140;  // Cnt.e
constexpr int64_t kPsdOverGate = 300;   // pSD.i
constexpr int64_t kMetalOverCont = 50;  // M1.c1, used on every side: a strip's ends are its endcaps
constexpr int64_t kPsdOverActiv = 180;  // pSD.c
constexpr int64_t kNwellOverActiv = 310;  // NW.c
constexpr int64_t kMetalSpace = 180;    // M1.b
constexpr int64_t kMetalArea = 90000;   // M1.d
// Poly resistors
const LayerKey kNsd{7, 0}, kRes{24, 0}, kSalBlock{28, 0}, kExtBlock{111, 0}, kPolyRes{128, 0};
constexpr int64_t kResWidth = 500;       // Rsil.a, Rppd.a, Rhi.a
constexpr int64_t kResLength = 500;      // Rsil.f, Rppd.e, Rhi.f
constexpr int64_t kResToCont = 120;      // Rsil.b
constexpr int64_t kSalToCont = 200;      // Rppd.c, Rhi.d: exactly
constexpr int64_t kSalOverPoly = 200;    // Sal.c
constexpr int64_t kImplantOverPoly = 180;  // Rsil.e, Rppd.b, Rppd.d, Rhi.c, Rhi.e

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
            out.push_back(rectShape({v.cutLayer, 0}, {cx, cy, cx + v.cut, cy + v.cut}));
        }
    // The lower metal's endcaps along x, the upper's along y: as routes usually run on alternating directions. Grown to
    // the metal's minimum width, not its minimum area: a via lands on a wire, and the wire carries the area.
    const auto metal = [&](int m, int64_t ex, int64_t ey) {
        const TechMetal& tm = t.metals[m];
        const int64_t gx = ceilToGrid(std::max<int64_t>(0, tm.minWidth - w - 2 * ex) / 2, t.grid);
        const int64_t gy = ceilToGrid(std::max<int64_t>(0, tm.minWidth - h - 2 * ey) / 2, t.grid);
        out.push_back(rectShape({tm.layer, 0}, {x0 - ex - gx, y0 - ey - gy, x0 + w + ex + gx, y0 + h + ey + gy}));
    };
    metal(v.lower, v.endcapLower, v.enclosureLower);
    metal(v.upper, v.enclosureUpper, v.endcapUpper);
    return out;
}

Generated mosCell(const Tech& t, bool pmos, int64_t w, int64_t l, int ng) {
    if (t.name != "sg13g2") throw std::invalid_argument("no transistor generator for process " + t.name);
    if (ng < 1) throw std::invalid_argument("a transistor needs at least one finger");
    if (l < 130) throw std::invalid_argument("gate length " + std::to_string(l) + " nm is below the process's 130 nm (Gat.a)");
    if (w % ng) throw std::invalid_argument("width " + std::to_string(w) + " nm does not divide over " + std::to_string(ng) + " fingers");
    const int64_t wf = w / ng;
    if (wf % t.grid || l % t.grid) throw std::invalid_argument("width per finger and length must be on the " + std::to_string(t.grid) + " nm grid");
    if (wf < kContSize + 2 * kActivOverCont) throw std::invalid_argument("a finger of " + std::to_string(wf) + " nm is narrower than its contact allows (300 nm)");
    // Several fingers strap their sources below the channel, so a drain's strip must fit above that strap at its minimum area
    if (ng > 1 && wf < 440) throw std::invalid_argument("several fingers need at least 440 nm each, for their source strap");

    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int64_t pitch = l + 2 * kContToGate + kContSize;     // one gate and one contact column
    const int64_t firstCont = kActivOverCont, firstGate = firstCont + kContSize + kContToGate;
    const int64_t activX1 = firstCont + ng * pitch + kContSize + kActivOverCont;
    add(kActiv, {0, 0, activX1, wf});

    // Source and drain columns: contacts up the finger, a Metal1 strip over them, grown downward to its minimum area
    const int rows = (int)std::max<int64_t>(1, (wf - 2 * kActivOverCont + kContSpace) / (kContSize + kContSpace));
    const int64_t stack = rows * kContSize + (rows - 1) * kContSpace;
    const int64_t y0 = floorToGrid((wf - stack) / 2, t.grid);
    const int64_t stripWidth = kContSize + 2 * kMetalOverCont;
    const int64_t stripTop = y0 + stack + kMetalOverCont;
    int64_t stripBottom = y0 - kMetalOverCont;
    if ((stripTop - stripBottom) * stripWidth < kMetalArea) stripBottom = stripTop - ceilToGrid(kMetalArea / stripWidth + 1, t.grid);

    const int64_t strapTop = -kGateEndcap;  // the source strap, under the gates' ends
    const int64_t strapBottom = strapTop - kContSize;
    std::vector<int64_t> columns;
    for (int c = 0; c <= ng; ++c) columns.push_back(firstCont + c * pitch);
    for (size_t c = 0; c < columns.size(); ++c) {
        const int64_t x = columns[c];
        for (int r = 0; r < rows; ++r) {
            const int64_t cy = y0 + r * (kContSize + kContSpace);
            add(kCont, {x, cy, x + kContSize, cy + kContSize});
        }
        const bool source = c % 2 == 0;
        const Rect strip{x - kMetalOverCont, ng > 1 && source ? strapBottom : stripBottom, x + kContSize + kMetalOverCont, stripTop};
        add(kMetal1, strip);
        if (ng == 1) g.terminals[source ? "S" : "D"].push_back({0, strip});
    }
    if (ng > 1) {
        const int64_t lastSource = columns[(ng / 2) * 2];
        const Rect strap{columns[0] - kMetalOverCont, strapBottom, lastSource + kContSize + kMetalOverCont, strapTop};
        add(kMetal1, strap);
        g.terminals["S"].push_back({0, strap});
        // The drains join on Metal2, over vias at the top of their strips
        const int lastDrain = (ng - 1) / 2 * 2 + 1;
        const TechVia& via = t.vias[0];
        const int64_t viaBottom = stripTop - via.endcapLower - via.cut;
        const int64_t viaX0 = columns[1] + (kContSize - via.cut) / 2;
        for (int c = 1; c <= lastDrain; c += 2) {
            const int64_t vx = columns[c] + (kContSize - via.cut) / 2;
            add({via.cutLayer, 0}, {floorToGrid(vx, t.grid), viaBottom, floorToGrid(vx, t.grid) + via.cut, viaBottom + via.cut});
        }
        Rect m2{floorToGrid(viaX0, t.grid) - via.endcapUpper, viaBottom - via.endcapUpper,
                floorToGrid(columns[lastDrain] + (kContSize - via.cut) / 2, t.grid) + via.cut + via.endcapUpper, viaBottom + via.cut + via.endcapUpper};
        const int64_t m2Width = ceilToGrid(t.metals[1].minArea / (m2.y1 - m2.y0) + 1, t.grid);  // M2.d
        if (m2.x1 - m2.x0 < m2Width) {
            const int64_t grow = ceilToGrid((m2Width - (m2.x1 - m2.x0) + 1) / 2, t.grid);
            m2.x0 -= grow;
            m2.x1 += grow;
        }
        add({t.metals[1].layer, 0}, m2);
        g.terminals["D"].push_back({1, m2});
    }

    // Gates, with their contacts above the drains' strips by the metal's spacing and off the channel by Cnt.e, strapped
    // in GatPoly
    const int64_t contY = std::max(stripTop + kMetalSpace + kMetalOverCont, wf + kContOnPolyToActiv);
    const int64_t padY0 = contY - kPolyOverCont, padY1 = contY + kContSize + kPolyOverCont;
    const int64_t padWidth = kContSize + 2 * kPolyOverCont;
    int64_t padLeft = 0, padRight = 0, contLeft = 0, contRight = 0;
    for (int f = 0; f < ng; ++f) {
        const int64_t gx = firstGate + f * pitch;
        add(kGatPoly, {gx, -kGateEndcap, gx + l, padY0});
        const int64_t cx = floorToGrid(gx + (l - kContSize) / 2, t.grid);
        add(kCont, {cx, contY, cx + kContSize, contY + kContSize});
        const int64_t px0 = std::min(gx, cx - kPolyOverCont), px1 = std::max(gx + l, cx - kPolyOverCont + padWidth);
        if (f == 0) { padLeft = px0; contLeft = cx; }
        padRight = px1;
        contRight = cx;
    }
    add(kGatPoly, {padLeft, padY0, padRight, padY1});
    // Wide enough for the minimum area over one contact
    const int64_t metalHeight = kContSize + 2 * kMetalOverCont;
    int64_t mx0 = contLeft - kMetalOverCont, mx1 = contRight + kContSize + kMetalOverCont;
    if ((mx1 - mx0) * metalHeight < kMetalArea) {
        const int64_t more = ceilToGrid((kMetalArea / metalHeight + 1 - (mx1 - mx0) + 1) / 2, t.grid);
        mx0 -= more;
        mx1 += more;
    }
    const Rect gate{mx0, contY - kMetalOverCont, mx1, contY + kContSize + kMetalOverCont};
    add(kMetal1, gate);
    g.terminals["G"].push_back({0, gate});

    if (pmos) {
        add(kPsd, {-kPsdOverActiv, -kPsdOverGate, activX1 + kPsdOverActiv, wf + kPsdOverGate});
        add(kNwell, {-kNwellOverActiv, -kNwellOverActiv, activX1 + kNwellOverActiv, wf + kNwellOverActiv});
    }
    return g;
}

// What matched transistors in one diffusion share: the diffusion, a column of contacts and Metal1 at every source and drain, the sources' strap below, a strip of
// field poly past each end, as another gate would etch, and a p-device's implant and well
struct MatchedRow {
    const int64_t pitch, firstGate, width;  // from one finger to the next; the first gate's left edge; the diffusion's
    int64_t stripBottom = 0, stripTop = 0;  // of each column's Metal1
    int64_t column(int c) const { return kActivOverCont + c * pitch; }  // its contacts' left edge: even columns are sources
};
static MatchedRow matchedRow(const Tech& t, Generated& g, bool pmos, int64_t wf, int64_t l, int fingers) {
    if (l < 130) throw std::invalid_argument("gate length " + std::to_string(l) + " nm is below the process's 130 nm (Gat.a)");
    if (wf % t.grid || l % t.grid) throw std::invalid_argument("width per finger and length must be on the " + std::to_string(t.grid) + " nm grid");
    if (wf < kContSize + 2 * kActivOverCont) throw std::invalid_argument("a finger of " + std::to_string(wf) + " nm is narrower than its contact and enclosure");
    const auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int64_t pitch = l + 2 * kContToGate + kContSize;
    MatchedRow m{pitch, kActivOverCont + kContSize + kContToGate, kActivOverCont + fingers * pitch + kContSize + kActivOverCont};
    const int rows = (int)std::max<int64_t>(1, (wf - 2 * kActivOverCont + kContSpace) / (kContSize + kContSpace));
    const int64_t stack = rows * kContSize + (rows - 1) * kContSpace, y0 = floorToGrid((wf - stack) / 2, t.grid), stripBottom = y0 - kMetalOverCont;
    m.stripBottom = stripBottom, m.stripTop = stripBottom + stack + 2 * kMetalOverCont;
    add(kActiv, {0, 0, m.width, wf});
    const int64_t strapTop = std::min(-kGateEndcap, stripBottom - kMetalSpace), strapBottom = strapTop - kContSize - 2 * kMetalOverCont;
    for (int c = 0; c <= fingers; ++c) {
        for (int r = 0; r < rows; ++r) add(kCont, {m.column(c), y0 + r * (kContSize + kContSpace), m.column(c) + kContSize, y0 + r * (kContSize + kContSpace) + kContSize});
        add(kMetal1, {m.column(c) - kMetalOverCont, c % 2 ? stripBottom : strapBottom, m.column(c) + kContSize + kMetalOverCont, m.stripTop});
    }
    const Rect strap{m.column(0) - kMetalOverCont, strapBottom, m.column(fingers) + kContSize + kMetalOverCont, strapTop};
    add(kMetal1, strap);
    g.terminals["S"].push_back({0, strap});
    constexpr int64_t kPolyToActiv = 70;  // Gat.d
    constexpr int64_t kPolyArea = 90000;  // Gat.e
    const int64_t stripHeight = std::max(wf + 2 * kGateEndcap, ceilToGrid(kPolyArea / l + 1, t.grid));
    for (const int64_t x : {-kPolyToActiv - l, m.width + kPolyToActiv}) add(kGatPoly, {x, wf + kGateEndcap - stripHeight, x + l, wf + kGateEndcap});
    if (pmos) {
        add(kPsd, {-kPsdOverActiv, -kPsdOverGate, m.width + kPsdOverActiv, wf + kPsdOverGate});
        add(kNwell, {-kNwellOverActiv, -kNwellOverActiv, m.width + kNwellOverActiv, wf + kNwellOverActiv});
    }
    return m;
}

// A row of a matched pair, its units (two gates about a drain) belonging to one transistor or the other: everything but the Metal2 rails, whose vias are here
struct PairRow {
    int64_t railX0, railX1;                 // the rails' ends: the same for all four
    int64_t drain[2], gate[2];              // their vias' lower edges, by transistor
    int64_t strapMiddle;                    // of the sources' Metal1
};
static PairRow pairRow(const Tech& t, Generated& g, bool pmos, int64_t wf, int64_t l, const std::vector<int>& units, bool traded) {
    const TechVia& via = t.vias[0];
    const TechMetal& m2 = t.metals[1];
    const int64_t rail = via.cut + 2 * via.endcapUpper, railPitch = rail + std::max(m2.minSpace, via.space);
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const MatchedRow row = matchedRow(t, g, pmos, wf, l, 2 * (int)units.size());
    const Rect strap = g.terminals["S"].back().second;
    const int64_t pitch = row.pitch, stripTop = row.stripTop;
    if (stripTop - row.stripBottom < railPitch + via.cut + 2 * via.endcapLower)  // both drains' vias on one strip
        throw std::invalid_argument("a finger of " + std::to_string(wf) + " nm is too narrow for a matched pair's two drain rails over it: use fewer, wider fingers");

    // A unit: two gates about a drain, joined in poly above it, one contact; its Metal1 rises to its own gate's rail
    const int64_t contY = std::max(stripTop + kMetalSpace + kMetalOverCont, wf + kContOnPolyToActiv);
    const int64_t upper = stripTop - via.endcapLower - via.cut, nearer = std::max(contY + kContSize + kMetalOverCont, upper + railPitch);
    PairRow out{0, 0, {}, {}, (strap.y0 + strap.y1) / 2};
    for (int b = 0; b < 2; ++b) {
        const int slot = traded ? !b : b;
        out.drain[b] = upper - slot * railPitch, out.gate[b] = nearer + slot * railPitch;
    }
    int64_t first = INT64_MAX, last = 0;
    for (int unit = 0; unit < (int)units.size(); ++unit) {
        const int b = units[(size_t)unit];
        const int64_t x = row.column(2 * unit + 1), gate = row.firstGate + 2 * unit * pitch, vx = x + floorToGrid((kContSize - via.cut) / 2, t.grid);
        for (int f = 0; f < 2; ++f) add(kGatPoly, {gate + f * pitch, -kGateEndcap, gate + f * pitch + l, contY - kPolyOverCont});
        add(kGatPoly, {gate, contY - kPolyOverCont, gate + pitch + l, contY + kContSize + kPolyOverCont});
        add(kCont, {x, contY, x + kContSize, contY + kContSize});
        add(kMetal1, {x - kMetalOverCont, contY - kMetalOverCont, x + kContSize + kMetalOverCont, out.gate[b] + via.cut + via.endcapLower});
        add({via.cutLayer, 0}, {vx, out.gate[b], vx + via.cut, out.gate[b] + via.cut});
        add({via.cutLayer, 0}, {vx, out.drain[b], vx + via.cut, out.drain[b] + via.cut});
        first = std::min(first, vx), last = std::max(last, vx + via.cut);
    }
    out.railX0 = first - via.endcapUpper, out.railX1 = last + via.endcapUpper;
    return out;
}

Generated mosPairCell(const Tech& t, bool pmos, int64_t w, int64_t l, int ng, int rows) {
    if (t.name != "sg13g2") throw std::invalid_argument("no transistor generator for process " + t.name);
    if (rows != 1 && rows != 2) throw std::invalid_argument("a matched pair lies in one row or two");
    if (ng < 4 || ng % 4) throw std::invalid_argument("a matched pair needs fingers in fours (ng 4, 8, ...), to lie A B B A about one centre; ng is " + std::to_string(ng));
    if (rows == 2 && ng != 4 && ng % 8) throw std::invalid_argument("a matched pair in two rows needs 4 fingers each, crossed over, or eights (ng 8, 16, ...); ng is " + std::to_string(ng));
    if (w % ng) throw std::invalid_argument("width " + std::to_string(w) + " nm does not divide over " + std::to_string(ng) + " fingers");
    const int64_t wf = w / ng;
    const TechVia& via = t.vias[0];
    const TechMetal& m2 = t.metals[1];
    std::vector<int> units;  // A B B A; in two rows of one unit each, A B
    for (int u = 0; u < ng / rows; ++u) units.push_back(u % 4 == 1 || u % 4 == 2);
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const auto drawRail = [&](const std::string& name, int64_t x0, int64_t x1, int64_t y) {  // y: its vias' lower edge
        const Rect r{x0, y - via.endcapUpper, x1, y + via.cut + via.endcapUpper};
        add({m2.layer, 0}, r);
        g.terminals[name].push_back({1, r});
    };
    const PairRow up = pairRow(t, g, pmos, wf, l, units, false);
    // the four rails are of one length, so each net's load is the other's
    if (rows == 1) {
        for (int b = 0; b < 2; ++b) drawRail(b ? "DB" : "DA", up.railX0, up.railX1, up.drain[b]), drawRail(b ? "GB" : "GA", up.railX0, up.railX1, up.gate[b]);
        return g;
    }
    // The other row, B A A B, upside down below, on the same sources' strap. Its two transistors' rails trade places, so the straps joining the rows are as long for one as for the other
    for (int& b : units) b = !b;
    Generated low;
    const PairRow down = pairRow(t, low, pmos, wf, l, units, true);
    const int64_t twice = 2 * up.strapMiddle;
    for (oadb::LayoutShape s : low.shapes) {
        for (auto& p : s.points) p.y = twice - p.y;
        g.shapes.push_back(std::move(s));
    }
    if (pmos) {  // the two rows' implant and well as one
        const int64_t right = 2 * (int64_t)units.size() * (l + 2 * kContToGate + kContSize) + 2 * kActivOverCont + kContSize;
        add(kPsd, {-kPsdOverActiv, twice, right + kPsdOverActiv, 0});
        add(kNwell, {-kNwellOverActiv, twice, right + kNwellOverActiv, 0});
    }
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
            add({m3.layer, 0}, strap);
            g.terminals[name].push_back({2, strap});
            for (const int64_t y : {top, bottom}) add({via2.cutLayer, 0}, {x + inset, y, x + inset + via2.cut, y + via2.cut});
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

Generated mosMirrorCell(const Tech& t, bool pmos, int64_t wf, int64_t l, const std::vector<int>& ng) {
    if (t.name != "sg13g2") throw std::invalid_argument("no transistor generator for process " + t.name);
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
    const MatchedRow row = matchedRow(t, g, pmos, wf, l, fingers);
    // The gates on one bar of poly above the diffusion, contacted over the sources inside, so the drains' Metal1 passes between
    const int64_t contY = std::max(row.stripTop + kMetalSpace + kMetalOverCont, wf + kContOnPolyToActiv), gateVia = contY + kContSize + kMetalOverCont;
    for (int f = 0; f < fingers; ++f) add(kGatPoly, {row.firstGate + f * row.pitch, -kGateEndcap, row.firstGate + f * row.pitch + l, contY - kPolyOverCont});
    add(kGatPoly, {row.firstGate, contY - kPolyOverCont, row.firstGate + (fingers - 1) * row.pitch + l, contY + kContSize + kPolyOverCont});
    const int64_t shift = floorToGrid((kContSize - via.cut) / 2, t.grid);
    const Rect across{row.column(1) + shift - via.endcapUpper, 0, row.column(fingers - 1) + shift + via.cut + via.endcapUpper, 0};  // the rails, all of one length
    const auto railAt = [&](const std::string& name, int64_t y) {
        const Rect r{across.x0, y - via.endcapUpper, across.x1, y + via.cut + via.endcapUpper};
        add({m2.layer, 0}, r);
        g.terminals[name].push_back({1, r});
    };
    const auto riser = [&](int c, int64_t from, int64_t to) {  // a column's Metal1 up to a rail's via
        add(kMetal1, {row.column(c) - kMetalOverCont, from, row.column(c) + kContSize + kMetalOverCont, to + via.cut + via.endcapLower});
        add({via.cutLayer, 0}, {row.column(c) + shift, to, row.column(c) + shift + via.cut, to + via.cut});
    };
    for (int c = 2; c < fingers; c += 2) {
        add(kCont, {row.column(c), contY, row.column(c) + kContSize, contY + kContSize});
        riser(c, contY - kMetalOverCont, gateVia);
    }
    railAt("G", gateVia);
    for (size_t u = 0; u < order.size(); ++u) riser(2 * (int)u + 1, row.stripTop, gateVia + (order[u] + 1) * railPitch);
    for (size_t d = 0; d < ng.size(); ++d) railAt("D" + std::to_string(d + 1), gateVia + ((int64_t)d + 1) * railPitch);
    return g;
}

Generated resCell(const Tech& t, const std::string& kind, int64_t w, int64_t l) {
    if (t.name != "sg13g2") throw std::invalid_argument("no resistor generator for process " + t.name);
    const bool sil = kind == "rsil", high = kind == "rhigh";
    if (!sil && !high && kind != "rppd") throw std::invalid_argument("a poly resistor is rsil, rppd or rhigh");
    if (w < kResWidth) throw std::invalid_argument("width " + std::to_string(w) + " nm is below the process's 500 nm");
    if (l < kResLength) throw std::invalid_argument("length " + std::to_string(l) + " nm is below the process's 500 nm");
    if (w % t.grid || l % t.grid) throw std::invalid_argument("width and length must be on the " + std::to_string(t.grid) + " nm grid");

    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    // The body from y = 0 to l; a head at each end, long enough for its contacts past the body's blocking layer
    const int64_t gap = sil ? kResToCont : kSalToCont;
    const int64_t head = gap + kContSize + kPolyOverCont;
    add(kGatPoly, {0, -head, w, l + head});
    add(kPolyRes, {0, 0, w, l});
    if (sil) add(kRes, {0, 0, w, l});
    else add(kSalBlock, {-kSalOverPoly, 0, w + kSalOverPoly, l});
    const Rect around{-kImplantOverPoly, -head - kImplantOverPoly, w + kImplantOverPoly, l + head + kImplantOverPoly};
    add(kExtBlock, around);
    if (!sil) add(kPsd, around);
    if (high) add(kNsd, around);

    const int cols = (int)std::max<int64_t>(1, (w - 2 * kPolyOverCont + kContSpace) / (kContSize + kContSpace));
    const int64_t row = cols * kContSize + (cols - 1) * kContSpace;
    const int64_t x0 = floorToGrid((w - row) / 2, t.grid);
    for (const bool top : {false, true}) {
        const int64_t cy = top ? l + gap : -gap - kContSize;
        for (int c = 0; c < cols; ++c) add(kCont, {x0 + c * (kContSize + kContSpace), cy, x0 + c * (kContSize + kContSpace) + kContSize, cy + kContSize});
        Rect metal{x0 - kMetalOverCont, cy - kMetalOverCont, x0 + row + kMetalOverCont, cy + kContSize + kMetalOverCont};
        // Its minimum area, grown away from the body
        const int64_t height = ceilToGrid(kMetalArea / (metal.x1 - metal.x0) + 1, t.grid);
        if (metal.y1 - metal.y0 < height) (top ? metal.y1 : metal.y0) = top ? metal.y0 + height : metal.y1 - height;
        add(kMetal1, metal);
        g.terminals[top ? "PLUS" : "MINUS"].push_back({0, metal});
    }
    return g;
}

Generated capCell(const Tech& t, int64_t w, int64_t l) {
    if (t.name != "sg13g2") throw std::invalid_argument("no capacitor generator for process " + t.name);
    const LayerKey kMim{36, 0}, kVmim{129, 0}, kMetal5{67, 0}, kTopMetal1{126, 0};
    constexpr int64_t kTopWidth = 1640;     // TM1.a: the top plate is the MIM itself
    constexpr int64_t kVia = 420, kViaSpace = 420, kTopOverVia = 420;  // TV1.a, TV1.b, TV1.d
    constexpr int64_t kBottomOverMim = 600;  // the LVS deck's bottom plate: Metal5 within 0.6 um of the MIM
    constexpr double kMaxArea = 5625e6;      // MIM.g, nm2
    if (w < kTopWidth || l < kTopWidth) throw std::invalid_argument("a MIM capacitor is at least 1640 nm a side here (its TopMetal1 plate's minimum width)");
    if ((double)w * (double)l > kMaxArea) throw std::invalid_argument("a MIM capacitor is at most 5625 um2 (MIM.g)");
    if (w % t.grid || l % t.grid) throw std::invalid_argument("width and length must be on the " + std::to_string(t.grid) + " nm grid");
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const Rect mim{0, 0, w, l};
    add(kMim, mim);
    const Rect top = mim, bottom{-kBottomOverMim, -kBottomOverMim, w + kBottomOverMim, l + kBottomOverMim};
    add(kTopMetal1, top);
    add(kMetal5, bottom);
    // As many vias as fit kTopOverVia inside the plate, centred
    const auto count = [&](int64_t span) { return (int)std::max<int64_t>(1, (span - 2 * kTopOverVia + kViaSpace) / (kVia + kViaSpace)); };
    const int cols = count(w), rows = count(l);
    const int64_t x0 = floorToGrid((w - (cols * kVia + (cols - 1) * kViaSpace)) / 2, t.grid), y0 = floorToGrid((l - (rows * kVia + (rows - 1) * kViaSpace)) / 2, t.grid);
    for (int c = 0; c < cols; ++c)
        for (int r = 0; r < rows; ++r) {
            const int64_t x = x0 + c * (kVia + kViaSpace), y = y0 + r * (kVia + kViaSpace);
            add(kVmim, {x, y, x + kVia, y + kVia});
        }
    g.terminals["PLUS"].push_back({metalIndex(t, "TopMetal1"), top});
    g.terminals["MINUS"].push_back({metalIndex(t, "Metal5"), bottom});
    return g;
}

Generated tapCell(const Tech& t, bool ntap) {
    if (t.name != "sg13g2") throw std::invalid_argument("no tie generator for process " + t.name);
    Generated g;
    auto add = [&](const LayerKey& k, const Rect& r) { g.shapes.push_back(rectShape(k, r)); };
    const int64_t activW = kContSize + 2 * kActivOverCont, activH = 410;  // Act.d: at least 0.122 um2
    const int64_t cy = floorToGrid((activH - kContSize) / 2, t.grid);
    add(kActiv, {0, 0, activW, activH});
    add(kCont, {kActivOverCont, cy, kActivOverCont + kContSize, cy + kContSize});
    const Rect metal{kActivOverCont - kMetalOverCont, cy - 95, kActivOverCont + kContSize + kMetalOverCont, cy + kContSize + 95};  // M1.d
    add(kMetal1, metal);
    if (ntap) add(kNwell, {-kNwellOverActiv, -kNwellOverActiv, activW + kNwellOverActiv, activH + kNwellOverActiv});
    else add(kPsd, {-kPsdOverActiv, -kPsdOverActiv, activW + kPsdOverActiv, activH + kPsdOverActiv});
    g.terminals["B"].push_back({0, metal});
    return g;
}

Generated guardRing(const Tech& t, bool ntap, const Rect& inner) {
    if (t.name != "sg13g2") throw std::invalid_argument("no guard ring generator for process " + t.name);
    if (inner.x1 - inner.x0 < kActivSpace || inner.y1 - inner.y0 < kActivSpace) throw std::invalid_argument("a guard ring needs something to go around");
    if (inner.x0 % t.grid || inner.y0 % t.grid || inner.x1 % t.grid || inner.y1 % t.grid) throw std::invalid_argument("a guard ring's edges are on the " + std::to_string(t.grid) + " nm grid");
    Generated g;
    // a ring of width w whose inner edge is `out` outside the box, as four strips, the horizontal ones through the corners
    const auto ring = [&](const LayerKey& k, int64_t out, int64_t w) {
        const Rect i{inner.x0 - out, inner.y0 - out, inner.x1 + out, inner.y1 + out};
        std::vector<Rect> four = {{i.x0 - w, i.y0 - w, i.x1 + w, i.y0}, {i.x0 - w, i.y1, i.x1 + w, i.y1 + w}, {i.x0 - w, i.y0, i.x0, i.y1}, {i.x1, i.y0, i.x1 + w, i.y1}};
        for (const Rect& r : four) g.shapes.push_back(rectShape(k, r));
        return four;
    };
    ring(kActiv, 0, kGuardRingWidth);
    for (const Rect& r : ring(kMetal1, kActivOverCont - kMetalOverCont, kContSize + 2 * kMetalOverCont)) g.terminals["B"].push_back({0, r});
    // contacts at the corners, and between them as many as fit, evenly on the grid
    const int64_t c = kActivOverCont, x0 = inner.x0 - kGuardRingWidth + c, y0 = inner.y0 - kGuardRingWidth + c, x1 = inner.x1 + c, y1 = inner.y1 + c;
    const auto along = [&](int64_t from, int64_t to) {
        std::vector<int64_t> at;
        const int64_t n = (to - from) / (kContSize + kContSpace);
        for (int64_t k = 0; k <= n; ++k) at.push_back(from + floorToGrid((to - from) * k / n, t.grid));
        return at;
    };
    const auto cont = [&](int64_t x, int64_t y) { g.shapes.push_back(rectShape(kCont, {x, y, x + kContSize, y + kContSize})); };
    for (const int64_t x : along(x0, x1)) cont(x, y0), cont(x, y1);
    const std::vector<int64_t> up = along(y0, y1);
    for (size_t k = 1; k + 1 < up.size(); ++k) cont(x0, up[k]), cont(x1, up[k]);
    if (ntap) g.shapes.push_back(rectShape(kNwell, {inner.x0 - kGuardRingWidth - kNwellOverActiv, inner.y0 - kGuardRingWidth - kNwellOverActiv, inner.x1 + kGuardRingWidth + kNwellOverActiv, inner.y1 + kGuardRingWidth + kNwellOverActiv}));
    else ring(kPsd, -kPsdOverActiv, kGuardRingWidth + 2 * kPsdOverActiv);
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
