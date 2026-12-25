#pragma once
// The command layer (docs/rebuild.md): every action of every tool is a command with a name, a description, a JSON
// schema for its parameters and a handler. The GUI, the scripting console and the MCP server all call through
// Registry::call, which validates the parameters (fail closed: an unknown key, a wrong type, a missing required one
// is an error), turns any exception into an error result, and logs every call so a session can be replayed.
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <map>
#include <vector>

namespace oadb { class Workspace; class Library; }
namespace sim { class Jobs; }

namespace flow { struct Platform; }

namespace cmd {

// What a command acts on: the session's workspace, the simulator it runs (TreeSPICE's treespice; "" when it has none,
// so simulate fails), and its background runs (made on first use; destroyed with it, stopping them)
struct Context {
    oadb::Workspace& workspace;
    std::string simulator;
    std::shared_ptr<sim::Jobs> jobs;
    const class Registry* registry = nullptr;  // set by Registry::call: the commands known to this one
};

struct Command {
    QString name;         // [a-z][a-z0-9_]* (MCP tool names allow no dots)
    QString description;  // one sentence: what it does and returns
    QJsonObject params;   // a JSON schema, {"type":"object", "properties":{...}, "required":[...]}
    std::function<QJsonValue(Context&, const QJsonObject&)> run;
    bool readOnly = false;  // reads the database only: no undo step, nothing for an editor to refresh
};

struct Result {
    bool ok = false;
    QJsonValue value;  // ok: the command's result
    QString error;     // !ok: why
};

class Registry {
public:
    void add(Command c);  // throws std::invalid_argument on a bad name, a duplicate or a malformed schema
    const Command* find(const QString& name) const;
    std::vector<const Command*> commands() const;  // sorted by name
    Result call(Context& ctx, const QString& name, const QJsonObject& args);
    const QJsonArray& log() const { return log_; }  // {"command", "args", "ok", "error"?} per call, in order

private:
    std::map<QString, Command> commands_;
    QJsonArray log_;
};

// value against the schema subset commands use: type (object, string, integer, number, boolean, array; absent: any),
// properties (no others allowed; none listed: a free-form map), required, enum, items. Returns "" or the first violation, with its path.
QString validate(const QJsonObject& schema, const QJsonValue& value, const QString& path = "params");

// Schema builders for commands: a typed, described property; an object schema whose `required` properties must be
// given and whose `optional` ones may be
QJsonObject param(const QString& type, const QString& description);
QJsonObject object(std::initializer_list<std::pair<const char*, QJsonObject>> required,
                   std::initializer_list<std::pair<const char*, QJsonObject>> optional = {});

void addCoreCommands(Registry& r);       // workspace, library, cell, view, property, undo/redo, export
void addSchematicCommands(Registry& r);  // cell properties, shapes, pins, instances, wires, labels, check, symbols
void addSimulationCommands(Registry& r);  // netlist, simulate, results_get
void addAdeCommands(Registry& r);         // ade_setup_get/set, ade_run, ade_stop, ade_history_list/get
void addPdkCommands(Registry& r);         // pdk_install
void addKitCommands(Registry& r);         // kit_list, kit_get, kit_check, kit_create, kit_set
// A GDS file into a library (layout_import_gds, flow_import_layout); lyp "" for none. Refused whole, or done in one undo step.
// keepExisting: a structure whose cell already has a layout is skipped (files of one set that share their via cells), not refused.
QJsonObject importGds(oadb::Library& l, const std::string& file, const std::string& lyp, bool keepExisting = false);
// A layout view and all it places to a GDS file (layout_export_gds, verify_*); returns the structures written.
// For LVS: abstracts, cells (below the top) written as their abstract cell property, their pins alone (its black boxes); withoutFill,
// no instance of a fill cell (layout_fill's, whose Activ and GatPoly fill IHP's deck would extract as transistors)
int exportGds(oadb::Workspace& ws, const std::string& lib, const std::string& cell, const std::string& view, const std::string& file,
              const std::set<std::string>& abstracts = {}, bool withoutFill = false);
// How many electrical rule violations an LVS report's two netlists have (verify_erc; cached beside the report)
int ercViolations(const std::string& lvsdb);
void addLayoutCommands(Registry& r);      // layout_import_gds, layout_export_gds, layout_layers, layout_info
void addVerifierCommands(Registry& r);    // verifier_setup_get/set, verifier_requirement_add/remove, verifier_map, verifier_check
void addLayoutEditCommands(Registry& r);  // layout_shape_add, ..., layout_pcell_mos, layout_generate, layout_connectivity
void addRtlCommands(Registry& r);         // rtl_design_set/get/list/remove, rtl_lint, rtl_read, rtl_write
void addSignoffCommands(Registry& r);     // timing_analyze, timing_report, power_analyze, power_report, power_map, flow_artifacts
void addVerifyCommands(Registry& r);      // verify_drc, verify_lvs, verify_status, verify_list, verify_markers
void addTestCommands(Registry& r);        // test_run, test_firmware, test_spice, test_shmoo, test_status, test_stop, test_list, test_signals, test_value
void addFlowCommands(Registry& r);        // flow_tools, flow_platforms, flow_run, flow_status, flow_stop, flow_list, flow_report
// The platform's Liberty at a corner with the variation of a routed netlist's cells in it (lib_variation), and those cells that have none; throws naming the ones not done
std::pair<std::string, QJsonArray> variedLibrary(Context& c, const flow::Platform& pdk, const std::string& corner, const std::string& netlist);
void addCharCommands(Registry& r);        // lib_characterize
void addFormalCommands(Registry& r);      // formal_equivalence, formal_prove, formal_result, formal_list
void addDftCommands(Registry& r);         // dft_patterns, dft_result, dft_list
void addJobCommands(Registry& r);         // jobs_list, job_log

// The ORFS platform of a library's attached process (layout_tech_set); throws when it has none or no decks
const flow::Platform& platformOf(const oadb::Library& l);

// A run directory a caller names (simulate's, an ADE point's): one under the workspace's simulation/ with results,
// else an error
std::string runDirectory(Context& c, const std::string& run);

}  // namespace cmd
