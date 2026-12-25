#pragma once
// A layout view against the schematic it was generated from: which of its nets are wired, which are still flight lines,
// and which are shorted. An editor's running check; sign-off is LVS's.
#include "layout/pcell.h"

#include <string>
#include <vector>

namespace layout {

struct Metal { bool cut; int index; Rect r; int net; };  // a rectangle on a metal, or a cut of a via; net: whose it is, where someone says so, else -1
// A layout view's metal and cuts, all it places included. A polygon is several rectangles; one with slanted edges its bounding box
std::vector<Metal> metalOf(oadb::Workspace& ws, const Tech& tech, const std::string& library, const std::string& cell, const std::string& view);
std::vector<size_t> joinedMetal(const Tech& tech, const std::vector<Metal>& metal);  // for each, a number that those joined to it share

struct NetTerminal { std::string net; int metal; Rect r; bool pin = false; };  // what a net must reach; pin: the cell's own, by its label
// The rectangles that the view's instances and pins declare, by the nets layout_generate recorded
std::vector<NetTerminal> terminalsOf(oadb::Workspace& ws, const std::string& library, const Tech& tech, const std::string& cell, const std::string& view);

struct NetStatus {
    std::string name;
    int terminals = 0;
    int groups = 0;  // separately wired groups of its terminals: 1 is connected
    std::vector<Rect> flightLines;  // from group to group: x0, y0 to x1, y1, in database units
};

struct ConnectivityReport {
    std::vector<NetStatus> nets;  // sorted by name
    std::vector<std::pair<std::string, std::string>> shorts;
    bool clean() const;
};

// `connectivity` is the view's prop written by layout_generate, as JSON text. Terminals are the rectangles the view's
// instances and pins declare; what joins them is the metal and cuts of the view and of all it places.
// ponytail: a slanted polygon counts as its bounding box, so it can read as touching what it only passes near; LVS decides.
ConnectivityReport checkConnectivity(oadb::Workspace& ws, const std::string& library, const Tech& tech, const std::string& cell, const std::string& view);

}  // namespace layout
