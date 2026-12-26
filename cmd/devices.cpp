#include "cmd/devices.h"

#include "flow/subprocess.h"
#include "kit/kit.h"

#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStandardPaths>

#include <cmath>
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace cmd {

namespace {

QString q(const std::string& s) { return QString::fromStdString(s); }

double siValue(const std::string& text, const std::string& what) {
    char* end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str()) throw std::invalid_argument(what + " '" + text + "' is not a number (a parameter's value must be plain to draw it)");
    std::string unit(end);
    for (auto& ch : unit) ch = (char)std::tolower((unsigned char)ch);
    static const std::map<std::string, double> scale = {{"", 1}, {"m", 1e-3}, {"u", 1e-6}, {"n", 1e-9}, {"p", 1e-12}, {"um", 1e-6}, {"nm", 1e-9}};
    const auto it = scale.find(unit);
    if (it == scale.end()) throw std::invalid_argument(what + " '" + text + "' has an unknown unit");
    return v * it->second;
}

// The process's first transistor of a kind goes by that kind, others by their own names
std::string shortName(const layout::Tech& t, const layout::DeviceSpec& d) {
    const std::string kind = d.p ? "pmos" : "nmos";
    return &layout::transistorOf(t, kind) == &d ? kind : d.name;
}

std::string python() {
    const QString own = qEnvironmentVariable("OPENVLSI_PYTHON");
    if (!own.isEmpty()) return own.toStdString();
    QString exe = QStandardPaths::findExecutable("python3");
    if (exe.isEmpty()) exe = QStandardPaths::findExecutable("python3", {"/opt/homebrew/bin", "/usr/local/bin", "/usr/bin"});
    if (exe.isEmpty()) throw std::runtime_error("no python3 found (set OPENVLSI_PYTHON): a kit's own generators are Python");
    return exe.toStdString();
}

// Runs <kit>/<script> with one argument, a JSON object: {"device", "params": as written, "si": in metres and the like, "kit": the kit whole}. It prints
// {"shapes": [{"layer", "rect": [x0, y0, x1, y1]} or {"layer", "polygon": [[x, y], ...]}], "terminals": {"D": [{"metal", "rect"}]}}, in microns.
DrawnDevice scripted(const layout::Tech& t, const layout::DeviceSpec& d, const std::function<std::string(const std::string&)>& value, const std::vector<std::string>& params, const std::string& who) {
    const kit::KitPtr k = kit::find(t.kit);
    const std::string file = k ? kit::path(*k, d.script) : "";
    if (file.empty()) throw std::runtime_error("the kit " + t.kit + " does not have " + d.script + ", which draws " + d.name);
    QJsonObject written, si;
    for (const auto& p : params) {
        const std::string v = value(p);
        if (v.empty()) continue;
        written[q(p)] = q(v);
        try { si[q(p)] = siValue(v, p); } catch (const std::invalid_argument&) {}  // not every parameter is a number
    }
    const QByteArray asked = QJsonDocument(QJsonObject{{"device", q(d.name)}, {"params", written}, {"si", si}, {"kit", k->json}}).toJson(QJsonDocument::Compact);
    acutesim::orchestration::Subprocess run(python(), {file, asked.toStdString()});
    run.setTimeout(std::chrono::seconds(60));
    run.setEnvironment({{"PYTHONDONTWRITEBYTECODE", "1"}});  // the kit's folder is watched, and is the user's
    const auto got = run.run();
    const std::string at = who + ": " + d.script + ", which draws " + d.name + ", ";
    if (got.timed_out) throw std::runtime_error(at + "took over a minute");
    if (got.exit_code != 0) {
        const QString said = q(got.stderr_output).trimmed();
        throw std::runtime_error(at + "failed: " + said.section('\n', -1).toStdString());
    }
    QJsonParseError e;
    const QJsonObject out = QJsonDocument::fromJson(QByteArray::fromStdString(got.stdout_output), &e).object();
    if (e.error != QJsonParseError::NoError) throw std::runtime_error(at + "printed something else than JSON: " + e.errorString().toStdString());

    DrawnDevice made{&d, "", {}, 0, 0, 1};
    const double unit = t.metersPerDbu * 1e6;
    const auto point = [&](const QJsonValue& v, const std::string& what) -> int64_t {
        if (!v.isDouble()) throw std::runtime_error(at + "gives a coordinate of " + what + " that is not a number");
        const double u = v.toDouble() / unit;
        const int64_t whole = std::llround(u);
        if (t.anyAngle) return whole;
        if (std::abs(u - double(whole)) > 1e-3 || whole % t.grid) throw std::runtime_error(at + "puts " + what + " at " + QString::number(v.toDouble()).toStdString() + " um, off the grid");
        return whole;
    };
    const auto box = [&](const QJsonValue& v, const std::string& what) {
        const QJsonArray a = v.toArray();
        if (a.size() != 4) throw std::runtime_error(at + "gives " + what + " a rect that is not [x0, y0, x1, y1]");
        const layout::Rect r{point(a[0], what), point(a[1], what), point(a[2], what), point(a[3], what)};
        if (r.x0 >= r.x1 || r.y0 >= r.y1) throw std::runtime_error(at + "gives " + what + " an empty rect");
        return r;
    };
    for (const auto& v : out.value("shapes").toArray()) {
        const QJsonObject s = v.toObject();
        const std::string name = s.value("layer").toString().toStdString();
        const auto key = layout::layerNamed(&t, name);
        if (!key) throw std::runtime_error(at + "draws on " + (name.empty() ? "no layer" : name + ", which the kit does not have"));
        if (s.contains("rect")) {
            made.g.shapes.push_back(layout::rectShape(*key, box(s.value("rect"), name)));
            continue;
        }
        oadb::LayoutShape one;
        one.layer = key->first, one.datatype = key->second, one.kind = "polygon";
        for (const auto& p : s.value("polygon").toArray()) {
            if (p.toArray().size() != 2) throw std::runtime_error(at + "gives " + name + " a point that is not [x, y]");
            one.points.push_back({point(p.toArray()[0], name), point(p.toArray()[1], name)});
        }
        if (one.points.size() < 3) throw std::runtime_error(at + "gives a shape on " + name + " with neither a rect nor a polygon of three points");
        if (!(one.points.front() == one.points.back())) one.points.push_back(one.points.front());
        made.g.shapes.push_back(one);
    }
    if (made.g.shapes.empty()) throw std::runtime_error(at + "drew nothing");
    const QJsonObject terminals = out.value("terminals").toObject();
    for (auto it = terminals.begin(); it != terminals.end(); ++it)
        for (const auto& v : it.value().toArray()) {
            const std::string metal = v.toObject().value("metal").toString().toStdString();
            const int m = layout::metalIndex(t, metal);
            if (m < 0) throw std::runtime_error(at + "has its terminal " + it.key().toStdString() + " on " + (metal.empty() ? "no metal" : metal + ", which is no metal of " + t.name));
            made.g.terminals[it.key().toStdString()].push_back({m, box(v.toObject().value("rect"), it.key().toStdString())});
        }
    if (made.g.terminals.empty()) throw std::runtime_error(at + "says of no terminal where it is: nothing could be wired to it");
    // what it was drawn from, the script itself too: a changed script draws a new cell
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(asked), hash.addData(QByteArray::fromStdString(got.stdout_output));
    made.master = d.name + "_" + hash.result().toHex().left(10).toStdString();
    return made;
}

}  // namespace

int64_t lengthOf(const std::string& text, const std::string& what, const layout::Tech& t) {
    const double units = siValue(text, what) / t.metersPerDbu;
    const int64_t rounded = std::llround(units);
    if (std::abs(units - double(rounded)) > 1e-6 * std::max(1.0, std::abs(units)) || rounded % t.grid)
        throw std::invalid_argument(what + " " + text + " is off the " + QString::number(double(t.grid) * t.metersPerDbu * 1e9).toStdString() + " nm grid");
    return rounded;
}

std::string mosMaster(const layout::Tech& t, const layout::DeviceSpec& d, int64_t w, int64_t l, int ng) {
    return shortName(t, d) + "_w" + std::to_string(w) + "_l" + std::to_string(l) + "_ng" + std::to_string(ng);
}
std::string mirrorMaster(const layout::Tech& t, const layout::DeviceSpec& d, int64_t fingerWidth, int64_t l, const std::vector<int>& ng) {
    std::string name = "mirror_" + shortName(t, d) + "_wf" + std::to_string(fingerWidth) + "_l" + std::to_string(l) + "_ng";
    for (size_t k = 0; k < ng.size(); ++k) name += (k ? "_" : "") + std::to_string(ng[k]);
    return name;
}
std::string twoEndedMaster(const layout::Tech&, const layout::DeviceSpec& d, int64_t w, int64_t l) { return d.name + "_w" + std::to_string(w) + "_l" + std::to_string(l); }

DrawnDevice drawDevice(const layout::Tech& t, const layout::DeviceSpec& d, const std::function<std::string(const std::string&)>& value, const std::vector<std::string>& params, const std::string& who) {
    if (d.make == "script") return scripted(t, d, value, params, who);
    DrawnDevice out{&d, "", {}, lengthOf(value("w"), who + "'s w", t), lengthOf(value("l"), who + "'s l", t), 1};
    if (d.make == "transistor") {
        out.ng = value("ng").empty() ? 1 : std::atoi(value("ng").c_str());
        out.g = layout::mosCell(t, d, out.w, out.l, out.ng);
        out.master = mosMaster(t, d, out.w, out.l, out.ng);
    } else {
        out.g = d.make == "resistor" ? layout::resCell(t, d, out.w, out.l) : layout::capCell(t, d, out.w, out.l);
        out.master = twoEndedMaster(t, d, out.w, out.l);
    }
    return out;
}

std::map<std::string, std::vector<std::pair<std::string, std::string>>> SchematicDevice::terminalPins() const {
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> out;
    if (!transistor()) {  // by the terminals it was drawn with (a resistor's body, the substrate under it, has none in the layout)
        for (const auto& [term, where] : drawn.g.terminals) out[term] = {{name, term}};
        return out;
    }
    const bool pair = !partners.empty() && mirror.empty();
    for (const std::string term : {"D", "G", "S"}) {
        const bool each = !partners.empty() && (term == "D" || (term == "G" && pair));  // a terminal of each one's: DA and DB, D1, D2, ...
        out[each ? term + (pair ? "A" : "1") : term].push_back({name, term});
        for (size_t k = 0; k < partners.size(); ++k) out[each ? term + (pair ? "B" : std::to_string(k + 2)) : term].push_back({partners[k].first, term});
    }
    return out;
}

std::map<std::string, std::string> SchematicDevice::terminalNets() const {
    std::map<std::string, std::string> out;
    for (const auto& [terminal, pins] : terminalPins()) {
        const auto& [who, pin] = pins.front();
        const std::map<std::string, std::string>* own = &nets;
        for (const auto& p : partners) if (p.first == who) own = &p.second;
        const auto n = own->find(pin);
        if (n == own->end()) throw std::invalid_argument(who + " has no net on " + pin);
        out[terminal] = n->second;
    }
    return out;
}

SchematicDevices schematicDevices(oadb::Workspace& ws, const layout::Tech& t, const std::string& library, const std::string& cell, const std::string& view, const sch::Connectivity& con) {
    using Device = SchematicDevice;
    oadb::Library& l = ws.library(library);
    SchematicDevices out;
    std::vector<Device>& devices = out.devices;
    for (const auto& i : sch::instances(l, cell, view)) {
        const layout::DeviceSpec* spec = layout::deviceNamed(t, i.cell);
        if (!spec) {
            if (i.cell == "vdc" || i.cell == "vsin" || i.cell == "vpulse" || i.cell == "gnd" || i.cell == "idc" || i.cell == "port") continue;  // the testbench's: no mask
            if (!con.instanceNets.count(i.name)) throw std::invalid_argument(i.name + " has no connections");
            out.others.push_back(i);
            continue;
        }
        oadb::Library& master = ws.library(i.lib);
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
        out.devices.push_back({i.name, drawDevice(t, *spec, value, {params.begin(), params.end()}, i.name), nets->second});
    }
    // A matched pair's transistors are one cell, and a mirror's, where the first of them was
    for (const auto& v : QJsonDocument::fromJson(QByteArray::fromStdString(l.prop(cell, view, "constraints").value_or("[]"))).array()) {
        const QJsonArray names = v.toObject()["instances"].toArray();
        if (v.toObject()["type"] == "symmetry") {
            const Device* two[2] = {};
            for (int k = 0; k < 2; ++k)
                for (const Device& d : devices) if (q(d.name) == names[k].toString()) two[k] = &d;
            if (!two[0] || !two[1]) throw std::invalid_argument("the schematic has no " + names[two[0] ? 1 : 0].toString().toStdString() + ", which a constraint makes symmetric (constraint_delete)");
            if (two[0]->drawn.spec != two[1]->drawn.spec || two[0]->drawn.master != two[1]->drawn.master)
                throw std::invalid_argument(two[0]->name + " and " + two[1]->name + " are symmetric but differ in kind or size");
            out.symmetric.push_back({two[0]->name, two[1]->name});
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
    return out;
}

}  // namespace cmd
