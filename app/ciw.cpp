#include "app/ciw.h"

#include "app/library_manager.h"
#include "app/ade_explorer.h"
#include "app/explore.h"
#include "app/formal_view.h"
#include "app/implement.h"
#include "app/coverage_view.h"
#include "app/floorplan_view.h"
#include "app/palette.h"
#include "app/patterns_view.h"
#include "app/layout_viewer.h"
#include "app/rtl_stage.h"
#include "app/test_stage.h"
#include "app/ui_commands.h"
#include "app/netlist_view.h"
#include "app/verifier.h"
#include "app/view_editor.h"
#include "app/waveform_viewer.h"

#include <QApplication>
#include <QFileDialog>
#include <QJsonDocument>
#include <QLineEdit>
#include <QMenuBar>
#include <QPlainTextEdit>
#include <QVBoxLayout>

namespace app {

namespace {
QString compact(const QJsonValue& v) {
    const QByteArray a = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
    return QString::fromUtf8(a.mid(1, a.size() - 2));
}
}  // namespace

Ciw::Ciw(Session& session, QWidget* parent) : QMainWindow(parent), session_(session) {
    setWindowTitle("OpenVLSI — " + session.workspaceFile());
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    log_ = new QPlainTextEdit(central);
    log_->setReadOnly(true);
    log_->setFont(QFont("Menlo"));
    log_->setAccessibleName("Command log");
    input_ = new QLineEdit(central);
    input_->setPlaceholderText("command {json arguments}, e.g. cell_list {\"library\": \"analog\"}");
    layout->addWidget(log_);
    layout->addWidget(input_);
    setCentralWidget(central);
    connect(input_, &QLineEdit::returnPressed, this, [this] {
        if (runLine(input_->text())) input_->clear();
    });

    // every command any window runs, echoed with its outcome
    connect(&session_, &Session::called, this, [this](const QString& name, const QJsonObject& args, const cmd::Result& r, bool readOnly) {
        if (readOnly && (!typed_ || session_.depth() > 0)) return;  // a window's browsing is not echoed; its changes and anything typed are
        append(name.toHtmlEscaped() + " " + (args.isEmpty() ? QString() : compact(args).toHtmlEscaped()));
        append(r.ok ? "<span style='color:gray'>⇒ " + compact(r.value).toHtmlEscaped() + "</span>"
                    : "<span style='color:#c0392b'>✗ " + r.error.toHtmlEscaped() + "</span>");
    });

    session_.addCommand({"editor_open", "Opens a view's tool (the GUI's command): the schematic or symbol editor, the layout editor, ADE Explorer on a maestro view, "
                                        "the Verifier, the hierarchy editor on a config view, an extracted view's netlist, or a veriloga view's text; returns the view's type.",
                         cmd::object({{"library", cmd::param("string", "library name")}, {"cell", cmd::param("string", "cell name")},
                                      {"view", cmd::param("string", "view name")}}),
                         [this](cmd::Context& c, const QJsonObject& a) {
                             const QString lib = a["library"].toString(), cell = a["cell"].toString(), view = a["view"].toString();
                             const std::string type = c.workspace.library(lib.toStdString()).viewType(cell.toStdString(), view.toStdString());
                             if (type != "schematic" && type != "symbol" && type != "maestro" && type != "layout" && type != "verifier" && type != "config" && type != "extracted" && type != "veriloga")
                                 throw std::runtime_error("no tool for a " + type + " view yet (schematic, symbol, maestro, layout, verifier, config, extracted and veriloga)");
                             QPointer<QWidget>& e = editors_[lib + "/" + cell + "/" + view];
                             if (!e && type == "maestro") e = new AdeExplorer(session_, lib, cell, view, this);
                             else if (!e && type == "layout") e = new LayoutViewer(session_, lib, cell, view, this);
                             else if (!e && type == "verifier") e = new Verifier(session_, lib, cell, view, this);
                             else if (!e && (type == "config" || type == "extracted" || type == "veriloga")) e = new NetlistView(session_, lib, cell, view, this);
                             else if (!e) e = new ViewEditor(session_, lib, cell, view, this);
                             present(e);
                             return QJsonValue(QString::fromStdString(type));
                         },
                         true});

    const QJsonObject kRun = cmd::param("string", "a run directory (simulate's run, an ADE point's dir)");
    session_.addCommand({"waveform_open", "Opens the waveform viewer on a run (the GUI's command); returns the run's top schematic.",
                         cmd::object({{"run", kRun}}),
                         [this](cmd::Context& c, const QJsonObject& a) { return QJsonValue(openViewer(c, a["run"].toString())->design()); }, true});
    session_.addCommand({"waveform_add", "Plots a calculator expression's waveform in a run's viewer (opened if need be).",
                         cmd::object({{"run", kRun}, {"expression", cmd::param("string", "a waveform: VT(out), dB20(VF(out)), ...")}}),
                         [this](cmd::Context& c, const QJsonObject& a) {
                             QString error;
                             if (!openViewer(c, a["run"].toString())->add(a["expression"].toString(), &error)) throw std::runtime_error(error.toStdString());
                             return a["expression"];
                         },
                         true});
    session_.addCommand({"waveform_clear", "Removes every trace from a run's viewer.", cmd::object({{"run", kRun}}),
                         [this](cmd::Context& c, const QJsonObject& a) {
                             openViewer(c, a["run"].toString())->clear();
                             return QJsonValue(true);
                         },
                         true});
    session_.addCommand({"waveform_probe", "Plots a net of a schematic in the newest viewer showing a run of it (the schematic's Plot Net).",
                         cmd::object({{"library", cmd::param("string", "library name")}, {"cell", cmd::param("string", "cell name")},
                                      {"view", cmd::param("string", "the schematic view")}, {"net", cmd::param("string", "net name")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString design = a["library"].toString() + "/" + a["cell"].toString() + "/" + a["view"].toString();
                             for (auto it = viewers_.rbegin(); it != viewers_.rend(); ++it) {
                                 if (!*it || (*it)->design() != design) continue;
                                 const QString e = (*it)->defaultAccess() + "(" + a["net"].toString() + ")";
                                 QString error;
                                 if ((*it)->defaultAccess().isEmpty() || !(*it)->add(e, &error))
                                     throw std::runtime_error(error.isEmpty() ? "the run has no waveform analysis" : error.toStdString());
                                 present(*it);
                                 return QJsonValue(e);
                             }
                             throw std::runtime_error("no waveform viewer shows a run of " + design.toStdString() + "; open one (waveform_open)");
                         },
                         true});
    session_.addCommand({"editor_select_net", "Selects a net's wires and labels in a schematic's editor (opened if need be); returns how many.",
                         cmd::object({{"library", cmd::param("string", "library name")}, {"cell", cmd::param("string", "cell name")},
                                      {"view", cmd::param("string", "the schematic view")}, {"net", cmd::param("string", "net name")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const cmd::Result r = session_.call("editor_open", {{"library", a["library"]}, {"cell", a["cell"]}, {"view", a["view"]}});
                             ViewEditor* e = editor(a["library"].toString(), a["cell"].toString(), a["view"].toString());
                             if (!r.ok || !e || !e->isSchematic()) throw std::runtime_error(r.ok ? "not a schematic" : r.error.toStdString());
                             const int n = e->selectNet(a["net"].toString());
                             if (n == 0) throw std::runtime_error("no wire or label of net " + a["net"].toString().toStdString() + " in " +
                                                                  a["cell"].toString().toStdString());
                             return QJsonValue(n);
                         },
                         true});

    session_.addCommand({"editor_select_instance", "Selects an instance in a schematic's editor (opened if need be), its name matched in any case, as LVS reports devices; "
                                                   "returns its name.",
                         cmd::object({{"library", cmd::param("string", "library name")}, {"cell", cmd::param("string", "cell name")},
                                      {"view", cmd::param("string", "the schematic view")}, {"instance", cmd::param("string", "instance name")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const cmd::Result r = session_.call("editor_open", {{"library", a["library"]}, {"cell", a["cell"]}, {"view", a["view"]}});
                             ViewEditor* e = editor(a["library"].toString(), a["cell"].toString(), a["view"].toString());
                             if (!r.ok || !e || !e->isSchematic()) throw std::runtime_error(r.ok ? "not a schematic" : r.error.toStdString());
                             if (!e->selectInstance(a["instance"].toString()))
                                 throw std::runtime_error("no instance " + a["instance"].toString().toStdString() + " in " + a["cell"].toString().toStdString());
                             return QJsonValue(e->selection().begin()->second);
                         },
                         true});

    session_.addCommand({"flow_explore_view", "Opens an exploration as a tab: its points on a chart and in a table (the GUI's command).",
                         cmd::object({{"explore", cmd::param("string", "an exploration: <design>/explore.N")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString name = a["explore"].toString();
                             const cmd::Result known = session_.call("flow_explore_report", {{"explore", name}});
                             if (!known.ok) throw std::runtime_error(known.error.toStdString());
                             auto& view = exploreViews_[name];
                             if (!view) {
                                 view = new ExploreView(session_, name, this);
                                 connect(view, &ExploreView::openRunRequested, this, [this](const QString& run) { session_.call("flow_view", {{"run", run}}); });
                             }
                             view->refresh();
                             present(view);
                             return QJsonValue(true);
                         },
                         true});

    session_.addCommand({"dft_view", "Opens a pattern run as a tab: its coverage, how it grows, and the faults it does not show (the GUI's command).",
                         cmd::object({{"run", cmd::param("string", "a pattern run: <design>/run.N, as dft_list names it")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString run = a["run"].toString();
                             const cmd::Result known = session_.call("dft_result", {{"run", run}});
                             if (!known.ok) throw std::runtime_error(known.error.toStdString());
                             auto& view = patternsViews_[run];
                             if (!view) view = new PatternsView(session_, run, this);
                             view->refresh();
                             present(view);
                             return QJsonValue(view->verdict());
                         },
                         true});

    const QJsonObject kFloorRun = cmd::param("string", "an implementation run: <design>/run.N");
    session_.addCommand({"floorplan_view", "Opens a run's floorplan as a tab, to change and build again: macros to drag, the die to size (the GUI's command). Returns it, as flow_floorplan does.",
                         cmd::object({{"run", kFloorRun}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString run = a["run"].toString();
                             const cmd::Result known = session_.call("flow_floorplan", {{"run", run}});
                             if (!known.ok) throw std::runtime_error(known.error.toStdString());
                             auto& view = floorplanViews_[run];
                             if (!view) view = new FloorplanView(session_, run, this);
                             present(view);
                             return QJsonValue(view->plan());
                         },
                         true});
    session_.addCommand({"floorplan_view_change", "Moves or turns a macro in an open floorplan tab, sizes its die, or changes its power straps, as the mouse and the fields do; returns the floorplan as it stands and what keeps it from being built.",
                         cmd::object({{"run", kFloorRun}}, {{"instance", cmd::param("string", "a macro's instance")}, {"x_um", cmd::param("number", "its lower left corner")}, {"y_um", cmd::param("number", "its lower left corner")},
                                                            {"orient", cmd::param("string", "R0, R180, MX or MY")}, {"power_grid", cmd::param("object", "its power straps, as flow_run's power_grid")}, {"die_um", QJsonObject{{"type", "array"}, {"description", "width and height"}, {"items", QJsonObject{{"type", "number"}}}}}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const auto it = floorplanViews_.find(a["run"].toString());
                             if (it == floorplanViews_.end() || !it->second) throw std::runtime_error("no floorplan tab is open for " + a["run"].toString().toStdString() + " (floorplan_view)");
                             FloorplanView& v = *it->second;
                             if (const QJsonArray die = a["die_um"].toArray(); die.size() == 2) v.setDie(die[0].toDouble(), die[1].toDouble());
                             if (a.contains("power_grid")) v.setStraps(a["power_grid"].toObject());
                             if (a.contains("instance")) {
                                 QJsonObject now;
                                 for (const auto& m : v.plan()["macros"].toArray()) if (m.toObject()["instance"] == a["instance"]) now = m.toObject();
                                 if (now.isEmpty()) throw std::runtime_error("the floorplan has no macro " + a["instance"].toString().toStdString());
                                 v.move(a["instance"].toString(), a["x_um"].toDouble(now["x_um"].toDouble()), a["y_um"].toDouble(now["y_um"].toDouble()), a["orient"].toString());
                             }
                             QJsonObject out = v.plan();
                             out["problem"] = v.problem();
                             return QJsonValue(out);
                         },
                         true});

    // A design has one coverage tab, whichever of its tests is asked for
    const QJsonObject kRuns{{"type", "array"}, {"description", "test runs of one design that counted coverage, each <name>/run.N"}, {"items", QJsonObject{{"type", "string"}}}};
    const auto coverageOf = [this](const QJsonArray& runs) -> QPointer<CoverageView>& {
        const cmd::Result r = session_.call("test_coverage", {{"runs", runs}, {"limit", 0}});
        if (!r.ok) throw std::runtime_error(r.error.toStdString());
        QStringList files;
        for (const auto& f : r.value.toObject()["files"].toArray()) files << f.toString();
        return coverageViews_[files.join('\n')];
    };
    session_.addCommand({"coverage_view", "Opens what these tests exercise of their design's Verilog as a tab: how much by module, the source with how often each line ran, what never happened (the GUI's command). "
                                          "Returns its summary.",
                         cmd::object({{"runs", kRuns}}),
                         [this, coverageOf](cmd::Context&, const QJsonObject& a) {
                             auto& view = coverageOf(a["runs"].toArray());
                             QStringList runs;
                             for (const auto& r : a["runs"].toArray()) runs << r.toString();
                             if (view) view->setRuns(runs);
                             else view = new CoverageView(session_, runs, this);
                             present(view);
                             return QJsonValue(view->summary());
                         },
                         true});
    session_.addCommand({"coverage_view_show", "Shows a line of one of the design's files in an open coverage tab, as a click on what never happened does; returns the tab's file and line.",
                         cmd::object({{"runs", kRuns}, {"file", cmd::param("string", "one of the design's files")}, {"line", cmd::param("integer", "the line")}}),
                         [coverageOf](cmd::Context&, const QJsonObject& a) {
                             auto& view = coverageOf(a["runs"].toArray());
                             if (!view) throw std::runtime_error("no coverage tab is open for these tests (coverage_view)");
                             if (!view->showLine(a["file"].toString(), a["line"].toInt())) throw std::runtime_error("the design has no file " + a["file"].toString().toStdString());
                             return QJsonValue(QJsonObject{{"file", view->file()}, {"line", view->line()}});
                         },
                         true});

    session_.addCommand({"formal_view", "Opens a formal run as a tab: its properties and the waveform of what breaks them, or what differs (the GUI's command).",
                         cmd::object({{"run", cmd::param("string", "a formal run: <design>/properties.N or <design>/equivalence.N")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString run = a["run"].toString();
                             const cmd::Result known = session_.call("formal_result", {{"run", run}});
                             if (!known.ok) throw std::runtime_error(known.error.toStdString());
                             auto& view = formalViews_[run];
                             if (!view) view = new FormalView(session_, run, this);
                             view->refresh();
                             present(view);
                             return QJsonValue(view->verdict());
                         },
                         true});

    session_.addCommand({"flow_view", "Opens an implementation run as a tab (the GUI's command).", cmd::object({{"run", cmd::param("string", "a run: <design>/run.N")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString run = a["run"].toString();
                             const cmd::Result status = session_.call("flow_status", {{"run", run}});
                             if (!status.ok) throw std::runtime_error(status.error.toStdString());
                             auto& view = flowViews_[run];
                             if (!view) {
                                 view = new FlowRunView(session_, run, this);
                                 connect(view, &FlowRunView::stageRequested, this, [this](const QString& r, const QString& stage) {
                                     if (stage == "drc" || stage == "lvs" || stage == "synth") return;  // nothing laid out there
                                     if (stage == "finish") {
                                         session_.call("flow_open_layout", {{"run", r}});
                                         return;
                                     }
                                     const QJsonObject args{{"run", r}, {"stage", stage}};
                                     const cmd::Result layout = session_.call("flow_stage_layout", args);
                                     if (layout.ok) session_.call("editor_open", layout.value.toObject());
                                     else runLine("flow_stage_layout " + QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact)));
                                 });
                                 connect(view, &FlowRunView::patternsRequested, this, [this](const QString& r, const QString& faults) {
                                     const cmd::Result p = session_.call("dft_patterns", {{"run", r}, {"faults", faults}, {"wait", false}});
                                     if (p.ok) session_.call("dft_view", {{"run", p.value.toObject()["run"]}});
                                     else note(p.error, true);
                                 });
                                 connect(view, &FlowRunView::floorplanRequested, this, [this](const QString& r) {
                                     const cmd::Result f = session_.call("floorplan_view", {{"run", r}});
                                     if (!f.ok) note(f.error, true);
                                 });
                                 connect(view, &FlowRunView::ecoRequested, this, [this](const QString& r) { changeLayout(r, {}); });
                                 connect(view, &FlowRunView::equivalenceRequested, this, [this](const QString& r) {
                                     const cmd::Result e = session_.call("formal_equivalence", {{"flow_run", r}, {"wait", false}});
                                     if (e.ok) session_.call("formal_view", {{"run", e.value.toObject()["run"]}});
                                     else note(e.error, true);
                                 });
                                 connect(view, &FlowRunView::signoffRequested, this, [this](const QString& r, bool timing) {
                                     session_.call(timing ? "timing_view" : "power_view", {{"run", r}});
                                 });
                                 connect(view, &FlowRunView::showMarkersRequested, this, [this](const QString& r, const QString& check) {
                                     const cmd::Result layout = session_.call("flow_open_layout", {{"run", r}});
                                     if (!layout.ok) return;
                                     QJsonObject a = layout.value.toObject();
                                     a["flow_run"] = r;
                                     a["check"] = check;
                                     session_.call("layout_view_markers", a);
                                 });
                                 connect(view, &FlowRunView::openLayoutRequested, this, [this](const QString& r) {
                                     const cmd::Result opened = session_.call("flow_open_layout", {{"run", r}});
                                     if (!opened.ok) runLine("flow_open_layout {\"run\": \"" + r + "\"}");
                                 });
                             }
                             present(view);
                             return QJsonValue(run);
                         },
                         true});
    session_.addCommand({"test_view", "Opens a test's run as a tab, with its waveforms (the GUI's command).", cmd::object({{"run", cmd::param("string", "a test's run: <name>/run.N")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const QString run = a["run"].toString();
                             const cmd::Result status = session_.call("test_status", {{"run", run}});
                             if (!status.ok) throw std::runtime_error(status.error.toStdString());
                             auto& view = testViews_[run];
                             if (!view) {
                                 view = new TestRunView(session_, run, this);
                                 connect(view, &TestRunView::opened, this, [this](const QString& r) { session_.call("test_view", {{"run", r}}); });
                             }
                             present(view);
                             return QJsonValue(run);
                         },
                         true});
    session_.addCommand({"flow_open_layout", "Imports a run's GDS if need be and opens its layout (the GUI's command); returns the library, cell and view.",
                         cmd::object({{"run", cmd::param("string", "a run: <design>/run.N")}}),
                         [this](cmd::Context&, const QJsonObject& a) {
                             const cmd::Result imported = session_.call("flow_import_layout", {{"run", a["run"]}});
                             if (!imported.ok) throw std::runtime_error(imported.error.toStdString());
                             const QJsonObject o = imported.value.toObject();
                             const cmd::Result opened = session_.call("editor_open", {{"library", o["library"]}, {"cell", o["cell"]}, {"view", o["view"]}});
                             if (!opened.ok) throw std::runtime_error(opened.error.toStdString());
                             return QJsonValue(o);
                         }});

    // The layout viewer's state, for a script
    const QJsonObject kLib = cmd::param("string", "library name"), kCell = cmd::param("string", "cell name"), kView = cmd::param("string", "the layout view");
    auto openLayout = [this](const QJsonObject& a) {
        const cmd::Result r = session_.call("editor_open", {{"library", a["library"]}, {"cell", a["cell"]}, {"view", a["view"]}});
        LayoutViewer* v = r.ok ? this->layout(a["library"].toString(), a["cell"].toString(), a["view"].toString()) : nullptr;
        if (!v) throw std::runtime_error(r.ok ? "not a layout view" : r.error.toStdString());
        return v;
    };
    session_.addCommand({"layout_view_layer", "Shows or hides a layer in a layout's viewer (opened if need be).",
                         cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"layer", cmd::param("integer", "layer number")},
                                      {"datatype", cmd::param("integer", "datatype number")}, {"visible", cmd::param("boolean", "shown or not")}}),
                         [openLayout](cmd::Context&, const QJsonObject& a) {
                             if (!openLayout(a)->setLayerVisible(a["layer"].toInt(), a["datatype"].toInt(), a["visible"].toBool()))
                                 throw std::runtime_error("the design has no shapes on that layer");
                             return QJsonValue(a["visible"]);
                         },
                         true});
    session_.addCommand({"layout_view_levels", "Sets how deep a layout's viewer draws shapes: 0 is the top cell, its instances as boxes.",
                         cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"levels", cmd::param("integer", "hierarchy levels")}}),
                         [openLayout](cmd::Context&, const QJsonObject& a) {
                             openLayout(a)->setLevels(a["levels"].toInt());
                             return QJsonValue(a["levels"]);
                         },
                         true});
    session_.addCommand({"layout_view_window", "Shows a window of a layout in its viewer, in microns (opened if need be).",
                         cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"x0", cmd::param("number", "left, microns")}, {"y0", cmd::param("number", "bottom, microns")},
                                      {"x1", cmd::param("number", "right, microns")}, {"y1", cmd::param("number", "top, microns")}}),
                         [openLayout](cmd::Context&, const QJsonObject& a) {
                             if (a["x1"].toDouble() <= a["x0"].toDouble() || a["y1"].toDouble() <= a["y0"].toDouble()) throw std::runtime_error("the window is empty");
                             openLayout(a)->zoomToMicrons(a["x0"].toDouble(), a["y0"].toDouble(), a["x1"].toDouble(), a["y1"].toDouble());
                             return QJsonValue(true);
                         },
                         true});
    session_.addCommand({"layout_view_markers", "Shows what a check found in a layout's viewer (opened if need be): the run of verify_drc or verify_lvs, or flow_run for an "
                                                "implementation's, with check drc (default) or lvs. An LVS's markers name what differs. Returns how many landed.",
                         cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}}, {{"run", cmd::param("string", "a verification run")}, {"flow_run", cmd::param("string", "an implementation run")},
                                                                                         {"check", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"drc", "lvs"}}, {"description", "for flow_run: which check's (default drc)"}}}}),
                         [this, openLayout](cmd::Context&, const QJsonObject& a) {
                             QJsonObject which;
                             if (a.contains("run")) which["run"] = a["run"];
                             if (a.contains("flow_run")) which["flow_run"] = a["flow_run"];
                             if (a.contains("check")) which["check"] = a["check"];
                             const cmd::Result markers = session_.call("verify_markers", which);
                             if (!markers.ok) throw std::runtime_error(markers.error.toStdString());
                             return QJsonValue(openLayout(a)->setMarkers(markers.value.toObject()));
                         },
                         true});
    session_.addCommand({"layout_view_marker", "Shows one marker of a layout's viewer: zooms to it and marks it.",
                         cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"index", cmd::param("integer", "which, from 0")}}),
                         [openLayout](cmd::Context&, const QJsonObject& a) {
                             auto* viewer = openLayout(a);
                             const QRectF w = viewer->markerWindow(a["index"].toInt());
                             if (w.isEmpty()) throw std::runtime_error("no such marker");
                             viewer->showMarker(a["index"].toInt());
                             return QJsonValue(a["index"]);
                         },
                         true});
    session_.addCommand({"layout_view_select", "Selects the smallest visible shape at a point of a layout's viewer; returns its layer, master and size.",
                         cmd::object({{"library", kLib}, {"cell", kCell}, {"view", kView}, {"x", cmd::param("number", "x, database units")}, {"y", cmd::param("number", "y, database units")}}),
                         [openLayout](cmd::Context&, const QJsonObject& a) {
                             const QJsonObject s = openLayout(a)->selectAtDbu(a["x"].toDouble(), a["y"].toDouble());
                             if (s.isEmpty()) throw std::runtime_error("no visible shape there");
                             return QJsonValue(s);
                         },
                         true});

    QMenu* file = menuBar()->addMenu("&File");
    file->addAction("&Quit", QKeySequence::Quit, qApp, &QApplication::quit);
    QMenu* tools = menuBar()->addMenu("&Tools");
    tools->addAction("&Library Manager", QKeySequence("Ctrl+L"), this, [this] {
        libraryManager()->show();
        libraryManager()->raise();
    });
    bindActions(this, {{"Quit", "ui_quit"}, {"Library Manager", "ui_library_manager"}});
    resize(820, 420);
}

LibraryManager* Ciw::libraryManager() {
    if (!libraryManager_) libraryManager_ = new LibraryManager(session_, this);
    return libraryManager_;
}

void Ciw::append(const QString& html) { log_->appendHtml(html); }

void Ciw::present(QWidget* tool) {
    if (host_) {
        host_(tool);
        return;
    }
    tool->show();
    tool->raise();
}

void Ciw::note(const QString& text, bool bad) { append("<span style='color:" + QString(bad ? "#c0392b" : "#2e8b57") + "'>● " + text.toHtmlEscaped() + "</span>"); }

QString Ciw::logText() const { return log_->toPlainText(); }

ViewEditor* Ciw::editor(const QString& lib, const QString& cell, const QString& view) const {
    const auto it = editors_.find(lib + "/" + cell + "/" + view);
    return it == editors_.end() ? nullptr : qobject_cast<ViewEditor*>(it->second.data());
}

WaveformViewer* Ciw::openViewer(cmd::Context& c, const QString& run) {
    const QString dir = QString::fromStdString(cmd::runDirectory(c, run.toStdString()));
    WaveformViewer* v = viewer(dir);
    if (!v) {
        v = new WaveformViewer(session_, dir, this);
        viewers_.push_back(v);
    }
    present(v);
    return v;
}

WaveformViewer* Ciw::viewer(const QString& run) const {
    for (const auto& v : viewers_) if (v && v->run() == run) return v;
    return nullptr;
}

AdeExplorer* Ciw::explorer(const QString& lib, const QString& cell, const QString& view) const {
    const auto it = editors_.find(lib + "/" + cell + "/" + view);
    return it == editors_.end() ? nullptr : qobject_cast<AdeExplorer*>(it->second.data());
}

RtlEditor* Ciw::rtlEditor(const QString& file, const QString& design) {
    auto& view = rtlEditors_[file];
    if (!view) {
        view = new RtlEditor(session_, file, design, this);
        // From source to GDS: the design's record says how
        connect(view, &RtlEditor::implementRequested, this, [this](const QString& name) {
            const cmd::Result d = session_.call("rtl_design_get", {{"design", name}});
            if (!d.ok) return;
            const QJsonObject o = d.value.toObject();
            QJsonObject args{{"design", name}, {"verilog", o["verilog"]}, {"top", o["top"]}, {"platform", o["platform"]}, {"clock_period_ns", o["clock_period_ns"]}, {"clock_port", o["clock_port"]}, {"wait", false}};
            if (o.contains("core_utilization")) args["core_utilization"] = o["core_utilization"];
            const cmd::Result run = session_.call("flow_run", args);
            if (run.ok) session_.call("flow_view", {{"run", run.value.toObject()["run"]}});
            else runLine("flow_run " + QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact)));
        });
        connect(view, &RtlEditor::proveRequested, this, [this, view = view.data()](const QString& name) {
            const cmd::Result run = session_.call("formal_prove", {{"design", name}, {"wait", false}});
            if (run.ok) session_.call("formal_view", {{"run", run.value.toObject()["run"]}});
            else view->say(run.error);
        });
        connect(view, &RtlEditor::simulateRequested, this, [this](const QString& name) {
            const cmd::Result d = session_.call("rtl_design_get", {{"design", name}});
            if (!d.ok) return;
            const QJsonObject o = d.value.toObject();
            if (o["testbenches"].toArray().isEmpty()) return;
            const QString bench = o["testbenches"].toArray()[0].toString();
            const cmd::Result run = session_.call("test_run", {{"name", name + "_rtl"}, {"testbench", o["testbenches"]}, {"top", QFileInfo(bench).baseName()}, {"level", "rtl"}, {"verilog", o["verilog"]}, {"wait", false}});
            if (run.ok) session_.call("test_view", {{"run", run.value.toObject()["run"]}});
        });
    }
    present(view);
    return view;
}

void Ciw::changeLayout(const QString& run, const QJsonObject& change) {
    QJsonObject prefill = change;
    prefill["run"] = run, prefill["wait"] = false;  // in the background: its tab follows it
    CommandForm form(*session_.registry().find("flow_eco"), prefill, this);
    if (form.exec() != QDialog::Accepted) return;
    QJsonObject args;
    QString error;
    if (!form.arguments(&args, &error)) return note(error, true);
    const cmd::Result r = session_.call("flow_eco", args);
    if (r.ok) session_.call("flow_view", {{"run", r.value.toObject()["run"]}});
    else note(r.error, true);
}

SignoffView* Ciw::signoffView(const QString& run, SignoffView::Kind kind) {
    auto& view = signoffViews_[run + (kind == SignoffView::Kind::Timing ? "/timing" : "/power")];
    if (!view) {
        view = new SignoffView(session_, run, kind, this);
        connect(view, &SignoffView::changeRequested, this, &Ciw::changeLayout);
    }
    present(view);
    return view;
}

TestRunView* Ciw::testView(const QString& run) const {
    const auto it = testViews_.find(run);
    return it == testViews_.end() ? nullptr : it->second.data();
}

FlowRunView* Ciw::flowView(const QString& run) const {
    const auto it = flowViews_.find(run);
    return it == flowViews_.end() ? nullptr : it->second.data();
}

NetlistView* Ciw::netlistView(const QString& lib, const QString& cell, const QString& view) const {
    const auto it = editors_.find(lib + "/" + cell + "/" + view);
    return it == editors_.end() ? nullptr : qobject_cast<NetlistView*>(it->second.data());
}

Verifier* Ciw::verifier(const QString& lib, const QString& cell, const QString& view) const {
    const auto it = editors_.find(lib + "/" + cell + "/" + view);
    return it == editors_.end() ? nullptr : qobject_cast<Verifier*>(it->second.data());
}

LayoutViewer* Ciw::layout(const QString& lib, const QString& cell, const QString& view) const {
    const auto it = editors_.find(lib + "/" + cell + "/" + view);
    return it == editors_.end() ? nullptr : qobject_cast<LayoutViewer*>(it->second.data());
}

bool Ciw::runLine(const QString& line) {
    const QString t = line.trimmed();
    if (t.isEmpty()) return false;
    const int brace = t.indexOf('{');
    const QString name = (brace < 0 ? t : t.left(brace)).trimmed();
    QJsonObject args;
    if (brace >= 0) {
        QJsonParseError e;
        const QJsonDocument d = QJsonDocument::fromJson(t.mid(brace).toUtf8(), &e);
        if (e.error != QJsonParseError::NoError || !d.isObject()) {
            append("<span style='color:#c0392b'>✗ the arguments are not a JSON object: " + e.errorString().toHtmlEscaped() + "</span>");
            return false;
        }
        args = d.object();
    }
    typed_ = true;
    const bool ok = session_.call(name, args).ok;
    typed_ = false;
    return ok;
}

}  // namespace app
