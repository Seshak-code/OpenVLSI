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

// SG13G2 low-voltage MOS. w is the total width over ng fingers, l the gate length, in database units. Throws with the
// reason when the size cannot be drawn: fingers narrower than contacts allow, or off the manufacturing grid.
// ponytail: no dogbone, so fingers narrower than 300 nm are refused though the process allows 150 nm; the upgrade is a
// contact landing outside the channel.
Generated mosCell(const Tech& t, bool pmos, int64_t w, int64_t l, int ng);
// Two such transistors of one size sharing their source, matched: one diffusion whose pairs of fingers belong to A B B A (repeated for more), so
// both centroids are the cell's centre and each sees the same neighbours; a strip of field poly past each end, as another gate would etch.
// Every source on one Metal1 strap (S); drains (DA, DB) and gates (GA, GB) on a Metal2 rail each. ng is each one's fingers, a multiple of 4.
// In two rows a gradient along y cancels too: B A A B below, back to back on one sources' strap, and for 4 fingers A B over B A; each net's two rails joined by a Metal3 strap.
Generated mosPairCell(const Tech& t, bool pmos, int64_t w, int64_t l, int ng, int rows = 1);
// The order of units of several devices about one centre: each device's are placed the same left and right of it, and spread out. count: units of each.
// Throws when two or more counts are odd: only one device can hold the middle.
std::vector<int> commonCentroid(const std::vector<int>& count);
// A current mirror: transistors of one finger width and length sharing source and gate, ng fingers each (even), in one diffusion about one centre as commonCentroid
// orders their pairs of fingers: B A B for 1 : 2. Sources on one Metal1 strap (S), the gates on a poly bar and a Metal2 rail (G), a Metal2 rail for each drain (D1, D2, ...).
Generated mosMirrorCell(const Tech& t, bool pmos, int64_t fingerWidth, int64_t l, const std::vector<int>& ng);
// SG13G2 poly resistors, one straight strip: rsil (silicided), rppd (p-doped, salicide blocked) or rhigh (both implants).
// w across the current and l along it, in database units; terminals PLUS and MINUS on Metal1 at its ends. Drawn so that the
// process's LVS deck measures exactly w and l: its PolyRes marker is the body.
// ponytail: no bends, so a long resistor is a long cell; the upgrade is a serpentine (the deck's b and ps parameters).
Generated resCell(const Tech& t, const std::string& kind, int64_t w, int64_t l);
// SG13G2 MIM capacitor (cap_cmim): a MIM rectangle w by l in database units, Metal5 under it as the bottom plate (MINUS),
// TopMetal1 over it as the top (PLUS), joined through a Vmim array. The process's LVS deck measures w and l as drawn.
Generated capCell(const Tech& t, int64_t w, int64_t l);
// The tie of a body: a contact in Activ, in pSD for the substrate (ntap false), or in NWell (ntap true)
Generated tapCell(const Tech& t, bool ntap);

// A guard ring: that tie as a closed ring around a box (its inner Activ edge), contacts all the way round, Metal1 over them. Around a well
// (ntap) the NWell fills the ring. Its terminal B is the whole ring.
Generated guardRing(const Tech& t, bool ntap, const Rect& inner);
constexpr int64_t kGuardRingWidth = 300;  // of its Activ
constexpr int64_t kGuardRingFromPsd = 490;  // a ptap ring's Activ from a pSD inside it: pSD.b between the two, and pSD.c of the ring's own

// What the two rows of layout_generate must keep clear of, as the cell's own extents (all layers)
struct CellExtent { int64_t x0, y0, x1, y1; };
CellExtent extentOf(const Generated& g);

}  // namespace layout
