#include "layout/tech.h"

#include <QJsonDocument>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>

namespace layout {

namespace {
std::string number(double v) {
    std::ostringstream o;
    o << v;
    return o.str();
}
}  // namespace

Tech techOf(const kit::Kit& k, std::vector<std::string>* problems) {
    Tech t;
    t.kit = k.name;
    const kit::Reader r = kit::Reader(k.json, "", problems).object("layout");
    r.known({"process", "unit_um", "grid_um", "pin_datatype", "label_datatype", "any_angle", "layers", "metals", "vias", "rules"});
    t.name = r.text("process", k.name);
    const double unit = r.number("unit_um", 0.001, 1e-9);
    t.metersPerDbu = unit * 1e-6;
    // microns to whole database units, on the grid
    const auto units = [&](const kit::Reader& at, const char* key, double um, bool needed) -> int64_t {
        const double v = um / unit;
        const auto whole = int64_t(std::llround(v));
        if (std::abs(v - double(whole)) > 1e-3) at.problem(key, "is " + number(um) + " um, which is not a whole number of the " + number(unit) + " um database unit");
        else if (needed && t.grid > 0 && whole % t.grid) at.problem(key, "is " + number(um) + " um, off the " + number(double(t.grid) * unit) + " um grid");
        return whole;
    };
    t.grid = units(r, "grid_um", r.required("grid_um", 1e-9), false);
    if (t.grid < 1) t.grid = 1;
    t.pinDatatype = int(r.number("pin_datatype", 2, 0));
    t.textDatatype = int(r.number("label_datatype", 25, 0));
    t.anyAngle = r.flag("any_angle");

    static const char* const kColors[] = {"#39bfff", "#ccccd9", "#d80000", "#93e837", "#dcd146", "#ffb060", "#c080ff", "#60d0a0"};
    std::set<std::string> names;
    std::map<std::pair<int, int>, std::string> numbers;
    static const std::regex gds("(\\d{1,5})/(\\d{1,5})"), color("#[0-9A-Fa-f]{6}"), plain("[A-Za-z_][A-Za-z0-9_.-]{0,63}");  // a name goes into scripts and forms
    for (const auto& l : r.rows("layers")) {
        l.known({"name", "gds", "color", "about"});
        TechLayer one{l.requiredText("name"), 0, 0, l.text("color", kColors[t.layers.size() % std::size(kColors)]), l.text("about")};
        std::smatch m;
        const std::string number = l.requiredText("gds");
        if (!number.empty() && !std::regex_match(number, m, gds)) l.problem("gds", "is \"" + number + "\": layer/datatype, as \"8/0\"");
        else if (!number.empty()) one.layer = std::stoi(m[1]), one.datatype = std::stoi(m[2]);
        if (!std::regex_match(one.color, color)) l.problem("color", "is \"" + one.color + "\": as \"#39bfff\"");
        if (!one.name.empty() && !std::regex_match(one.name, plain)) l.problem("name", "is letters, digits, _ . and -, a letter first");
        if (!one.name.empty() && !names.insert(one.name).second) l.problem("name", "is " + one.name + ", which another layer has");
        if (const auto [at, fresh] = numbers.emplace(std::pair{one.layer, one.datatype}, one.name); !number.empty() && !fresh) l.problem("gds", "is " + number + ", which " + at->second + " has");
        t.layers.push_back(one);
    }
    if (t.layers.empty()) r.problem("layers", "is missing: a process has layers");
    const auto drawn = [&](const kit::Reader& at, const char* key) {  // a layer of the table, by name
        const std::string name = at.requiredText(key);
        for (const auto& l : t.layers) if (l.name == name) return &l;
        if (!name.empty()) at.problem(key, "is " + name + ", which is not in layout.layers");
        return static_cast<const TechLayer*>(nullptr);
    };
    for (const auto& m : r.rows("metals")) {
        m.known({"layer", "min_width_um", "min_space_um", "min_area_um2", "wide_over_um", "wide_space_um"});
        const TechLayer* l = drawn(m, "layer");
        TechMetal one{l ? l->name : "", l ? l->layer : 0, units(m, "min_width_um", m.required("min_width_um", 1e-9), true), units(m, "min_space_um", m.required("min_space_um", 1e-9), true),
                      int64_t(std::llround(m.number("min_area_um2", 0, 0) / unit / unit))};
        if (m.has("wide_over_um") != m.has("wide_space_um")) m.problem("has one of wide_over_um and wide_space_um: they are one rule");
        one.wideOver = units(m, "wide_over_um", m.number("wide_over_um", 0, 0), true), one.wideSpace = units(m, "wide_space_um", m.number("wide_space_um", 0, 0), true);
        if (l && l->datatype) m.problem("layer", "is " + l->name + ", whose datatype is not 0: a metal is drawn on datatype 0");
        t.metals.push_back(one);
    }
    for (const auto& m : t.metals)  // their pins and labels, where the table does not name them
        for (const auto& [suffix, datatype] : {std::pair{".pin", t.pinDatatype}, {".text", t.textDatatype}})
            if (!m.name.empty() && !names.count(m.name + suffix)) t.layers.push_back({m.name + suffix, m.layer, datatype, std::find_if(t.layers.begin(), t.layers.end(), [&](const TechLayer& l) { return l.name == m.name; })->color, ""});
    for (const auto& v : r.rows("vias")) {
        v.known({"layer", "from", "to", "cut_um", "space_um", "array_space_um", "from_enclosure_um", "from_endcap_um", "to_enclosure_um", "to_endcap_um"});
        const TechLayer* l = drawn(v, "layer");
        TechVia one{};
        one.name = l ? l->name : "", one.cutLayer = l ? l->layer : 0;
        one.lower = metalIndex(t, v.requiredText("from")), one.upper = metalIndex(t, v.requiredText("to"));
        if (one.lower < 0 && v.has("from")) v.problem("from", "is " + v.text("from") + ", which is not in layout.metals");
        if (one.upper < 0 && v.has("to")) v.problem("to", "is " + v.text("to") + ", which is not in layout.metals");
        one.cut = units(v, "cut_um", v.required("cut_um", 1e-9), true), one.space = units(v, "space_um", v.required("space_um", 1e-9), true);
        const auto beyond = [&](const char* key, double otherwise) { return units(v, key, v.number(key, otherwise, 0), true); };
        one.enclosureLower = beyond("from_enclosure_um", 0), one.enclosureUpper = beyond("to_enclosure_um", 0);
        one.endcapLower = beyond("from_endcap_um", double(one.enclosureLower) * unit), one.endcapUpper = beyond("to_endcap_um", double(one.enclosureUpper) * unit);
        one.arraySpace = beyond("array_space_um", 0);
        const int k = int(t.vias.size());
        if (one.lower >= 0 && one.upper >= 0 && (one.lower != k || one.upper != k + 1)) v.problem("joins " + v.text("from") + " to " + v.text("to") + ": the vias are listed from the lowest up, each from a metal to the next one of layout.metals");
        t.vias.push_back(one);
    }
    if (!t.metals.empty() && t.vias.size() + 1 < t.metals.size()) r.problem("vias", "leaves " + t.metals[t.vias.size() + 1].name + " joined to nothing below it");
    static const std::set<std::string> alone = {"width", "space", "area", "size"}, between = {"enclosure", "extension", "separation", "overlap", "inside", "forbidden"};
    std::set<std::string> ruleNames;
    for (const auto& x : r.rows("rules")) {
        x.known({"name", "check", "layer", "other", "um", "um2", "about"});
        TechRule one{x.requiredText("name"), x.requiredText("check"), "", "", 0, x.text("about")};
        if (!one.name.empty() && !ruleNames.insert(one.name).second) x.problem("name", "is " + one.name + ", which another rule has");
        if (!one.check.empty() && !alone.count(one.check) && !between.count(one.check)) x.problem("check", "is " + one.check + " (known: width, space, area, size, enclosure, extension, separation, overlap, inside, forbidden)");
        if (const TechLayer* l = drawn(x, "layer")) one.layer = l->name;
        if (between.count(one.check)) {
            if (const TechLayer* l = drawn(x, "other")) one.other = l->name;
        } else if (x.has("other")) {
            x.problem("other", "has no part in a check of " + one.check);
        }
        if (one.check != "inside" && one.check != "forbidden") one.value = x.required(one.check == "area" ? "um2" : "um", 0);
        t.rules.push_back(one);
    }
    return t;
}

namespace {

// Every process there is, by name; what was handed out before a kit changed stays valid
struct Known { uint64_t of = 0; std::map<std::string, const Tech*> now; std::map<std::string, std::string> text; std::vector<std::unique_ptr<Tech>> ever; };

std::map<std::string, const Tech*> known() {
    static std::mutex lock;
    static Known k;
    const std::lock_guard<std::mutex> hold(lock);
    if (const uint64_t now = kit::generation(); k.of != now) {
        std::map<std::string, const Tech*> next;
        std::map<std::string, std::string> text;
        for (const auto& one : kit::all()) {
            if (!one->error.empty() || !one->json.contains("layout")) continue;
            const std::string as = QJsonDocument(one->json["layout"].toObject()).toJson(QJsonDocument::Compact).toStdString();
            std::vector<std::string> problems;
            auto t = std::make_unique<Tech>(techOf(*one, &problems));
            if (!problems.empty()) continue;  // kit_check says why
            text[t->name] = as;
            if (const auto had = k.now.find(t->name); had != k.now.end() && k.text[t->name] == as) next[t->name] = had->second;
            else next[t->name] = t.get(), k.ever.push_back(std::move(t));
        }
        k.now = next, k.text = text, k.of = now;
    }
    return k.now;
}

}  // namespace

const Tech* findTech(const std::string& name) {
    const auto all = known();
    const auto at = all.find(name);
    return at == all.end() ? nullptr : at->second;
}

std::vector<std::string> techNames() {
    std::vector<std::string> out;
    for (const auto& [name, t] : known()) out.push_back(name);
    return out;
}

int64_t wireStep(const Tech& t) {
    int64_t pitch = 0;
    for (const auto& m : t.metals) pitch = pitch ? std::min(pitch, m.minWidth + m.minSpace) : m.minWidth + m.minSpace;
    return std::max<int64_t>(1, std::llround(double(pitch) / 7 / double(t.grid))) * t.grid;
}

std::optional<LayerKey> layerNamed(const Tech* tech, const std::string& name) {
    const size_t slash = name.find('/');
    if (slash != std::string::npos) {
        char* end = nullptr;
        const long layer = std::strtol(name.c_str(), &end, 10);
        if (end != name.c_str() + slash) return std::nullopt;
        const long datatype = std::strtol(name.c_str() + slash + 1, &end, 10);
        if (*end || end == name.c_str() + slash + 1 || layer < 0 || layer > 32767 || datatype < 0 || datatype > 32767) return std::nullopt;
        return LayerKey{(int)layer, (int)datatype};
    }
    if (tech)
        for (const auto& l : tech->layers)
            if (l.name == name) return LayerKey{l.layer, l.datatype};
    return std::nullopt;
}

int metalIndex(const Tech& tech, const std::string& name) {
    for (size_t k = 0; k < tech.metals.size(); ++k)
        if (tech.metals[k].name == name) return (int)k;
    return -1;
}

}  // namespace layout
