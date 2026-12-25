#pragma once
// Wires for a generated layout: every net's terminals joined on the process's metals, by its own rules.
#include "layout/connectivity.h"

#include <atomic>
#include <map>
#include <string>
#include <vector>

namespace layout {

struct RouteOptions {
    std::vector<std::string> nets;           // these alone; empty: every net with something left to join
    std::map<std::string, int64_t> widths;   // how wide a net's wires may be where there is room, database units, with as many cuts to a via as that fits; else the metal's least
    std::map<std::string, std::string> shields;  // a quiet net -> the net (a ground) whose wires run along both sides of its own, wherever there is room
    int top = 3;                             // the highest metal, an index; a net whose terminal is above it goes that far
    int64_t step = 0;                        // the grid the wires' centres are on
    const std::atomic<bool>* cancel = nullptr;
};

struct RoutedNet { std::string name; double um = 0; int vias = 0; std::vector<oadb::LayoutShape> shapes; std::string mirrors; double shielded = 0; };  // mirrors: the net whose wires its own mirror, or ""; shielded: um of its wires' sides with a shield along them
struct RouteResult {
    std::vector<RoutedNet> nets;       // joined whole
    std::vector<std::string> failed;   // no way was found: nothing is drawn for them
};

// In a view generated about an axis, two nets whose devices' terminals mirror each other's are joined alike, one the mirror image of the other; with their pins where those mirror too.
// The cell's own shapes and all it places stay as they are and are kept clear of; wires a net already has are used.
RouteResult route(oadb::Workspace& ws, const std::string& library, const Tech& tech, const std::string& cell, const std::string& view, const RouteOptions& options);

}  // namespace layout
