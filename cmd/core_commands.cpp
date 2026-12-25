// The design database's commands: what the Library Manager does, callable from the GUI, scripts and MCP alike
#include "cmd/registry.h"
#include "oadb/oadb.h"

#include <QJsonDocument>

#include <algorithm>
#include <map>
#include <regex>
#include <stdexcept>
#include <string>

namespace cmd {

namespace {

QJsonObject str(const QString& description) { return param("string", description); }
QJsonObject params(std::initializer_list<std::pair<const char*, QJsonObject>> props) { return object(props); }

std::string s(const QJsonObject& a, const char* key) { return a[key].toString().toStdString(); }
QString q(const std::string& v) { return QString::fromStdString(v); }

oadb::Library& lib(Context& c, const QJsonObject& a) { return c.workspace.library(s(a, "library")); }

const QJsonObject kLib = str("library name"), kCell = str("cell name"), kView = str("view name");

// "lib/cell" and "lib/cell/view" in a property's text (a config's top and bindings, an ADE setup's designs) as another's
std::string renamed(std::string text, const std::string& from, const std::string& to) {
    for (const std::string end : {"\"", "/"}) {
        const std::string was = "\"" + from + end, now = "\"" + to + end;
        for (size_t at = 0; (at = text.find(was, at)) != std::string::npos; at += now.size()) text.replace(at, was.size(), now);
    }
    return text;
}

// All a library says of a cell said of another: how many instances
int rename(oadb::Library& l, const std::string& fromLib, const std::string& from, const std::string& toLib, const std::string& to) {
    int moved = 0;
    l.change("rename " + from + " to " + to, [&] {
        moved = l.moveMasters(fromLib, from, toLib, to);
        for (const auto& cell : l.cells())
            for (const auto& v : l.views(cell))
                for (const auto& [key, value] : l.props(cell, v.name))
                    if (const std::string now = renamed(value, fromLib + "/" + from, toLib + "/" + to); now != value) l.setProp(cell, v.name, key, now);
    });
    return moved;
}

// A cell's own netlist (its CDL) defines it by name
void nameInNetlist(oadb::Library& l, const std::string& from, const std::string& to) {
    const auto text = l.cellProp(to, "cdl");
    if (!text) return;
    static const std::regex head("(\\.SUBCKT[ \\t]+)([^ \\t\\\\]+)", std::regex::icase);
    std::string out;
    auto from_ = text->cbegin();
    for (std::smatch m; std::regex_search(from_, text->cend(), m, head); from_ = m.suffix().first) out += std::string(m.prefix()) + m[1].str() + (m[2] == from ? to : m[2].str());
    out += std::string(from_, text->cend());
    if (out != *text) l.setCellProp(to, "cdl", out);
}

void copyView(oadb::Library& from, const std::string& cell, const std::string& view, oadb::Library& into, const std::string& toCell, const std::string& toView) {
    const std::string type = from.viewType(cell, view);
    into.createView(toCell, toView, type);
    for (const auto& x : from.pins(cell, view)) into.addPin(toCell, toView, x);
    for (const auto& x : from.instances(cell, view)) into.addInstance(toCell, toView, x);
    for (const auto& x : from.wires(cell, view)) into.addWire(toCell, toView, x);
    for (const auto& x : from.labels(cell, view)) into.addLabel(toCell, toView, x);
    for (const auto& x : from.shapes(cell, view)) into.addShape(toCell, toView, x);
    std::map<std::string, std::string> ids;  // a layout instance's, there and here
    if (const auto shapes = from.layoutShapes(cell, view); type == "layout") {
        auto placed = from.layoutInstances(cell, view);
        for (auto& i : placed) if (i.lib.empty() && &from != &into) i.lib = from.name();
        into.addLayoutObjects(toCell, toView, shapes, placed);
        const auto now = into.layoutInstances(toCell, toView);
        for (size_t k = 0; k < now.size() && k < placed.size(); ++k) ids[std::to_string(placed[k].id)] = std::to_string(now[k].id);
    }
    for (auto [key, value] : from.props(cell, view)) {
        value = renamed(value, from.name() + "/" + cell, into.name() + "/" + toCell);
        if (key == "connectivity") {  // what layout_generate placed, by the instances' ids
            QJsonObject all = QJsonDocument::fromJson(QByteArray::fromStdString(value)).object();
            const QJsonObject was = all["instances"].toObject();
            QJsonObject is;
            for (auto it = was.begin(); it != was.end(); ++it) if (const auto id = ids.find(it.key().toStdString()); id != ids.end()) is[q(id->second)] = it.value();
            all["instances"] = is;
            value = QJsonDocument(all).toJson(QJsonDocument::Compact).toStdString();
        }
        into.setProp(toCell, toView, key, value);
    }
}

}  // namespace

void addCoreCommands(Registry& r) {
    r.add({"workspace_libraries", "Lists the workspace's libraries.", params({}), [](Context& c, const QJsonObject&) {
               QJsonArray out;
               for (const auto& n : c.workspace.libraries()) out.append(q(n));
               return QJsonValue(out);
           }, true});
    r.add({"api_info", "What this API is: mode app (the running window, which follows every call) or headless (the database only), and how many commands it has.", params({}),
           [](Context& c, const QJsonObject&) {
               const auto all = c.registry->commands();
               return QJsonValue(QJsonObject{{"mode", c.registry->find("ui_state") ? "app" : "headless"}, {"commands", (int)all.size()}, {"workspace", QString::fromStdString(c.workspace.file())}});
           },
           true});
    r.add({"api_list", "Every command: its name, description, parameters as a JSON schema, whether it only reads. query narrows it to names and descriptions holding that text.",
           object({}, {{"query", param("string", "text to look for")}}),
           [](Context& c, const QJsonObject& a) {
               QJsonArray out;
               const QString query = a["query"].toString();
               for (const auto* k : c.registry->commands())
                   if (query.isEmpty() || k->name.contains(query, Qt::CaseInsensitive) || k->description.contains(query, Qt::CaseInsensitive))
                       out.append(QJsonObject{{"name", k->name}, {"description", k->description}, {"params", k->params}, {"read_only", k->readOnly}});
               return QJsonValue(out);
           },
           true});
    r.add({"library_create", "Creates a library file and defines it in the workspace.",
           params({{"library", kLib}, {"path", str("file path, relative to the workspace file")}}),
           [](Context& c, const QJsonObject& a) {
               c.workspace.createLibrary(s(a, "library"), s(a, "path"));
               return QJsonValue(a["library"]);
           }});
    r.add({"library_define", "Adds an existing library file to the workspace.",
           params({{"library", kLib}, {"path", str("file path, relative to the workspace file")}}),
           [](Context& c, const QJsonObject& a) {
               c.workspace.defineLibrary(s(a, "library"), s(a, "path"));
               return QJsonValue(a["library"]);
           }});
    r.add({"library_undefine", "Removes a library from the workspace (its file stays).", params({{"library", kLib}}),
           [](Context& c, const QJsonObject& a) {
               c.workspace.undefineLibrary(s(a, "library"));
               return QJsonValue(a["library"]);
           }});
    r.add({"library_export", "Returns the library as deterministic text (for diffs and review).", params({{"library", kLib}}),
           [](Context& c, const QJsonObject& a) { return QJsonValue(q(lib(c, a).exportText())); }, true});

    r.add({"cell_list", "Lists a library's cells.", params({{"library", kLib}}), [](Context& c, const QJsonObject& a) {
               QJsonArray out;
               for (const auto& n : lib(c, a).cells()) out.append(q(n));
               return QJsonValue(out);
           }, true});
    r.add({"cell_create", "Creates an empty cell.", params({{"library", kLib}, {"cell", kCell}}), [](Context& c, const QJsonObject& a) {
               lib(c, a).createCell(s(a, "cell"));
               return QJsonValue(a["cell"]);
           }});
    r.add({"cell_rename", "Renames a cell, and everything in the workspace that names it follows: its instances in schematics and layouts, configs and ADE setups. Each library's change is an undo step of its own. Returns "
                          "the new name and how many instances moved.",
           params({{"library", kLib}, {"cell", kCell}, {"to", str("new cell name")}}),
           [](Context& c, const QJsonObject& a) {
               const std::string home = s(a, "library"), from = s(a, "cell"), to = s(a, "to");
               int placed = 0;
               lib(c, a).change("rename cell " + from + " to " + to, [&] {
                   lib(c, a).renameCell(from, to);
                   nameInNetlist(lib(c, a), from, to);
                   placed += rename(lib(c, a), home, from, home, to);
               });
               for (const auto& other : c.workspace.libraries())
                   if (other != home) placed += rename(c.workspace.library(other), home, from, home, to);
               return QJsonValue(QJsonObject{{"cell", a["to"]}, {"instances", placed}});
           }});
    r.add({"cell_copy", "Copies a cell with its properties and all of its views, in this library or into another, as one undo step there. What it places stays placed; its own configs and ADE setups that name it name the copy.",
           cmd::object({{"library", kLib}, {"cell", kCell}, {"to", str("the copy's name")}}, {{"to_library", str("the library to put it in (default the same)")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library &from = lib(c, a), &into = a.contains("to_library") ? c.workspace.library(s(a, "to_library")) : from;
               const std::string cell = s(a, "cell"), to = s(a, "to");
               into.change("copy " + from.name() + "/" + cell + " to " + to, [&] {
                   into.createCell(to);
                   for (const auto& [key, value] : from.cellProps(cell)) into.setCellProp(to, key, value);
                   nameInNetlist(into, cell, to);
                   for (const auto& v : from.views(cell)) copyView(from, cell, v.name, into, to, v.name);
               });
               return QJsonValue(a["to"]);
           }});
    r.add({"view_copy", "Copies a view: beside it under another name, or to another cell (made when there is none), in this library or another. One undo step.",
           cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}}, {{"to_view", str("the copy's name (default the same)")}, {"to_cell", str("the cell to put it in (default the same)")}, {"to_library", str("and the library (default the same)")}}),
           [](Context& c, const QJsonObject& a) {
               oadb::Library &from = lib(c, a), &into = a.contains("to_library") ? c.workspace.library(s(a, "to_library")) : from;
               const std::string cell = s(a, "cell"), view = s(a, "view"), toCell = a.contains("to_cell") ? s(a, "to_cell") : cell, toView = a.contains("to_view") ? s(a, "to_view") : view;
               into.change("copy " + cell + "/" + view + " to " + toCell + "/" + toView, [&] {
                   const auto cells = into.cells();
                   if (std::find(cells.begin(), cells.end(), toCell) == cells.end()) into.createCell(toCell);
                   copyView(from, cell, view, into, toCell, toView);
               });
               return QJsonValue(QJsonObject{{"library", q(into.name())}, {"cell", q(toCell)}, {"view", q(toView)}});
           }});
    r.add({"cell_delete", "Deletes a cell with all its views.", params({{"library", kLib}, {"cell", kCell}}),
           [](Context& c, const QJsonObject& a) {
               lib(c, a).deleteCell(s(a, "cell"));
               return QJsonValue(a["cell"]);
           }});

    r.add({"view_list", "Lists a cell's views with their types.", params({{"library", kLib}, {"cell", kCell}}),
           [](Context& c, const QJsonObject& a) {
               QJsonArray out;
               for (const auto& v : lib(c, a).views(s(a, "cell"))) out.append(QJsonObject{{"view", q(v.name)}, {"type", q(v.type)}});
               return QJsonValue(out);
           }, true});
    r.add({"library_views", "Every cell of a library with its views and their types, in one call: {cell: [{view, type}]} (a navigator's whole tree).",
           params({{"library", kLib}}),
           [](Context& c, const QJsonObject& a) {
               QJsonObject out;
               oadb::Library& l = lib(c, a);
               for (const auto& cell : l.cells()) {
                   QJsonArray views;
                   for (const auto& v : l.views(cell)) views.append(QJsonObject{{"view", q(v.name)}, {"type", q(v.type)}});
                   out[q(cell)] = views;
               }
               return QJsonValue(out);
           }, true});
    r.add({"view_create", "Creates an empty view of a cell.",
           params({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"type", str("view type: schematic, symbol, layout, config, maestro, verifier or veriloga")}}),
           [](Context& c, const QJsonObject& a) {
               lib(c, a).createView(s(a, "cell"), s(a, "view"), s(a, "type"));
               return QJsonValue(a["view"]);
           }});
    r.add({"view_delete", "Deletes a view.", params({{"library", kLib}, {"cell", kCell}, {"view", kView}}),
           [](Context& c, const QJsonObject& a) {
               lib(c, a).deleteView(s(a, "cell"), s(a, "view"));
               return QJsonValue(a["view"]);
           }});

    r.add({"prop_set", "Sets a view's property to a JSON value (undoable).",
           params({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"key", str("property name")},
                   {"value", QJsonObject{{"description", "any JSON value"}}}}),
           [](Context& c, const QJsonObject& a) {
               const QJsonDocument d = a["value"].isObject() ? QJsonDocument(a["value"].toObject())
                                       : a["value"].isArray() ? QJsonDocument(a["value"].toArray())
                                                              : QJsonDocument(QJsonArray{a["value"]});  // a scalar: wrapped
               QByteArray text = d.toJson(QJsonDocument::Compact);
               if (!a["value"].isObject() && !a["value"].isArray()) text = text.mid(1, text.size() - 2);  // unwrapped again
               lib(c, a).setProp(s(a, "cell"), s(a, "view"), s(a, "key"), text.toStdString());
               return a["value"];
           }});
    r.add({"prop_get", "Returns a view's property.", params({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"key", str("property name")}}),
           [](Context& c, const QJsonObject& a) {
               const auto v = lib(c, a).prop(s(a, "cell"), s(a, "view"), s(a, "key"));
               if (!v) throw std::runtime_error("no property '" + s(a, "key") + "' on " + s(a, "cell") + "/" + s(a, "view"));
               const QByteArray wrapped = "[" + QByteArray::fromStdString(*v) + "]";
               return QJsonDocument::fromJson(wrapped).array().at(0);
           }, true});

    r.add({"edit_undo", "Undoes the library's last change; returns what it undid.", params({{"library", kLib}}),
           [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const std::string label = l.undoLabel();
               if (!l.undo()) throw std::runtime_error("nothing to undo in library " + l.name());
               return QJsonValue(q(label));
           }});
    r.add({"edit_redo", "Redoes the library's last undone change; returns what it redid.", params({{"library", kLib}}),
           [](Context& c, const QJsonObject& a) {
               auto& l = lib(c, a);
               const std::string label = l.redoLabel();
               if (!l.redo()) throw std::runtime_error("nothing to redo in library " + l.name());
               return QJsonValue(q(label));
           }});
}

}  // namespace cmd
