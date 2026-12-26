#pragma once
// Generated geometry: a via, a substrate or well tie, and a transistor, each drawn from a process's rules. Checked in
// tests/test_layout_edit against the PDK's own DRC and LVS decks.
#include "layout/tech.h"

#include <map>
#include <string>
#include <vector>

namespace layout {

struct Rect { int64_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; };

oadb::LayoutShape rectShape(const LayerKey& layer, const Rect& r);

struct Generated {
    std::vector<oadb::LayoutShape> shapes;
    std::map<std::string, std::vector<std::pair<int, Rect>>> terminals;  // name -> (metal index, rectangle) it can be reached on
};

// A cut array at a point, centred, with its metals' enclosures: the long side of each metal carries its endcap
std::vector<oadb::LayoutShape> viaShapes(const Tech& t, int via, int64_t x, int64_t y, int cols = 1, int rows = 1);

// Everything below is drawn from what the process's kit says (DeviceRules, DeviceSpec): none of it knows a process.
// A planar transistor. w is the total width over ng fingers, l the gate length, in database units. Throws with the
// reason when the size cannot be drawn: fingers narrower than contacts allow, or off the manufacturing grid.
// ponytail: no dogbone, so a finger narrower than its contact and their enclosure is refused though a process may allow it; the upgrade is a
// contact landing outside the channel.
Generated mosCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l, int ng);
// Two such transistors of one size sharing their source, matched: one diffusion whose pairs of fingers belong to A B B A (repeated for more), so
// both centroids are the cell's centre and each sees the same neighbours; a strip of field poly past each end, as another gate would etch.
// Every source on one Metal1 strap (S); drains (DA, DB) and gates (GA, GB) on a Metal2 rail each. ng is each one's fingers, a multiple of 4.
// In two rows a gradient along y cancels too: B A A B below, back to back on one sources' strap, and for 4 fingers A B over B A; each net's two rails joined by a Metal3 strap.
Generated mosPairCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l, int ng, int rows = 1);
// The order of units of several devices about one centre: each device's are placed the same left and right of it, and spread out. count: units of each.
// Throws when two or more counts are odd: only one device can hold the middle.
std::vector<int> commonCentroid(const std::vector<int>& count);
// A current mirror: transistors of one finger width and length sharing source and gate, ng fingers each (even), in one diffusion about one centre as commonCentroid
// orders their pairs of fingers: B A B for 1 : 2. Sources on one Metal1 strap (S), the gates on a poly bar and a Metal2 rail (G), a Metal2 rail for each drain (D1, D2, ...).
Generated mosMirrorCell(const Tech& t, const DeviceSpec& d, int64_t fingerWidth, int64_t l, const std::vector<int>& ng);
// A resistor of one straight strip, w across the current and l along it, in database units; terminals PLUS and MINUS on the first metal at its ends. What marks its
// body (as SG13G2's PolyRes does) is exactly w by l, so that a process's LVS deck measures what was asked.
// ponytail: no bends, so a long resistor is a long cell; the upgrade is a serpentine.
Generated resCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l);
// A plate capacitor, w by l in database units: a metal under the plate, wider all round (MINUS), one over it (PLUS), joined to the plate by an array of cuts.
Generated capCell(const Tech& t, const DeviceSpec& d, int64_t w, int64_t l);
// The tie of a body: a contact in active, of the substrate (ntap false) or of the well (ntap true)
Generated tapCell(const Tech& t, bool ntap);

// A guard ring: that tie as a closed ring around a box (its inner Activ edge), contacts all the way round, Metal1 over them. The well of an
// ntap ring fills it. Its terminal B is the whole ring.
Generated guardRing(const Tech& t, bool ntap, const Rect& inner);
int64_t guardRingWidth(const Tech& t);  // of its active

// What the two rows of layout_generate must keep clear of, as the cell's own extents (all layers)
struct CellExtent { int64_t x0, y0, x1, y1; };
CellExtent extentOf(const Generated& g);

}  // namespace layout
