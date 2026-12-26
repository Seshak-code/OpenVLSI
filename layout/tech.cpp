#include "layout/tech.h"

#include <QJsonArray>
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
#include <stdexcept>

namespace layout {

namespace {
std::string number(double v) {
    std::ostringstream o;
    o.precision(9);
    o << v;
    return o.str();
}
}  // namespace

namespace {
// The kit's devices part, read against its layers and metals
void devicesOf(const kit::Kit& k, Tech& t, std::vector<std::string>* problems) {
    const kit::Reader d = kit::Reader(k.json, "", problems).object("devices");
    d.known({"planar", "ties", "cells", "placement", "models", "models_from"});
    t.modelsFrom = d.text("models_from");
    for (const auto& m : d.rows("models")) {
        m.known({"file", "section"});
        t.models.push_back({m.requiredText("file"), m.text("section")});
        const std::string& file = t.models.back().first;
        if (file.rfind("$", 0) == 0) {
            if (file.rfind("$MODELS/", 0) != 0 && file.rfind("$OSDI/", 0) != 0) m.problem("file", "is " + file + ": the folders named when a kit is installed are $MODELS and $OSDI");
        } else if (!file.empty() && kit::path(k, file).empty() && kit::text(k, file).empty()) {
            m.problem("file", "is " + file + ", which the kit does not have");
        }
    }
    const double unit = t.metersPerDbu * 1e6;
    const auto whole = [&](const kit::Reader& at, const char* key, double um) -> int64_t {
        const int64_t v = std::llround(um / unit);
        if (std::abs(um / unit - double(v)) > 1e-3 || v % t.grid) at.problem(key, "is " + number(um) + " um, off the " + number(double(t.grid) * unit) + " um grid");
        return v;
    };
    const auto needed = [&](const kit::Reader& at, const char* key) { return whole(at, key, at.required(key, 0)); };
    const auto given = [&](const kit::Reader& at, const char* key, int64_t otherwise) { return at.has(key) ? whole(at, key, at.number(key, 0, 0)) : otherwise; };
    const auto layer = [&](const kit::Reader& at, const char* key) -> LayerKey {
        const std::string name = at.requiredText(key);
        for (const auto& l : t.layers) if (l.name == name) return {l.layer, l.datatype};
        if (!name.empty()) at.problem(key, "is " + name + ", which is not in layout.layers");
        return {};
    };
    const auto covers = [&](const kit::Reader& at, const char* key) {
        std::vector<Cover> out;
        for (const auto& c : at.rows(key)) {
            c.known({"layer", "um", "x_um", "y_um", "fills"});
            if (!c.has("um") && !(c.has("x_um") && c.has("y_um"))) c.problem("says not how far: um, or x_um and y_um");
            const int64_t all = given(c, "um", 0);
            out.push_back({layer(c, "layer"), given(c, "x_um", all), given(c, "y_um", all), c.flag("fills")});
        }
        return out;
    };
    if (d.has("planar")) {
        const kit::Reader p = d.object("planar");
        p.known({"active", "gate", "contact", "well", "contact_um", "contact_space_um", "active_space_um", "active_over_contact_um", "contact_to_gate_um", "gate_beyond_active_um", "gate_over_contact_um",
                 "gate_contact_to_active_um", "gate_to_active_um", "gate_space_um", "gate_area_um2", "metal_over_contact_um", "metal_beside_contact_um", "gate_contact_covers", "contact_ohm"});
        DeviceRules r{};
        r.active = layer(p, "active"), r.gate = layer(p, "gate"), r.contact = layer(p, "contact");
        if (p.has("well")) r.well = layer(p, "well");
        r.contactSize = needed(p, "contact_um"), r.contactSpace = needed(p, "contact_space_um"), r.activeSpace = needed(p, "active_space_um");
        r.activeOverContact = needed(p, "active_over_contact_um"), r.contactToGate = needed(p, "contact_to_gate_um"), r.gateBeyondActive = needed(p, "gate_beyond_active_um");
        r.gateOverContact = needed(p, "gate_over_contact_um"), r.gateContactToActive = needed(p, "gate_contact_to_active_um"), r.gateToActive = needed(p, "gate_to_active_um"), r.gateSpace = needed(p, "gate_space_um");
        r.gateArea = p.number("gate_area_um2", 0, 0) / unit / unit;
        r.metalOverContact = needed(p, "metal_over_contact_um"), r.metalBesideContact = given(p, "metal_beside_contact_um", r.metalOverContact);
        r.gateContactCovers = covers(p, "gate_contact_covers");
        r.contactOhms = p.number("contact_ohm", 0, 0);
        if (p.has("contact_um") && r.contactSize <= 0) p.problem("contact_um", "is 0");
        if (t.metals.size() < 2 || t.vias.empty()) p.problem("needs two metals and the via between them (layout.metals, layout.vias): a transistor of several fingers joins its drains on the second");
        else if (r.contactSize + 2 * r.metalBesideContact < t.metals[0].minWidth) p.problem("metal_beside_contact_um", "leaves " + t.metals[0].name + " over a contact narrower than its min_width_um");
        const kit::Reader w = d.object("placement");
        w.known({"ring_gap_um", "apart_um", "rows_apart_um", "tie_every_um", "blocks_apart_um", "pin_um"});
        r.ringGap = needed(w, "ring_gap_um"), r.apart = needed(w, "apart_um"), r.rowsApart = needed(w, "rows_apart_um"), r.tieEvery = needed(w, "tie_every_um"), r.blocksApart = given(w, "blocks_apart_um", 2 * r.apart);
        const QJsonArray pin = w.json().value("pin_um").toArray();
        if (pin.size() != 2 || !pin[0].isDouble() || !pin[1].isDouble()) w.problem("pin_um", "is not [width, height]");
        else r.pinW = whole(w, "pin_um", pin[0].toDouble()), r.pinH = whole(w, "pin_um", pin[1].toDouble());
        t.planar = r;
    }
    if (d.has("ties")) {
        const kit::Reader ties = d.object("ties");
        ties.known({"substrate", "well"});
        for (const int n : {0, 1}) {
            const char* key = n ? "well" : "substrate";
            if (!ties.has(key)) continue;
            const kit::Reader one = ties.object(key);
            one.known({"active", "covers", "height_um", "ring_from_cover_um", "ring_corner_contacts"});
            t.tie[n] = Tie{one.has("active") ? layer(one, "active") : t.planar ? t.planar->active : LayerKey{}, covers(one, "covers"), needed(one, "height_um"), given(one, "ring_from_cover_um", 0), one.flag("ring_corner_contacts", true)};
        }
        if (!t.planar) ties.problem("needs devices.planar, whose contact it has");
    }
    std::set<std::string> names;
    for (const auto& c : d.rows("cells")) {
        DeviceSpec one;
        one.name = c.requiredText("name"), one.make = c.requiredText("make"), one.about = c.text("about");
        if (!one.name.empty() && !std::regex_match(one.name, std::regex("[A-Za-z_][A-Za-z0-9_]{0,63}"))) c.problem("name", "is letters, digits and _, a letter first");
        if (!one.name.empty() && !names.insert(one.name).second) c.problem("name", "is " + one.name + ", which another device has");
        const std::string polarity = c.text("polarity", one.make == "transistor" ? "" : "n");
        if (polarity != "n" && polarity != "p") c.problem("polarity", polarity.empty() ? "is missing: n or p" : "is " + polarity + ": n or p");
        one.p = polarity == "p";
        one.minW = given(c, "min_w_um", 0), one.minL = given(c, "min_l_um", 0);
        if (one.make != "script" && one.make != "capacitor" && !t.planar && !one.make.empty()) c.problem("make", "is " + one.make + ", which is drawn by devices.planar, and that is missing");
        if (one.make == "transistor") {
            c.known({"name", "make", "about", "polarity", "min_w_um", "min_l_um", "covers", "pins", "params", "lvs", "netlist", "extracted"});
            one.covers = covers(c, "covers");
        } else if (one.make == "resistor") {
            c.known({"name", "make", "about", "min_w_um", "min_l_um", "strip", "body", "contact_gap_um", "covers", "pins", "params", "lvs", "netlist", "extracted"});
            one.strip = c.has("strip") ? layer(c, "strip") : t.planar ? t.planar->gate : LayerKey{};
            one.body = covers(c, "body"), one.covers = covers(c, "covers"), one.contactGap = needed(c, "contact_gap_um");
        } else if (one.make == "capacitor") {
            c.known({"name", "make", "about", "min_w_um", "min_l_um", "plate", "cut", "top", "bottom", "max_area_um2", "cut_um", "cut_space_um", "plate_over_cut_um", "bottom_over_plate_um", "pins", "params", "lvs", "netlist", "extracted"});
            one.plate = layer(c, "plate"), one.cut = layer(c, "cut");
            for (const auto& [key, at] : {std::pair{"top", &one.top}, {"bottom", &one.bottom}}) {
                const std::string metal = c.requiredText(key);
                if ((*at = metalIndex(t, metal)) < 0 && !metal.empty()) c.problem(key, "is " + metal + ", which is not in layout.metals");
            }
            one.maxArea = c.number("max_area_um2", 0, 0) / unit / unit;
            one.cutSize = needed(c, "cut_um"), one.cutSpace = needed(c, "cut_space_um"), one.plateOverCut = needed(c, "plate_over_cut_um"), one.bottomOverPlate = needed(c, "bottom_over_plate_um");
            one.minW = std::max(one.minW, one.cutSize + 2 * one.plateOverCut), one.minL = std::max(one.minL, one.cutSize + 2 * one.plateOverCut);
        } else if (one.make == "script") {
            c.known({"name", "make", "about", "polarity", "script", "pins", "params", "lvs", "netlist", "extracted"});
            one.script = c.requiredText("script");
            if (!one.script.empty() && kit::path(k, one.script).empty()) c.problem("script", "is " + one.script + ", which the kit does not have");
        } else if (!one.make.empty()) {
            c.problem("make", "is " + one.make + " (known: transistor, resistor, capacitor, script)");
        }
        one.pins = c.texts("pins");
        if (one.pins.empty()) {
            if (one.make == "transistor") one.pins = {"D", "G", "S", "B"};
            else if (one.make == "resistor" || one.make == "capacitor") one.pins = {"PLUS", "MINUS"};
        }
        const QJsonObject given = c.object("params").json();
        const auto um = [&](int64_t v) { return number(double(v) * unit) + "u"; };
        if (one.make == "transistor") one.params = {{"w", um(std::max(one.minW, int64_t(std::llround(1 / unit))))}, {"l", um(one.minL)}, {"ng", "1"}, {"m", "1"}};
        else if (one.make != "script") one.params = {{"w", um(one.minW)}, {"l", um(one.minL)}, {"m", "1"}};
        for (auto it = given.begin(); it != given.end(); ++it) {
            const std::string key = it.key().toStdString(), value = it.value().toVariant().toString().toStdString();
            const auto at = std::find_if(one.params.begin(), one.params.end(), [&](const auto& p) { return p.first == key; });
            if (at == one.params.end()) one.params.push_back({key, value});
            else at->second = value;
        }
        one.lvs = c.text("lvs");
        if (c.has("netlist")) {
            const kit::Reader n = c.object("netlist");
            n.known({"prefix", "template"});
            one.prefix = n.requiredText("prefix"), one.netlist = n.requiredText("template");
        }
        // a line's names are the device's own
        static const std::regex hole(R"(\[([|@])([^\]]*)\])");
        for (const char* key : {"lvs", "netlist"}) {
            const std::string line = *key == 'l' ? one.lvs : one.netlist;
            for (std::sregex_iterator m(line.begin(), line.end(), hole), end; m != end; ++m) {
                const std::string sign = (*m)[1], what = (*m)[2], plain = what.substr(0, what.find(':'));
                const bool there = sign == "|" ? std::count(one.pins.begin(), one.pins.end(), what) > 0
                                               : plain == "name" || std::any_of(one.params.begin(), one.params.end(), [&](const auto& p) { return p.first == plain; });
                if (!there) c.problem(key, "has " + m->str() + ", and the device has no such " + (sign == "|" ? "pin" : "parameter"));
                else if (what != plain && what != plain + ":um") c.problem(key, "has " + m->str() + ": after a parameter's colon comes um, or nothing");
            }
        }
        one.extracted = c.text("extracted");
        if (!one.extracted.empty() && one.lvs.empty()) c.problem("extracted", "adds what the LVS deck measured, and the deck does not know the device (lvs)");
        t.devices.push_back(one);
    }
}
}  // namespace

LvsForm lvsForm(const DeviceSpec& d) {
    static const std::regex pin(R"(\[\|([^\]]*)\])"), given(R"(([A-Za-z_]\w*)=\[@(\w+)(:um)?\])"), fixed(R"(([A-Za-z_]\w*)=([^\[]\S*))");
    LvsForm out;
    std::istringstream words(d.lvs);
    for (std::string w; words >> w;) {
        std::smatch m;
        if (std::regex_match(w, m, pin)) out.pins.push_back(m[1]);
        else if (std::regex_match(w, m, given)) out.params[m[1]] = {m[2], m[3].matched};
        else if (std::regex_match(w, m, fixed)) out.fixed[m[1]] = m[2];
        else if (w.find('[') == std::string::npos) out.type = w;
    }
    return out;
}

Tech techOf(const kit::Kit& k, std::vector<std::string>* problems) {
    Tech t;
    t.kit = k.name;
    const kit::Reader r = kit::Reader(k.json, "", problems).object("layout");
    r.known({"process", "unit_um", "grid_um", "pin_datatype", "label_datatype", "any_angle", "permittivity", "layers", "metals", "vias", "rules"});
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
    t.permittivity = r.number("permittivity", 0, 1);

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
        m.known({"layer", "min_width_um", "min_space_um", "min_area_um2", "wide_over_um", "wide_space_um", "height_um", "thickness_um", "ohm_sq", "area_ff_um2", "edge_ff_um"});
        const TechLayer* l = drawn(m, "layer");
        TechMetal one{l ? l->name : "", l ? LayerKey{l->layer, l->datatype} : LayerKey{}, units(m, "min_width_um", m.required("min_width_um", 1e-9), true), units(m, "min_space_um", m.required("min_space_um", 1e-9), true),
                      int64_t(std::llround(m.number("min_area_um2", 0, 0) / unit / unit))};
        if (m.has("wide_over_um") != m.has("wide_space_um")) m.problem("has one of wide_over_um and wide_space_um: they are one rule");
        one.wideOver = units(m, "wide_over_um", m.number("wide_over_um", 0, 0), true), one.wideSpace = units(m, "wide_space_um", m.number("wide_space_um", 0, 0), true);
        if (m.has("height_um") != m.has("thickness_um")) m.problem("has one of height_um and thickness_um: together they are where the wire is");
        one.height = m.number("height_um", 0, 1e-6), one.thickness = m.number("thickness_um", 0, 1e-6);
        one.ohms = m.number("ohm_sq", 0, 0), one.area = m.number("area_ff_um2", 0, 0), one.edge = m.number("edge_ff_um", 0, 0);
        if (one.height > 0)
            for (const auto& below : t.metals)
                if (below.height > 0 && one.height <= below.height + below.thickness) m.problem("height_um", "is " + number(one.height) + " um, and " + below.name + " below it reaches to " + number(below.height + below.thickness));
        t.metals.push_back(one);
    }
    for (const auto& m : t.metals)  // their pins and labels, where the table does not name them
        for (const auto& [suffix, datatype] : {std::pair{".pin", t.pinDatatype}, {".text", t.textDatatype}})
            if (!m.name.empty() && !names.count(m.name + suffix)) t.layers.push_back({m.name + suffix, m.layer.first, datatype, std::find_if(t.layers.begin(), t.layers.end(), [&](const TechLayer& l) { return l.name == m.name; })->color, ""});
    for (const auto& v : r.rows("vias")) {
        v.known({"layer", "from", "to", "cut_um", "space_um", "array_space_um", "from_enclosure_um", "from_endcap_um", "to_enclosure_um", "to_endcap_um", "ohm"});
        const TechLayer* l = drawn(v, "layer");
        TechVia one{};
        one.name = l ? l->name : "", one.cutLayer = l ? LayerKey{l->layer, l->datatype} : LayerKey{};
        one.lower = metalIndex(t, v.requiredText("from")), one.upper = metalIndex(t, v.requiredText("to"));
        if (one.lower < 0 && v.has("from")) v.problem("from", "is " + v.text("from") + ", which is not in layout.metals");
        if (one.upper < 0 && v.has("to")) v.problem("to", "is " + v.text("to") + ", which is not in layout.metals");
        one.cut = units(v, "cut_um", v.required("cut_um", 1e-9), true), one.space = units(v, "space_um", v.required("space_um", 1e-9), true);
        const auto beyond = [&](const char* key, double otherwise) { return units(v, key, v.number(key, otherwise, 0), true); };
        one.enclosureLower = beyond("from_enclosure_um", 0), one.enclosureUpper = beyond("to_enclosure_um", 0);
        one.endcapLower = beyond("from_endcap_um", double(one.enclosureLower) * unit), one.endcapUpper = beyond("to_endcap_um", double(one.enclosureUpper) * unit);
        one.arraySpace = beyond("array_space_um", 0), one.ohms = v.number("ohm", 0, 0);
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
    if (k.json.contains("devices")) devicesOf(k, t, problems);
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
            const std::string as = QJsonDocument(QJsonObject{{"layout", one->json.value("layout")}, {"devices", one->json.value("devices")}, {"kit", QString::fromStdString(one->folders.front())}}).toJson(QJsonDocument::Compact).toStdString();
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

std::string lvsLine(const DeviceSpec& d, const std::string& name, const std::function<std::string(const std::string&)>& value, const std::function<std::string(const std::string&)>& net) {
    static const std::regex hole(R"(\[([|@])([^\]:]*)(:um)?\])");
    std::string out;
    std::sregex_iterator m(d.lvs.begin(), d.lvs.end(), hole), end;
    size_t from = 0;
    for (; m != end; ++m) {
        out += d.lvs.substr(from, size_t(m->position()) - from);
        from = size_t(m->position() + m->length());
        const std::string what = (*m)[2];
        if ((*m)[1] == "|") {
            out += net(what);
        } else if (what == "name") {
            out += name;
        } else if (const std::string v = value(what); !(*m)[3].matched) {
            out += v;
        } else {
            char* rest = nullptr;
            const double n = std::strtod(v.c_str(), &rest);
            const std::string unit(rest);
            const std::map<std::string, double> scale = {{"", 1e6}, {"u", 1}, {"um", 1}, {"n", 1e-3}, {"nm", 1e-3}, {"m", 1e3}};
            if (rest == v.c_str() || !scale.count(unit)) throw std::invalid_argument(name + "'s " + what + " '" + v + "' is no length");
            out += number(n * scale.at(unit));
        }
    }
    return out + d.lvs.substr(from);
}

const DeviceSpec* deviceNamed(const Tech& t, const std::string& name) {
    for (const auto& d : t.devices) if (d.name == name) return &d;
    return nullptr;
}

const DeviceSpec& transistorOf(const Tech& t, const std::string& type) {
    std::string names;
    for (const auto& d : t.devices) {
        if (d.make != "transistor") continue;
        if (d.name == type || type == (d.p ? "pmos" : "nmos")) return d;
        names += (names.empty() ? "" : ", ") + d.name;
    }
    throw std::invalid_argument(names.empty() ? "the kit " + t.kit + " has no transistor drawn from rules (devices.cells)" : "no transistor " + type + " in " + t.name + ": nmos or pmos, or by name " + names);
}

bool anyTransistor(const std::string& name) {
    for (const auto& [n, t] : known())
        if (const DeviceSpec* d = deviceNamed(*t, name); d && d->make == "transistor") return true;
    return false;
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
