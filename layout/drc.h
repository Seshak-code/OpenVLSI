#pragma once
// A design rule check for a process that brings no deck of its own: a KLayout DRC script made from what its kit says of its metals, vias and rules.
#include "layout/tech.h"

#include <string>

namespace layout {

// Run as klayout -b -r <script> -rd in_gds=... -rd report_file=..., as the PDKs' decks are
std::string rulesDeck(const Tech& t);

}  // namespace layout
