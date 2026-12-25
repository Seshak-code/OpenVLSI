#pragma once
// What a layout editor must know of a process: its layers, metals and vias with their design rules, and how to draw a
// transistor. Read from its process kit (kit/kit.h, docs/kits.md); a library attaches one by name (layout_tech_set).
#include "kit/kit.h"
#include "layout/flatten.h"

#include <optional>
#include <string>
#include <vector>

namespace layout {

struct TechLayer { std::string name; int layer, datatype; std::string color, about; };

struct TechMetal {
    std::string name;
    int layer;
    int64_t minWidth, minSpace, minArea;  // database units, and their square
    int64_t wideOver = 0, wideSpace = 0;  // a shape wider than the first keeps the second from others (0: no such rule)
};

struct TechVia {
    std::string name;
    int cutLayer;
    int lower, upper;                     // indices into Tech::metals
    int64_t cut, space;                   // the cut's size and spacing
    int64_t enclosureLower, endcapLower;  // the lower metal's minimum enclosure, and on the two sides that are its endcap
    int64_t enclosureUpper, endcapUpper;
    int64_t arraySpace = 0;               // the space one way in an array of more than 3 by 3 cuts (0: space)
};

// A design rule of the kit's own, beside those of its metals and vias: what layout/drc checks where a process has no deck
struct TechRule {
    std::string name, check;              // width, space, area, size, enclosure, extension, separation, overlap, inside, forbidden
    std::string layer, other;             // other: what it is measured against, for the checks between two layers
    double value = 0;                     // um, or um2 for an area
    std::string about;
};

struct Tech {
    std::string name;
    double metersPerDbu;
    int64_t grid;                         // the manufacturing grid
    int pinDatatype, textDatatype;        // a metal's pin rectangles and labels
    std::vector<TechLayer> layers;        // the palette, in drawing order
    std::vector<TechMetal> metals;        // bottom up
    std::vector<TechVia> vias;            // vias[k] joins metals[k] and metals[k + 1]
    std::vector<TechRule> rules;
    std::string kit;                      // whose it is
    bool anyAngle = false;                // shapes may be curved or slanted, off the grid between their corners
};

const Tech* findTech(const std::string& name);  // nullptr when there is no such process; stands for as long as the program runs, and a kit that changes gives another
std::vector<std::string> techNames();
Tech techOf(const kit::Kit& k, std::vector<std::string>* problems);  // a kit's layout part, and all that is wrong with it

// "Metal1" (its drawing layer), "Metal1.pin", or numbers "8/0". Nothing when the name is not one.
std::optional<LayerKey> layerNamed(const Tech* tech, const std::string& name);
int64_t wireStep(const Tech& tech);  // a seventh of the finest metal's pitch, on the grid: what a router steps by (50 nm in SG13G2)
int metalIndex(const Tech& tech, const std::string& name);  // -1 when it is no metal

}  // namespace layout
