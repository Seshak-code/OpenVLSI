#pragma once
// The checks of a process that brings no decks of its own. The first is of its design rules: a KLayout DRC script made from what its kit says of its metals, vias and rules.
#include "layout/tech.h"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace layout {

// Run as klayout -b -r <script> -rd in_gds=... -rd report_file=..., as the PDKs' decks are
std::string rulesDeck(const Tech& t);

// A comparison with the schematic for a process that brings no LVS deck: each generated device is a box known by the labels on its terminals (boxes: its cell's name,
// its terminals), and what is compared is the metal that joins them. transistors: boxes whose S and D may trade places. Run with -rd input, schematic, topcell,
// report, target_netlist, as IHP's deck is
std::string boxesDeck(const Tech& t, const std::map<std::string, std::vector<std::string>>& boxes, const std::set<std::string>& transistors);

}  // namespace layout
