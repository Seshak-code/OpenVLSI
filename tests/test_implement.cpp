// test_implement: the Implement stage, offscreen, on run records written here: the pipeline follows a run's stages, a report's
// failures are shown with their reasons, a finished flow is not called clean. A real run is tools/m5_gate.py's.
#include "app/explore.h"
#include "app/formal_view.h"
#include "app/test_stage.h"
#include "app/floorplan_view.h"
#include "app/implement.h"
#include "app/palette.h"
#include "app/signoff.h"
#include "app/shell.h"
#include "flow/rtl_flow.h"

#include <QApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QSettings>
#include <QTableWidget>
#include <QTimer>
#include <QTreeWidget>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}

int main(int argc, char** argv) {
    QApplication qapp(argc, argv);
    QApplication::setOrganizationName("OpenVLSI-test");
    QSettings().clear();
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("implement" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    const auto writeRun = [&](const std::string& name, const QString& state, const QStringList& states) {
        const fs::path run = dir / "implementation" / "gcd" / name;
        fs::create_directories(run);
        static const char* names[] = {"synth", "floorplan", "place", "cts", "route", "finish", "drc", "lvs"};
        QJsonArray stages;
        for (int k = 0; k < 8; ++k) stages.append(QJsonObject{{"name", names[k]}, {"state", states[k]}});
        const QJsonObject rec{{"run", QString::fromStdString("gcd/" + name)}, {"design", "gcd"}, {"top", "gcd"}, {"platform", "ihp-sg13g2"}, {"verilog", QJsonArray{}},
                              {"clock_period_ns", 10.0}, {"clock_port", "clk"}, {"core_utilization", 40.0}, {"dir", QString::fromStdString(run.string())},
                              {"state", state}, {"stage", QJsonValue(QJsonValue::Null)}, {"stages", stages}, {"pid", (qint64)::getpid()}, {"started", 1.0}};
        std::ofstream(run / "run.json") << QJsonDocument(rec).toJson().toStdString();
        std::ofstream(run / "flow.log") << "line one\nthe end of the log\n";
        return run;
    };
    writeRun("run.1", "running", {"done", "done", "running", "pending", "pending", "pending", "pending", "pending"});
    const fs::path finished = writeRun("run.2", "done", {"done", "done", "done", "done", "done", "done", "done", "done"});

    // One stage with real metrics, in ORFS's own file: what a finished run leaves
    const fs::path logs = finished / "logs" / "ihp-sg13g2" / "gcd" / "base";
    fs::create_directories(logs);
    std::ofstream(logs / "1_synth.json") << R"({"synth__design__instance__count": 421, "synth__design__instance__area": 5947.6})";
    std::ofstream(logs / "6_report.json") << R"({"finish__design__instance__count": 500, "finish__design__instance__area": 6330.4,
        "finish__design__die__area": 24630, "finish__design__core__area": 14000, "finish__design__instance__utilization": 0.445, "finish__timing__setup__ws": -0.25,
        "finish__timing__setup__tns": -3.5, "finish__timing__hold__ws": 0.298, "finish__power__total": 0.000481, "finish__power__internal__total": 0.0002,
        "finish__power__switching__total": 0.0002, "finish__power__leakage__total": 0.00001})";

    {
        app::Theme::apply(qapp, app::Theme::Mode::Dark);
        app::Session session(QString::fromStdString((dir / "openvlsi.libs").string()));
        app::Shell shell(session);

        shell.showStage(shell.stageIndex("implement"));
        auto* panel = shell.implementPanel();
        check(panel != nullptr, "the rail has an Implement stage");
        panel->refresh();
        check(panel->runs()->topLevelItemCount() == 1 && panel->runs()->topLevelItem(0)->childCount() == 2, "the panel lists the design's runs");

        const cmd::Result opened = session.call("flow_view", {{"run", "gcd/run.2"}});
        check(opened.ok, "flow_view opens a run: " + opened.error.toStdString());
        check(shell.tabTitles().contains("gcd run.2"), "as a tab");
        auto* view = shell.ciw()->flowView("gcd/run.2");
        check(view && view->pipeline()->stateOf("route") == "done", "the pipeline shows its stages");
        check(view->logText().contains("the end of the log"), "the log tails");
        check(view->verdict() == "Finished, not clean", "a flow that finished with missing reports and a negative slack is not called clean: " + view->verdict().toStdString());
        check(view->reasons().contains("setup timing not met"), "and it says why");
        check(view->reasons().contains("no report") || view->reasons().contains("no GDS"), "a missing report is a reason, not a blank");

        int slackRow = -1, finishColumn = -1;
        for (int k = 0; k < view->metrics()->rowCount(); ++k)
            if (view->metrics()->verticalHeaderItem(k)->text().startsWith("Setup slack")) slackRow = k;
        for (int k = 0; k < view->metrics()->columnCount(); ++k)
            if (view->metrics()->horizontalHeaderItem(k)->text() == "Finish") finishColumn = k;
        check(slackRow >= 0 && finishColumn >= 0 && view->metrics()->item(slackRow, finishColumn) && view->metrics()->item(slackRow, finishColumn)->text() == "-0.250", "metrics read from ORFS's reports, by stage");
        check(view->metrics()->item(slackRow, finishColumn)->foreground().color() == app::Theme::current().fail, "and a negative slack is marked");

        check(session.call("flow_view", {{"run", "gcd/run.1"}}).ok, "a running one too");
        auto* live = shell.ciw()->flowView("gcd/run.1");
        check(live->pipeline()->stateOf("place") == "running" && live->verdict().startsWith("Running"), "it says it is running");
        check(live->findChild<QPushButton*>() != nullptr, "with its buttons");

        check(session.call("flow_view", {{"run", "gcd/run.2"}}).ok && shell.tabTitles().count("gcd run.2") == 1, "opening one again shows the same tab");
        check(!session.call("flow_view", {{"run", "gcd/run.9"}}).ok, "a missing run is refused");
        check(!session.call("flow_view", {{"run", "../../etc"}}).ok, "a path is not a run");
        const cmd::Result noGds = session.call("flow_import_layout", {{"run", "gcd/run.2"}});
        check(!noGds.ok && noGds.error.contains("GDS"), "importing a run with no GDS says so");
        check(session.call("ui_theme", {{"mode", "light"}}).ok, "the stage follows the theme");

        // An exploration of four finished runs and one that failed: a passes and is fastest, b passes and is smallest, c passes and is worse than a in
        // everything, d is the fastest of all but misses its timing
        const auto writePoint = [&](const std::string& name, double slack, double area, double power) {
            const fs::path run = writeRun(name, "done", {"done", "done", "done", "done", "done", "done", "done", "done"}), tail = fs::path("ihp-sg13g2") / "gcd" / "base";
            for (const char* d : {"logs", "reports", "results"}) fs::create_directories(run / d / tail);
            std::ofstream(run / "logs" / tail / "6_report.json") << QJsonDocument(QJsonObject{{"finish__design__instance__count", 500}, {"finish__design__instance__area", area}, {"finish__design__die__area", 2 * area},
                {"finish__design__core__area", 14000}, {"finish__design__instance__utilization", 0.4}, {"finish__timing__setup__ws", slack}, {"finish__timing__setup__tns", std::min(0.0, slack)},
                {"finish__timing__hold__ws", 0.1}, {"finish__power__total", power}, {"finish__power__internal__total", power}, {"finish__power__switching__total", 0.0}, {"finish__power__leakage__total", 0.0}}).toJson().toStdString();
            std::ofstream(run / "reports" / tail / "6_drc.lyrdb") << "<report-database><categories></categories><items></items></report-database>";
            std::ofstream(run / "results" / tail / "6_lvs.lvsdb") << "J(\n)\nZ(\n X(top TOP 1\n  Z(\n   N(1 2 1)\n   D(1 1 1)\n  )\n )\n)\n";
        };
        writePoint("run.3", 6.0, 7000, 0.0004);   // a: 4 ns, 7000 um2, 4 pJ
        writePoint("run.4", 5.0, 6000, 0.0003);   // b: 5 ns, 6000 um2, 3 pJ
        writePoint("run.5", 4.0, 7500, 0.0005);   // c
        writePoint("run.6", -0.5, 5000, 0.0002);  // d
        const fs::path explore = dir / "implementation" / "gcd" / "explore.1";
        fs::create_directories(explore);
        QJsonArray points;
        for (int k = 3; k <= 6; ++k) points.append(QJsonObject{{"values", QJsonObject{{"PLACE_DENSITY", k / 10.0}}}, {"run", "gcd/run." + QString::number(k)}, {"state", "done"}});
        points.append(QJsonObject{{"values", QJsonObject{{"PLACE_DENSITY", 0.7}}}, {"state", "failed"}, {"error", "no such platform"}});
        std::ofstream(explore / "run.json") << QJsonDocument(QJsonObject{{"run", "gcd/explore.1"}, {"kind", "explore"}, {"design", "gcd"}, {"platform", "ihp-sg13g2"}, {"sweep", QJsonObject{{"PLACE_DENSITY", QJsonArray{0.3, 0.4, 0.5, 0.6, 0.7}}}},
            {"points", points}, {"state", "done"}, {"pid", (qint64)::getpid()}, {"started", 1.0}, {"finished", 2.0}}).toJson().toStdString();
        const cmd::Result compared = session.call("flow_explore_report", {{"explore", "gcd/explore.1"}});
        const QJsonObject rep = compared.value.toObject();
        const auto point = [&](int k) { return rep["points"].toArray().at(k).toObject(); };
        check(compared.ok && point(0)["passes"].toBool() && point(1)["passes"].toBool() && point(2)["passes"].toBool() && !point(3)["passes"].toBool() && !point(4)["passes"].toBool(),
              "flow_explore_report: a missed slack or a failed run does not pass: " + compared.error.toStdString());
        check(std::abs(point(0)["fmax_mhz"].toDouble() - 250) < 1e-6 && std::abs(point(1)["energy_pj"].toDouble() - 3) < 1e-9, "the top frequency is the clock's less its slack, the energy the power over a cycle");
        check(rep["best"].toObject() == QJsonObject{{"fastest", "gcd/run.3"}, {"smallest", "gcd/run.4"}, {"least_energy", "gcd/run.4"}}, "the best are of those that pass");
        check(point(0)["front"].toBool() && point(1)["front"].toBool() && !point(2)["front"].toBool() && !point(3).contains("front"), "one beaten in everything is not on the front");
        panel->refresh();
        check(panel->runs()->topLevelItem(0)->childCount() == 7, "the panel lists the exploration with the runs");
        check(session.call("flow_explore_view", {{"explore", "gcd/explore.1"}}).ok && shell.tabTitles().contains("gcd explore.1"), "it opens as a tab");
        auto* compare = shell.findChild<app::ExploreView*>();
        check(compare && compare->table()->rowCount() == 5 && compare->table()->item(0, 1)->text() == "passes, fastest" && compare->table()->item(3, 1)->text() == "misses timing" && compare->table()->item(4, 1)->text() == "failed",
              "with how each point came out");
        check(compare && compare->verdict() == "5 of 5 runs finished, 3 pass", "and its count: " + (compare ? compare->verdict().toStdString() : ""));
        if (compare) compare->table()->setCurrentCell(1, 0);
        for (auto* b : compare->findChildren<QPushButton*>())
            if (b->text() == "Open Run") b->click();
        check(shell.tabTitles().contains("gcd run.4"), "Open Run opens the chosen point's run");
        for (const char* bad : {"gcd/explore.9", "../explore.1", "gcd/run.3"}) check(!session.call("flow_explore_view", {{"explore", bad}}).ok, std::string(bad) + " is no exploration");

        // A formal run: the failing property chosen at once, with its waveform, and its line in the source
        const fs::path formal = dir / "formal" / "gcd" / "properties.1", other = dir / "formal" / "gcd" / "equivalence.1";
        fs::create_directories(formal);
        fs::create_directories(other);
        std::ofstream(dir / "gcd.v") << "module gcd (input clk);\n\nendmodule\n";
        std::ofstream(formal / "p2.vcd") << "$timescale 1ns $end\n$scope module gcd $end\n$var wire 1 a clk $end\n$var wire 2 b count [1:0] $end\n$var wire 1 c bad_EN $end\n$upscope $end\n$enddefinitions $end\n#0\n0a\nb00 b\n1c\n#10\nb01 b\n#20\n";
        const QString source = QString::fromStdString((dir / "gcd.v").string()) + ":2.1-2.9";
        std::ofstream(formal / "run.json") << QJsonDocument(QJsonObject{{"run", "gcd/properties.1"}, {"kind", "properties"}, {"design", "gcd"}, {"state", "done"}, {"passed", false}, {"properties", QJsonArray{
            QJsonObject{{"name", "good"}, {"kind", "assert"}, {"state", "proven"}, {"source", source}}, QJsonObject{{"name", "bad"}, {"kind", "assert"}, {"state", "fails"}, {"cycles", 2}, {"source", source}, {"vcd", QString::fromStdString((formal / "p2.vcd").string())}}}}}).toJson().toStdString();
        std::ofstream(other / "run.json") << QJsonDocument(QJsonObject{{"run", "gcd/equivalence.1"}, {"kind", "equivalence"}, {"design", "gcd"}, {"state", "done"}, {"equivalent", false}, {"points", 9}, {"registers_matched", 4},
            {"differ_count", 1}, {"undecided_count", 0}, {"differ", QJsonArray{"count[1].d"}}, {"undecided", QJsonArray{}}}).toJson().toStdString();
        check(session.call("formal_view", {{"run", "gcd/properties.1"}}).value == "1 of 2 hold" && shell.tabTitles().contains("gcd properties.1"), "formal_view opens a run as a tab with its verdict");
        auto* proofs = shell.findChild<app::FormalView*>();
        check(proofs && proofs->table()->currentRow() == 1 && proofs->waves()->shown() == QStringList{"gcd.clk", "gcd.count"}, "the property that fails is chosen, its waveform shown without the prover's own signals: " + (proofs ? proofs->waves()->shown().join(" ").toStdString() : ""));
        if (proofs)
            for (auto* b : proofs->findChildren<QPushButton*>())
                if (b->text() == "Show Source") b->click();
        check(session.call("rtl_view_state", {{"file", QString::fromStdString((dir / "gcd.v").string())}}).value.toObject()["line"] == 2, "Show Source opens the source at its line");
        check(session.call("formal_view", {{"run", "gcd/equivalence.1"}}).value.toString().startsWith("Not equivalent: 1 point differs") && !session.call("formal_view", {{"run", "gcd/equivalence.7"}}).ok, "an equivalence that fails says how many points differ; a missing run is refused");

        // A floorplan, made here by OpenROAD: a memory and an inverter on a die of 1000 by 400
        const auto tools = acutesim::compute::orchestration::RtlFlowTools::detect();
        const fs::path pdk = fs::path(tools.flowDir) / "platforms" / "ihp-sg13g2" / "lef", odb = finished / "results" / "ihp-sg13g2" / "gcd" / "base" / "2_floorplan.odb";
        if (tools.openroad.empty() || !fs::exists(pdk / "RM_IHPSG13_1P_64x64_c2_bm_bist.lef")) std::printf("  SKIP: no OpenROAD, or no memory of the platform's\n");
        else {
            fs::create_directories(odb.parent_path());
            std::ofstream(dir / "fp.v") << "module fp();\n  RM_IHPSG13_1P_64x64_c2_bm_bist ram ();\n  sg13g2_inv_1 i0 ();\nendmodule\n";
            std::ofstream(dir / "fp.tcl") << "read_lef " << (pdk / "sg13g2_tech.lef").string() << "\nread_lef " << (pdk / "sg13g2_stdcell.lef").string() << "\nread_lef " << (pdk / "RM_IHPSG13_1P_64x64_c2_bm_bist.lef").string() << "\nread_verilog " << (dir / "fp.v").string()
                                          << "\nlink_design fp\ninitialize_floorplan -die_area {0 0 1000 400} -core_area {20 20 980 380} -site CoreSite\nplace_macro -macro_name ram -location {50 60} -orientation R0 -exact\nwrite_db " << odb.string() << "\n";
            const int made = std::system((tools.openroad + " -no_init -no_splash -exit " + (dir / "fp.tcl").string() + " > " + (dir / "fp.log").string() + " 2>&1").c_str());
            const QJsonObject plan = session.call("flow_floorplan", {{"run", "gcd/run.2"}}).value.toObject();
            const QJsonObject ram = plan["macros"].toArray().at(0).toObject();
            check(made == 0 && plan["die_um"] == QJsonArray{0.0, 0.0, 1000.0, 400.0} && ram["instance"] == "ram" && ram["x_um"] == 50.0 && ram["y_um"] == 60.0 && ram["pins"].toArray().size() == 343 && plan["cell_area_um2"].toDouble() > 5,
                  "flow_floorplan reads the die, the memory where it stands, and its 343 pins");
            check(session.call("floorplan_view", {{"run", "gcd/run.2"}}).ok && shell.tabTitles().contains("gcd run.2 floorplan"), "it opens as a tab");
            auto* floor = shell.findChild<app::FloorplanView*>();
            shell.resize(1400, 900);
            shell.show();
            QApplication::processEvents();
            // dragged by its middle, 60 pixels up
            app::FloorplanCanvas* canvas = floor->canvas();
            const QRectF before = canvas->macroRect(0);
            const QPointF from = before.center(), to = from - QPointF(0, 60);
            const auto mouse = [&](QEvent::Type type, const QPointF& at, Qt::MouseButton button, Qt::MouseButtons held) {
                QMouseEvent e(type, at, canvas->mapToGlobal(at), button, held, Qt::NoModifier);
                QApplication::sendEvent(canvas, &e);
            };
            mouse(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
            mouse(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
            mouse(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
            const double x = floor->plan()["macros"].toArray()[0].toObject()["x_um"].toDouble(), y = floor->plan()["macros"].toArray()[0].toObject()["y_um"].toDouble();
            check(x == 50 && y > 70 && std::abs(canvas->macroRect(0).center().y() - to.y()) < 1 && floor->problem().isEmpty(), "dragging it 60 pixels up moves it there, to y " + std::to_string(y));
            QKeyEvent turn(QEvent::KeyPress, Qt::Key_R, Qt::NoModifier), right(QEvent::KeyPress, Qt::Key_Right, Qt::ShiftModifier);
            QApplication::sendEvent(canvas, &turn);
            QApplication::sendEvent(canvas, &right);
            const QJsonObject now = floor->plan()["macros"].toArray()[0].toObject();
            check(now["orient"] == "MY" && now["x_um"] == 60.0, "R turns it, Shift and an arrow move it by ten");
            const QJsonObject off = session.call("floorplan_view_change", {{"run", "gcd/run.2"}, {"instance", "ram"}, {"x_um", 300}}).value.toObject();
            check(off["problem"].toString().contains("outside the core") && !floor->buildButton()->isEnabled() && session.call("floorplan_view_change", {{"run", "gcd/run.2"}, {"die_um", QJsonArray{1200, 400}}}).value.toObject()["problem"] == "" && floor->buildButton()->isEnabled(),
                  "past the core it cannot be built, and in a wider die it can");
            QJsonObject grid;
            check(app::strapsFrom("TopMetal1=5/38 TopMetal2=4.4/37.8", &grid) && grid["TopMetal2"].toObject()["pitch_um"] == 37.8 && app::strapsText(grid) == "TopMetal1=5/38 TopMetal2=4.4/37.8" && !app::strapsFrom("TopMetal1=5", &grid) &&
                      session.call("floorplan_view_change", {{"run", "gcd/run.2"}, {"power_grid", grid}}).value.toObject()["power_grid"] == grid && floor->findChild<QLineEdit*>()->text() == app::strapsText(grid),
                  "power straps as one types them, and in the tab");
            check(!session.call("floorplan_view_change", {{"run", "gcd/run.2"}, {"instance", "rom"}}).ok && !session.call("flow_floorplan", {{"run", "gcd/run.1"}}).ok, "a macro that is not there, or a run with no floorplan, is refused");
        }

        // Changing the finished layout from its timing: a right click on a path's cell offers the sizes it could be, and opens flow_eco's form filled in
        fs::create_directories(finished / "signoff");
        const QJsonObject path{{"slack_ns", 0.5}, {"corner", "typ"}, {"mode", ""}, {"startpoint", "a"}, {"endpoint", "b"}, {"steps", QJsonArray{
            QJsonObject{{"instance", "_42_"}, {"cell", "sg13g2_nand2_1"}, {"pin", "_42_/Y"}, {"net", "n7"}, {"x_um", 1.0}, {"y_um", 2.0}, {"arrival_ns", 0.1}, {"slew_ns", 0.05}}}}};
        fs::create_directories(finished / "results" / "ihp-sg13g2" / "gcd" / "base");
        for (const char* f : {"6_final.odb", "6_final.sdc", "6_final.spef"}) std::ofstream(finished / "results" / "ihp-sg13g2" / "gcd" / "base" / f) << "x";
        std::ofstream(finished / "signoff" / "timing.json") << QJsonDocument(QJsonObject{{"state", "done"}, {"analysis", QJsonObject{}}, {"corners", QJsonArray{}}, {"clocks", QJsonArray{}}, {"wns_ns", 0.0}, {"tns_ns", 0.0},
            {"setup", QJsonArray{path}}, {"hold", QJsonArray{}}}).toJson().toStdString();
        const cmd::Result sizes = session.call("flow_cell_alternatives", {{"run", "gcd/run.2"}, {"cell", "sg13g2_nand2_1"}});
        if (!sizes.ok) std::printf("  SKIP: no platform files: %s\n", sizes.error.toStdString().c_str());
        else {
            check(sizes.value.toObject()["alternatives"].toArray().size() == 1 && !session.call("flow_cell_alternatives", {{"run", "gcd/run.2"}, {"cell", "nand"}}).ok, "a NAND2 comes in one other size; a cell the library lacks is refused");
            check(session.call("timing_view", {{"run", "gcd/run.2"}}).ok, "the timing tab");
            shell.resize(1400, 900);
            shell.show();  // rows have places only once it has a size
            QApplication::processEvents();
            auto* timing = shell.findChild<app::SignoffView*>();
            QStringList offered;
            QString swap, buffer;
            // the menu and the form each hold the event loop until answered
            QTimer answer;
            int turn = 0;
            QObject::connect(&answer, &QTimer::timeout, [&] {
                if (auto* form = qobject_cast<app::CommandForm*>(QApplication::activeModalWidget())) {
                    const auto text = [&](const char* name) { auto* f = qobject_cast<QLineEdit*>(form->field(name)); return f ? f->text() : QString("?"); };
                    (turn == 1 ? swap : buffer) = text("run") + " " + text(turn == 1 ? "swap" : "buffer");
                    form->reject();
                } else if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget()); menu && !menu->property("answered").toBool()) {
                    menu->setProperty("answered", true);
                    auto* sizesMenu = menu->actions().value(0)->menu();
                    if (offered.isEmpty()) for (auto* a : sizesMenu->actions()) offered << a->text();
                    QAction* chosen = turn++ ? menu->actions().value(1) : sizesMenu->actions().value(0);
                    QTimer::singleShot(0, menu, [chosen, menu] { chosen->trigger(); menu->close(); });  // not from in here: the form it opens needs this timer
                }
            });
            answer.start(20);
            for (int k = 0; k < 2; ++k) emit timing->detail()->customContextMenuRequested(timing->detail()->visualItemRect(timing->detail()->item(0, 0)).center());
            answer.stop();
            check(offered == QStringList{"sg13g2_nand2_2   10.8864 µm²"} && swap.startsWith("gcd/run.2 ") && swap.contains("\"_42_\"") && swap.contains("\"sg13g2_nand2_2\"") && buffer.contains("\"n7\""),
                  "a right click on a path's cell (" + session.call("timing_report", {{"run", "gcd/run.2"}}).error.toStdString() + "): " + offered.join(", ").toStdString() + "; the form then holds " + swap.toStdString() + " and " + buffer.toStdString());
        }
    }
    QSettings().clear();
    fs::remove_all(dir);
    std::printf(g_fail ? "FAILED (%d)\n" : "OK\n", g_fail);
    return g_fail ? 1 : 0;
}
