// test_simulation: the netlister and TreeSPICE runs, through the commands. Primitive symbols netlist by their spice
// templates and parameter defaults; a schematic cell is a .subckt with globals and ground; a config's view list and
// bindings switch a cell between primitive and schematic; op, dc, ac and tran results come back right (a divider, an
// inverter's transfer, an RC pole). Every way a netlist would be wrong is an error, as are bad cards, a failing
// simulator and a run outside the workspace.
#include "cmd/registry.h"
#include "oadb/oadb.h"
#include "sim/veriloga.h"

#include <QJsonDocument>

#include <cmath>
#include <complex>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <unistd.h>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("sim test " + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    cmd::Registry r;
    cmd::addCoreCommands(r);
    cmd::addSchematicCommands(r);
    cmd::addSimulationCommands(r);
    cmd::addPdkCommands(r);
    auto ws = oadb::Workspace::load((dir / "openvlsi.libs").string());
    cmd::Context ctx{ws, OPENVLSI_TREESPICE};
    auto call = [&](const char* name, QJsonObject a) { return r.call(ctx, name, a); };
    auto must = [&](const char* name, QJsonObject a) {
        auto res = call(name, a);
        if (!res.ok) check(false, std::string(name) + " must succeed: " + res.error.toStdString());
        return res.value;
    };
    auto error = [&](const char* name, QJsonObject a) {  // the call's error ("" when it succeeded)
        auto res = call(name, a);
        return res.ok ? std::string() : res.error.toStdString();
    };
    auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };

    must("library_create", {{"library", "prims"}, {"path", "prims.oalib"}});
    must("library_create", {{"library", "sims"}, {"path", "sims.oalib"}});

    // primitives: a symbol's pins, its spice template and parameter defaults
    struct P { const char* name; const char* dir; int x, y; };
    auto primitive = [&](const char* cell, std::vector<P> pins, const char* prefix, const char* tmpl, QJsonObject params) {
        must("cell_create", {{"library", "prims"}, {"cell", cell}});
        must("view_create", {{"library", "prims"}, {"cell", cell}, {"view", "symbol"}, {"type", "symbol"}});
        for (const auto& p : pins)
            must("pin_add", {{"library", "prims"}, {"cell", cell}, {"view", "symbol"}, {"name", p.name}, {"direction", p.dir}, {"x", p.x}, {"y", p.y}});
        must("cell_prop_set", {{"library", "prims"}, {"cell", cell}, {"key", "spice"}, {"value", QJsonObject{{"prefix", prefix}, {"template", tmpl}}}});
        if (!params.isEmpty()) must("cell_prop_set", {{"library", "prims"}, {"cell", cell}, {"key", "params"}, {"value", params}});
    };
    const std::vector<P> two = {{"PLUS", "inputOutput", 0, 100}, {"MINUS", "inputOutput", 0, -100}};
    const std::vector<P> mos = {{"D", "inputOutput", 0, 100}, {"G", "input", -100, 0}, {"S", "inputOutput", 0, -100}, {"B", "inputOutput", 100, 0}};
    primitive("res", two, "R", "[|PLUS] [|MINUS] [@r]", {{"r", "1k"}});
    primitive("cap", two, "C", "[|PLUS] [|MINUS] [@c]", {});
    primitive("vdc", two, "V", "[|PLUS] [|MINUS] dc [@dc] [@ac:ac %]", {{"dc", "0"}});
    primitive("nmos", mos, "M", "[|D] [|G] [|S] [|B] [@model] [@w:w=%] [@l:l=%]", {{"model", "nch"}, {"w", "1u"}, {"l", "1u"}});
    primitive("pmos", mos, "M", "[|D] [|G] [|S] [|B] [@model] [@w:w=%] [@l:l=%]", {{"model", "pch"}, {"w", "2u"}, {"l", "1u"}});

    // a schematic: instances whose pins get nets by labels placed on them
    auto schematic = [&](const char* cell) {
        must("cell_create", {{"library", "sims"}, {"cell", cell}});
        must("view_create", {{"library", "sims"}, {"cell", cell}, {"view", "schematic"}, {"type", "schematic"}});
    };
    auto inst = [&](const char* cell, const char* name, const char* master, int x, int y, std::vector<const char*> nets, QJsonObject params = {},
                    const char* masterLib = "prims") {
        QJsonObject a{{"library", "sims"}, {"cell", cell}, {"view", "schematic"}, {"master_library", masterLib}, {"master_cell", master},
                      {"x", x}, {"y", y}, {"params", params}};
        if (name) a["name"] = name;
        const QString n = must("instance_add", a).toString();
        const auto pins = must("view_get", {{"library", masterLib}, {"cell", master}, {"view", "symbol"}}).toObject()["pins"].toArray();
        for (int k = 0; k < (int)nets.size() && k < pins.size(); ++k) {  // nets in the symbol's (name-sorted) pin order
            const QJsonArray at = pins[k].toObject()["at"].toArray();
            must("label_add", {{"library", "sims"}, {"cell", cell}, {"view", "schematic"}, {"name", nets[k]},
                               {"x", x + at[0].toInt()}, {"y", y + at[1].toInt()}});
        }
        return n;
    };
    auto sc = [](const char* cell, const char* view = "schematic") { return QJsonObject{{"library", "sims"}, {"cell", cell}, {"view", view}}; };
    auto with = [](QJsonObject a, QJsonObject extra) { for (auto it = extra.begin(); it != extra.end(); ++it) a[it.key()] = it.value(); return a; };
    auto vec = [](const QJsonObject& plot, const QString& name) {  // a vector's name as the simulator spelled it
        for (const auto& v : plot["vectors"].toArray()) if (v.toString().compare(name, Qt::CaseInsensitive) == 0) return v.toString();
        return QString();
    };

    // ── a divider: primitives, defaults, ground; op and tran ──
    schematic("div");
    inst("div", "V0", "vdc", 0, 0, {"gnd!", "in"}, {{"dc", "1"}});      // pins MINUS, PLUS
    inst("div", "R0", "res", 500, 0, {"out", "in"});                    // r from the cell's default
    inst("div", "R1", "res", 1000, 0, {"gnd!", "out"}, {{"r", "3k"}});
    const std::string div = must("netlist", sc("div")).toString().toStdString();
    check(has(div, "* sims/div/schematic (OpenVLSI)\n") && has(div, "V0 in 0 dc 1\n") && has(div, "R0 in out 1k\n") &&
              has(div, "R1 out 0 3k\n") && !has(div, ".global"),
          "primitives netlist by template and default; gnd! is node 0 (" + div + ")");
    const QJsonObject run = must("simulate", with(sc("div"), {{"cards", QJsonArray{".op", ".tran 1n 10n"}}})).toObject();
    const QJsonArray plots = run["plots"].toArray();
    const QJsonObject op = plots[0].toObject();
    const double vout = op["values"].toObject()[vec(op, "v(out)")].toDouble();
    check(plots.size() == 2 && op["name"] == "Operating Point" && std::abs(vout - 0.75) < 1e-9,
          "the divider's operating point: v(out) = 0.75 (" + std::to_string(vout) + ")");
    check(plots[1].toObject()["name"] == "Transient Analysis" && plots[1].toObject()["vectors"].toArray()[0] == "time" &&
              plots[1].toObject()["points"].toInt() > 2,
          "a second analysis is a second plot, with its scale first");
    const std::string runDir = run["run"].toString().toStdString();
    check(fs::exists(fs::path(runDir) / "input.cir") && fs::exists(fs::path(runDir) / "log.txt") && has(runDir, "simulation") &&
              runDir.substr(runDir.size() - 4) == "run1",
          "the run keeps its netlist and log under the workspace (" + runDir + ")");
    const QJsonObject tran = must("results_get", {{"run", run["run"]}, {"plot", 1}, {"vectors", QJsonArray{"time", vec(plots[1].toObject(), "v(out)")}}}).toObject();
    const QJsonArray vo = tran["vectors"].toObject()[vec(plots[1].toObject(), "v(out)")].toArray();
    check(tran["vectors"].toObject().size() == 2 && !vo.isEmpty() && std::abs(vo.last().toDouble() - 0.75) < 1e-9,
          "results_get returns just the named vectors (v(out) stays 0.75)");
    const QJsonObject again = must("simulate", with(sc("div"), {{"cards", QJsonArray{".op"}}})).toObject();
    check(again["run"].toString().endsWith("run2"), "each run gets its own directory");

    // ── an inverter cell, a .subckt with globals, swept ──
    schematic("inv");
    for (auto [name, dir, x] : {std::tuple{"A", "input", -500}, std::tuple{"Y", "output", 500}})
        must("pin_add", with(sc("inv"), {{"name", name}, {"direction", dir}, {"x", x}, {"y", 0}}));
    inst("inv", "MN", "nmos", 0, -300, {"gnd!", "Y", "A", "gnd!"});  // B D G S
    inst("inv", "MP", "pmos", 0, 300, {"vdd!", "Y", "A", "vdd!"});
    must("symbol_generate", {{"library", "sims"}, {"cell", "inv"}});
    schematic("invtb");
    inst("invtb", "I0", "inv", 0, 0, {"in", "out"}, {}, "sims");
    inst("invtb", "VDD", "vdc", -1000, 0, {"gnd!", "vdd!"}, {{"dc", "1.8"}});
    inst("invtb", "VIN", "vdc", -1500, 0, {"gnd!", "in"});
    const std::string inv = must("netlist", sc("invtb")).toString().toStdString();
    check(has(inv, ".global vdd!\n") && has(inv, ".subckt inv A Y\n") && has(inv, "MN Y A 0 0 nch w=1u l=1u\n") &&
              has(inv, "MP Y A vdd! vdd! pch w=2u l=1u\n") && has(inv, ".ends inv\n") && has(inv, "XI0 in out inv\n") &&
              has(inv, "VDD vdd! 0 dc 1.8\n"),
          "a schematic cell is a .subckt; vdd! is global; names get their element letter unless they start with it (" + inv + ")");
    const QJsonObject models{{"cards", QJsonArray{".model nch nmos level=1 vto=0.5 kp=100u", ".model pch pmos level=1 vto=-0.5 kp=50u",
                                                  ".dc VIN 0 1.8 0.1"}}};
    const QJsonObject dc = must("simulate", with(sc("invtb"), models)).toObject()["plots"].toArray()[0].toObject();
    const QJsonArray sweep = must("results_get", {{"run", must("simulate", with(sc("invtb"), models)).toObject()["run"]}, {"plot", 0}})
                                 .toObject()["vectors"].toObject()[vec(dc, "v(out)")].toArray();
    check(sweep.size() == 19 && sweep.first().toDouble() > 1.75 && sweep.last().toDouble() < 0.05,
          "the inverter's DC transfer: out high at in = 0, low at in = 1.8 (" + std::to_string(sweep.first().toDouble()) + " .. " +
              std::to_string(sweep.last().toDouble()) + ")");

    // ── an RC pole: AC, complex ──
    schematic("rc");
    inst("rc", "V0", "vdc", 0, 0, {"gnd!", "in"}, {{"ac", "1"}});
    inst("rc", "R0", "res", 500, 0, {"out", "in"});
    inst("rc", "C0", "cap", 1000, 0, {"gnd!", "out"}, {{"c", "1n"}});
    const double f3 = 1 / (2 * M_PI * 1e3 * 1e-9);
    const QJsonObject ac = must("simulate", with(sc("rc"), {{"cards", QJsonArray{QString(".ac lin 1 %1 %1").arg(f3, 0, 'g', 12)}}})).toObject();
    const QJsonObject acPlot = ac["plots"].toArray()[0].toObject();
    const QJsonObject h = must("results_get", {{"run", ac["run"]}, {"plot", 0}}).toObject()["vectors"].toObject()[vec(acPlot, "v(out)")].toObject();
    const double mag = std::abs(std::complex<double>(h["re"].toArray()[0].toDouble(), h["im"].toArray()[0].toDouble()));
    check(acPlot["complex"].toBool() && std::abs(mag - 1 / std::sqrt(2.0)) < 1e-6, "an RC at its pole: |v(out)| = 1/√2 (" + std::to_string(mag) + ")");

    // ── a config: view list and bindings switch a cell between its spice and its schematic ──
    must("cell_create", {{"library", "sims"}, {"cell", "rload"}});
    must("view_create", {{"library", "sims"}, {"cell", "rload"}, {"view", "schematic"}, {"type", "schematic"}});
    for (auto [name, y] : {std::pair{"P", 300}, std::pair{"N", -300}})
        must("pin_add", with(sc("rload"), {{"name", name}, {"direction", "inputOutput"}, {"x", -500}, {"y", y}}));
    inst("rload", "R0", "res", 0, 200, {"mid", "P"});
    inst("rload", "R1", "res", 0, -200, {"N", "mid"});
    must("symbol_generate", {{"library", "sims"}, {"cell", "rload"}});
    must("cell_prop_set", {{"library", "sims"}, {"cell", "rload"}, {"key", "spice"}, {"value", QJsonObject{{"prefix", "R"}, {"template", "[|P] [|N] 3k"}}}});
    schematic("cfgtb");
    inst("cfgtb", "V0", "vdc", 0, 0, {"gnd!", "in"}, {{"dc", "1"}});
    inst("cfgtb", "R9", "res", 500, 0, {"out", "in"});
    inst("cfgtb", nullptr, "rload", 1000, 0, {"gnd!", "out"}, {}, "sims");  // pins N, P
    auto voutOf = [&](const char* view) {
        const QJsonObject o = must("simulate", with(sc("cfgtb", view), {{"cards", QJsonArray{".op"}}})).toObject()["plots"].toArray()[0].toObject();
        return o["values"].toObject()[vec(o, "v(out)")].toDouble();
    };
    const std::string flat = must("netlist", sc("cfgtb")).toString().toStdString();
    check(has(flat, "RI0 out 0 3k\n") && !has(flat, ".subckt") && std::abs(voutOf("schematic") - 0.75) < 1e-9,
          "by default a cell with a spice property is a primitive (" + flat + ")");
    for (auto [view, props] : {std::pair{"config", QJsonObject{{"viewList", QJsonArray{"schematic", "spice"}}}},
                               std::pair{"bound", QJsonObject{{"bindings", QJsonObject{{"sims/rload", "schematic"}}}}}}) {
        must("view_create", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", view}, {"type", "config"}});
        must("prop_set", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", view}, {"key", "top"}, {"value", "sims/cfgtb/schematic"}});
        for (auto it = props.begin(); it != props.end(); ++it)
            must("prop_set", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", view}, {"key", it.key()}, {"value", it.value()}});
        const std::string text = must("netlist", sc("cfgtb", view)).toString().toStdString();
        check(has(text, ".subckt rload N P\n") && has(text, "XI0 0 out rload\n") && std::abs(voutOf(view) - 2.0 / 3) < 1e-9,
              std::string("a config's ") + (std::string(view) == "config" ? "view list" : "binding") + " descends into rload's schematic: v(out) = 2/3");
    }
    must("prop_set", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", "bound"}, {"key", "bindings"}, {"value", QJsonObject{{"sims/rload", "layout"}}}});
    check(has(error("netlist", sc("cfgtb", "bound")), "bound to 'layout'"), "a binding to a view the cell lacks is an error");

    // ── an extracted view (verify_extract writes them): a layout's own netlist, in place of the schematic ──
    must("view_create", {{"library", "sims"}, {"cell", "rload"}, {"view", "extracted"}, {"type", "extracted"}});
    must("view_create", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", "post"}, {"type", "config"}});
    must("prop_set", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", "post"}, {"key", "top"}, {"value", "sims/cfgtb/schematic"}});
    must("prop_set", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", "post"}, {"key", "viewList"}, {"value", QJsonArray{"extracted", "schematic", "spice"}}});
    check(has(error("netlist", sc("cfgtb", "post")), "no ports"), "an extracted view that holds nothing is an error, not an empty subcircuit");
    must("prop_set", {{"library", "sims"}, {"cell", "rload"}, {"view", "extracted"}, {"key", "ports"}, {"value", QJsonArray{"N", "P"}}});
    must("prop_set", {{"library", "sims"}, {"cell", "rload"}, {"view", "extracted"}, {"key", "netlist"}, {"value", "Rwire P N 1k\nCpar1 P 0 1f\n"}});
    const std::string post = must("netlist", sc("cfgtb", "post")).toString().toStdString();
    check(has(post, ".subckt rload N P\nRwire P N 1k\nCpar1 P 0 1f\n.ends rload\n") && has(post, "XI0 0 out rload\n") && std::abs(voutOf("post") - 0.5) < 1e-9,
          "a config whose view list puts extracted first simulates that netlist: v(out) = 1/2");
    check(std::abs(voutOf("config") - 2.0 / 3) < 1e-9, "and the others still descend into the schematic");
    must("prop_set", {{"library", "sims"}, {"cell", "rload"}, {"view", "extracted"}, {"key", "ports"}, {"value", QJsonArray{"A", "B"}}});
    check(has(error("netlist", sc("cfgtb", "post")), "differ"), "an extracted view whose ports are not the symbol's is refused");

    // ── a config as a hierarchy editor reads and writes it ──
    const auto cellOf = [](const QJsonObject& config, const char* name) {
        for (const auto& v : config["cells"].toArray())
            if (v.toObject()["cell"] == name) return v.toObject();
        return QJsonObject();
    };
    QJsonObject got = must("config_get", sc("cfgtb", "post")).toObject();
    check(got["top"] == "sims/cfgtb/schematic" && got["viewList"].toArray() == QJsonArray{"extracted", "schematic", "spice"} && got["cells"].toArray().size() == 3,
          "config_get: the top, the view list, and the three cells the test bench places");
    check(cellOf(got, "rload")["uses"] == "extracted" && cellOf(got, "rload")["views"].toArray() == QJsonArray{"spice", "extracted", "schematic"} && !cellOf(got, "rload")["bound"].toBool() &&
              cellOf(got, "res")["uses"] == "spice" && cellOf(got, "res")["placed"] == 1,
          "each with the views a netlist could use and the one it gets");
    check(cellOf(must("config_get", sc("cfgtb")).toObject(), "rload")["uses"] == "spice", "a schematic resolves under the default list: a primitive first");
    got = must("config_set", with(sc("cfgtb", "made"), {{"top", "sims/cfgtb/schematic"}, {"viewList", QJsonArray{"schematic", "spice"}}})).toObject();
    check(cellOf(got, "rload")["uses"] == "schematic" && cellOf(got, "res")["placed"] == 3, "config_set makes a config, and its walk descends: the three resistors placed in all");
    got = must("config_set", with(sc("cfgtb", "made"), {{"bindings", QJsonObject{{"sims/rload", "extracted"}}}})).toObject();
    check(cellOf(got, "rload")["uses"] == "extracted" && cellOf(got, "rload")["bound"].toBool() && got["viewList"].toArray() == QJsonArray{"schematic", "spice"},
          "a binding goes ahead of the list, and what was not given stays");
    got = must("config_set", with(sc("cfgtb", "made"), {{"bindings", QJsonObject{{"sims/rload", "layout"}}}})).toObject();
    check(has(cellOf(got, "rload")["error"].toString().toStdString(), "bound to 'layout'") && cellOf(got, "res")["uses"] == "spice", "a cell bound to a view it lacks says so, and the rest still resolve");
    check(has(error("config_set", with(sc("cfgtb", "made"), {{"top", "sims/rload/symbol"}})), "not a schematic") && has(error("config_set", with(sc("cfgtb"), {{"viewList", QJsonArray{"spice"}}})), "not a config") &&
              has(error("config_set", with(sc("cfgtb", "made"), {{"viewList", QJsonArray{}}})), "at least one") && has(error("config_set", with(sc("cfgtb", "made"), {{"bindings", QJsonObject{{"rload", "spice"}}}})), "is not"),
          "config_set refuses a top that is no schematic, a view that is no config, an empty list and a binding that names no cell");
    // ── one instance bound apart from its cell's others, at the top and below it. rload: 3k as spice, 2k by its schematic, 1k extracted ──
    must("prop_set", {{"library", "sims"}, {"cell", "rload"}, {"view", "extracted"}, {"key", "ports"}, {"value", QJsonArray{"N", "P"}}});
    schematic("nest");
    for (auto [name, y] : {std::pair{"P", 300}, std::pair{"N", -300}}) must("pin_add", with(sc("nest"), {{"name", name}, {"direction", "inputOutput"}, {"x", -900}, {"y", y}}));
    inst("nest", "X1", "rload", 0, 400, {"m", "P"}, {}, "sims");
    inst("nest", "X2", "rload", 0, -400, {"N", "m"}, {}, "sims");
    must("symbol_generate", {{"library", "sims"}, {"cell", "nest"}});
    for (const char* of : {"rload", "nest"}) {
        const std::string cell = std::string("of_") + of;
        schematic(cell.c_str());
        inst(cell.c_str(), "V0", "vdc", 0, 0, {"gnd!", "in"}, {{"dc", "1"}});
        inst(cell.c_str(), "J1", of, 1000, 600, {"a", "in"}, {}, "sims");
        inst(cell.c_str(), "J2", of, 1000, -600, {"gnd!", "a"}, {}, "sims");
    }
    const auto half = [&](const char* cell, const QJsonObject& instances) {
        must("config_set", with(sc(cell, "some"), {{"top", QString("sims/%1/schematic").arg(cell)}, {"viewList", QJsonArray{"schematic", "spice"}}, {"instances", instances}}));
        const QJsonObject o = must("simulate", with(sc(cell, "some"), {{"cards", QJsonArray{".op"}}})).toObject()["plots"].toArray()[0].toObject();
        return o["values"].toObject()[vec(o, "v(a)")].toDouble();
    };
    check(std::abs(half("of_rload", {}) - 0.5) < 1e-9 && std::abs(half("of_rload", {{"J1", "extracted"}}) - 2.0 / 3) < 1e-9 && std::abs(half("of_rload", {{"J1", "extracted"}, {"J2", "spice"}}) - 0.75) < 1e-9,
          "one instance on its extraction, one on its primitive, and their cell's others where they were");
    check(std::abs(half("of_nest", {{"J1/X1", "extracted"}}) - 4.0 / 7) < 1e-9 && std::abs(half("of_nest", {{"J1/X1", "extracted"}, {"J2/X1", "extracted"}, {"J2/X2", "spice"}}) - 4.0 / 7) < 1e-9,
          "and one below another: a second subcircuit for the cell that holds it, as the first is still used");
    const std::string bound = must("netlist", sc("of_nest", "some")).toString().toStdString();
    check(has(bound, ".subckt nest__J1 N P\n") && has(bound, ".subckt nest__J2 N P\n") && has(bound, ".subckt rload__extracted N P\n") && must("config_get", sc("of_nest", "some")).toObject()["instances"].toObject().size() == 3,
          "each named by where it is");
    must("config_set", with(sc("of_nest", "some"), {{"instances", QJsonObject{{"J3", "extracted"}}}}));
    const std::string nowhere = error("netlist", sc("of_nest", "some"));
    must("config_set", with(sc("of_nest", "some"), {{"instances", QJsonObject{{"J1", "extracted"}}}}));
    check(has(nowhere, "has no instance there") && has(error("netlist", sc("of_nest", "some")), "is bound to 'extracted'") && has(error("config_set", with(sc("of_nest", "some"), {{"instances", QJsonObject{{"J1/", "spice"}}}})), "is not"),
          "a binding for an instance there is none of, to a view its cell lacks, and one that is no path are errors (" + nowhere + ")");

    must("view_create", {{"library", "sims"}, {"cell", "cfgtb"}, {"view", "blank"}, {"type", "config"}});
    check(must("config_get", sc("cfgtb", "blank")).toObject()["top"] == "" && must("config_get", sc("cfgtb", "blank")).toObject()["cells"].toArray().isEmpty() && has(error("netlist", sc("cfgtb", "blank")), "needs a top"),
          "a config with no top yet reads as empty, and still cannot be netlisted");

    // ── pdk_install of a FinFET PDK (a stand-in ASAP7 tree): M primitives on the cards, corners as sections ──
    {
        const fs::path a7 = dir / "asap7", cards = a7 / "models" / "hspice";
        fs::create_directories(cards);
        for (const char* c : {"TT", "SS", "FF"}) std::ofstream(cards / ("7nm_" + std::string(c) + "_160803.pm")) << "* " << c << "\n";
        std::ofstream(dir / "bsimcmg107.osdi") << "stand-in";
        const QJsonObject args{{"pdk", "asap7"}, {"root", QString::fromStdString(a7.string())}, {"osdi", QString::fromStdString((dir / "bsimcmg107.osdi").string())}};
        const QJsonObject got = must("pdk_install", args).toObject();
        const QJsonArray libs = got["libraries"].toArray();
        const std::string lib = got["models"].toObject()["mos"].toString().toStdString();
        std::ifstream li(lib);
        const std::string text((std::istreambuf_iterator<char>(li)), std::istreambuf_iterator<char>());
        check(libs == QJsonArray{"analogLib", "asap7"} && got["models"].toObject()["corners"].toArray() == QJsonArray{"tt", "ss", "ff"} &&
                  has(text, ".LIB ss\n.include \"" + (cards / "7nm_SS_160803.pm").string() + "\"\n.ENDL ss"),
              "pdk_install asap7: analogLib and asap7, the corners tt/ss/ff as sections of asap7.lib over the PDK's files");
        schematic("fin");
        inst("fin", "MN0", "nmos_lvt", 0, 0, {"gnd!", "out", "in", "gnd!"}, {{"nfin", "3"}}, "asap7");  // B, D, G, S
        const std::string fin = must("netlist", sc("fin")).toString().toStdString();
        check(has(fin, "MN0 out in 0 0 nmos_lvt nfin=3 l=20n m=1") && has(fin, ".lib \"" + lib + "\" tt") && has(fin, ".osdi"),
              "an ASAP7 device netlists as the card's MOSFET (nfin, drawn l), its OSDI model and the tt section");
        const fs::path a5 = dir / "asap5", c5 = a5 / "models" / "hspice";
        fs::create_directories(c5);
        for (const char* c : {"tt", "ss", "ff", "fs"}) std::ofstream(c5 / ("asap5_" + std::string(c) + ".pm")) << "*\n";
        QJsonObject five = args;
        five["pdk"] = "asap5";
        five["root"] = QString::fromStdString(a5.string());
        check(has(error("pdk_install", five), "asap5_sf.pm"), "a FinFET PDK missing a corner's file is refused");
        std::ofstream(c5 / "asap5_sf.pm") << "*\n";
        check(must("pdk_install", five).toObject()["libraries"].toArray() == QJsonArray{"asap5"},
              "a second PDK in the workspace shares its analogLib");
    }

    // ── what would make a wrong netlist is an error ──
    auto refused = [&](const char* cell, std::function<void()> build, const std::string& why, const char* what) {
        schematic(cell);
        build();
        const std::string e = error("netlist", sc(cell));
        check(has(e, why), std::string(what) + " (" + e + ")");
    };
    refused("nocap", [&] { inst("nocap", "C1", "cap", 0, 0, {"a", "b"}); }, "no value for parameter c", "a parameter with no value");
    refused("localgnd", [&] { inst("localgnd", "R1", "res", 0, 0, {"gnd", "x"}); }, "would be SPICE's ground", "a local net named gnd");
    refused("cases", [&] { inst("cases", "R1", "res", 0, 0, {"a", "A"}); }, "ignores case", "nets SPICE would merge (a, A)");
    refused("short", [&] {
        inst("short", "R1", "res", 0, 0, {"a", "b"});
        must("label_add", with(sc("short"), {{"name", "c"}, {"x", 0}, {"y", 100}}));
    }, "does not check", "a schematic that does not check (a short)");
    refused("elements", [&] {
        inst("elements", "RX", "res", 0, 0, {"a", "b"});
        inst("elements", "rx", "res", 500, 0, {"c", "d"});
    }, "one element to SPICE", "two instances SPICE would merge (RX, rx)");
    refused("spaces", [&] { inst("spaces", "R1", "res", 0, 0, {"a", "b"}, {{"r", "1k .include x"}}); }, "holds spaces",
            "a parameter value with spaces (a second card in disguise)");
    schematic("loop");
    must("pin_add", with(sc("loop"), {{"name", "A"}, {"direction", "input"}, {"x", 0}, {"y", 0}}));
    must("symbol_generate", {{"library", "sims"}, {"cell", "loop"}});
    inst("loop", nullptr, "loop", 1000, 0, {"A"}, {}, "sims");
    refused("looptb", [&] { inst("looptb", nullptr, "loop", 0, 0, {"x"}, {}, "sims"); }, "contains itself", "a schematic that contains itself");
    must("pin_add", {{"library", "sims"}, {"cell", "rload"}, {"view", "symbol"}, {"name", "Q"}, {"direction", "input"}, {"x", 900}, {"y", 900}});
    check(has(error("netlist", sc("cfgtb", "config")), "differ"), "a symbol whose pins differ from its schematic's");

    check(has(error("simulate", with(sc("div"), {{"cards", QJsonArray{"R9 a b 1k"}}})), "one line starting with") &&
              has(error("simulate", with(sc("div"), {{"cards", QJsonArray{".op\n.include /etc/passwd"}}})), "one line") &&
              has(error("simulate", with(sc("div"), {{"cards", QJsonArray{".options reltol=1e-4"}}})), "no analysis"),
          "cards: an element, a second line, no analysis are refused");
    check(has(error("simulate", with(sc("invtb"), {{"cards", QJsonArray{".op"}}})), "the simulation failed"),
          "a failing simulation (no MOS models) is an error with its log");
    {
        const std::string e = error("simulate", with(sc("div"), {{"cards", QJsonArray{".dc VNOPE 0 1 0.5"}}}));
        check(has(e, "VNOPE") && has(e, "not found"), "a failed analysis is an error that quotes the simulator (" + e + ")");
        const std::string e2 = error("simulate", with(sc("invtb"), {{"cards", QJsonArray{".model nch nmos level=1", ".model pch pmos level=1", ".dc VVIN 0 1.8 0.1"}}}));
        check(has(e2, "VVIN") && has(e2, "not found"), "the same with models and a subcircuit (" + e2 + ")");
    }
    check(has(error("results_get", {{"run", QString::fromStdString(dir.string())}, {"plot", 0}}), "no run") &&
              has(error("results_get", {{"run", run["run"]}, {"plot", 7}}), "no plot 7"),
          "results_get refuses a directory outside the simulations, and a missing plot");
    cmd::Context none{ws};
    check(!r.call(none, "simulate", with(sc("div"), {{"cards", QJsonArray{".op"}}})).ok, "no simulator is an error");

    // ── Verilog-A: a block's behaviour as text, read, compiled and simulated beside its circuit ──
    {
        const auto refusal = [](const char* text) { try { sim::readVerilogA(text); return std::string(); } catch (const std::exception& e) { return std::string(e.what()); } };
        const sim::VerilogA old = sim::readVerilogA("// module no(x);\n`include \"disciplines.vams\"\nmodule amp(inp, inn, out); /* ports */ input inp, inn; output out;\n electrical inp, inn, out;\n parameter real gain = 1k from (0:inf); parameter integer n = 2;\nanalog V(out) <+ gain * V(inp, inn);\nendmodule"),
                             ansi = sim::readVerilogA("module r2(inout electrical a, b, input electrical c);\nparameter real r = 1;\nendmodule");
        check(old.module == "amp" && old.ports.size() == 3 && old.ports[1].name == "inn" && old.ports[1].direction == "input" && old.ports[2].direction == "output" && old.parameters == std::vector<std::string>{"gain", "n"} &&
                  ansi.ports.size() == 3 && ansi.ports[1].name == "b" && ansi.ports[1].direction == "inputOutput" && ansi.ports[2].direction == "input",
              "a module's name, ports with their directions, and parameters, in the old form and the new");
        check(has(refusal("analog V(a) <+ 1;"), "no module") && has(refusal("module m(a, b); input a; endmodule"), "port b") && has(refusal("module m(d); input [3:0] d; endmodule"), "bus"), "no module, a port with no direction, and a bus are said");
        const char* text = "`include \"disciplines.vams\"\nmodule lowpass(in, out);\n  input in; output out; electrical in, out;\n  parameter real tau = 1u from (0:inf);\n  electrical x;\n  analog begin\n    I(x) <+ V(x) - V(in) + tau * ddt(V(x));\n    V(out) <+ V(x);\n  end\nendmodule\n";
        must("cell_create", {{"library", "sims"}, {"cell", "lowpass"}});
        const QJsonObject lp{{"library", "sims"}, {"cell", "lowpass"}};
        if (sim::findOpenVaf().empty()) {
            const QJsonObject saved = must("veriloga_set", with(lp, {{"source", text}})).toObject();
            check(has(saved["errors"].toString().toStdString(), "OpenVAF") && must("veriloga_get", lp) == text, "without the compiler a text is saved, and says what is missing");
            std::printf("  [SKIP] no OpenVAF here (OPENVAF, the PATH or ~/eda/bin): nothing compiled\n");
        } else {
            const QJsonObject bad = must("veriloga_set", with(lp, {{"source", QString(text).replace("tau * ddt", "tao * ddt")}})).toObject();
            check(has(bad["errors"].toString().toStdString(), "'tao' was not found") && has(bad["errors"].toString().toStdString(), "line 7:"), "a wrong name comes back with its line: " + bad["errors"].toString().toStdString().substr(0, 90));
            const QJsonObject good = must("veriloga_set", with(lp, {{"source", text}})).toObject();
            check(good["errors"] == "" && good["ports"].toArray().size() == 2 && good["parameters"].toArray() == QJsonArray{"tau"}, "the right one compiles");
            must("symbol_generate", with(lp, {{"from", "veriloga"}}));
            // the same filter as an RC, both on one source: a step's answer
            must("cell_create", {{"library", "sims"}, {"cell", "vatb"}});
            must("view_create", with(sc("vatb"), {{"type", "schematic"}}));
            const auto put = [&](const char* master, const char* name, int x, const QJsonObject& params, const std::map<QString, QString>& nets, const char* lib = "sims") {
                must("instance_add", with(sc("vatb"), {{"master_library", lib}, {"master_cell", master}, {"name", name}, {"x", x}, {"y", 0}, {"params", params}}));
                for (const auto& p : must("view_get", {{"library", lib}, {"cell", master}, {"view", "symbol"}}).toObject()["pins"].toArray())
                    must("label_add", with(sc("vatb"), {{"name", nets.at(p.toObject()["name"].toString())}, {"x", x + p.toObject()["at"].toArray()[0].toInt()}, {"y", p.toObject()["at"].toArray()[1]}}));
            };
            put("lowpass", "F1", 0, {{"tau", "2u"}}, {{"in", "in"}, {"out", "va"}});
            put("lowpass", "F2", 2000, {}, {{"in", "in"}, {"out", "va1"}});
            must("cell_copy", {{"library", "prims"}, {"cell", "vdc"}, {"to", "vstep"}, {"to_library", "sims"}});
            must("cell_prop_set", {{"library", "sims"}, {"cell", "vstep"}, {"key", "spice"}, {"value", QJsonObject{{"prefix", "V"}, {"template", "[|PLUS] [|MINUS] pulse(0 1 1u 1n 1n 1 2)"}}}});
            put("vstep", "VS", -2000, {}, {{"PLUS", "in"}, {"MINUS", "gnd!"}});
            const std::string deck = must("netlist", sc("vatb")).toString().toStdString();
            check(has(deck, "NF1 in va lowpass_F1\n.model lowpass_F1 lowpass tau=2u") && has(deck, "NF2 in va1 lowpass_F2\n.model lowpass_F2 lowpass\n") && has(deck, ".osdi \""), "its instances are N elements, each on a model card with its parameters");
            const QJsonObject run = must("simulate", with(sc("vatb"), {{"cards", QJsonArray{".tran 20n 6u"}}})).toObject();
            const auto at = [&](const char* node, const char* t) { return must("wave_eval", {{"run", run["run"]}, {"expression", QString("value(VT(%1), %2)").arg(node, t)}}).toDouble(); };
            check(std::abs(at("va", "3u") - (1 - std::exp(-1.0))) < 3e-3 && std::abs(at("va1", "3u") - (1 - std::exp(-2.0))) < 3e-3, "one and two time constants after a step: " + std::to_string(at("va", "3u")) + ", " + std::to_string(at("va1", "3u")));
            must("instance_set_params", with(sc("vatb"), {{"instance", "F1"}, {"params", QJsonObject{{"q", "1"}}}}));
            check(has(error("netlist", sc("vatb")), "no parameter q"), "a parameter the module has not is refused");
        }
    }

    fs::remove_all(dir);
    std::printf("%s (%d failure%s)\n", g_fail ? "FAILED" : "OK", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
