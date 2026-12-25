// The capacitance of wires from their cross-section, by solving for the charge on them: what an extraction needs where the process
// gives no value (between two nets), or gives it for a wire alone (to ground, beside or below another).
#pragma once
#include <vector>

namespace layout {

struct Bar { double left, right, bottom, top; };  // a wire's cross-section, um; the ground plane is at height 0

// fF per um of length: between bars i and j at [i][j], and from a bar to ground at [i][i]. One dielectric, everywhere above the plane.
std::vector<std::vector<double>> capacitance(const std::vector<Bar>& bars, double relativePermittivity);

}  // namespace layout
