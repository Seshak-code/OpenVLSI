#pragma once
// What a layout editor must know of a process: its layers, metals and vias with their design rules, and how to draw a
// transistor. Read from its process kit (kit/kit.h, docs/kits.md); a library attaches one by name (layout_tech_set).
#include "kit/kit.h"
#include "layout/flatten.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace layout {

struct TechLayer { std::string name; int layer, datatype; std::string color, about; };

struct TechMetal {
    std::string name;
    LayerKey layer;
    int64_t minWidth, minSpace, minArea;  // database units, and their square
    int64_t wideOver = 0, wideSpace = 0;  // a shape wider than the first keeps the second from others (0: no such rule)
    double height = 0, thickness = 0;     // um: its underside above the substrate, and its own (0: the kit does not say, nor below)
    double ohms = 0, area = 0, edge = 0;  // a square's; fF to ground per um2, and per um of edge
};

struct TechVia {
    std::string name;
    LayerKey cutLayer;
    int lower, upper;                     // indices into Tech::metals
    int64_t cut, space;                   // the cut's size and spacing
    int64_t enclosureLower, endcapLower;  // the lower metal's minimum enclosure, and on the two sides that are its endcap
    int64_t enclosureUpper, endcapUpper;
    int64_t arraySpace = 0;               // the space one way in an array of more than 3 by 3 cuts (0: space)
    double ohms = 0;                      // one cut's
};

// A design rule of the kit's own, beside those of its metals and vias: what layout/drc checks where a process has no deck
struct TechRule {
    std::string name, check;              // width, space, area, size, enclosure, extension, separation, overlap, inside, forbidden
    std::string layer, other;             // other: what it is measured against, for the checks between two layers
    double value = 0;                     // um, or um2 for an area
    std::string about;
};

// ── What the device generators (layout/pcell.h) go by ──
struct Cover { LayerKey layer; int64_t x, y; bool fills; };  // a layer over a device, so far beyond what it covers; fills: inside a guard ring too, as a well does

struct DeviceRules {                      // of a planar transistor and the like: distances in database units
    LayerKey active, gate, contact;
    std::optional<LayerKey> well;         // drawn as one over the row of p-devices
    int64_t contactSize, contactSpace;
    int64_t activeSpace, activeOverContact, contactToGate, gateBeyondActive;
    int64_t gateOverContact, gateContactToActive, gateToActive, gateSpace;  // gateToActive: field poly's
    double gateArea;                      // the least of a piece of it
    int64_t metalOverContact, metalBesideContact;  // the first metal beyond a contact at a strip's ends, and at its sides
    std::vector<Cover> gateContactCovers;  // over a gate's contacts
    int64_t ringGap;                      // from a guard ring to what is in it
    int64_t apart, rowsApart, tieEvery, blocksApart, pinW, pinH;  // how layout_generate places
    double contactOhms = 0;               // one contact's
};

struct DeviceSpec {
    std::string name, make;               // make: transistor, resistor, capacitor or script
    std::string about;
    bool p = false;                       // a p-device: in the upper row, in the well
    std::vector<Cover> covers;            // of a transistor's active, a resistor's whole strip
    int64_t minW = 0, minL = 0;
    // a resistor: its strip's layer, what marks its body (x beyond its sides), and from there to its contacts
    LayerKey strip{};
    std::vector<Cover> body;
    int64_t contactGap = 0;
    // a capacitor: its plate, the metals above and below it, and the cuts between the plate and the upper
    LayerKey plate{}, cut{};
    int top = 0, bottom = 0;
    double maxArea = 0;                   // 0: no limit
    int64_t cutSize = 0, cutSpace = 0, plateOverCut = 0, bottomOverPlate = 0;
    std::string script;                   // a kit's own generator: a file of the kit's (docs/kits.md)
    // as a schematic has it, and its line in a netlist: [@name], [|pin], [@parameter], [@parameter:um] for a length as a plain number of microns
    std::vector<std::string> pins;
    std::vector<std::pair<std::string, std::string>> params;  // with their defaults
    std::string lvs;                      // for the LVS deck; "" the deck does not know it
    std::string prefix, netlist;          // for a simulation (sim/netlist.h)
    std::string extracted;                // what an extraction adds to that line: [@as] is what the LVS deck measured as AS, [@as:um2] as LvsForm's microns, squared
};

struct Tie { LayerKey active; std::vector<Cover> covers; int64_t height, ringFromCover; bool cornerContacts; };  // of a body; ringFromCover: a ring's active from a cover of the same layer in it; cornerContacts: a ring may have them there

struct Tech {
    std::string name;
    double metersPerDbu;
    int64_t grid;                         // the manufacturing grid
    int pinDatatype, textDatatype;        // a metal's pin rectangles and labels
    double permittivity = 0;              // relative, of what is between the wires; 0: not said
    std::vector<TechLayer> layers;        // the palette, in drawing order
    std::vector<TechMetal> metals;        // bottom up
    std::vector<TechVia> vias;            // vias[k] joins metals[k] and metals[k + 1]
    std::vector<TechRule> rules;
    std::optional<DeviceRules> planar;    // nothing: no transistor, resistor or tie can be drawn from rules
    std::optional<Tie> tie[2];            // of the substrate (p), of the well (n)
    std::vector<DeviceSpec> devices;
    std::vector<std::pair<std::string, std::string>> models;  // what a simulation of them reads: a file of the kit's, or in a folder named when it is installed ($MODELS/, $OSDI/), and the section of it, "" none
    std::string modelsFrom;  // who publishes what $MODELS holds, "" when the kit has all of it
    std::string kit;                      // whose it is
    bool anyAngle = false;                // shapes may be curved or slanted, off the grid between their corners
};

const Tech* findTech(const std::string& name);  // nullptr when there is no such process; stands for as long as the program runs, and a kit that changes gives another
std::vector<std::string> techNames();
const DeviceSpec* deviceNamed(const Tech& t, const std::string& name);  // nullptr: the process has none
const DeviceSpec& transistorOf(const Tech& t, const std::string& type);  // by its name, or nmos / pmos for the process's first of that kind; throws, naming those there are
bool anyTransistor(const std::string& name);                            // of any process there is
// A device's line for an LVS deck, from DeviceSpec::lvs. value: a parameter as the schematic has it; net: a pin's; both throw for one there is not
std::string lvsLine(const DeviceSpec& d, const std::string& name, const std::function<std::string(const std::string&)>& value, const std::function<std::string(const std::string&)>& net);
// How a device's lvs line names it and what it says of it: the deck's own class, its terminals in that order, and which of the deck's parameters is which of ours
struct LvsForm {
    struct Param { std::string ours; bool microns; };  // microns: given as a plain number of them, which KLayout reads as metres, and holds a million times as large
    std::string type;
    std::vector<std::string> pins;
    std::map<std::string, Param> params;               // "w" -> ours
    std::map<std::string, std::string> fixed;          // "b" -> "0"
};
LvsForm lvsForm(const DeviceSpec& d);
Tech techOf(const kit::Kit& k, std::vector<std::string>* problems);  // a kit's layout part, and all that is wrong with it

// "Metal1" (its drawing layer), "Metal1.pin", or numbers "8/0". Nothing when the name is not one.
std::optional<LayerKey> layerNamed(const Tech* tech, const std::string& name);
int64_t wireStep(const Tech& tech);  // a seventh of the finest metal's pitch, on the grid: what a router steps by (50 nm in SG13G2)
int metalIndex(const Tech& tech, const std::string& name);  // -1 when it is no metal

}  // namespace layout
