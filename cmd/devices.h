#pragma once
// A device as its process's kit has it drawn: by one of the recipes of layout/pcell.h, or by a script of the kit's own (docs/kits.md).
#include "layout/pcell.h"

#include <functional>
#include <string>

namespace cmd {

struct DrawnDevice {
    const layout::DeviceSpec* spec;
    std::string master;                  // the cell's name: everything it was drawn from is in it, so the same again is the same cell
    layout::Generated g;
    int64_t w = 0, l = 0;                // database units; 0 for a script's
    int ng = 1;
};

// value: a parameter of the instance as the schematic has it ("1u"), "" none. who: for messages, "M1"
DrawnDevice drawDevice(const layout::Tech& t, const layout::DeviceSpec& d, const std::function<std::string(const std::string&)>& value, const std::vector<std::string>& params, const std::string& who);

int64_t lengthOf(const std::string& text, const std::string& what, const layout::Tech& t);  // "1u", "0.13u", "740n", "1e-6" to database units on the grid
std::string mosMaster(const layout::Tech& t, const layout::DeviceSpec& d, int64_t w, int64_t l, int ng);
std::string mirrorMaster(const layout::Tech& t, const layout::DeviceSpec& d, int64_t fingerWidth, int64_t l, const std::vector<int>& ng);
std::string twoEndedMaster(const layout::Tech& t, const layout::DeviceSpec& d, int64_t w, int64_t l);  // a resistor's or a capacitor's

}  // namespace cmd
