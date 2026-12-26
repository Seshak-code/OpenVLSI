#pragma once
// A cell's behaviour in Verilog-A: its text read for what a netlist and a symbol need, and compiled by OpenVAF into the OSDI file TreeSPICE loads
#include <string>
#include <vector>

namespace sim {

struct VerilogA {
    struct Port { std::string name, direction; };  // input, output or inputOutput
    std::string module;
    std::vector<Port> ports;  // in the module's order, which is the order of a netlist's nodes
    std::vector<std::string> parameters;
};
VerilogA readVerilogA(const std::string& source);  // the first module; throws when there is none or a port has no direction

std::string findOpenVaf();  // $OPENVAF, openvaf-r or openvaf on the PATH, then ~/eda/bin; "" when there is none
// source compiled into dir (made if need be) and the .osdi's path; once for each text. Throws with the compiler's messages
std::string compileVerilogA(const std::string& source, const std::string& dir);
std::string compileVerilogAFile(const std::string& file, const std::string& dir);  // the same of a file, what it includes looked for beside it: a published model is many files, whose ports need not read here

}  // namespace sim
