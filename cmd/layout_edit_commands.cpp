// Layout editing as commands: shapes, instances, vias, pins and stretching; transistors and ties drawn from the process's
// rules; a layout generated from its schematic, and how much of it is wired.
#include "cmd/devices.h"
#include "cmd/registry.h"
#include "layout/connectivity.h"
#include "layout/flatten.h"
#include "layout/pcell.h"
#include "layout/route.h"
#include "oadb/oadb.h"
#include "sch/schematic.h"

#include <QJsonArray>
#include <QJsonDocument>

#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

namespace cmd {

namespace {

const QJsonObject kLib = param("string", "library name"), kCell = param("string", "cell name"), kView = param("string", "the layout view (default \"layout\")");
const QJsonObject kLayerParam = param("string", "a layer: Metal1, Metal1.pin, or numbers 8/0");

std::string str(const QJsonObject& a, const char* k) { return a[k].toString().toStdString(); }
std::string viewOf(const QJsonObject& a) { return a.contains("view") ? str(a, "view") : "layout"; }
oadb::Library& libOf(Context& c, const QJsonObject& a) { return c.workspace.library(str(a, "library")); }
QString q(const std::string& s) { return QString::fromStdString(s); }

const layout::Tech* attached(const oadb::Library& l) {
    const auto name = l.libraryProp("tech");
    if (!name) return nullptr;
    const layout::Tech* t = layout::findTech(QJsonDocument::fromJson(QByteArray::fromStdString("[" + *name + "]")).array()[0].toString().toStdString());
    if (!t) throw std::runtime_error("library " + l.name() + " attaches an unknown process " + *name);
    if (const auto u = l.libraryProp("metersPerDbu"); u && std::abs(std::stod(*u) / t->metersPerDbu - 1) > 1e-6)
        throw std::runtime_error("the kit " + t->kit + " has another unit_um than when library " + l.name() + " was attached to it: what is drawn would change size");
    return t;
}
const layout::Tech& needTech(const oadb::Library& l) {
    const layout::Tech* t = attached(l);
    if (!t) throw std::runtime_error("library " + l.name() + " has no process attached (layout_tech_set)");
    return *t;
}
layout::LayerKey layerOf(const oadb::Library& l, const std::string& name) {
    const auto k = layout::layerNamed(attached(l), name);
    if (!k) throw std::invalid_argument("no layer '" + name + "'" + (attached(l) ? " in " + attached(l)->name : ": without a process, give numbers, as 8/0"));
    return *k;
}
void needLayoutView(const oadb::Library& l, const std::string& cell, const std::string& view) {
    if (l.viewType(cell, view) != "layout") throw std::invalid_argument(cell + "/" + view + " is not a layout view");
}
int64_t whole(const QJsonValue& v, const char* what) {
    const double d = v.toDouble();
    if (d != std::floor(d) || std::abs(d) > 2e9) throw std::invalid_argument(std::string(what) + " must be a whole number of database units that fits GDS");
    return (int64_t)d;
}
oadb::Point pointOf(const QJsonValue& v) {
    const QJsonArray a = v.toArray();
    if (a.size() != 2) throw std::invalid_argument("a point is [x, y]");
    return {whole(a[0], "x"), whole(a[1], "y")};
}
std::vector<oadb::Point> pointsOf(const QJsonValue& v) {
    std::vector<oadb::Point> out;
    for (const auto& p : v.toArray()) out.push_back(pointOf(p));
    return out;
}
QJsonArray json(const std::vector<oadb::Point>& ps) {
    QJsonArray a;
    for (const auto& p : ps) a.append(QJsonArray{(double)p.x, (double)p.y});
    return a;
}
std::vector<int64_t> idsOf(const QJsonObject& a, const char* key) {
    std::vector<int64_t> out;
    for (const auto& v : a[key].toArray()) out.push_back(whole(v, "an object's id"));
    return out;
}
const QJsonObject kPointList = {{"type", "array"}, {"description", "points [[x, y], ...], in database units"},
                                {"items", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "number"}}}}}};
const QJsonObject kIdList = {{"type", "array"}, {"description", "object ids (layout_objects_get)"}, {"items", QJsonObject{{"type", "number"}}}};

// A master cell's layout view, generated once: the name holds every parameter, so the same size is the same master
std::string ensureMaster(oadb::Library& l, const layout::Generated& g, const std::string& name, const layout::Tech& t) {
    bool have = false;
    for (const auto& c : l.cells()) have = have || c == name;
    if (have) {
        for (const auto& v : l.views(name))
            if (v.name == "layout") return name;
    } else {
        l.createCell(name);
    }
    l.createView(name, "layout", "layout");
    l.setProp(name, "layout", "metersPerDbu", QString::number(t.metersPerDbu, 'g', 17).toStdString());
    QJsonObject terminals;
    for (const auto& [term, rects] : g.terminals) {
        QJsonArray list;
        for (const auto& [metal, r] : rects) list.append(QJsonArray{metal, (double)r.x0, (double)r.y0, (double)r.x1, (double)r.y1});
        terminals[q(term)] = list;
    }
    l.setProp(name, "layout", "terminals", QJsonDocument(terminals).toJson(QJsonDocument::Compact).toStdString());
    l.addLayoutObjects(name, "layout", g.shapes, {});
    return name;
}

}  // namespace

void addLayoutEditCommands(Registry& r) {
    const QJsonObject kTransistor{{"type", "string"}, {"x-choices", true}, {"description", "nmos or pmos, the process's first of each, or a transistor by its name in the process's kit (layout_devices)"}};
    r.add({"layout_tech_set", "Attaches a process to a library: its layers, metals, vias and generators become available to its layouts.",
           object({{"library", kLib}, {"tech", QJsonObject{{"type", "string"}, {"x-choices", true}, {"description", "the process: layout_tech_get without a library lists them; a kit of your own adds one (kit_create)"}}}}),
           [](Context& c, const QJsonObject& a) {
               if (!layout::findTech(str(a, "tech"))) {
                   std::string names;
                   for (const auto& n : layout::techNames()) names += (names.empty() ? "" : ", ") + n;
                   throw std::invalid_argument("no process '" + str(a, "tech") + "' (there are: " + names + "; kit_check says what is wrong with a kit that is not among them)");
               }
               oadb::Library& l = libOf(c, a);
               const double unit = layout::findTech(str(a, "tech"))->metersPerDbu;
               for (const auto& cell : l.cells())
                   for (const auto& v : l.views(cell))
                       if (v.type == "layout" && std::abs(layout::unitOf(l, cell, v.name) / unit - 1) > 1e-6)
                           throw std::invalid_argument(l.name() + "/" + cell + " is drawn in units of " + QString::number(layout::unitOf(l, cell, v.name) * 1e9).toStdString() + " nm, and " + str(a, "tech") + "'s is " +
                                                       QString::number(unit * 1e9).toStdString() + " nm: attach it to a library of its own");
               l.change("attach " + str(a, "tech"), [&] {
                   l.setLibraryProp("metersPerDbu", QString::number(unit, 'g', 17).toStdString());
                   l.setLibraryProp("tech", QJsonDocument(QJsonArray{a["tech"]}).toJson(QJsonDocument::Compact).mid(1).chopped(1).toStdString());
               });
               return a["tech"].toVariant().toJsonValue();
           }});
    r.add({"layout_tech_get", "A library's process with its metals, vias and layers; without a library, the processes known.",
           object({}, {{"library", kLib}}),
           [](Context& c, const QJsonObject& a) {
               if (!a.contains("library")) {
                   QJsonArray names;
                   for (const auto& n : layout::techNames()) names.append(q(n));
                   return QJsonValue(names);
               }
               const layout::Tech& t = needTech(libOf(c, a));
               QJsonArray layers, metals, vias;
               for (const auto& l : t.layers) layers.append(QJsonObject{{"name", q(l.name)}, {"layer", l.layer}, {"datatype", l.datatype}, {"color", q(l.color)}});
               for (const auto& m : t.metals) metals.append(QJsonObject{{"name", q(m.name)}, {"minWidth", (double)m.minWidth}, {"minSpace", (double)m.minSpace}});
               for (const auto& v : t.vias) vias.append(QJsonObject{{"name", q(v.name)}, {"lower", q(t.metals[v.lower].name)}, {"upper", q(t.metals[v.upper].name)}, {"cut", (double)v.cut}});
               return QJsonValue(QJsonObject{{"name", q(t.name)}, {"grid", (double)t.grid}, {"layers", layers}, {"metals", metals}, {"vias", vias}});
           },
           true});

    r.add({"layout_shape_add", "Adds a shape to a layout view: rect (two corners), polygon, path (with width) or text; returns its id. Points are in database units.",
           object({{"library", kLib}, {"cell", kCell}, {"layer", kLayerParam}, {"kind", param("string", "rect, polygon, path or text")}, {"points", kPointList}},
                  {{"view", kView}, {"width", param("number", "a path's width")}, {"pathType", param("integer", "a path's ends: 0 flush, 1 round, 2 extended")},
                   {"text", param("string", "a text's string")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a), kind = str(a, "kind");
               needLayoutView(l, cell, view);
               const layout::LayerKey key = layerOf(l, str(a, "layer"));
               std::vector<oadb::Point> p = pointsOf(a["points"]);
               oadb::LayoutShape s;
               if (kind == "rect") {
                   if (p.size() != 2 || p[0].x == p[1].x || p[0].y == p[1].y) throw std::invalid_argument("a rect is two corners with an area");
                   s = layout::rectShape(key, {std::min(p[0].x, p[1].x), std::min(p[0].y, p[1].y), std::max(p[0].x, p[1].x), std::max(p[0].y, p[1].y)});
               } else {
                   s.layer = key.first;
                   s.datatype = key.second;
                   s.kind = kind;
                   if (kind == "polygon") {
                       if (p.size() < 3) throw std::invalid_argument("a polygon needs three points");
                       if (!(p.front() == p.back())) p.push_back(p.front());
                   } else if (kind == "path") {
                       if (p.size() < 2) throw std::invalid_argument("a path needs two points");
                       s.width = whole(a["width"], "a path's width");
                       if (s.width <= 0) throw std::invalid_argument("a path needs a width");
                       s.pathType = a["pathType"].toInt(0);
                       if (s.pathType != 0 && s.pathType != 1 && s.pathType != 2) throw std::invalid_argument("pathType is 0, 1 or 2");
                   } else if (kind == "text") {
                       if (p.size() != 1) throw std::invalid_argument("a text has one point");
                       if (a["text"].toString().isEmpty()) throw std::invalid_argument("a text needs its string");
                       s.text = str(a, "text");
                   } else {
                       throw std::invalid_argument("no shape kind '" + kind + "' (rect, polygon, path, text)");
                   }
                   s.points = p;
               }
               return QJsonValue((double)l.addLayoutShape(cell, view, s));
           }});

    r.add({"layout_objects_get", "The objects a layout view holds itself (not through its instances): shapes and instances with their ids.",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               QJsonArray shapes, instances;
               for (const auto& s : l.layoutShapes(cell, view))
                   shapes.append(QJsonObject{{"id", (double)s.id}, {"layer", s.layer}, {"datatype", s.datatype}, {"kind", q(s.kind)}, {"points", json(s.points)},
                                             {"width", (double)s.width}, {"pathType", s.pathType}, {"text", q(s.text)}});
               for (const auto& i : l.layoutInstances(cell, view))
                   instances.append(QJsonObject{{"id", (double)i.id}, {"library", q(i.lib)}, {"cell", q(i.cell)}, {"view", q(i.view)}, {"at", QJsonArray{(double)i.at.x, (double)i.at.y}},
                                                {"angle", i.angle}, {"mirrorX", i.mirrorX}, {"cols", i.cols}, {"rows", i.rows}});
               return QJsonValue(QJsonObject{{"shapes", shapes}, {"instances", instances}});
           },
           true});

    r.add({"layout_instance_add", "Places a master in a layout view; returns the instance's id. A placement that would make a cell contain itself is refused.",
           object({{"library", kLib}, {"cell", kCell}, {"master", param("string", "the master cell")}, {"at", param("array", "where, [x, y] in database units")}},
                  {{"view", kView}, {"masterLibrary", param("string", "the master's library, when not this one")}, {"masterView", param("string", "the master's view")},
                   {"angle", param("number", "degrees counter-clockwise: 0, 90, 180 or 270")}, {"mirrorX", param("boolean", "mirrored about the x axis first")},
                   {"cols", param("integer", "array columns")}, {"rows", param("integer", "array rows")},
                   {"colStep", param("array", "column pitch, [dx, dy]")}, {"rowStep", param("array", "row pitch, [dx, dy]")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               oadb::LayoutInstance i;
               i.lib = a.contains("masterLibrary") ? str(a, "masterLibrary") : "";
               i.cell = str(a, "master");
               i.view = a.contains("masterView") ? str(a, "masterView") : "";
               i.at = pointOf(a["at"]);
               i.angle = a["angle"].toDouble(0);
               if (i.angle != 0 && i.angle != 90 && i.angle != 180 && i.angle != 270) throw std::invalid_argument("an instance's angle is 0, 90, 180 or 270");
               i.mirrorX = a["mirrorX"].toBool(false);
               i.cols = a["cols"].toInt(1);
               i.rows = a["rows"].toInt(1);
               if (i.cols < 1 || i.rows < 1) throw std::invalid_argument("an array has at least one column and row");
               if (a.contains("colStep")) i.colStep = pointOf(a["colStep"]);
               if (a.contains("rowStep")) i.rowStep = pointOf(a["rowStep"]);
               int64_t id = 0;
               // Loaded inside the change: a missing master or a cycle throws and rolls the placement back
               l.change("place " + i.cell + " in " + cell, [&] {
                   id = l.addLayoutInstance(cell, view, i);
                   layout::Hierarchy check(c.workspace, str(a, "library"), cell, view);
               });
               return QJsonValue((double)id);
           }});

    r.add({"layout_objects_move", "Moves shapes and instances of a layout view by dx, dy (one undo step).",
           object({{"library", kLib}, {"cell", kCell}, {"dx", param("number", "database units")}, {"dy", param("number", "database units")}},
                  {{"view", kView}, {"shapes", kIdList}, {"instances", kIdList}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const auto shapes = idsOf(a, "shapes"), instances = idsOf(a, "instances");
               if (shapes.empty() && instances.empty()) throw std::invalid_argument("no objects given");
               l.moveLayoutObjects(cell, view, shapes, instances, whole(a["dx"], "dx"), whole(a["dy"], "dy"));
               return QJsonValue((int)(shapes.size() + instances.size()));
           }});
    r.add({"layout_objects_copy", "Copies shapes and instances of a layout view, offset by dx, dy; returns the new ids (one undo step).",
           object({{"library", kLib}, {"cell", kCell}, {"dx", param("number", "database units")}, {"dy", param("number", "database units")}},
                  {{"view", kView}, {"shapes", kIdList}, {"instances", kIdList}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const auto ws = idsOf(a, "shapes"), wi = idsOf(a, "instances");
               if (ws.empty() && wi.empty()) throw std::invalid_argument("no objects given");
               const std::set<int64_t> sset(ws.begin(), ws.end()), iset(wi.begin(), wi.end());
               const int64_t dx = whole(a["dx"], "dx"), dy = whole(a["dy"], "dy");
               QJsonArray newShapes, newInstances;
               size_t found = 0;
               l.change("copy in " + cell, [&] {
                   for (auto s : l.layoutShapes(cell, view))
                       if (sset.count(s.id)) {
                           ++found;
                           for (auto& p : s.points) p = {p.x + dx, p.y + dy};
                           newShapes.append((double)l.addLayoutShape(cell, view, s));
                       }
                   for (auto i : l.layoutInstances(cell, view))
                       if (iset.count(i.id)) {
                           ++found;
                           i.at = {i.at.x + dx, i.at.y + dy};
                           newInstances.append((double)l.addLayoutInstance(cell, view, i));
                       }
                   if (found != sset.size() + iset.size()) throw std::invalid_argument("an id is not an object of this view");
               });
               return QJsonValue(QJsonObject{{"shapes", newShapes}, {"instances", newInstances}});
           }});
    r.add({"layout_objects_delete", "Deletes shapes and instances of a layout view (one undo step).",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}, {"shapes", kIdList}, {"instances", kIdList}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const auto shapes = idsOf(a, "shapes"), instances = idsOf(a, "instances");
               if (shapes.empty() && instances.empty()) throw std::invalid_argument("no objects given");
               l.deleteLayoutObjects(cell, view, shapes, instances);
               return QJsonValue((int)(shapes.size() + instances.size()));
           }});
    r.add({"layout_stretch", "Moves the vertices of the given shapes that lie in a window by dx, dy: an edge or a corner, as Stretch does. A shape with no vertex in the window is an error.",
           object({{"library", kLib}, {"cell", kCell}, {"shapes", kIdList}, {"window", param("array", "x0, y0, x1, y1, database units")}, {"dx", param("number", "database units")}, {"dy", param("number", "database units")}},
                  {{"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const QJsonArray w = a["window"].toArray();
               if (w.size() != 4) throw std::invalid_argument("the window is x0, y0, x1, y1");
               const int64_t x0 = whole(w[0], "x0"), y0 = whole(w[1], "y0"), x1 = whole(w[2], "x1"), y1 = whole(w[3], "y1");
               const int64_t dx = whole(a["dx"], "dx"), dy = whole(a["dy"], "dy");
               const auto ids = idsOf(a, "shapes");
               const std::set<int64_t> wanted(ids.begin(), ids.end());
               if (wanted.empty()) throw std::invalid_argument("no shapes given");
               size_t done = 0;
               l.change("stretch in " + cell, [&] {
                   for (auto s : l.layoutShapes(cell, view)) {
                       if (!wanted.count(s.id)) continue;
                       if (s.kind == "text") throw std::invalid_argument("a text has no edges to stretch");
                       int moved = 0;
                       for (auto& p : s.points)
                           if (p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1) {
                               p = {p.x + dx, p.y + dy};
                               ++moved;
                           }
                       if (!moved) throw std::invalid_argument("shape " + std::to_string(s.id) + " has no vertex in the window");
                       l.setLayoutShapePoints(cell, view, s.id, s.points);
                       ++done;
                   }
                   if (done != wanted.size()) throw std::invalid_argument("an id is not a shape of this view");
               });
               return QJsonValue((int)done);
           }});

    r.add({"layout_chop", "Cuts a window out of rectangles and straight paths, as Chop does: what is left of each becomes new rectangles. Returns the new shapes' ids (one undo step).",
           object({{"library", kLib}, {"cell", kCell}, {"shapes", kIdList}, {"window", param("array", "x0, y0, x1, y1, database units")}}, {{"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const QJsonArray w = a["window"].toArray();
               if (w.size() != 4) throw std::invalid_argument("the window is x0, y0, x1, y1");
               const layout::Rect cut{std::min(whole(w[0], "x0"), whole(w[2], "x1")), std::min(whole(w[1], "y0"), whole(w[3], "y1")), std::max(whole(w[0], "x0"), whole(w[2], "x1")), std::max(whole(w[1], "y0"), whole(w[3], "y1"))};
               if (cut.x0 == cut.x1 || cut.y0 == cut.y1) throw std::invalid_argument("the window has no area");
               const auto ids = idsOf(a, "shapes");
               const std::set<int64_t> wanted(ids.begin(), ids.end());
               if (wanted.empty()) throw std::invalid_argument("no shapes given");
               QJsonArray made;
               size_t done = 0;
               l.change("chop in " + cell, [&] {
                   for (const auto& s : l.layoutShapes(cell, view)) {
                       if (!wanted.count(s.id)) continue;
                       ++done;
                       // ponytail: rectangles only; a polygon needs a boolean engine
                       layout::Rect r{INT64_MAX, INT64_MAX, INT64_MIN, INT64_MIN};
                       std::set<std::pair<int64_t, int64_t>> corners;
                       for (const auto& p : s.points) r = {std::min(r.x0, p.x), std::min(r.y0, p.y), std::max(r.x1, p.x), std::max(r.y1, p.y)}, corners.insert({p.x, p.y});
                       if (s.kind == "path" && s.points.size() == 2 && (r.x0 == r.x1 || r.y0 == r.y1) && s.pathType != 1) {
                           const int64_t h = s.width / 2, end = s.pathType == 2 ? h : 0;
                           r = r.y0 == r.y1 ? layout::Rect{r.x0 - end, r.y0 - h, r.x1 + end, r.y1 + h} : layout::Rect{r.x0 - h, r.y0 - end, r.x1 + h, r.y1 + end};
                       } else if (s.kind != "polygon" || corners.size() != 4 || !std::all_of(corners.begin(), corners.end(), [&](const auto& p) { return (p.first == r.x0 || p.first == r.x1) && (p.second == r.y0 || p.second == r.y1); })) {
                           throw std::invalid_argument("shape " + std::to_string(s.id) + " is no rectangle or straight path: only those are chopped");
                       }
                       const layout::Rect in{std::max(r.x0, cut.x0), std::max(r.y0, cut.y0), std::min(r.x1, cut.x1), std::min(r.y1, cut.y1)};
                       if (in.x0 >= in.x1 || in.y0 >= in.y1) throw std::invalid_argument("the window does not touch shape " + std::to_string(s.id));
                       // left and right of the cut the full height, between them what is under and over it
                       for (const layout::Rect& piece : {layout::Rect{r.x0, r.y0, in.x0, r.y1}, {in.x1, r.y0, r.x1, r.y1}, {in.x0, r.y0, in.x1, in.y0}, {in.x0, in.y1, in.x1, r.y1}})
                           if (piece.x0 < piece.x1 && piece.y0 < piece.y1) made.append(double(l.addLayoutShape(cell, view, layout::rectShape({s.layer, s.datatype}, piece))));
                       l.deleteLayoutObjects(cell, view, {s.id}, {});
                   }
                   if (done != wanted.size()) throw std::invalid_argument("an id is not a shape of this view");
               });
               return QJsonValue(made);
           }});

    r.add({"layout_via_add", "Adds a via between a metal and the next one up at a point: its cuts and both metals' enclosures from the process's rules, as plain shapes. Returns their ids.",
           object({{"library", kLib}, {"cell", kCell}, {"from", param("string", "the lower metal, as Metal1")}, {"at", param("array", "the centre, [x, y]")}},
                  {{"view", kView}, {"cols", param("integer", "cut columns")}, {"rows", param("integer", "cut rows")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const layout::Tech& t = needTech(l);
               const int metal = layout::metalIndex(t, str(a, "from"));
               if (metal < 0 || metal >= (int)t.vias.size()) throw std::invalid_argument(str(a, "from") + " has no via above it in " + t.name);
               const oadb::Point at = pointOf(a["at"]);
               QJsonArray ids;
               l.change("via in " + cell, [&] {
                   for (const auto& s : layout::viaShapes(t, metal, at.x, at.y, a["cols"].toInt(1), a["rows"].toInt(1))) ids.append((double)l.addLayoutShape(cell, view, s));
               });
               return QJsonValue(ids);
           }});
    r.add({"layout_pin_add", "Adds a pin: a metal rectangle with its pin shape and a label naming the net. Returns their ids.",
           object({{"library", kLib}, {"cell", kCell}, {"name", param("string", "the net")}, {"metal", param("string", "the metal, as Metal1")}, {"box", param("array", "x0, y0, x1, y1, database units")}},
                  {{"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const layout::Tech& t = needTech(l);
               const int m = layout::metalIndex(t, str(a, "metal"));
               if (m < 0) throw std::invalid_argument(str(a, "metal") + " is no metal of " + t.name);
               if (str(a, "name").empty()) throw std::invalid_argument("a pin needs its net's name");
               const QJsonArray b = a["box"].toArray();
               if (b.size() != 4) throw std::invalid_argument("the box is x0, y0, x1, y1");
               const layout::Rect r{whole(b[0], "x0"), whole(b[1], "y0"), whole(b[2], "x1"), whole(b[3], "y1")};
               if (r.x0 >= r.x1 || r.y0 >= r.y1) throw std::invalid_argument("the box is empty");
               const layout::LayerKey metal = t.metals[m].layer;
               const int layer = metal.first;
               QJsonArray ids;
               l.change("pin " + str(a, "name") + " in " + cell, [&] {
                   ids.append((double)l.addLayoutShape(cell, view, layout::rectShape(metal, r)));
                   ids.append((double)l.addLayoutShape(cell, view, layout::rectShape({layer, t.pinDatatype}, r)));
                   oadb::LayoutShape text;
                   text.layer = layer;
                   text.datatype = t.textDatatype;
                   text.kind = "text";
                   text.points = {{(r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2}};
                   text.text = str(a, "name");
                   ids.append((double)l.addLayoutShape(cell, view, text));
               });
               return QJsonValue(ids);
           }});

    r.add({"layout_pcell_mos", "Generates a transistor master from the process's rules (once per size) and returns its cell's name.",
           object({{"library", kLib}, {"type", kTransistor}, {"w", param("number", "total width, database units")}, {"l", param("number", "gate length, database units")}},
                  {{"ng", param("integer", "fingers")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               const layout::DeviceSpec& d = layout::transistorOf(t, str(a, "type"));
               const int64_t w = whole(a["w"], "w"), len = whole(a["l"], "l");
               const int ng = a["ng"].toInt(1);
               const layout::Generated g = layout::mosCell(t, d, w, len, ng);
               std::string name;
               l.change("generate " + d.name, [&] { name = ensureMaster(l, g, mosMaster(t, d, w, len, ng), t); });
               return QJsonValue(q(name));
           }});
    r.add({"layout_pcell_pair", "Generates the master of a matched pair (once per size) and returns its cell's name: two transistors of one size sharing their source in one diffusion, their fingers A B B A "
                                "about one centre, poly strips past both ends; terminals S on Metal1, DA, DB, GA and GB on Metal2.",
           object({{"library", kLib}, {"type", kTransistor}, {"w", param("number", "each one's total width, database units")},
                   {"l", param("number", "gate length, database units")}, {"ng", param("integer", "each one's fingers: 4, 8, ...")}},
                  {{"rows", param("integer", "1 (default), or 2: B A A B below, so that a gradient up the page cancels too (ng 4, crossed over, or 8, 16, ...)")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               const layout::DeviceSpec& d = layout::transistorOf(t, str(a, "type"));
               const int64_t w = whole(a["w"], "w"), len = whole(a["l"], "l");
               const layout::Generated g = layout::mosPairCell(t, d, w, len, a["ng"].toInt(), a["rows"].toInt(1));
               std::string name;
               l.change("generate a matched pair", [&] { name = ensureMaster(l, g, (a["rows"].toInt(1) == 2 ? "quad_" : "pair_") + mosMaster(t, d, w, len, a["ng"].toInt()), t); });
               return QJsonValue(q(name));
           }});
    r.add({"layout_pcell_mirror", "Generates the master of a current mirror (once per size) and returns its cell's name: transistors of one finger width and length sharing source and gate, their pairs of fingers "
                                  "about one centre (B A B for 1 : 2), poly strips past both ends; terminals S on Metal1, G and D1, D2, ... on Metal2.",
           object({{"library", kLib}, {"type", kTransistor}, {"finger_w", param("number", "the width of one finger, database units")},
                   {"l", param("number", "gate length, database units")}, {"ng", QJsonObject{{"type", "array"}, {"description", "each one's fingers, even, as [2, 4] for 1 : 2; at most one may have half as many that are odd"}, {"items", QJsonObject{{"type", "integer"}}}}}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               std::vector<int> ng;
               for (const auto& v : a["ng"].toArray()) ng.push_back(v.toInt());
               const layout::DeviceSpec& d = layout::transistorOf(t, str(a, "type"));
               const int64_t wf = whole(a["finger_w"], "finger_w"), len = whole(a["l"], "l");
               const layout::Generated g = layout::mosMirrorCell(t, d, wf, len, ng);
               std::string name;
               l.change("generate a current mirror", [&] { name = ensureMaster(l, g, mirrorMaster(t, d, wf, len, ng), t); });
               return QJsonValue(q(name));
           }});
    // A device of two ends, by its name in the kit; the first of its make when none is given
    const auto twoEnded = [](Context& c, const QJsonObject& a, const char* make) {
        oadb::Library& l = libOf(c, a);
        const layout::Tech& t = needTech(l);
        const layout::DeviceSpec* d = nullptr;
        std::string names;
        for (const auto& one : t.devices)
            if (one.make == make) {
                names += (names.empty() ? "" : ", ") + one.name;
                if (!d && (!a.contains("type") || one.name == str(a, "type"))) d = &one;
            }
        if (!d) throw std::invalid_argument(names.empty() ? "the kit " + t.kit + " has no " + make + " drawn from rules (devices.cells)" : "a " + std::string(make) + " of " + t.name + " is " + names);
        const int64_t w = whole(a["w"], "w"), len = whole(a["l"], "l");
        const layout::Generated g = std::string(make) == "resistor" ? layout::resCell(t, *d, w, len) : layout::capCell(t, *d, w, len);
        std::string name;
        l.change("generate " + d->name, [&] { name = ensureMaster(l, g, twoEndedMaster(t, *d, w, len), t); });
        return QJsonValue(q(name));
    };
    r.add({"layout_pcell_res", "Generates a resistor master from the process's rules (once per size) and returns its cell's name: one straight strip, with PLUS and MINUS on the first metal at its ends.",
           object({{"library", kLib}, {"type", QJsonObject{{"type", "string"}, {"x-choices", true}, {"description", "which, by its name in the process's kit: rsil, rppd or rhigh in SG13G2 (layout_devices)"}}},
                   {"w", param("number", "width across the current, database units")}, {"l", param("number", "length along it, database units")}}),
           [twoEnded](Context& c, const QJsonObject& a) { return twoEnded(c, a, "resistor"); }});
    r.add({"layout_pcell_cap", "Generates a plate capacitor master from the process's rules (once per size) and returns its cell's name: the plate w by l, the metal under it as MINUS, the one over it as PLUS "
                               "(SG13G2's cap_cmim: Metal5 and TopMetal1).",
           object({{"library", kLib}, {"w", param("number", "width, database units")}, {"l", param("number", "length, database units")}},
                  {{"type", QJsonObject{{"type", "string"}, {"x-choices", true}, {"description", "which, by its name in the process's kit (default its first)"}}}}),
           [twoEnded](Context& c, const QJsonObject& a) { return twoEnded(c, a, "capacitor"); }});
    r.add({"layout_devices", "The devices a library's process can draw, from its kit: each one's name, how it is made (transistor, resistor, capacitor, or a script of the kit's own), n or p, and its least width and length in microns.",
           object({{"library", kLib}}),
           [](Context& c, const QJsonObject& a) {
               const layout::Tech& t = needTech(libOf(c, a));
               const double um = t.metersPerDbu * 1e6;
               QJsonArray out;
               for (const auto& d : t.devices) {
                   QJsonObject one{{"name", q(d.name)}, {"make", q(d.make)}, {"about", q(d.about)}};
                   if (d.make == "transistor" || d.make == "script") one["polarity"] = d.p ? "p" : "n";
                   if (d.minW) one["min_w_um"] = double(d.minW) * um;
                   if (d.minL) one["min_l_um"] = double(d.minL) * um;
                   if (!d.script.empty()) one["script"] = q(d.script);
                   out.append(one);
               }
               return QJsonValue(out);
           },
           true});
    r.add({"layout_device", "Generates the master of any device of the process's kit, by a recipe or by the kit's own script (once per set of parameters), and returns its cell's name.",
           object({{"library", kLib}, {"device", QJsonObject{{"type", "string"}, {"x-choices", true}, {"description", "its name (layout_devices)"}}},
                   {"params", QJsonObject{{"type", "object"}, {"description", "its parameters as a schematic gives them: {\"w\": \"1u\", \"l\": \"0.13u\", \"ng\": \"2\"}"}}}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               const layout::DeviceSpec* d = layout::deviceNamed(t, str(a, "device"));
               if (!d) throw std::invalid_argument(t.name + "'s kit has no device " + str(a, "device") + " (layout_devices)");
               const QJsonObject given = a["params"].toObject();
               std::vector<std::string> names;
               for (const auto& k : given.keys()) names.push_back(k.toStdString());
               const DrawnDevice drawn = drawDevice(t, *d, [&](const std::string& p) { return given.value(q(p)).toVariant().toString().toStdString(); }, names, d->name);
               std::string name;
               l.change("generate " + d->name, [&] { name = ensureMaster(l, drawn.g, drawn.master, t); });
               return QJsonValue(q(name));
           }});
    r.add({"layout_pcell_tap", "Generates a body tie master (ptap of the substrate, ntap of the well) and returns its cell's name.",
           object({{"library", kLib}, {"type", param("string", "ptap or ntap")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               const std::string type = str(a, "type");
               if (type != "ptap" && type != "ntap") throw std::invalid_argument("a tie is ptap or ntap");
               std::string name;
               l.change("generate " + type, [&] { name = ensureMaster(l, layout::tapCell(t, type == "ntap"), type, t); });
               return QJsonValue(q(name));
           }});

    r.add({"layout_guard_ring", "Draws a guard ring around shapes and instances of a layout view: a closed ring of substrate ties (ptap), or of well ties in an NWell that fills it (ntap), with contacts and "
                                "Metal1 all round; other wires leave over Metal2. net records what it is tied to, for layout_connectivity; wire it to that supply. Returns the ring's instance and its box.",
           object({{"library", kLib}, {"cell", kCell}, {"type", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"ptap", "ntap"}}, {"description", "ptap around n-devices, ntap around p-devices"}}}},
                  {{"view", kView}, {"shapes", kIdList}, {"instances", kIdList}, {"window", param("array", "or around this box: x0, y0, x1, y1, database units")},
                   {"gap", param("number", "from what it encloses to the ring's active, database units (default: the process's, 360 in SG13G2)")}, {"net", param("string", "the net it is tied to, as vss")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const bool ntap = a["type"] == "ntap";
               const int64_t gap = a.contains("gap") ? whole(a["gap"], "gap") : t.planar ? t.planar->ringGap : 0;
               layout::Box around;
               if (a.contains("window")) {
                   const QJsonArray w = a["window"].toArray();
                   if (w.size() != 4) throw std::invalid_argument("the window is x0, y0, x1, y1");
                   around.add(double(whole(w[0], "x0")), double(whole(w[1], "y0")));
                   around.add(double(whole(w[2], "x1")), double(whole(w[3], "y1")));
               }
               std::set<int64_t> wanted;
               for (const int64_t id : idsOf(a, "shapes")) wanted.insert(id);
               for (const int64_t id : idsOf(a, "instances")) wanted.insert(-id);
               if (!wanted.empty()) {
                   const layout::Flat flat = layout::Hierarchy(c.workspace, str(a, "library"), cell, view).flatten();
                   std::set<int64_t> found;
                   const auto& tie = t.tie[ntap];
                   for (const auto& s : flat.shapes) {
                       if (!wanted.count(s.object)) continue;
                       found.insert(s.object);
                       const layout::Cover* same = nullptr;  // the ring's own layer over it, if this is one
                       for (const auto& k : tie ? tie->covers : std::vector<layout::Cover>{}) if (k.layer == flat.layers[s.layer].key) same = &k;
                       if (same && same->fills) continue;  // the ring's own well takes theirs in
                       const double more = same ? double(std::max<int64_t>(0, tie->ringFromCover - gap)) : 0;
                       around.add(s.x0 + flat.originX - more, s.y0 + flat.originY - more);
                       around.add(s.x1 + flat.originX + more, s.y1 + flat.originY + more);
                   }
                   if (found.size() != wanted.size()) throw std::invalid_argument("an id is not a drawn shape or instance of this view");
               }
               if (around.empty()) throw std::invalid_argument("give shapes, instances or a window to go around");
               if (gap < 0) throw std::invalid_argument("the gap is 0 or more");
               const auto snap = [&](double v, bool up) { return int64_t(up ? std::ceil(v / double(t.grid)) : std::floor(v / double(t.grid))) * t.grid; };
               const layout::Rect inner{snap(around.x0, false) - gap, snap(around.y0, false) - gap, snap(around.x1, true) + gap, snap(around.y1, true) + gap};
               // the master's own origin is the ring's inner corner, so rings of one size share it
               const layout::Generated g = layout::guardRing(t, ntap, {0, 0, inner.x1 - inner.x0, inner.y1 - inner.y0});
               int64_t id = 0;
               l.change("guard ring in " + cell, [&] {
                   oadb::LayoutInstance i;
                   i.cell = ensureMaster(l, g, "guard_" + str(a, "type") + "_" + std::to_string(inner.x1 - inner.x0) + "x" + std::to_string(inner.y1 - inner.y0), t);
                   i.at = {inner.x0, inner.y0};
                   id = l.addLayoutInstance(cell, view, i);
                   if (!a.contains("net")) return;
                   QJsonObject known = QJsonDocument::fromJson(QByteArray::fromStdString(l.prop(cell, view, "connectivity").value_or("{}"))).object(), placed = known["instances"].toObject();
                   placed[QString::number(id)] = QJsonObject{{"instance", "guard ring " + a["net"].toString()}, {"nets", QJsonObject{{"B", a["net"]}}}};
                   known["instances"] = placed;
                   l.setProp(cell, view, "connectivity", QJsonDocument(known).toJson(QJsonDocument::Compact).toStdString());
               });
               const int64_t w = layout::guardRingWidth(t);
               return QJsonValue(QJsonObject{{"instance", double(id)}, {"box", QJsonArray{double(inner.x0 - w), double(inner.y0 - w), double(inner.x1 + w), double(inner.y1 + w)}}});
           }});
    r.add({"layout_generate", "Generates a layout view from a schematic: a master per transistor, poly resistor or MIM capacitor size, n-devices, resistors and capacitors in one row and p-devices above, a tie per transistor body net, every other cell the schematic places by its own layout beside them, a labelled pin per schematic pin, and each terminal's net recorded. The wiring is left to route (layout_route); layout_connectivity tells what remains.",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}, {"schematic", param("string", "the schematic view (default \"schematic\")")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::Tech& t = needTech(l);
               const std::string libName = str(a, "library"), cell = str(a, "cell"), view = viewOf(a);
               const std::string schematic = a.contains("schematic") ? str(a, "schematic") : "schematic";
               for (const auto& v : l.views(cell))
                   if (v.name == view) throw std::invalid_argument(cell + " already has a view " + view);
               const sch::Connectivity con = sch::extract(c.workspace, libName, cell, schematic);
               if (!con.ok()) throw std::invalid_argument("the schematic has errors: " + con.errors.front());

               struct Device { std::string name; DrawnDevice drawn; std::map<std::string, std::string> nets;  // drawn as one cell with these: a matched pair's other (mirror empty), or a mirror's, with each one's fingers
                               std::vector<std::pair<std::string, std::map<std::string, std::string>>> partners = {}; std::vector<int> mirror = {}; int rows = 1;
                               bool upper() const { return drawn.spec->p; } bool transistor() const { return drawn.spec->make == "transistor"; } };
               std::vector<Device> devices;
               struct Block { std::string name, lib, cell; std::map<std::string, std::string> nets; layout::Box box; };
               std::vector<Block> blocks;
               for (const auto& i : sch::instances(l, cell, schematic)) {
                   const layout::DeviceSpec* spec = layout::deviceNamed(t, i.cell);
                   if (!spec) {
                       if (i.cell == "vdc" || i.cell == "vsin" || i.cell == "vpulse" || i.cell == "gnd" || i.cell == "idc" || i.cell == "port") continue;  // the testbench's: no mask
                       // Another cell, by its own layout
                       bool drawn = false;
                       for (const auto& v : c.workspace.library(i.lib).views(i.cell)) drawn = drawn || (v.name == "layout" && v.type == "layout");
                       std::string known;
                       for (const auto& d : t.devices) known += (known.empty() ? "" : ", ") + d.name;
                       if (!drawn) throw std::invalid_argument("no generator for instance " + i.name + " of " + i.cell + " in the kit " + t.kit + " (" + (known.empty() ? "it has none" : known) + "), and " + i.lib + "/" + i.cell + " has no layout to place");
                       const auto nets = con.instanceNets.find(i.name);
                       if (nets == con.instanceNets.end()) throw std::invalid_argument(i.name + " has no connections");
                       blocks.push_back({i.name, i.lib, i.cell, nets->second, layout::Hierarchy(c.workspace, i.lib, i.cell, "layout").box()});
                       if (blocks.back().box.empty()) throw std::invalid_argument("the layout of " + i.lib + "/" + i.cell + " is empty");
                       continue;
                   }
                   oadb::Library& master = c.workspace.library(i.lib);
                   const QJsonObject defaults = QJsonDocument::fromJson(QByteArray::fromStdString(master.cellProp(i.cell, "params").value_or("{}"))).object();
                   const auto value = [&](const std::string& p) {
                       const auto it = i.params.find(p);
                       return it != i.params.end() ? it->second : defaults.value(q(p)).toVariant().toString().toStdString();
                   };
                   if (!value("m").empty() && value("m") != "1") throw std::invalid_argument(i.name + " has m=" + value("m") + ": draw it as fingers (ng), or several instances");
                   std::set<std::string> params;
                   for (const auto& k : defaults.keys()) params.insert(k.toStdString());
                   for (const auto& [k, v] : i.params) params.insert(k);
                   const auto nets = con.instanceNets.find(i.name);
                   if (nets == con.instanceNets.end()) throw std::invalid_argument(i.name + " has no connections");
                   devices.push_back({i.name, drawDevice(t, *spec, value, {params.begin(), params.end()}, i.name), nets->second});
               }
               if (devices.empty() && blocks.empty()) throw std::invalid_argument(cell + "/" + schematic + " has no transistors or resistors to draw");
               // A matched pair's transistors are one cell, and a mirror's, where the first of them was
               std::vector<std::pair<std::string, std::string>> symmetric;  // drawn as each other's mirror image about one axis
               for (const auto& v : QJsonDocument::fromJson(QByteArray::fromStdString(l.prop(cell, schematic, "constraints").value_or("[]"))).array()) {
                   const QJsonArray names = v.toObject()["instances"].toArray();
                   if (v.toObject()["type"] == "symmetry") {
                       const Device* two[2] = {};
                       for (int k = 0; k < 2; ++k)
                           for (const Device& d : devices) if (q(d.name) == names[k].toString()) two[k] = &d;
                       if (!two[0] || !two[1]) throw std::invalid_argument("the schematic has no " + names[two[0] ? 1 : 0].toString().toStdString() + ", which a constraint makes symmetric (constraint_delete)");
                       if (two[0]->drawn.spec != two[1]->drawn.spec || two[0]->drawn.master != two[1]->drawn.master)
                           throw std::invalid_argument(two[0]->name + " and " + two[1]->name + " are symmetric but differ in kind or size");
                       symmetric.push_back({two[0]->name, two[1]->name});
                       continue;
                   }
                   const bool mirror = v.toObject()["type"] == "current_mirror";
                   const std::string what = mirror ? "a current mirror" : "a matched pair";
                   std::vector<Device> all;
                   std::string together;
                   for (const auto& n : names) {
                       const auto at = std::find_if(devices.begin(), devices.end(), [&](const Device& d) { return q(d.name) == n.toString(); });
                       if (at == devices.end()) throw std::invalid_argument("the schematic has no " + n.toString().toStdString() + ", which a constraint makes part of " + what + " (constraint_delete)");
                       all.push_back(*at);
                       together += (together.empty() ? "" : n == names.last() ? " and " : ", ") + at->name;
                   }
                   Device& one = all.front();
                   for (const Device& d : all) {
                       const DrawnDevice &x = d.drawn, &y = one.drawn;
                       if (!d.transistor()) throw std::invalid_argument(d.name + " is a " + x.spec->name + ": " + what + " is of transistors");
                       const bool alike = x.spec == y.spec && x.l == y.l && (mirror ? x.w / x.ng == y.w / y.ng && x.w % x.ng == 0 : x.w == y.w && x.ng == y.ng);
                       if (!alike) throw std::invalid_argument(together + " are " + what + " but differ in " + (mirror ? "length or finger width" : "size"));
                       for (const char* shared : {"S", "B", "G"})
                           if ((mirror || *shared != 'G') && one.nets[shared] != d.nets.at(shared))
                               throw std::invalid_argument(together + " are " + what + " but do not share their " + (*shared == 'S' ? "source" : *shared == 'B' ? "body" : "gate"));
                       if (mirror) one.mirror.push_back(x.ng);
                       if (&d != &one) one.partners.push_back({d.name, d.nets});
                   }
                   DrawnDevice& o = one.drawn;
                   o.g = mirror ? layout::mosMirrorCell(t, *o.spec, o.w / o.ng, o.l, one.mirror) : layout::mosPairCell(t, *o.spec, o.w, o.l, o.ng, one.rows = v.toObject()["rows"].toInt(1));
                   o.master = mirror ? mirrorMaster(t, *o.spec, o.w / o.ng, o.l, one.mirror) : (one.rows == 2 ? "quad_" : "pair_") + mosMaster(t, *o.spec, o.w, o.l, o.ng);
                   for (auto& d : devices) if (d.name == one.name) d = one;
                   devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const Device& d) { return std::any_of(one.partners.begin(), one.partners.end(), [&](const auto& p) { return p.first == d.name; }); }), devices.end());
               }

               QJsonObject placedNets;
               int pinCount = 0;
               std::optional<int64_t> axis;  // twice the x that both rows are symmetric about
               // How the process's kit has them placed; for blocks alone, by its metals
               const bool rules = t.planar.has_value();
               const int64_t coarse = t.metals.empty() ? 200 * t.grid : 4 * (t.metals[0].minWidth + t.metals[0].minSpace);
               const int64_t kGap = rules ? t.planar->apart : coarse;  // between devices: past the well's spacing, the implants' and the actives'
               const int64_t pinW = rules ? t.planar->pinW : coarse / 4, pinH = rules ? t.planar->pinH : coarse / 4, pinAside = (kGap * 94 / 100 + t.grid - 1) / t.grid * t.grid;
               l.change("generate " + cell + "/" + view, [&] {
                   l.createView(cell, view, "layout");
                   l.setProp(cell, view, "metersPerDbu", QString::number(t.metersPerDbu, 'g', 17).toStdString());
                   // Two rows: n-devices from y = 0, p-devices above the tallest n-device
                   // Both rows share their columns: every origin is past the widest left extent, so a p and an n device line up
                   int64_t kMargin = 0;  // the largest reach left of a cell's origin: the well's, in most processes
                   for (const auto& d : t.devices) for (const auto& k : d.covers) kMargin = std::max(kMargin, k.x);
                   for (const auto& d : devices) if (d.drawn.spec->make == "script") kMargin = std::max(kMargin, -layout::extentOf(d.drawn.g).x0);
                   int64_t rowTop = 0, x[2] = {0, 0}, nwellX0 = INT64_MAX, nwellX1 = INT64_MIN, nwellY0 = INT64_MAX, nwellY1 = INT64_MIN;
                   // (a capacitor, far taller than a transistor, stands beside both rows; in a symmetric layout it is on the axis, in the lower one)
                   const bool aside = symmetric.empty() && std::any_of(devices.begin(), devices.end(), [](const Device& d) { return d.drawn.spec->make != "capacitor"; });
                   for (const auto& d : devices)
                       if (!d.upper() && !(aside && d.drawn.spec->make == "capacitor")) rowTop = std::max(rowTop, layout::extentOf(d.drawn.g).y1);
                   const int64_t pY = rowTop + (rules ? t.planar->rowsApart : 2 * coarse);
                   std::map<std::pair<bool, std::string>, bool> tied;
                   struct Cell { std::string master; layout::Generated g; bool upper; QJsonObject nets; bool aside = false; };
                   std::vector<Cell> cells;
                   const auto place = [&](const std::string& master, const layout::Generated& g, bool upper, const QJsonObject& nets) { cells.push_back({master, g, upper, nets}); };
                   const auto put = [&](const Cell& c, int64_t at, bool mirrored) {
                       const layout::CellExtent own = layout::extentOf(c.g), e = mirrored ? layout::CellExtent{-own.x1, own.y0, -own.x0, own.y1} : own;
                       const bool upper = c.upper;
                       oadb::LayoutInstance i;
                       i.cell = c.master;
                       i.at = {at, upper ? pY + kMargin : 0};
                       if (mirrored) i.mirrorX = true, i.angle = 180;  // about the x axis and half round: about the y axis
                       if (upper) {
                           nwellX0 = std::min(nwellX0, i.at.x + e.x0);
                           nwellX1 = std::max(nwellX1, i.at.x + e.x1);
                           nwellY0 = std::min(nwellY0, i.at.y + e.y0);
                           nwellY1 = std::max(nwellY1, i.at.y + e.y1);
                       }
                       const int64_t id = l.addLayoutInstance(cell, view, i);
                       placedNets[QString::number(id)] = c.nets;
                   };
                   for (const auto& d : devices) {
                       const std::string master = ensureMaster(l, d.drawn.g, d.drawn.master, t);
                       const auto body = d.nets.find("B");
                       if (!d.transistor()) {
                           // By the terminals it was drawn with (a resistor's body, the substrate under it, has none in the layout)
                           QJsonObject nets;
                           for (const auto& [term, where] : d.drawn.g.terminals) {
                               const auto n = d.nets.find(term);
                               if (n == d.nets.end()) throw std::invalid_argument(d.name + " has no net on " + term);
                               nets[q(term)] = q(n->second);
                           }
                           place(master, d.drawn.g, d.upper(), QJsonObject{{"instance", q(d.name)}, {"nets", nets}});
                           cells.back().aside = aside && d.drawn.spec->make == "capacitor";
                           if (d.drawn.spec->make == "script" && body != d.nets.end() && !d.drawn.g.terminals.count("B") && t.tie[d.upper()]) tied[{d.upper(), body->second}] = true;
                           continue;
                       }
                       const bool pair = !d.partners.empty() && d.mirror.empty();
                       QJsonObject nets;
                       std::string names = d.name;
                       for (const char* term : {"D", "G", "S"}) {
                           const auto n = d.nets.find(term);
                           if (n == d.nets.end()) throw std::invalid_argument(d.name + " has no net on " + term);
                           const bool each = !d.partners.empty() && (*term == 'D' || (*term == 'G' && pair));  // a terminal of each one's: DA and DB, D1, D2, ...
                           nets[each ? QString(term) + (pair ? "A" : "1") : QString(term)] = q(n->second);
                           for (size_t k = 0; each && k < d.partners.size(); ++k) nets[QString(term) + (pair ? QString("B") : QString::number(k + 2))] = q(d.partners[k].second.at(term));
                       }
                       for (const auto& p : d.partners) names += " " + p.first;
                       place(master, d.drawn.g, d.upper(), QJsonObject{{"instance", q(names)}, {"nets", nets}});
                       if (body == d.nets.end()) throw std::invalid_argument(d.name + " has no net on B");
                       if (t.tie[d.upper()]) tied[{d.upper(), body->second}] = true;
                   }
                   for (const auto& [key, unused] : tied) {
                       (void)unused;
                       const layout::Generated g = layout::tapCell(t, key.first);
                       const std::string master = ensureMaster(l, g, key.first ? "ntap" : "ptap", t);
                       place(master, g, key.first, QJsonObject{{"instance", q("tie " + key.second)}, {"nets", QJsonObject{{"B", q(key.second)}}}});
                   }
                   if (symmetric.empty()) {
                       // A tie near enough to every transistor (SG13G2's LU.a, LU.b: within 20 um): in a long row, one more wherever the last, or the row's start, would be too far
                       const int64_t kTieEvery = rules ? t.planar->tieEvery : INT64_MAX;
                       int64_t since[2] = {0, 0};
                       const auto next = [&](const Cell& c) { put(c, x[c.upper] + kMargin, false), x[c.upper] += kMargin + layout::extentOf(c.g).x1 + kGap; };
                       const auto isTie = [](const Cell& c) { return c.nets["instance"].toString().startsWith("tie "); };
                       const auto isAside = [](const Cell& c) { return c.aside; };
                       for (const Cell& c : cells) {
                           if (isAside(c)) continue;
                           if (!isTie(c) && x[c.upper] > since[c.upper] && x[c.upper] + kMargin + layout::extentOf(c.g).x1 - since[c.upper] > kTieEvery) {
                               for (const Cell& tie : cells)
                                   if (isTie(tie) && tie.upper == c.upper) next(tie);
                               since[c.upper] = x[c.upper];
                           }
                           next(c);
                       }
                       x[0] = std::max(x[0], x[1]);
                       for (const Cell& c : cells)
                           if (isAside(c)) next(c);
                   } else {
                       // Each row about one axis: those with no partner in the middle, the pairs outside them, first to last, each one's second mirrored; then the ties.
                       // ponytail: several alone in the middle are centred together, not each: give them one device, a matched pair or a mirror, to have them on the axis
                       const auto named = [&](const std::string& n) { return [&, n](const Cell& c) { return c.nets["instance"].toString().toStdString() == n; }; };
                       int64_t left[2] = {0, 0}, twiceAxis[2] = {0, 0};  // from the row's own start
                       struct Seat { const Cell* cell; int64_t at; bool mirrored; };
                       std::vector<Seat> seats[2];
                       for (const bool upper : {false, true}) {
                           std::vector<std::pair<const Cell*, const Cell*>> pairs;
                           std::vector<const Cell*> alone, ties;
                           for (const Cell& c : cells) {
                               if (c.upper != upper) continue;
                               const std::string n = c.nets["instance"].toString().toStdString();
                               const auto p = std::find_if(symmetric.begin(), symmetric.end(), [&](const auto& x2) { return x2.first == n || x2.second == n; });
                               if (n.rfind("tie ", 0) == 0) ties.push_back(&c);
                               else if (p == symmetric.end()) alone.push_back(&c);
                               else if (p->first == n) pairs.push_back({&c, &*std::find_if(cells.begin(), cells.end(), named(p->second))});
                           }
                           int64_t at = 0;
                           const auto seat = [&](const Cell* c, bool mirrored) {
                               const layout::CellExtent e = layout::extentOf(c->g);
                               seats[upper].push_back({c, at + kMargin - (mirrored ? -e.x1 : e.x0), mirrored});
                               at += kMargin + (e.x1 - e.x0) + kGap;
                           };
                           for (size_t k = pairs.size(); k-- > 0;) seat(pairs[k].first, false);
                           for (const Cell* c : alone) seat(c, false);
                           for (const auto& p : pairs) seat(p.second, true);
                           twiceAxis[upper] = at - kGap + kMargin;  // both ends are kMargin in
                           for (const Cell* c : ties) seat(c, false);
                       }
                       const int64_t widest = std::max(twiceAxis[0], twiceAxis[1]);
                       for (const bool upper : {false, true}) {
                           left[upper] = (widest - twiceAxis[upper]) / 2 / t.grid * t.grid;
                           for (const Seat& s2 : seats[upper]) put(*s2.cell, left[upper] + s2.at, s2.mirrored);
                           if (!seats[upper].empty()) axis = 2 * left[upper] + twiceAxis[upper];
                       }
                   }
                   // The cells it places, by their own layouts: on shelves to the right of the devices, as wide together as high
                   if (!blocks.empty()) {
                       const int64_t kApart = rules ? t.planar->blocksApart : 2 * coarse;  // two wells of different nets
                       int64_t left0 = devices.empty() ? 0 : axis ? *axis + kMargin + kApart : std::max(x[0], x[1]) + kApart, widest = 0, atX = left0, atY = 0, shelf = 0;
                       if (axis) left0 = atX = left0 + pinAside + pinW;  // past the pins there
                       double area = 0;
                       for (const Block& b : blocks) area += (b.box.x1 - b.box.x0 + kApart) * (b.box.y1 - b.box.y0 + kApart), widest = std::max(widest, int64_t(std::ceil(b.box.x1 - b.box.x0)));
                       const int64_t wide = std::max(widest, int64_t(1.2 * std::sqrt(area)));
                       for (const Block& b : blocks) {
                           const int64_t w = int64_t(std::ceil((b.box.x1 - b.box.x0) / double(t.grid))) * t.grid, h = int64_t(std::ceil((b.box.y1 - b.box.y0) / double(t.grid))) * t.grid;
                           if (atX > left0 && atX + w > left0 + wide) atX = left0, atY += shelf + kApart, shelf = 0;
                           oadb::LayoutInstance i;
                           if (b.lib != libName) i.lib = b.lib;
                           i.cell = b.cell;
                           i.at = {atX - int64_t(std::floor(b.box.x0 / double(t.grid))) * t.grid, atY - int64_t(std::floor(b.box.y0 / double(t.grid))) * t.grid};
                           const int64_t id = l.addLayoutInstance(cell, view, i);
                           QJsonObject nets;
                           for (const auto& [pin, net] : b.nets) nets[q(pin)] = q(net);
                           placedNets[QString::number(id)] = QJsonObject{{"instance", q(b.name)}, {"nets", nets}};
                           atX += w + kApart, shelf = std::max(shelf, h);
                       }
                   }
                   // One well across the p row: the devices share their tie (LU.a)
                   if (rules && t.planar->well && nwellX0 < nwellX1) l.addLayoutShape(cell, view, layout::rectShape(*t.planar->well, {nwellX0, nwellY0, nwellX1, nwellY1}));
                   // A pin for each schematic pin, in a column to the left of the rows; in a symmetric layout, those of two nets that mirror each other across from one another, each on its device's side
                   std::map<std::string, std::string> twin;
                   std::set<std::string> right;
                   if (axis) {
                       const auto pairUp = [&](const std::map<std::string, std::string>& one, const std::map<std::string, std::string>& other) {
                           for (const auto& [term, net] : one)
                               if (const auto o = other.find(term); o != other.end() && o->second != net && twin.emplace(net, o->second).second) twin.emplace(o->second, net), right.insert(o->second);
                       };
                       for (const Device& d : devices) {
                           if (d.mirror.empty() && d.partners.size() == 1) pairUp(d.nets, d.partners[0].second);
                           for (const auto& [x1, x2] : symmetric)
                               if (d.name == x1)
                                   for (const Device& e : devices) if (e.name == x2) pairUp(d.nets, e.nets);
                       }
                   }
                   std::map<std::string, int64_t> pinAt;
                   int64_t pinY = 0;
                   const int metal = 0;
                   for (const auto& p : sch::pins(l, cell, schematic)) {
                       const auto other = twin.find(p.name);
                       const bool two = other != twin.end() && twin[other->second] == p.name;
                       const auto across = two ? pinAt.find(other->second) : pinAt.end();
                       const int64_t y = across != pinAt.end() ? across->second : pinY;
                       const layout::Rect box = two && right.count(p.name) ? layout::Rect{*axis + pinAside, y, *axis + pinAside + pinW, y + pinH} : layout::Rect{-pinAside - pinW, y, -pinAside, y + pinH};
                       pinAt[p.name] = y;
                       const int layer = t.metals[metal].layer.first;
                       l.addLayoutShape(cell, view, layout::rectShape(t.metals[metal].layer, box));
                       l.addLayoutShape(cell, view, layout::rectShape({layer, t.pinDatatype}, box));
                       oadb::LayoutShape text;
                       text.layer = layer;
                       text.datatype = t.textDatatype;
                       text.kind = "text";
                       text.points = {{(box.x0 + box.x1) / 2, (box.y0 + box.y1) / 2}};
                       text.text = p.name;
                       l.addLayoutShape(cell, view, text);
                       ++pinCount;
                       if (across == pinAt.end()) pinY += 2 * pinH;
                   }
                   QJsonObject connected{{"schematic", q(schematic)}, {"instances", placedNets}};
                   if (axis) connected["twice_axis"] = double(*axis);
                   l.setProp(cell, view, "connectivity", QJsonDocument(connected).toJson(QJsonDocument::Compact).toStdString());
               });
               return QJsonValue(QJsonObject{{"devices", (int)devices.size()}, {"cells", (int)blocks.size()}, {"pins", pinCount}, {"instances", placedNets.size()}});
           }});
    r.add({"layout_route", "Routes a generated layout's nets: joins each net's terminals with wires and vias on the process's metals, clear of all that is there by its rules, taking up and rerouting a net in "
                           "another's way (one undo step). In a layout generated about an axis, two nets whose devices mirror each other's get wires that do too (mirrors names the other). Wires already drawn are kept and used. Returns each net's length and vias, those it found no way for, and what layout_connectivity then says. Check it with verify_drc and verify_lvs.",
           object({{"library", kLib}, {"cell", kCell}},
                  {{"view", kView}, {"nets", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}, {"description", "these nets only (default: all with something left to join)"}}},
                   {"widths_um", QJsonObject{{"type", "object"}, {"description", "wider wires, by net, as {\"vdd\": 0.8}: that wide wherever there is room once all is routed, with as many cuts to a via as that fits; else each metal's least width"}}},
                   {"shields", QJsonObject{{"type", "object"}, {"description", "quiet nets, each with the ground whose wires are to run along both sides of its own, wherever there is room: {\"vref\": \"vss\"}"}}},
                   {"top", param("string", "the highest metal to use (default the fourth); a terminal above it is still reached")},
                   {"step", param("integer", "the grid of the wires' centres, database units (default: a seventh of the finest metal's pitch): smaller finds tighter ways, slower")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const std::string cell = str(a, "cell"), view = viewOf(a);
               needLayoutView(l, cell, view);
               const layout::Tech& t = needTech(l);
               layout::RouteOptions o;
               for (const auto& v : a["nets"].toArray()) o.nets.push_back(v.toString().toStdString());
               const QJsonObject widths = a["widths_um"].toObject();
               for (auto it = widths.begin(); it != widths.end(); ++it) {
                   if (!(it.value().toDouble() > 0)) throw std::invalid_argument("the width of " + it.key().toStdString() + " is a number of microns above 0");
                   o.widths[it.key().toStdString()] = std::llround(it.value().toDouble() * 1e-6 / t.metersPerDbu);
               }
               const QJsonObject shields = a["shields"].toObject();
               for (auto it = shields.begin(); it != shields.end(); ++it) {
                   if (!it.value().isString()) throw std::invalid_argument("a shield is a net's name: {\"" + it.key().toStdString() + "\": \"vss\"}");
                   o.shields[it.key().toStdString()] = it.value().toString().toStdString();
               }
               if (a.contains("top") && (o.top = layout::metalIndex(t, str(a, "top"))) < 0) throw std::invalid_argument(str(a, "top") + " is no metal of " + t.name);
               o.top = std::min(o.top, int(t.metals.size()) - 1);
               if (a.contains("step")) o.step = whole(a["step"], "step");
               const layout::RouteResult found = layout::route(c.workspace, str(a, "library"), t, cell, view, o);
               QJsonArray nets, failed;
               l.change("route " + cell, [&] {
                   for (const auto& n : found.nets) {
                       l.addLayoutObjects(cell, view, n.shapes, {});
                       QJsonObject one{{"net", q(n.name)}, {"length_um", n.um}, {"vias", n.vias}};
                       if (!n.mirrors.empty()) one["mirrors"] = q(n.mirrors);
                       if (n.shielded > 0) one["shielded_um"] = n.shielded;
                       nets.append(one);
                   }
               });
               for (const auto& n : found.failed) failed.append(q(n));
               const layout::ConnectivityReport rep = layout::checkConnectivity(c.workspace, str(a, "library"), t, cell, view);
               QJsonArray open, shorts;
               for (const auto& n : rep.nets) if (n.groups > 1) open.append(q(n.name));
               for (const auto& [x, y] : rep.shorts) shorts.append(QJsonArray{q(x), q(y)});
               return QJsonValue(QJsonObject{{"routed", nets}, {"failed", failed}, {"open", open}, {"shorts", shorts}, {"clean", rep.clean()}});
           }});
    r.add({"layout_connectivity", "How much of a generated layout is wired: per net its terminals, separately wired groups and the flight lines still to route; and any nets the wiring shorts. Bounding boxes only: sign-off is LVS.",
           object({{"library", kLib}, {"cell", kCell}}, {{"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library& l = libOf(c, a);
               const layout::ConnectivityReport rep = layout::checkConnectivity(c.workspace, str(a, "library"), needTech(l), str(a, "cell"), viewOf(a));
               QJsonArray nets, shorts;
               for (const auto& n : rep.nets) {
                   QJsonArray lines;
                   for (const auto& f : n.flightLines) lines.append(QJsonArray{(double)f.x0, (double)f.y0, (double)f.x1, (double)f.y1});
                   nets.append(QJsonObject{{"net", q(n.name)}, {"terminals", n.terminals}, {"groups", n.groups}, {"flightLines", lines}});
               }
               for (const auto& [x, y] : rep.shorts) shorts.append(QJsonArray{q(x), q(y)});
               return QJsonValue(QJsonObject{{"nets", nets}, {"shorts", shorts}, {"clean", rep.clean()}});
           },
           true});
}

}  // namespace cmd
