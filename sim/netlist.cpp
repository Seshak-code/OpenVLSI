#include "sim/netlist.h"

#include <functional>

#include "sch/schematic.h"
#include "sim/calc.h"
#include "sim/veriloga.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace sim {

namespace {

using oadb::Error;

QJsonValue parsed(const std::string& text) {  // a stored JSON value (scalars included)
    return QJsonDocument::fromJson(QByteArray("[") + QByteArray::fromStdString(text) + "]").array().at(0);
}
std::string upper(std::string s) {
    for (auto& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}
std::string str(const QJsonValue& v) {
    if (v.isString()) return v.toString().toStdString();
    if (v.isDouble()) {
        std::ostringstream o;
        o.precision(17);
        o << v.toDouble();
        return o.str();
    }
    return "";
}
bool startsWith(const std::string& s, const std::string& p) { return upper(s).rfind(upper(p), 0) == 0; }

struct Netlister {
    oadb::Workspace& ws;
    std::vector<std::string> viewList{"spice", "schematic"};
    bool own = false;                          // a config's list; without one a cell with neither may be Verilog-A alone
    std::map<std::string, std::string> bindings;
    std::map<std::string, std::string> instances;  // an instance's path from the top -> its view
    std::set<std::string> met;                     // of those, the ones there are
    std::set<std::string> globals;
    std::string subckts;                       // definitions, each after the ones it uses
    std::map<std::string, std::string> names;  // SUBCKT NAME -> lib/cell/view
    std::vector<std::string> stack;            // the schematics being netlisted, outermost first
    std::vector<Model> models;
    std::map<std::string, std::string> params;  // the primitives' .param defaults

    // "spice" (a primitive) or the schematic view an instance of lib/cell descends into
    std::string switchView(const std::string& lib, const std::string& cell) {
        oadb::Library& l = ws.library(lib);
        const auto b = bindings.find(lib + "/" + cell);
        return viewAmong(lib, cell, b == bindings.end() ? viewList : std::vector<std::string>{b->second}, b != bindings.end());
    }
    // and an instance's, which its own binding may set
    std::string viewAt(const std::string& path, const std::string& lib, const std::string& cell) {
        const auto b = instances.find(path);
        if (b == instances.end()) return switchView(lib, cell);
        met.insert(path);
        return viewAmong(lib, cell, {b->second}, true);
    }
    std::string viewAmong(const std::string& lib, const std::string& cell, const std::vector<std::string>& tries, bool bound) {
        oadb::Library& l = ws.library(lib);
        for (const auto& v : tries) {
            if (v == "spice") {
                if (l.cellProp(cell, "spice")) return v;
                continue;
            }
            for (const auto& info : l.views(cell))
                if (info.name == v && (info.type == "schematic" || info.type == "extracted" || info.type == "veriloga")) return v;
        }
        if (!own && !bound)
            for (const auto& info : l.views(cell)) if (info.type == "veriloga") return info.name;
        std::string list;
        for (const auto& v : tries) list += (list.empty() ? "" : " ") + v;
        throw Error("netlist: " + lib + "/" + cell + (bound ? " is bound to '" + list + "', which is not" : " has none of the views")
                    + " (" + list + ") a netlist can use: a schematic, extracted or veriloga view, or spice with a spice cell property");
    }

    // a net's SPICE node
    std::string node(const std::string& net, const std::string& where) {
        if (net.find_first_of("(),=\"'") != std::string::npos) throw Error("netlist: " + where + ": net " + net + " has a character SPICE cannot take");
        if (!net.empty() && net.back() == '!') {
            if (net == "gnd!") return "0";
            globals.insert(net);
            return net;
        }
        if (upper(net) == "0" || upper(net) == "GND")
            throw Error("netlist: " + where + ": the local net " + net + " would be SPICE's ground; name it gnd! for ground, or rename it");
        return net;
    }

    std::string expand(const std::string& tmpl, const oadb::Instance& i, const std::map<std::string, std::string>& nets,
                       const QJsonObject& defaults, const std::string& where) {
        std::string out;
        for (size_t k = 0; k < tmpl.size(); ++k) {
            // its matching ']': a pin of a bus ([|req_msg[3]]) holds a pair of its own
            size_t close = std::string::npos;
            for (size_t at = k, depth = 0; tmpl[k] == '[' && at < tmpl.size(); ++at) {
                if (tmpl[at] == '[') ++depth;
                else if (tmpl[at] == ']' && --depth == 0) { close = at; break; }
            }
            if (close == std::string::npos || close == k + 1 || (tmpl[k + 1] != '|' && tmpl[k + 1] != '@')) {
                out += tmpl[k];
                continue;
            }
            const char kind = tmpl[k + 1];
            const std::string field = tmpl.substr(k + 2, close - k - 2);
            k = close;
            if (kind == '|') {
                const auto n = nets.find(field);
                if (n == nets.end()) throw Error("netlist: " + where + ": the spice template names pin " + field + ", which the symbol lacks");
                out += n->second;
                continue;
            }
            const size_t colon = field.find(':');
            const std::string p = field.substr(0, colon);
            std::string v;
            bool has = true;
            if (p == "instanceName") v = i.name;
            else if (p == "cellName") v = i.cell;
            else if (const auto it = i.params.find(p); it != i.params.end()) v = it->second;
            else if (defaults.contains(QString::fromStdString(p))) v = str(defaults[QString::fromStdString(p)]);
            else has = false;
            if (has && (v.empty() || std::any_of(v.begin(), v.end(), [](unsigned char c) { return std::isspace(c) || c < 0x20; })))
                throw Error("netlist: " + where + ": parameter " + p + " = '" + v + "' is empty or holds spaces");
            if (colon == std::string::npos) {
                if (!has) throw Error("netlist: " + where + ": no value for parameter " + p + " (the instance's, or the cell's params default)");
                out += v;
            } else if (has) {
                std::string text = field.substr(colon + 1);
                if (text == "um") {  // a length as a plain number of microns, for models that take one
                    std::ostringstream number;
                    number.precision(9);
                    number << siNumber(v) * 1e6;
                    out += number.str();
                    continue;
                }
                for (size_t at; (at = text.find('%')) != std::string::npos;) text.replace(at, 1, v);
                out += text;
            }
        }
        std::istringstream words(out);  // single spaces
        std::string w, line;
        while (words >> w) line += (line.empty() ? "" : " ") + w;
        return line;
    }

    std::vector<std::string> ports(const std::string& lib, const std::string& cell, const std::string& view) {
        std::vector<std::string> out;
        if (ws.library(lib).viewType(cell, view) == "extracted") {  // as its extraction recorded them: its schematic's
            const auto stored = ws.library(lib).prop(cell, view, "ports");
            if (!stored) throw Error("netlist: " + lib + "/" + cell + "/" + view + " has no ports: extract it again (verify_extract)");
            for (const auto& p : parsed(*stored).toArray()) out.push_back(p.toString().toStdString());
            return out;
        }
        for (const auto& p : sch::pins(ws.library(lib), cell, view)) out.push_back(p.name);  // sorted by name
        return out;
    }

    // the element lines of a schematic
    std::string body(const std::string& lib, const std::string& cell, const std::string& view, const std::string& path = "") {
        const std::string self = lib + "/" + cell + "/" + view;
        const sch::Connectivity k = sch::extract(ws, lib, cell, view);
        if (!k.ok()) {
            std::string all;
            for (const auto& e : k.errors) all += "; " + e;
            throw Error("netlist: " + self + " does not check:" + all.substr(1));
        }
        std::map<std::string, std::string> nodes;  // NODE -> net, for nets SPICE would merge
        for (const auto& n : k.nets) {
            const std::string s = node(n.name, self);
            if (const auto [it, fresh] = nodes.emplace(upper(s), n.name); !fresh && it->second != n.name)
                throw Error("netlist: " + self + ": nets " + it->second + " and " + n.name + " are one node to SPICE (it ignores case)");
        }
        std::ostringstream o;
        std::map<std::string, std::string> elements;  // ELEMENT -> instance
        for (const auto& i : sch::instances(ws.library(lib), cell, view)) {
            const std::string where = self + " instance " + i.name;
            std::map<std::string, std::string> nets;
            if (const auto it = k.instanceNets.find(i.name); it != k.instanceNets.end())
                for (const auto& [pin, net] : it->second) nets[pin] = node(net, where);
            const std::string here = path.empty() ? i.name : path + "/" + i.name, sw = viewAt(here, i.lib, i.cell);
            std::string element;
            if (sw == "spice") {
                const QJsonObject spice = parsed(*ws.library(i.lib).cellProp(i.cell, "spice")).toObject();
                const std::string prefix = spice["prefix"].toString().toStdString(), tmpl = spice["template"].toString().toStdString();
                if (prefix.empty() || !std::isalpha((unsigned char)prefix[0]) || tmpl.empty())
                    throw Error("netlist: " + i.lib + "/" + i.cell + ": its spice property needs a prefix (a letter) and a template");
                const auto d = ws.library(i.lib).cellProp(i.cell, "params");
                for (const auto& m : spice["models"].toArray()) {
                    const Model md{m.toObject()["file"].toString().toStdString(), m.toObject()["section"].toString().toStdString()};
                    if (md.file.empty()) throw Error("netlist: " + i.lib + "/" + i.cell + ": a spice model needs a file");
                    if (std::none_of(models.begin(), models.end(), [&](const Model& x) { return x.file == md.file; })) models.push_back(md);
                }
                const QJsonObject g = spice["globals"].toObject();
                for (auto it = g.begin(); it != g.end(); ++it) params[it.key().toStdString()] = str(it.value());
                element = startsWith(i.name, prefix) ? i.name : prefix + i.name;
                o << element << " " << expand(tmpl, i, nets, d ? parsed(*d).toObject() : QJsonObject(), where) << "\n";
            } else if (ws.library(i.lib).viewType(i.cell, sw) == "veriloga") {
                // A module of its own: OSDI's N element on its ports in their order, its parameters on a model card
                oadb::Library& l = ws.library(i.lib);
                const auto source = l.prop(i.cell, sw, "source");
                if (!source) throw Error("netlist: " + i.lib + "/" + i.cell + "/" + sw + " has no text yet (veriloga_set)");
                const std::string text = parsed(*source).toString().toStdString();
                VerilogA module;
                try {
                    module = readVerilogA(text);
                    const Model md{compileVerilogA(text, (std::filesystem::absolute(std::filesystem::path(ws.file()).parent_path()) / "veriloga" / (i.lib + "_" + i.cell)).string()), ""};
                    if (std::none_of(models.begin(), models.end(), [&](const Model& x) { return x.file == md.file; })) models.push_back(md);
                } catch (const std::exception& e) {
                    throw Error("netlist: " + i.lib + "/" + i.cell + "/" + sw + " does not compile: " + e.what());
                }
                element = startsWith(i.name, "N") ? i.name : "N" + i.name;
                o << element;
                for (const auto& p : module.ports) {
                    if (!nets.count(p.name)) throw Error("netlist: " + where + ": the symbol has no pin " + p.name + ", which module " + module.module + " has");
                    o << " " << nets.at(p.name);
                }
                if (nets.size() != module.ports.size()) throw Error("netlist: " + where + ": the symbol has pins that module " + module.module + " has not");
                o << " " << module.module << "_" << i.name << "\n.model " << module.module << "_" << i.name << " " << module.module;
                for (const auto& [k, v] : i.params) {
                    if (std::find(module.parameters.begin(), module.parameters.end(), k) == module.parameters.end()) throw Error("netlist: " + where + ": module " + module.module + " has no parameter " + k);
                    if (v.empty() || std::any_of(v.begin(), v.end(), [](unsigned char c) { return std::isspace(c) || c < 0x20; })) throw Error("netlist: " + where + ": parameter " + k + " = '" + v + "' is empty or holds spaces");
                    o << " " << k << "=" << v;
                }
                o << "\n";
            } else {
                if (!i.params.empty())
                    throw Error("netlist: " + where + ": parameters on a subcircuit instance are not supported yet");
                const std::vector<std::string> sub = ports(i.lib, i.cell, sw), sym = ports(i.lib, i.cell, i.view);
                if (sub != sym)
                    throw Error("netlist: " + where + ": the pins of " + i.lib + "/" + i.cell + "/" + i.view + " differ from its " + sw + "'s");
                const std::string name = define(i.lib, i.cell, sw, here);
                element = startsWith(i.name, "X") ? i.name : "X" + i.name;
                o << element;
                for (const auto& p : sub) o << " " << nets.at(p);
                o << " " << name << "\n";
            }
            if (const auto [it, fresh] = elements.emplace(upper(element), i.name); !fresh)
                throw Error("netlist: " + self + ": instances " + it->second + " and " + i.name + " are one element to SPICE (" + element + ")");
        }
        return o.str();
    }

    // a schematic as a .subckt (once); its name: the cell's, or, for an instance bound to another view than its cell's, that and the view's, and for one with a binding
    // below it, that and its path
    std::string define(const std::string& lib, const std::string& cell, const std::string& view, const std::string& path = "") {
        std::string key = lib + "/" + cell + "/" + view, name = cell;
        const auto below = instances.lower_bound(path + "/");
        const bool deep = !path.empty() && below != instances.end() && below->first.rfind(path + "/", 0) == 0;
        if (deep && ws.library(lib).viewType(cell, view) == "extracted") throw Error("netlist: the config binds " + below->first + ", but " + path + " is on its extracted view, whose instances are not bound one by one");
        std::string usual;
        try {
            usual = path.empty() ? view : switchView(lib, cell);
        } catch (const Error&) {
        }
        if (deep) name += "__" + path, key += " at " + path;
        else if (view != usual) name += "__" + view;
        for (char& ch : name)
            if (!std::isalnum((unsigned char)ch) && ch != '_' && name.size() > cell.size()) ch = '_';
        if (std::find(stack.begin(), stack.end(), key) != stack.end()) throw Error("netlist: " + key + " contains itself");
        if (const auto it = names.find(upper(name)); it != names.end()) {
            if (it->second != key) throw Error("netlist: " + it->second + " and " + key + " would both be subcircuit " + name);
            return name;
        }
        std::string lines;
        if (ws.library(lib).viewType(cell, view) == "extracted") {
            // A layout's own netlist, as verify_extract wrote it: its elements, and the model files and parameters they need
            oadb::Library& l = ws.library(lib);
            const auto text = l.prop(cell, view, "netlist");
            if (!text) throw Error("netlist: " + key + " holds no netlist: extract it again (verify_extract)");
            lines = parsed(*text).toString().toStdString();
            for (const auto& m : parsed(l.prop(cell, view, "models").value_or("[]")).toArray()) {
                const Model md{m.toObject()["file"].toString().toStdString(), m.toObject()["section"].toString().toStdString()};
                if (std::none_of(models.begin(), models.end(), [&](const Model& x) { return x.file == md.file; })) models.push_back(md);
            }
            const QJsonObject g = parsed(l.prop(cell, view, "globals").value_or("{}")).toObject();
            for (auto it = g.begin(); it != g.end(); ++it) params[it.key().toStdString()] = str(it.value());
            // The cells its lines place, each resolved through the config as any instance is
            stack.push_back(key);
            for (const auto& p : parsed(l.prop(cell, view, "places").value_or("[]")).toArray()) {
                const std::string pl = p.toObject()["library"].toString().toStdString(), pc = p.toObject()["cell"].toString().toStdString();
                const std::string sw = switchView(pl, pc);
                if (sw == "spice") {
                    // A cell whose netlist is its own (a PDK cell): the subcircuit its model files define, under its own name
                    const QJsonObject spice = parsed(*ws.library(pl).cellProp(pc, "spice")).toObject();
                    for (const auto& m : spice["models"].toArray()) {
                        const Model md{m.toObject()["file"].toString().toStdString(), m.toObject()["section"].toString().toStdString()};
                        if (std::none_of(models.begin(), models.end(), [&](const Model& x) { return x.file == md.file; })) models.push_back(md);
                    }
                    const QJsonObject g = spice["globals"].toObject();
                    for (auto it = g.begin(); it != g.end(); ++it) params[it.key().toStdString()] = str(it.value());
                    continue;
                }
                define(pl, pc, sw);
            }
            stack.pop_back();
        } else {
            stack.push_back(key);
            lines = body(lib, cell, view, path);
            stack.pop_back();
        }
        names[upper(name)] = key;
        std::string head = ".subckt " + name;
        for (const auto& p : ports(lib, cell, view)) head += " " + node(p, key);
        subckts += head + "\n" + lines + ".ends " + name + "\n";
        return name;
    }
};

}  // namespace

std::string modelCard(const Model& m) {
    const bool osdi = m.file.size() > 5 && m.file.compare(m.file.size() - 5, 5, ".osdi") == 0;
    if (osdi) return ".osdi \"" + m.file + "\"";
    return m.section.empty() ? ".include \"" + m.file + "\"" : ".lib \"" + m.file + "\" " + m.section;
}

std::string primitiveLine(oadb::Workspace& ws, const oadb::Instance& i, const std::map<std::string, std::string>& nets) {
    const std::string where = "instance " + i.name + " of " + i.lib + "/" + i.cell;
    const auto stored = ws.library(i.lib).cellProp(i.cell, "spice");
    if (!stored) throw Error("netlist: " + where + ": the cell has no spice property");
    const QJsonObject spice = parsed(*stored).toObject();
    const std::string prefix = spice["prefix"].toString().toStdString(), tmpl = spice["template"].toString().toStdString();
    if (prefix.empty() || tmpl.empty()) throw Error("netlist: " + where + ": its spice property needs a prefix and a template");
    const auto d = ws.library(i.lib).cellProp(i.cell, "params");
    Netlister n{ws};
    return (startsWith(i.name, prefix) ? i.name : prefix + i.name) + " " + n.expand(tmpl, i, nets, d ? parsed(*d).toObject() : QJsonObject(), where);
}

std::string netlist(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view) {
    const Deck d = deck(ws, lib, cell, view);
    std::string out = d.text;
    for (const auto& [k, v] : d.globals) out += ".param " + k + "=" + v + "\n";
    for (const auto& m : d.models) out += modelCard(m) + "\n";
    return out;
}

namespace {
// lib/cell/view's netlister and the schematic it starts from; needTop false leaves a config with no top as tl "" for an editor
Netlister configured(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view, std::string& tl, std::string& tc, std::string& tv, bool needTop) {
    Netlister n{ws};
    tl = lib, tc = cell, tv = view;
    const std::string type = ws.library(lib).viewType(cell, view);
    if (type == "config") {
        oadb::Library& l = ws.library(lib);
        const auto top = l.prop(cell, view, "top");
        const QString t = top ? parsed(*top).toString() : QString();
        const QStringList parts = t.split('/');
        if (parts.size() != 3 && (needTop || !t.isEmpty())) throw Error("netlist: config " + lib + "/" + cell + "/" + view + " needs a top: \"lib/cell/view\"");
        if (parts.size() == 3) tl = parts[0].toStdString(), tc = parts[1].toStdString(), tv = parts[2].toStdString();
        else tl.clear();
        if (const auto vl = l.prop(cell, view, "viewList")) {
            n.viewList.clear(), n.own = true;
            for (const auto& v : parsed(*vl).toArray()) n.viewList.push_back(v.toString().toStdString());
            if (n.viewList.empty()) throw Error("netlist: config " + cell + "/" + view + ": an empty viewList");
        }
        if (const auto b = l.prop(cell, view, "bindings")) {
            const QJsonObject o = parsed(*b).toObject();
            for (auto it = o.begin(); it != o.end(); ++it) n.bindings[it.key().toStdString()] = it.value().toString().toStdString();
        }
        if (const auto i = l.prop(cell, view, "instances")) {
            const QJsonObject o = parsed(*i).toObject();
            for (auto it = o.begin(); it != o.end(); ++it) n.instances[it.key().toStdString()] = it.value().toString().toStdString();
        }
    } else if (type != "schematic") {
        throw Error("netlist: " + lib + "/" + cell + "/" + view + " is a " + type + " view, not a schematic or config");
    }
    if (!tl.empty() && ws.library(tl).viewType(tc, tv) != "schematic") throw Error("netlist: the top " + tl + "/" + tc + "/" + tv + " is not a schematic");
    return n;
}
}  // namespace

ConfigInfo configInfo(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view) {
    std::string tl, tc, tv;
    Netlister n = configured(ws, lib, cell, view, tl, tc, tv, false);
    ConfigInfo info{tl.empty() ? std::string() : tl + "/" + tc + "/" + tv, n.viewList, n.bindings, n.instances, {}};
    if (tl.empty()) return info;
    std::map<std::string, size_t> at;
    std::set<std::string> walked;
    std::function<void(const std::string&, const std::string&, const std::string&)> walk;
    // A cell met through its schematic (each instance) or its extraction (each cell its netlist places, counted once)
    const auto meet = [&](const std::string& l, const std::string& c, int count) {
        const std::string key = l + "/" + c;
        const auto [slot, fresh] = at.emplace(key, info.cells.size());
        if (fresh) {
            ConfigCell cellInfo{l, c, 0, {}, "", "", n.bindings.count(key) > 0};
            oadb::Library& master = ws.library(l);
            if (master.cellProp(c, "spice")) cellInfo.views.push_back("spice");
            for (const auto& known : master.views(c))
                if (known.type == "schematic" || known.type == "extracted" || known.type == "veriloga") cellInfo.views.push_back(known.name);
            try {
                cellInfo.uses = n.switchView(l, c);
            } catch (const std::exception& e) {
                cellInfo.error = e.what();
            }
            info.cells.push_back(cellInfo);
        }
        ConfigCell& entry = info.cells[slot->second];
        entry.placed += count;
        if (!entry.uses.empty() && entry.uses != "spice") walk(l, c, entry.uses);
    };
    walk = [&](const std::string& l, const std::string& c, const std::string& v) {
        if (!walked.insert(l + "/" + c + "/" + v).second) return;
        if (ws.library(l).viewType(c, v) == "extracted") {
            for (const auto& p : parsed(ws.library(l).prop(c, v, "places").value_or("[]")).toArray()) meet(p.toObject()["library"].toString().toStdString(), p.toObject()["cell"].toString().toStdString(), 1);
            return;
        }
        for (const auto& i : ws.library(l).instances(c, v)) meet(i.lib, i.cell, (int)sch::bits(i.name).size());
    };
    walk(tl, tc, tv);
    return info;
}

Deck deck(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view) {
    std::string tl, tc, tv;
    Netlister n = configured(ws, lib, cell, view, tl, tc, tv, true);
    n.stack.push_back(tl + "/" + tc + "/" + tv);
    const std::string top = n.body(tl, tc, tv);
    for (const auto& [path, bound] : n.instances)
        if (!n.met.count(path)) throw Error("netlist: the config binds instance " + path + " to " + bound + ", and " + tl + "/" + tc + "/" + tv + " has no instance there");
    std::string out = "* " + tl + "/" + tc + "/" + tv + " (OpenVLSI)\n";
    if (!n.globals.empty()) {
        out += ".global";
        for (const auto& g : n.globals) out += " " + g;
        out += "\n";
    }
    return {out + n.subckts + top, n.models, n.params};
}

}  // namespace sim
