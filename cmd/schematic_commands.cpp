// The schematic and symbol editors' commands: what their tools do, callable from the GUI, scripts and MCP alike
#include "cmd/registry.h"
#include "layout/tech.h"
#include "layout/pcell.h"
#include "oadb/oadb.h"
#include "sch/schematic.h"
#include "sim/calc.h"

#include <QJsonDocument>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace cmd {

namespace {

std::string s(const QJsonObject& a, const char* key) { return a[key].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }
oadb::Library& lib(Context& c, const QJsonObject& a) { return c.workspace.library(s(a, "library")); }

const QJsonObject kLib = param("string", "library name"), kCell = param("string", "cell name"),
                  kView = param("string", "view name");
const QJsonObject kCoord = param("integer", "coordinate, in database units");
const QJsonObject kPoints = {{"type", "array"}, {"description", "points [[x, y], ...], in database units"},
                             {"items", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "integer"}}}}}};
// [{kind, key}]: an instance by name, the others by id
const QJsonObject kObjects = {
    {"type", "array"}, {"description", "objects: [{kind, key}], an instance's key its name, the others' their id"},
    {"items", QJsonObject{{"type", "object"},
                          {"properties", QJsonObject{{"kind", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"shape", "pin", "instance", "wire", "label"}}}},
                                                     {"key", QJsonObject{{"description", "the instance's name, or the object's id"}}}}},
                          {"required", QJsonArray{"kind", "key"}}}}};
const QJsonObject kOrient = {{"type", "string"}, {"description", "orientation"},
                             {"enum", QJsonArray{"R0", "R90", "R180", "R270", "MX", "MY", "MXR90", "MYR90"}}};

oadb::Point point(const QJsonValue& v) {
    const QJsonArray a = v.toArray();
    if (a.size() != 2) throw std::invalid_argument("a point is [x, y]");
    return {(int64_t)a[0].toDouble(), (int64_t)a[1].toDouble()};
}
std::vector<oadb::Point> points(const QJsonValue& v) {
    std::vector<oadb::Point> out;
    for (const auto& p : v.toArray()) out.push_back(point(p));
    return out;
}
std::vector<std::pair<std::string, std::string>> objects(const QJsonValue& v) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& o : v.toArray()) {
        const QJsonValue k = o.toObject()["key"];
        if (!k.isString() && !k.isDouble()) throw std::invalid_argument("an object's key is its name or its id");
        out.emplace_back(o.toObject()["kind"].toString().toStdString(),
                         k.isString() ? k.toString().toStdString() : std::to_string((long long)k.toDouble()));
    }
    if (out.empty()) throw std::invalid_argument("no objects given");
    return out;
}
QJsonArray json(const std::vector<oadb::Point>& ps) {
    QJsonArray a;
    for (const auto& p : ps) a.append(QJsonArray{(double)p.x, (double)p.y});
    return a;
}
QJsonValue parsed(const std::string& text) {  // stored JSON text -> value (scalars included)
    return QJsonDocument::fromJson(QByteArray("[") + QByteArray::fromStdString(text) + "]").array().at(0);
}
std::string text(const QJsonValue& v) {
    const QByteArray a = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
    return a.mid(1, a.size() - 2).toStdString();
}

// The view's objects as JSON: what an editor (or an agent) reads back
QJsonObject viewJson(oadb::Library& l, const std::string& cell, const std::string& view) {
    QJsonArray pins, insts, wires, labels, shapes;
    for (const auto& p : l.pins(cell, view))
        pins.append(QJsonObject{{"id", (double)p.id}, {"name", q(p.name)}, {"direction", q(p.direction)}, {"at", json({p.at})[0]}});
    std::map<QString, QJsonValue> matched;  // by a layout constraint: with whom
    for (const auto& v : QJsonDocument::fromJson(QByteArray::fromStdString(l.prop(cell, view, "constraints").value_or("[]"))).array()) {
        const QJsonArray all = v.toObject()["instances"].toArray();
        for (const auto& one : all) {
            QStringList others;
            for (const auto& n : all) if (n != one) others << n.toString();
            matched[one.toString()] = others.join(", ");
        }
    }
    for (const auto& i : l.instances(cell, view)) {
        QJsonObject params;
        for (const auto& [k, v] : i.params) params[q(k)] = q(v);
        insts.append(QJsonObject{{"name", q(i.name)}, {"master", q(i.lib + "/" + i.cell + "/" + i.view)}, {"at", json({i.at})[0]},
                                 {"orient", q(i.orient)}, {"params", params}});
        if (const auto m = matched.find(q(i.name)); m != matched.end()) {
            QJsonObject o = insts.last().toObject();
            o["matched"] = m->second;
            insts.replace(insts.size() - 1, o);
        }
    }
    for (const auto& w : l.wires(cell, view)) wires.append(QJsonObject{{"id", (double)w.id}, {"points", json(w.points)}});
    for (const auto& b : l.labels(cell, view))
        labels.append(QJsonObject{{"id", (double)b.id}, {"name", q(b.name)}, {"at", json({b.at})[0]}});
    for (const auto& h : l.shapes(cell, view))
        shapes.append(QJsonObject{{"id", (double)h.id}, {"kind", q(h.kind)}, {"layer", q(h.layer)}, {"points", json(h.points)}, {"text", q(h.text)},
                                  {"justify", q(h.justify)}});
    return {{"type", q(l.viewType(cell, view))}, {"pins", pins}, {"instances", insts}, {"wires", wires}, {"labels", labels}, {"shapes", shapes}};
}

}  // namespace

void addSchematicCommands(Registry& r) {
    r.add({"cell_prop_set", "Sets a cell property (CDF parameters, simulator info, instNamePrefix, ...) to a JSON value.",
           object({{"library", kLib}, {"cell", kCell}, {"key", param("string", "property name")}, {"value", param("", "any JSON value")}}),
           [](Context& c, const QJsonObject& a) {
               lib(c, a).setCellProp(s(a, "cell"), s(a, "key"), text(a["value"]));
               return a["value"];
           }});
    r.add({"cell_prop_get", "Returns a cell property.", object({{"library", kLib}, {"cell", kCell}, {"key", param("string", "property name")}}),
           [](Context& c, const QJsonObject& a) {
               const auto v = lib(c, a).cellProp(s(a, "cell"), s(a, "key"));
               if (!v) throw std::runtime_error("no property '" + s(a, "key") + "' on cell " + s(a, "cell"));
               return parsed(*v);
           }, true});

    r.add({"view_get", "Returns a schematic's or symbol's objects: pins, instances (matched: those a constraint draws it with), wires, labels, shapes.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}}),
           [](Context& c, const QJsonObject& a) { return QJsonValue(viewJson(lib(c, a), s(a, "cell"), s(a, "view"))); }, true});
    r.add({"shape_add", "Adds a drawing shape (line, rect, polygon, ellipse, label) to a symbol or schematic; returns its id.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView},
                   {"kind", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"line", "rect", "polygon", "ellipse", "label"}}, {"description", "shape kind"}}},
                   {"points", kPoints}},
                  {{"layer", param("string", "drawing layer (default device)")}, {"text", param("string", "a label's text")},
                   {"justify", QJsonObject{{"type", "string"}, {"description", "a label's justification (default centerLeft)"},
                                           {"enum", QJsonArray{"upperLeft", "upperCenter", "upperRight", "centerLeft", "centerCenter",
                                                               "centerRight", "lowerLeft", "lowerCenter", "lowerRight"}}}}}),
           [](Context& c, const QJsonObject& a) {
               const std::string layer = a.contains("layer") ? s(a, "layer") : "device";
               return QJsonValue((double)lib(c, a).addShape(s(a, "cell"), s(a, "view"), {0, s(a, "kind"), layer, points(a["points"]), s(a, "text"), s(a, "justify")}));
           }});
    r.add({"pin_add", "Adds a pin (a symbol's terminal or a schematic's port), d<3:0> for a bus's; returns its id.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"name", param("string", "pin name")},
                   {"direction", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"input", "output", "inputOutput"}}, {"description", "direction"}}},
                   {"x", kCoord}, {"y", kCoord}}),
           [](Context& c, const QJsonObject& a) {
               sch::bits(s(a, "name"));  // a bus's name it can read, or it throws
               return QJsonValue((double)lib(c, a).addPin(s(a, "cell"), s(a, "view"),
                                                          {0, s(a, "name"), s(a, "direction"), {(int64_t)a["x"].toDouble(), (int64_t)a["y"].toDouble()}}));
           }});
    r.add({"instance_add", "Places an instance of a master symbol in a schematic; returns its name (by the master's "
                           "instNamePrefix, else I, and the next free number, unless given; I0<3:0> is an array of four).",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"master_library", kLib}, {"master_cell", kCell},
                   {"x", kCoord}, {"y", kCoord}},
                  {{"master_view", param("string", "the master's view (default symbol)")}, {"orient", kOrient},
                   {"name", param("string", "instance name")}, {"params", param("object", "parameter values (strings)")}}),
           [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const std::string ml = s(a, "master_library"), mc = s(a, "master_cell"),
                                 mv = a.contains("master_view") ? s(a, "master_view") : "symbol";
               if (c.workspace.library(ml).viewType(mc, mv) != "symbol")
                   throw std::runtime_error(ml + "/" + mc + "/" + mv + " is not a symbol");
               std::string name = s(a, "name");
               if (name.empty()) {
                   std::string prefix = "I";
                   if (const auto p = c.workspace.library(ml).cellProp(mc, "instNamePrefix")) prefix = parsed(*p).toString().toStdString();
                   std::set<std::string> taken;
                   for (const auto& i : l.instances(s(a, "cell"), s(a, "view"))) taken.insert(i.name);
                   int k = 0;
                   do name = prefix + std::to_string(k++); while (taken.count(name));
               }
               sch::bits(name);
               std::map<std::string, std::string> params;
               const QJsonObject po = a["params"].toObject();
               for (auto it = po.begin(); it != po.end(); ++it) {
                   if (!it.value().isString()) throw std::invalid_argument("parameter " + it.key().toStdString() + ": a value is a string");
                   params[it.key().toStdString()] = it.value().toString().toStdString();
               }
               l.addInstance(s(a, "cell"), s(a, "view"), {0, name, ml, mc, mv, {(int64_t)a["x"].toDouble(), (int64_t)a["y"].toDouble()},
                                                           a.contains("orient") ? s(a, "orient") : "R0", params});
               return QJsonValue(q(name));
           }});
    r.add({"instance_move", "Moves (and optionally reorients) an instance.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"instance", param("string", "instance name")}, {"x", kCoord}, {"y", kCoord}},
                  {{"orient", kOrient}}),
           [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               std::string orient = s(a, "orient");
               if (orient.empty())
                   for (const auto& i : l.instances(s(a, "cell"), s(a, "view"))) if (i.name == s(a, "instance")) orient = i.orient;
               if (orient.empty()) throw std::runtime_error("no instance " + s(a, "instance"));
               l.moveInstance(s(a, "cell"), s(a, "view"), s(a, "instance"), {(int64_t)a["x"].toDouble(), (int64_t)a["y"].toDouble()}, orient);
               return a["instance"];
           }});
    r.add({"instance_rename", "Renames an instance, in the layout constraints on it too; I0<3:0> makes it an array of four. Returns its new name.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"instance", param("string", "instance name")}, {"to", param("string", "its new name")}}),
           [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const std::string cell = s(a, "cell"), view = s(a, "view"), from = s(a, "instance"), to = s(a, "to");
               sch::bits(to);
               l.change("rename " + from + " to " + to, [&] {
                   l.renameInstance(cell, view, from, to);
                   const auto stored = l.prop(cell, view, "constraints");
                   if (!stored) return;
                   QJsonArray all = parsed(*stored).toArray();
                   for (int k = 0; k < all.size(); ++k) {
                       QJsonObject one = all[k].toObject();
                       QJsonArray names = one["instances"].toArray();
                       for (int n = 0; n < names.size(); ++n) if (names[n] == a["instance"]) names[n] = a["to"];
                       one["instances"] = names;
                       all[k] = one;
                   }
                   l.setProp(cell, view, "constraints", text(all));
               });
               return a["to"];
           }});
    r.add({"instance_set_params", "Sets instance parameters (strings; \"\" removes one).",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"instance", param("string", "instance name")},
                   {"params", param("object", "parameter values (strings)")}}),
           [](Context& c, const QJsonObject& a) {
               std::map<std::string, std::string> params;
               const QJsonObject po = a["params"].toObject();
               for (auto it = po.begin(); it != po.end(); ++it) {
                   if (!it.value().isString()) throw std::invalid_argument("parameter " + it.key().toStdString() + ": a value is a string");
                   params[it.key().toStdString()] = it.value().toString().toStdString();
               }
               lib(c, a).setInstanceParams(s(a, "cell"), s(a, "view"), s(a, "instance"), params);
               return a["instance"];
           }});
    // What the layout must keep, said on the schematic: its view property "constraints", [{type, instances}]
    const QJsonObject kConstraint = {{"type", "string"}, {"enum", QJsonArray{"matched_pair", "current_mirror", "symmetry"}},
                                     {"description", "matched_pair: two transistors of one size sharing source and body, drawn as one cell, their fingers A B B A (rows 2: B A A B below them). current_mirror: two or more of one length and "
                                                     "finger width sharing source, gate and body, drawn as one cell, their pairs of fingers about one centre: B A B for 1 : 2 (ng 2 and 4). "
                                                     "symmetry: two devices alike, of any kind, drawn as each other's mirror image about the layout's axis"}};
    const QJsonObject kInstances = {{"type", "array"}, {"description", "the instances' names"}, {"items", QJsonObject{{"type", "string"}}}};
    const auto constraintsOf = [](oadb::Library& l, const QJsonObject& a) {
        return QJsonDocument::fromJson(QByteArray::fromStdString(l.prop(s(a, "cell"), s(a, "view"), "constraints").value_or("[]"))).array();
    };
    r.add({"constraint_add", "Adds a layout constraint to a schematic's instances; layout_generate draws by it.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"type", kConstraint}, {"instances", kInstances}}, {{"rows", param("integer", "a matched pair in 1 row (default) or 2")}}),
           [constraintsOf](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const QJsonArray names = a["instances"].toArray();
               const bool mirror = a["type"] == "current_mirror", symmetry = a["type"] == "symmetry";
               const std::string what = mirror ? "a current mirror" : symmetry ? "a symmetric pair" : "a matched pair";
               QStringList given;
               for (const auto& n : names) given << n.toString();
               given.removeDuplicates();
               if (given.size() != names.size() || (mirror ? names.size() < 2 : names.size() != 2)) throw std::invalid_argument(what + (mirror ? " is two instances or more, each named once" : " is two instances"));
               std::vector<oadb::Instance> found;
               for (const auto& n : names) {
                   const auto here = l.instances(s(a, "cell"), s(a, "view"));
                   const auto at = std::find_if(here.begin(), here.end(), [&](const oadb::Instance& i) { return q(i.name) == n.toString(); });
                   if (at == here.end()) throw std::invalid_argument("no instance " + n.toString().toStdString() + " in this schematic");
                   if (!symmetry && !layout::anyTransistor(at->cell)) throw std::invalid_argument(at->name + " is a " + at->cell + ": " + what + " is of transistors, as a process's kit names them (layout_devices)");
                   found.push_back(*at);
               }
               const auto value = [&](const oadb::Instance& i, const char* p) {
                   const auto own = i.params.find(p);
                   const QJsonObject defaults = QJsonDocument::fromJson(QByteArray::fromStdString(c.workspace.library(i.lib).cellProp(i.cell, "params").value_or("{}"))).object();
                   return sim::siNumber(own != i.params.end() ? own->second : defaults[p].toVariant().toString().toStdString());
               };
               std::vector<int> units;
               std::string together;
               for (const auto& i : found) {
                   const auto finger = [&](const oadb::Instance& x) { return value(x, "w") / value(x, "ng"); };
                   if (i.cell != found[0].cell || (mirror ? value(i, "l") != value(found[0], "l") || std::abs(finger(i) / finger(found[0]) - 1) > 1e-6 : i.params != found[0].params))
                       throw std::invalid_argument(found[0].name + " and " + i.name + " differ in kind or " + (mirror ? "length or the width of a finger: a mirror's ratio is in its fingers (ng)" : "size: " + what + " is two alike"));
                   if (const int ng = mirror ? (int)value(i, "ng") : 2; ng >= 2 && ng % 2 == 0) units.push_back(ng / 2);
                   else throw std::invalid_argument(i.name + " has " + std::to_string(ng) + " fingers: a mirror's transistors need an even number");
                   together += (together.empty() ? "" : ", ") + i.name;
               }
               if (mirror) layout::commonCentroid(units);  // throws when they cannot lie about one centre
               QJsonArray all = constraintsOf(l, a);
               for (const auto& v : all)
                   for (const auto& n : v.toObject()["instances"].toArray())
                       if (names.contains(n)) throw std::invalid_argument(n.toString().toStdString() + " is already matched or symmetric");
               QJsonObject added{{"type", a["type"]}, {"instances", names}};
               if (const int rows = a["rows"].toInt(1); rows != 1) {
                   if (rows != 2 || a["type"] != "matched_pair") throw std::invalid_argument("rows is 1 or 2, of a matched pair");
                   added["rows"] = 2;
               }
               all.append(added);
               l.change("match " + together, [&] { l.setProp(s(a, "cell"), s(a, "view"), "constraints", QJsonDocument(all).toJson(QJsonDocument::Compact).toStdString()); });
               return QJsonValue(all);
           }});
    r.add({"constraint_delete", "Takes away the layout constraints that name any of these instances; returns those left.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"instances", kInstances}}),
           [constraintsOf](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const QJsonArray before = constraintsOf(l, a), names = a["instances"].toArray();
               QJsonArray left;
               for (const auto& v : before) {
                   bool named = false;
                   for (const auto& n : v.toObject()["instances"].toArray()) named = named || names.contains(n);
                   if (!named) left.append(v);
               }
               if (left.size() == before.size()) throw std::invalid_argument("no constraint names them");
               l.change("unmatch", [&] { l.setProp(s(a, "cell"), s(a, "view"), "constraints", QJsonDocument(left).toJson(QJsonDocument::Compact).toStdString()); });
               return QJsonValue(left);
           }});
    r.add({"constraint_list", "A schematic's layout constraints: [{type, instances}].", object({{"library", kLib}, {"cell", kCell}, {"view", kView}}),
           [constraintsOf](Context& c, const QJsonObject& a) { return QJsonValue(constraintsOf(lib(c, a), a)); }, true});
    r.add({"wire_add", "Draws a wire (a polyline) in a schematic; returns its id.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"points", kPoints}}),
           [](Context& c, const QJsonObject& a) {
               return QJsonValue((double)lib(c, a).addWire(s(a, "cell"), s(a, "view"), {0, points(a["points"])}));
           }});
    r.add({"label_add", "Places a net label on a wire (or pin): it names that net; a name ending in ! is global. d<3:0> names a bus, d<2> on a wire drawn from it a tap; a,b<1:0> and <*2>a "
                        "bundle nets. Returns its id.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"name", param("string", "net name")}, {"x", kCoord}, {"y", kCoord}}),
           [](Context& c, const QJsonObject& a) {
               sch::bits(s(a, "name"));
               return QJsonValue((double)lib(c, a).addLabel(s(a, "cell"), s(a, "view"),
                                                            {0, s(a, "name"), {(int64_t)a["x"].toDouble(), (int64_t)a["y"].toDouble()}}));
           }});
    r.add({"objects_delete", "Deletes schematic/symbol objects, as one undo step.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"objects", kObjects}}), [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const auto objs = objects(a["objects"]);
               l.change("delete " + std::to_string(objs.size()) + " object(s)", [&] {
                   for (const auto& [kind, key] : objs) l.deleteObject(s(a, "cell"), s(a, "view"), kind, key);
               });
               return QJsonValue((double)objs.size());
           }});
    r.add({"objects_move", "Moves schematic/symbol objects by (dx, dy), as one undo step (instances keep their orientation).",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"objects", kObjects},
                   {"dx", param("integer", "x offset, in database units")}, {"dy", param("integer", "y offset, in database units")}}),
           [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const auto objs = objects(a["objects"]);
               const int64_t dx = (int64_t)a["dx"].toDouble(), dy = (int64_t)a["dy"].toDouble();
               l.change("move " + std::to_string(objs.size()) + " object(s)", [&] {
                   for (const auto& [kind, key] : objs) l.moveObject(s(a, "cell"), s(a, "view"), kind, key, dx, dy);
               });
               return QJsonValue((double)objs.size());
           }});

    r.add({"schematic_check", "Checks a schematic's connectivity: returns its nets (with each instance pin and port), errors "
                              "(shorts, labels on nothing, missing masters), warnings (floating pins, dangling wires, "
                              "a symbol whose pins differ), and each wire's and label's net (by id). Nets are single bits; a bus's wire has the bus's name.",
           object({{"library", kLib}, {"cell", kCell}, {"view", kView}}), [](Context& c, const QJsonObject& a) {
               const sch::Connectivity k = sch::extract(c.workspace, s(a, "library"), s(a, "cell"), s(a, "view"));
               QJsonArray nets, errors, warnings;
               for (const auto& n : k.nets) {
                   QJsonArray terms;
                   for (const auto& t : n.terminals)
                       terms.append(t.instance.empty() ? QJsonObject{{"pin", q(t.pin)}} : QJsonObject{{"instance", q(t.instance)}, {"pin", q(t.pin)}});
                   nets.append(QJsonObject{{"name", q(n.name)}, {"global", n.global}, {"terminals", terms}});
               }
               for (const auto& e : k.errors) errors.append(q(e));
               for (const auto& w : k.warnings) warnings.append(q(w));
               QJsonObject wireNets, labelNets;
               for (const auto& [id, n] : k.wireNets) wireNets[QString::number((qint64)id)] = q(n);
               for (const auto& [id, n] : k.labelNets) labelNets[QString::number((qint64)id)] = q(n);
               return QJsonValue(QJsonObject{{"ok", k.ok()}, {"nets", nets}, {"errors", errors}, {"warnings", warnings},
                                             {"wires", wireNets}, {"labels", labelNets}});
           }, true});
    r.add({"symbol_generate", "Creates a symbol view from a schematic's pins (inputs left, outputs right, inout on top).",
           object({{"library", kLib}, {"cell", kCell}},
                  {{"from", param("string", "schematic view (default schematic)")}, {"to", param("string", "new symbol view (default symbol)")}}),
           [](Context& c, const QJsonObject& a) {
               const std::string from = a.contains("from") ? s(a, "from") : "schematic", to = a.contains("to") ? s(a, "to") : "symbol";
               sch::generateSymbol(lib(c, a), s(a, "cell"), from, to);
               return QJsonValue(q(to));
           }});
}

}  // namespace cmd
