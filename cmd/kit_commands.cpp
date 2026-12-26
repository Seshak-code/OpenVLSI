// Process kits as commands: which there are, what one holds, what is wrong with it, and making and changing one's own (kit/kit.h, docs/kits.md).
#include "cmd/registry.h"
#include "flow/rtl_flow.h"
#include "kit/kit.h"
#include "layout/tech.h"
#include "oadb/oadb.h"
#include "sim/veriloga.h"

#include <QJsonDocument>
#include <QSaveFile>

#include <algorithm>
#include <filesystem>
#include <regex>
#include <set>
#include <stdexcept>

namespace cmd {

namespace {

namespace fs = std::filesystem;
QString q(const std::string& s) { return QString::fromStdString(s); }
std::string s(const QJsonObject& a, const char* k) { return a[k].toString().toStdString(); }
const QJsonObject kKit{{"type", "string"}, {"x-choices", true}, {"description", "the kit's name (kit_list)"}};

kit::KitPtr needKit(const std::string& name) {
    if (const auto k = kit::find(name)) return k;
    std::string known;
    for (const auto& k : kit::all()) known += (known.empty() ? "" : ", ") + k->name;
    throw std::invalid_argument("no process kit " + name + " (there are: " + known + ")");
}

// All that is wrong with a kit, each with its place in the file, and what it does without
QJsonObject checked(const kit::Kit& k) {
    std::vector<std::string> problems;
    QJsonArray lacks;
    const auto without = [&](const char* part, const char* means) { lacks.append(QJsonObject{{"part", part}, {"means", means}}); };
    if (!k.error.empty()) {
        problems.push_back(k.error);
    } else {
        const kit::Reader r(k.json, "", &problems);
        r.known({"name", "extends", "title", "about", "layout", "devices", "checks", "digital"});
        if (const std::string own = r.text("name", k.name); own != k.name && !k.own.value("name").isUndefined()) r.problem("name", "is " + own + ", and its folder is " + k.name + ": they are the same");
        const flow::Platform p = flow::platformFrom(k, &problems);
        if (k.json.contains("layout")) {
            const layout::Tech t = layout::techOf(k, &problems);
            if (t.devices.empty()) without("devices", "no transistor, resistor or capacitor is drawn for you: cells are drawn by hand, or by a script of your own");
            if (sim::findOpenVaf().empty() && std::any_of(t.models.begin(), t.models.end(), [](const auto& m) { return fs::path(m.first).extension() == ".va"; }))
                without("devices.models", "it has models in Verilog-A, and OpenVAF, which compiles them, is not here (on the PATH, in ~/eda/bin, or named in OPENVAF): its devices cannot be installed");
            if (!t.modelsFrom.empty()) without("devices.models", ("its models are not in it: they are " + t.modelsFrom + "'s. Get them, and name their folder in kit_install's models").c_str());
            if (t.metals.empty()) without("layout.metals", "nothing can be wired: no vias, pins or routing");
            if (p.techLef.empty() && std::any_of(t.metals.begin(), t.metals.end(), [&](const auto& m) { return !(m.area > 0 || m.edge > 0 || (m.height > 0 && t.permittivity > 0)); }))
                without("layout.metals.height_um", "with no height_um, thickness_um and layout.permittivity a layout's wiring cannot be extracted (verify_extract): a simulation has its devices alone");
            for (const auto& other : kit::all())
                if (other->name != k.name && other->error.empty() && other->json.contains("layout") && other->json.value("layout").toObject().value("process").toString(q(other->name)) == q(t.name))
                    problems.push_back("layout.process is " + t.name + ", which the kit " + other->name + " has too: a library could not tell them apart");
        } else {
            without("layout", "no layout can be drawn by hand on it");
        }
        if (p.drcDeck.empty() && k.json.contains("layout")) without("checks.drc.deck", "verify_drc checks the rules of layout.metals, layout.vias and layout.rules, and no others");
        if (p.lvsDeck.empty()) without("checks.lvs.deck", "verify_lvs compares a layout by the wiring between its generated devices, and not what is drawn inside one");
        if (!p.digital) without("digital", "Verilog cannot be taken to layout on it (flow_run)");
        // the files it names
        const std::string flowDir = acutesim::compute::orchestration::RtlFlowTools::detect().flowDir;
        std::set<std::string> files;
        for (const auto& f : {p.drcDeck, p.lvsDeck, p.cdl, p.setRC, p.techLef, p.layerProperties}) files.insert(f);
        for (const auto* list : {&p.liberty, &p.cellGds, &p.cellVerilog}) files.insert(list->begin(), list->end());
        for (const auto& [name, liberty] : p.corners) files.insert(liberty.begin(), liberty.end());
        files.erase("");
        for (const auto& f : files)
            if (!fs::exists(flow::platformFile(p, flowDir, f)))
                problems.push_back("it names the file " + f + ", which is not in its folder" + (k.where == "built in" || k.folders.size() > 1 ? " nor among the flow's (" + (flowDir.empty() ? std::string("OpenROAD-flow-scripts is not set up") : flowDir) + ")" : ""));
    }
    QJsonArray list;
    for (const auto& p : problems) list.append(q(p));
    return {{"kit", q(k.name)}, {"folder", q(k.folders.front())}, {"where", q(k.where)}, {"ok", problems.empty()}, {"problems", list}, {"without", lacks}};
}

void save(const fs::path& folder, const QJsonObject& json) {
    fs::create_directories(folder);
    QSaveFile f(q((folder / "kit.json").string()));
    if (!f.open(QIODevice::WriteOnly) || f.write(QByteArray::fromStdString(kit::written(json))) < 0 || !f.commit()) throw std::runtime_error("cannot write " + (folder / "kit.json").string() + ": " + f.errorString().toStdString());
}

// Where a new kit starts when it extends none: two metals and a via, to be replaced by the process's own
QJsonObject firstLayout() {
    const auto layer = [](const char* name, const char* gds, const char* color, const char* about) { return QJsonObject{{"name", name}, {"gds", gds}, {"color", color}, {"about", about}}; };
    return {{"unit_um", 0.001}, {"grid_um", 0.005}, {"pin_datatype", 2}, {"label_datatype", 25},
            {"layers", QJsonArray{layer("Metal1", "8/0", "#39bfff", "the lowest metal"), layer("Via1", "19/0", "#ccccff", "joins Metal1 to Metal2"), layer("Metal2", "10/0", "#ccccd9", "the metal above it")}},
            {"metals", QJsonArray{QJsonObject{{"layer", "Metal1"}, {"min_width_um", 0.2}, {"min_space_um", 0.2}, {"min_area_um2", 0.1}}, QJsonObject{{"layer", "Metal2"}, {"min_width_um", 0.2}, {"min_space_um", 0.2}, {"min_area_um2", 0.1}}}},
            {"vias", QJsonArray{QJsonObject{{"layer", "Via1"}, {"from", "Metal1"}, {"to", "Metal2"}, {"cut_um", 0.2}, {"space_um", 0.2}, {"from_enclosure_um", 0.05}, {"to_enclosure_um", 0.05}}}}};
}

}  // namespace

void addKitCommands(Registry& r) {
    r.add({"kit_list", "The process kits there are: for each its name, title, what it is, where it comes from (built in, yours, or this workspace's), its folder, whether it is sound (kit_check) and "
                       "what it can be used for: layout, drc, lvs, digital.",
           object({}),
           [](Context&, const QJsonObject&) {
               QJsonArray out;
               for (const auto& k : kit::all()) {
                   QJsonObject e{{"name", q(k->name)}, {"title", k->json.value("title").toString(q(k->name))}, {"about", k->json.value("about").toString()}, {"where", q(k->where)}, {"folder", q(k->folders.front())}};
                   if (k->own.value("extends").isString()) e["extends"] = k->own.value("extends");
                   std::vector<std::string> problems;
                   QJsonArray good;
                   if (k->error.empty()) {
                       const flow::Platform p = flow::platformFrom(*k, &problems);
                       if (k->json.contains("layout")) layout::techOf(*k, &problems), good.append("layout"), good.append("drc");
                       if (!p.lvsDeck.empty() || k->json.contains("devices")) good.append("lvs");
                       if (p.digital) good.append("digital");
                   } else {
                       problems.push_back(k->error);
                   }
                   e["ok"] = problems.empty();
                   if (!problems.empty()) e["problem"] = q(problems.front() + (problems.size() > 1 ? " (and " + std::to_string(problems.size() - 1) + " more: kit_check)" : ""));
                   e["for"] = problems.empty() ? good : QJsonArray();
                   out.append(e);
               }
               return QJsonValue(out);
           },
           true});
    r.add({"kit_get", "A process kit whole, as its kit.json with what it extends merged in: its layers, metals, vias and rules, its checks, and its digital part.", object({{"kit", kKit}}, {{"own", param("boolean", "its own file alone, without what it extends")}}),
           [](Context&, const QJsonObject& a) {
               const auto k = needKit(s(a, "kit"));
               if (!k->error.empty()) throw std::invalid_argument("the kit " + k->name + " cannot be read: " + k->error);
               return QJsonValue(a["own"].toBool() ? k->own : k->json);
           },
           true});
    r.add({"kit_check", "Everything wrong with a process kit, each problem with its place in kit.json (layout.metals[2].min_width_um is missing), and the parts it does without, with what that means. "
                        "kit names one there is; folder, one anywhere, before it is put in place.",
           object({}, {{"kit", kKit}, {"folder", param("string", "a folder with a kit.json")}}),
           [](Context&, const QJsonObject& a) {
               if (a.contains("kit") == a.contains("folder")) throw std::invalid_argument("give a kit's name, or a folder");
               if (a.contains("folder")) return QJsonValue(checked(*kit::read(s(a, "folder"))));
               return QJsonValue(checked(*needKit(s(a, "kit"))));
           },
           true});
    r.add({"kit_create", "Makes a process kit of your own: a folder with a kit.json, from a kit it extends (all of that one, and only what you change differs) or from a small start with two metals and a via. "
                         "It is yours in every workspace (OPENVLSI_KITS, else ~/OpenVLSI/kits), or with workspace true this one's alone. Then edit the file, or use kit_set. Returns what kit_check says of it.",
           object({{"kit", param("string", "its name: letters, digits, _ and -")}},
                  {{"extends", QJsonObject{{"type", "string"}, {"x-choices", true}, {"description", "a kit to start from (kit_list)"}}}, {"title", param("string", "its name as people say it")}, {"about", param("string", "what process it is")}, {"workspace", param("boolean", "for this workspace alone (default false)")}}),
           [](Context& c, const QJsonObject& a) {
               const std::string name = s(a, "kit");
               static const std::regex plain("[A-Za-z][A-Za-z0-9_-]{0,63}");
               if (!std::regex_match(name, plain)) throw std::invalid_argument("a kit's name is letters, digits, _ and -, a letter first");
               if (const auto had = kit::find(name)) throw std::invalid_argument("there is a kit " + name + " already (" + had->where + ", " + had->folders.front() + ")");
               QJsonObject json{{"name", q(name)}, {"title", a["title"].toString(q(name))}, {"about", a["about"].toString()}};
               if (a.contains("extends")) needKit(s(a, "extends")), json["extends"] = a["extends"];
               else json["layout"] = firstLayout();
               const fs::path here = a["workspace"].toBool() ? fs::absolute(fs::path(c.workspace.file())).parent_path() / "kits" : fs::path(kit::userFolder());
               if (fs::exists(here / name)) throw std::invalid_argument((here / name).string() + " is there already");
               save(here / name, json);
               kit::refresh(fs::absolute(fs::path(c.workspace.file())).parent_path().string(), true);
               return QJsonValue(checked(*needKit(name)));
           },
           true});
    r.add({"kit_set", "Changes one value of a kit of your own, by its path of names, a table's row by its name: [\"layout\", \"metals\", \"Metal1\", \"min_width_um\"] to 0.25. A row that is not there is added; null takes a value or a row out. "
                      "A kit built in is not changed: make one that extends it (kit_create). Returns what kit_check then says.",
           object({{"kit", kKit}, {"path", QJsonObject{{"type", "array"}, {"description", "the names from the top of kit.json down"}, {"items", QJsonObject{{"type", "string"}}}}},
                   {"value", QJsonObject{{"description", "a number, text, true or false, a list, an object, or null to take it out"}}}}),
           [](Context& c, const QJsonObject& a) {
               const auto k = needKit(s(a, "kit"));
               if (k->where == "built in") throw std::invalid_argument(k->name + " is built in. Make a kit of your own from it: kit_create with extends " + k->name);
               if (!k->error.empty() && k->own.isEmpty()) throw std::invalid_argument("the kit " + k->name + " cannot be read, so not changed: " + k->error);
               std::vector<std::string> path;
               for (const auto& v : a["path"].toArray()) path.push_back(v.toString().toStdString());
               save(k->folders.front(), kit::changed(*k, path, a["value"]));
               kit::refresh(fs::absolute(fs::path(c.workspace.file())).parent_path().string(), true);
               return QJsonValue(checked(*needKit(k->name)));
           },
           true});
}

}  // namespace cmd
