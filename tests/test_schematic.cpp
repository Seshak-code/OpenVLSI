// test_schematic: the schematic and symbol model, through its commands. Primitive NMOS/PMOS symbols, an inverter
// schematic (ports, T-junctions, labelled supply stubs joined by name) whose connectivity is exactly the inverter's;
// orientations; crossing wires that do not connect; shorts, labels on nothing, floating pins, missing masters;
// symbol generation; undo.
#include "cmd/registry.h"
#include "oadb/oadb.h"
#include "sch/schematic.h"

#include <QJsonDocument>
#include <QPoint>
#include <QStringList>

#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <unistd.h>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}
static std::string str(const QJsonValue& v) {
    return QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact).toStdString();
}
static QJsonArray xy(int64_t x, int64_t y) { return QJsonArray{(double)x, (double)y}; }

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("sch_test_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    // orientations: (2, 1) under each
    {
        const std::vector<std::pair<std::string, oadb::Point>> want = {
            {"R0", {2, 1}}, {"R90", {-1, 2}}, {"R180", {-2, -1}}, {"R270", {1, -2}},
            {"MY", {-2, 1}}, {"MX", {2, -1}}, {"MYR90", {-1, -2}}, {"MXR90", {1, 2}}};
        bool all = true;
        for (const auto& [o, p] : want) all = all && sch::transform(o, {2, 1}) == p;
        check(all, "the eight orientations place (2, 1) as Virtuoso does");
    }

    cmd::Registry r;
    cmd::addCoreCommands(r);
    cmd::addSchematicCommands(r);
    auto ws = oadb::Workspace::load((dir / "openvlsi.libs").string());
    cmd::Context ctx{ws};
    bool failed = false;
    auto call = [&](const char* name, QJsonObject a) {
        auto res = r.call(ctx, name, a);
        if (!res.ok) std::printf("    (%s: %s)\n", name, res.error.toStdString().c_str());
        return res;
    };
    auto must = [&](const char* name, QJsonObject a) {  // a step the test relies on: its failure fails the test
        auto res = call(name, a);
        failed = failed || !res.ok;
        if (!res.ok) check(false, std::string(name) + " must succeed: " + res.error.toStdString());
        return res.value;
    };

    // primitives: MOS symbols, D/S on top and bottom, G left, B right; instNamePrefix M
    must("library_create", {{"library", "prims"}, {"path", "prims.oalib"}});
    for (const char* dev : {"nmos", "pmos"}) {
        const bool p = std::string(dev) == "pmos";
        must("cell_create", {{"library", "prims"}, {"cell", dev}});
        must("view_create", {{"library", "prims"}, {"cell", dev}, {"view", "symbol"}, {"type", "symbol"}});
        must("cell_prop_set", {{"library", "prims"}, {"cell", dev}, {"key", "instNamePrefix"}, {"value", "M"}});
        const QJsonObject sym{{"library", "prims"}, {"cell", dev}, {"view", "symbol"}};
        auto pin = [&](const char* n, int64_t x, int64_t y) {
            QJsonObject a = sym;
            a["name"] = n; a["direction"] = "inputOutput"; a["x"] = (double)x; a["y"] = (double)y;
            must("pin_add", a);
        };
        pin(p ? "S" : "D", 0, 100);
        pin(p ? "D" : "S", 0, -100);
        pin("G", -100, 0);
        pin("B", 100, 0);
        QJsonObject box = sym;
        box["kind"] = "rect"; box["points"] = QJsonArray{xy(-50, -100), xy(50, 100)};
        must("shape_add", box);
    }
    check(!failed, "primitive nmos/pmos symbols: pins, a body, instNamePrefix");

    // the inverter
    must("library_create", {{"library", "analog"}, {"path", "analog.oalib"}});
    must("cell_create", {{"library", "analog"}, {"cell", "inv"}});
    must("view_create", {{"library", "analog"}, {"cell", "inv"}, {"view", "schematic"}, {"type", "schematic"}});
    const QJsonObject sc{{"library", "analog"}, {"cell", "inv"}, {"view", "schematic"}};
    auto with = [&](QJsonObject extra) { QJsonObject a = sc; for (auto it = extra.begin(); it != extra.end(); ++it) a[it.key()] = it.value(); return a; };
    auto inst = [&](const char* name, const char* dev, int64_t x, int64_t y, const char* orient = "R0") {
        QJsonObject e{{"master_library", "prims"}, {"master_cell", dev}, {"x", (double)x}, {"y", (double)y}, {"orient", orient}};
        if (name) e["name"] = name;
        return call("instance_add", with(e));
    };
    auto wire = [&](QJsonArray pts) { return must("wire_add", with({{"points", pts}})); };
    auto label = [&](const char* n, int64_t x, int64_t y) { return call("label_add", with({{"name", n}, {"x", (double)x}, {"y", (double)y}})); };
    failed = false;
    must("pin_add", with({{"name", "A"}, {"direction", "input"}, {"x", -300.}, {"y", 150.}}));
    must("pin_add", with({{"name", "Y"}, {"direction", "output"}, {"x", 300.}, {"y", 150.}}));
    failed = failed || !inst("MP", "pmos", 0, 300).ok || !inst("MN", "nmos", 0, 0).ok;
    wire({xy(0, 200), xy(0, 100)});                 // drain to drain
    wire({xy(0, 150), xy(300, 150)});               // T into it, out to Y
    wire({xy(-100, 300), xy(-100, 0)});             // gate to gate
    wire({xy(-300, 150), xy(-100, 150)});           // A, T into the gates
    wire({xy(0, 400), xy(0, 500)});                 // PMOS source stub
    wire({xy(100, 300), xy(100, 450)});             // PMOS bulk stub
    wire({xy(0, -100), xy(0, -200)});               // NMOS source stub
    wire({xy(100, 0), xy(100, -150)});              // NMOS bulk stub
    failed = failed || !label("vdd!", 0, 450).ok || !label("vdd!", 100, 400).ok || !label("gnd!", 0, -150).ok || !label("gnd!", 100, -100).ok;
    check(!failed, "the inverter schematic: ports, two instances, wires, supply labels");

    auto check1 = must("schematic_check", sc).toObject();
    std::map<std::string, std::string> nets;  // name -> its terminals, as text
    for (const auto& n : check1["nets"].toArray()) {
        std::string t;
        for (const auto& x : n.toObject()["terminals"].toArray())
            t += (t.empty() ? "" : " ") + x.toObject()["instance"].toString().toStdString() + "." + x.toObject()["pin"].toString().toStdString();
        nets[n.toObject()["name"].toString().toStdString()] = t;
    }
    const std::map<std::string, std::string> want = {
        {"A", ".A MN.G MP.G"}, {"Y", ".Y MN.D MP.D"}, {"vdd!", "MP.B MP.S"}, {"gnd!", "MN.B MN.S"}};
    check(check1["ok"].toBool() && nets == want && check1["warnings"].toArray().isEmpty(),
          "connectivity is the inverter's: A, Y, vdd!, gnd! (" + str(check1) + ")");

    // symbol generation; then the symbol matches the schematic
    check(must("symbol_generate", {{"library", "analog"}, {"cell", "inv"}}).toString() == "symbol", "symbol_generate");
    auto sym = must("view_get", {{"library", "analog"}, {"cell", "inv"}, {"view", "symbol"}}).toObject();
    const auto sp = sym["pins"].toArray();
    check(sp.size() == 2 && sp[0].toObject()["name"] == "A" && sp[0].toObject()["direction"] == "input" &&
              sp[0].toObject()["at"].toArray()[0].toDouble() < 0 && sp[1].toObject()["name"] == "Y" &&
              sp[1].toObject()["at"].toArray()[0].toDouble() > 0,
          "the symbol has A on the left (input) and Y on the right (output)");
    check(!call("symbol_generate", {{"library", "analog"}, {"cell", "inv"}}).ok, "generating over an existing symbol is an error");
    std::map<QString, QString> just;
    for (const auto& h : sym["shapes"].toArray())
        if (h.toObject()["kind"] == "label") just[h.toObject()["text"].toString()] = h.toObject()["justify"].toString();
    check(just["A"] == "centerLeft" && just["Y"] == "centerRight" && just["[@cellName]"] == "centerCenter",
          "the generated labels are justified away from their pins");

    // Buses: a four-bit register file's worth of inverters as one array between two buses, a tap, a bundle, and what is refused
    {
        using Names = std::vector<std::string>;
        const auto wrong = [](const char* n) { try { sch::bits(n); return false; } catch (const std::exception&) { return true; } };
        check(sch::bits("d<3:1>") == Names{"d<3>", "d<2>", "d<1>"} && sch::bits("d[0:1]") == Names{"d[0]", "d[1]"} && sch::bits("a,b<1:0>") == Names{"a", "b<1>", "b<0>"} && sch::bits("<*2>a,b") == Names{"a", "a", "b"} &&
                  sch::bits("d<6:0:3>") == Names{"d<6>", "d<3>", "d<0>"} && sch::bits("r.out[9]$_DFF_") == Names{"r.out[9]$_DFF_"} && sch::bits("q[3]") == Names{"q[3]"},
              "bus names read, and a synthesizer's own left alone");
        check(wrong("d<3") && wrong("d<a>") && wrong("d<3:0>x") && wrong("a,") && wrong("<*0>a") && wrong("d<999999:0>") && wrong("d>1<"), "malformed ones refused");
        must("cell_create", {{"library", "analog"}, {"cell", "inv4"}});
        must("view_create", {{"library", "analog"}, {"cell", "inv4"}, {"view", "schematic"}, {"type", "schematic"}});
        const QJsonObject bus{{"library", "analog"}, {"cell", "inv4"}, {"view", "schematic"}};
        const auto on = [&](const char* what, QJsonObject extra) { for (auto it = bus.begin(); it != bus.end(); ++it) extra[it.key()] = it.value(); return call(what, extra); };
        const auto netsOf = [&](QStringList* errors) {
            std::map<std::string, std::string> got;
            const QJsonObject k = on("schematic_check", {}).value.toObject();
            for (const auto& n : k["nets"].toArray()) {
                std::string& t = got[n.toObject()["name"].toString().toStdString()];
                for (const auto& x : n.toObject()["terminals"].toArray()) t += (t.empty() ? "" : " ") + x.toObject()["instance"].toString().toStdString() + "." + x.toObject()["pin"].toString().toStdString();
            }
            for (const auto& e : k["errors"].toArray()) *errors << e.toString();
            return got;
        };
        // the inverter's symbol: A at (-100, y) on its left, Y on its right
        QPoint a, y;
        for (const auto& p : sp) (p.toObject()["name"] == "A" ? a : y) = QPoint(p.toObject()["at"].toArray()[0].toInt(), p.toObject()["at"].toArray()[1].toInt());
        on("instance_add", {{"master_library", "analog"}, {"master_cell", "inv"}, {"x", 0}, {"y", 0}, {"name", "I0<3:0>"}});
        on("instance_add", {{"master_library", "analog"}, {"master_cell", "inv"}, {"x", 0}, {"y", 2000}, {"name", "I1"}});
        on("instance_add", {{"master_library", "analog"}, {"master_cell", "inv"}, {"x", 0}, {"y", 4000}, {"name", "I2<1:0>"}});
        on("pin_add", {{"name", "d<3:0>"}, {"direction", "input"}, {"x", -1000}, {"y", a.y()}});
        on("pin_add", {{"name", "q<3:0>"}, {"direction", "output"}, {"x", 1500}, {"y", y.y()}});
        on("wire_add", {{"points", QJsonArray{xy(-1000, a.y()), xy(a.x(), a.y())}}});
        on("wire_add", {{"points", QJsonArray{xy(y.x(), y.y()), xy(1500, y.y())}}});
        on("wire_add", {{"points", QJsonArray{xy(-800, a.y()), xy(-800, 2000 + a.y()), xy(a.x(), 2000 + a.y())}}});  // from the bus to one inverter: a tap once it is named
        on("wire_add", {{"points", QJsonArray{xy(a.x(), 4000 + a.y()), xy(-900, 4000 + a.y())}}});                    // both of I2's inputs on one net
        on("label_add", {{"name", "en"}, {"x", -900}, {"y", 4000 + a.y()}});
        QStringList errors;
        netsOf(&errors);
        check(errors.size() == 1 && errors[0].contains("I1 pin A is 1 wide") && errors[0].contains("d<3:0> 4"), "a bus onto a pin of one bit is an error: " + errors.join("; ").toStdString());
        on("label_add", {{"name", "d<2>"}, {"x", -800}, {"y", 1000}});
        errors.clear();
        auto got = netsOf(&errors);
        check(errors.isEmpty() && got["d<3>"] == ".d<3> I0<3>.A" && got["d<2>"] == ".d<2> I0<2>.A I1.A" && got["q<0>"] == ".q<0> I0<0>.Y" && got["en"] == "I2<0>.A I2<1>.A" && got.size() == 12,
              "an array on two buses, each bit its own; a tap by its name; one net to every one of an array (" + std::to_string(got.size()) + " nets) " + errors.join("; ").toStdString());
        // two more on a bundle of what is there, unnamed between them
        on("instance_add", {{"master_library", "analog"}, {"master_cell", "inv"}, {"x", 0}, {"y", 6000}, {"name", "I3<0:1>"}});
        on("instance_add", {{"master_library", "analog"}, {"master_cell", "inv"}, {"x", 3000}, {"y", 6000}, {"name", "I4<0:1>"}});
        on("wire_add", {{"points", QJsonArray{xy(y.x(), 6000 + y.y()), xy(2000, 6000 + y.y()), xy(2000, 7000), xy(2500, 7000), xy(2500, 6000 + a.y()), xy(3000 + a.x(), 6000 + a.y())}}});
        on("wire_add", {{"points", QJsonArray{xy(a.x(), 6000 + a.y()), xy(-900, 6000 + a.y())}}});
        on("label_add", {{"name", "en,d<0>"}, {"x", -900}, {"y", 6000 + a.y()}});
        got = netsOf(&errors);
        std::string between;
        for (const auto& [n, t] : got) if (n.rfind("net", 0) == 0 && t.find("I4") != std::string::npos && t.find("A") != std::string::npos && t.find("I3") != std::string::npos) between += n.substr(n.size() - 3) + ": " + t + "; ";
        check(errors.isEmpty() && got["en"] == "I2<0>.A I2<1>.A I3<0>.A" && got["d<0>"] == ".d<0> I0<0>.A I3<1>.A" && between == "<0>: I3<1>.Y I4<1>.A; <1>: I3<0>.Y I4<0>.A; ", "a bundle of nets, and an unnamed bus between two arrays: " + between + errors.join("; ").toStdString());
        check(!on("label_add", {{"name", "d<2"}, {"x", -800}, {"y", 1000}}).ok && !on("pin_add", {{"name", "d<x>"}, {"direction", "input"}, {"x", 0}, {"y", 0}}).ok, "a malformed name is refused where it is given");
        on("pin_add", {{"name", "d<2>"}, {"direction", "input"}, {"x", 0}, {"y", -3000}});
        errors.clear();
        netsOf(&errors);
        check(errors.join(' ').contains("two pins d<2>"), "a bit that two pins hold is an error");
        must("edit_undo", {{"library", "analog"}});
        check(must("symbol_generate", {{"library", "analog"}, {"cell", "inv4"}}).toString() == "symbol" && str(on("schematic_check", {}).value.toObject()["warnings"]).find("differ") == std::string::npos, "its symbol has the buses as pins");
    }

    // a floating instance: auto-named by its prefix, four floating pins; then undone
    auto m = inst(nullptr, "nmos", 800, 800, "R90");
    auto check2 = must("schematic_check", sc).toObject();
    int floating = 0;
    for (const auto& w : check2["warnings"].toArray()) floating += w.toString().contains("M0 pin") ? 1 : 0;
    check(m.ok && m.value.toString() == "M0" && check2["ok"].toBool() && floating == 4,
          "an unconnected instance (auto-named M0) warns of its four floating pins");
    check(call("edit_undo", {{"library", "analog"}}).ok &&
              must("view_get", sc).toObject()["instances"].toArray().size() == 2, "undo removes it again");

    // an instance's parameters go and come back with it
    must("instance_set_params", with({{"instance", "MP"}, {"params", QJsonObject{{"w", "2u"}, {"l", "180n"}}}}));
    must("objects_delete", with({{"objects", QJsonArray{QJsonObject{{"kind", "instance"}, {"key", "MP"}}}}}));
    const bool gone = must("view_get", sc).toObject()["instances"].toArray().size() == 1;
    must("edit_undo", {{"library", "analog"}});
    QJsonObject mp;
    for (const auto& i : must("view_get", sc).toObject()["instances"].toArray()) if (i.toObject()["name"] == "MP") mp = i.toObject();
    check(gone && mp["params"].toObject() == QJsonObject{{"w", "2u"}, {"l", "180n"}},
          "deleting an instance takes its parameters; undo brings both back (" + str(mp) + ")");

    // crossing wires do not connect
    wire({xy(400, -50), xy(600, -50)});
    wire({xy(500, -150), xy(500, 50)});
    label("c1", 450, -50);
    label("c2", 500, 0);
    auto check3 = must("schematic_check", sc).toObject();
    bool c1 = false, c2 = false;
    for (const auto& n : check3["nets"].toArray()) { c1 = c1 || n.toObject()["name"] == "c1"; c2 = c2 || n.toObject()["name"] == "c2"; }
    check(check3["ok"].toBool() && c1 && c2, "crossing wires stay two nets (c1, c2)");
    {
        QStringList wireNets, labelNets;
        for (const auto& w : must("view_get", sc).toObject()["wires"].toArray()) {
            const QJsonArray p0 = w.toObject()["points"].toArray()[0].toArray();
            if (p0 == xy(400, -50) || p0 == xy(500, -150))
                wireNets << check3["wires"].toObject()[QString::number((qint64)w.toObject()["id"].toDouble())].toString();
        }
        const QJsonObject labels = check3["labels"].toObject();
        for (auto it = labels.begin(); it != labels.end(); ++it) labelNets << it.value().toString();
        check(wireNets == QStringList{"c1", "c2"} && labelNets.contains("c1") && labelNets.contains("vdd!"),
              "the check names each wire's and each label's net (" + wireNets.join(",").toStdString() + ")");
    }

    // objects move together, as one undo step; a move naming a missing object moves nothing
    {
        auto exported = [&] { return must("library_export", {{"library", "analog"}}).toString().toStdString(); };
        const std::string before = exported();
        const auto v = must("view_get", sc).toObject();
        QJsonArray objs;
        for (const auto& w : v["wires"].toArray())
            if (w.toObject()["points"].toArray()[0].toArray() == xy(400, -50)) objs.append(QJsonObject{{"kind", "wire"}, {"key", w.toObject()["id"]}});
        for (const auto& l : v["labels"].toArray())
            if (l.toObject()["name"] == "c1") objs.append(QJsonObject{{"kind", "label"}, {"key", l.toObject()["id"]}});
        must("objects_move", with({{"objects", objs}, {"dx", 0.}, {"dy", -1000.}}));
        const std::string moved = exported();
        check(objs.size() == 2 && moved.find("wire (400 -1050) (600 -1050)") != std::string::npos &&
                  moved.find("label c1 (450 -1050)") != std::string::npos && must("schematic_check", sc).toObject()["ok"].toBool(),
              "objects_move moves a wire and its label together (the label still names it)");
        objs.append(QJsonObject{{"kind", "wire"}, {"key", 99999}});
        check(!call("objects_move", with({{"objects", objs}, {"dx", 5.}, {"dy", 0.}})).ok && exported() == moved,
              "a move naming a missing object moves nothing");
        check(call("edit_undo", {{"library", "analog"}}).ok && exported() == before, "one undo returns them all");
    }

    // Copies, and a rename that everything follows
    {
        const auto textOf = [&](const char* lib, const QString& cell) {  // that cell's part of the library's text, its name left out
            QString all = must("library_export", {{"library", lib}}).toString(), out;
            bool in = false;
            for (const QString& line : all.split('\n', Qt::SkipEmptyParts)) {
                if (line.startsWith("cell ")) { in = line == "cell " + cell; continue; }
                if (in) out += line + "\n";
            }
            return out;
        };
        must("library_create", {{"library", "other"}, {"path", "other.oalib"}});
        must("cell_prop_set", {{"library", "analog"}, {"cell", "inv"}, {"key", "cdl"}, {"value", ".SUBCKT inv A Y\n.ENDS\n.SUBCKT inv2 A\n.ENDS\n"}});
        must("cell_copy", {{"library", "analog"}, {"cell", "inv"}, {"to", "inv_b"}});
        must("cell_copy", {{"library", "analog"}, {"cell", "inv"}, {"to", "inv"}, {"to_library", "other"}});
        QString mine = textOf("analog", "inv");
        check(mine.contains("instance MP prims/pmos/symbol") && mine == textOf("other", "inv") && mine.replace(".SUBCKT inv A", ".SUBCKT inv_b A") == textOf("analog", "inv_b"),
              "a cell copied beside itself and into another library: the same views, objects and properties, its own netlist under its new name");
        must("view_copy", {{"library", "analog"}, {"cell", "inv"}, {"view", "schematic"}, {"to_view", "schematic_old"}});
        check(must("view_list", {{"library", "analog"}, {"cell", "inv"}}).toArray().size() == 3 && !call("view_copy", {{"library", "analog"}, {"cell", "inv"}, {"view", "schematic"}}).ok, "a view copied beside itself; onto itself it is refused");
        // a testbench in the other library, a config and an ADE setup that name the inverter
        must("cell_create", {{"library", "other"}, {"cell", "tb"}});
        must("view_create", {{"library", "other"}, {"cell", "tb"}, {"view", "schematic"}, {"type", "schematic"}});
        must("instance_add", {{"library", "other"}, {"cell", "tb"}, {"view", "schematic"}, {"master_library", "analog"}, {"master_cell", "inv"}, {"x", 0}, {"y", 0}});
        must("instance_add", {{"library", "other"}, {"cell", "tb"}, {"view", "schematic"}, {"master_library", "other"}, {"master_cell", "inv"}, {"x", 900}, {"y", 0}});
        must("view_create", {{"library", "other"}, {"cell", "tb"}, {"view", "config"}, {"type", "config"}});
        must("prop_set", {{"library", "other"}, {"cell", "tb"}, {"view", "config"}, {"key", "bindings"}, {"value", QJsonObject{{"analog/inv", "schematic"}, {"other/inv", "schematic"}}}});
        must("prop_set", {{"library", "other"}, {"cell", "tb"}, {"view", "config"}, {"key", "top"}, {"value", "analog/inv/schematic"}});
        const QJsonObject moved = must("cell_rename", {{"library", "analog"}, {"cell", "inv"}, {"to", "not1"}}).toObject();
        const QString tb = textOf("other", "tb");
        check(moved["instances"].toInt() == 6, "a rename says how many instances moved: " + std::to_string(moved["instances"].toInt()));
        check(tb.contains("instance I0 analog/not1/symbol") && tb.contains("instance I1 other/inv/symbol") && str(must("prop_get", {{"library", "other"}, {"cell", "tb"}, {"view", "config"}, {"key", "bindings"}})).find("analog/not1") != std::string::npos &&
                  must("prop_get", {{"library", "other"}, {"cell", "tb"}, {"view", "config"}, {"key", "top"}}) == "analog/not1/schematic" && must("cell_prop_get", {{"library", "analog"}, {"cell", "not1"}, {"key", "cdl"}}).toString().startsWith(".SUBCKT not1 A"),
              "renamed, its instances, a config's top and bindings and its own netlist follow; another library's cell of that name does not");
        must("cell_rename", {{"library", "analog"}, {"cell", "not1"}, {"to", "inv"}});
        check(textOf("other", "tb").contains("instance I0 analog/inv/symbol") && textOf("analog", "inv").contains("instance MP prims/pmos/symbol"), "and back");
        check(!call("cell_rename", {{"library", "analog"}, {"cell", "inv"}, {"to", "inv_b"}}).ok && textOf("other", "tb").contains("instance I0 analog/inv/symbol"), "a name that is taken changes nothing");
        must("cell_copy", {{"library", "analog"}, {"cell", "inv"}, {"to", "inv_c"}});
        must("edit_undo", {{"library", "analog"}});
        check(!must("cell_list", {{"library", "analog"}}).toArray().contains("inv_c"), "one undo takes a copy away");
    }

    // errors: a short, a label on nothing
    label("Y2", 200, 150);
    label("orphan", 1000, 1000);
    auto check4 = must("schematic_check", sc).toObject();
    const std::string errs = str(check4["errors"]);
    check(!check4["ok"].toBool() && errs.find("short") != std::string::npos && errs.find("Y, Y2") != std::string::npos &&
              errs.find("orphan") != std::string::npos,
          "a second name on Y is a short, a label on nothing an error (" + errs + ")");

    // validation at the commands
    check(!inst("BAD", "nosuchcell", 0, 0).ok, "an instance of a missing master is refused");
    check(!call("instance_add", with({{"master_library", "prims"}, {"master_cell", "nmos"}, {"x", 0.}, {"y", 0.}, {"orient", "R45"}})).ok,
          "an orientation outside the eight is refused");
    check(!call("wire_add", with({{"points", QJsonArray{xy(0, 0)}}})).ok, "a one-point wire is refused");
    check(!call("pin_add", {{"library", "prims"}, {"cell", "nmos"}, {"view", "symbol"}, {"name", "G"}, {"direction", "input"}, {"x", 0.}, {"y", 0.}}).ok,
          "a duplicate pin name is refused");
    check(!call("wire_add", {{"library", "prims"}, {"cell", "nmos"}, {"view", "symbol"}, {"points", QJsonArray{xy(0, 0), xy(1, 0)}}}).ok,
          "a symbol holds no wires");

    // the library text shows the schematic
    const std::string text = must("library_export", {{"library", "analog"}}).toString().toStdString();
    check(text.find("instance MP prims/pmos/symbol (0 300) R0") != std::string::npos && text.find("label vdd! (0 450)") != std::string::npos,
          "library_export lists instances, wires and labels");

    fs::remove_all(dir);
    std::printf("%s (%d failure%s)\n", g_fail ? "FAILED" : "OK", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
