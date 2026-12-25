#include "app/verify_stage.h"

#include "app/icons.h"
#include "app/theme.h"

#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <tuple>

#include <map>

namespace app {

VerifyPanel::VerifyPanel(Session& session, Actions actions, QWidget* parent) : QWidget(parent), session_(session), actions_(std::move(actions)) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* row = new QHBoxLayout();
    row->setSpacing(0);
    auto* drc = new QPushButton("Run DRC…", this);
    auto* lvs = new QPushButton("Run LVS…", this);
    connect(drc, &QPushButton::clicked, this, [this] { if (actions_.form) actions_.form("verify_drc"); });
    connect(lvs, &QPushButton::clicked, this, [this] { if (actions_.form) actions_.form("verify_lvs"); });
    drc->setProperty("api", "verify_drc");
    lvs->setProperty("api", "verify_lvs");
    auto* extract = new QPushButton("Extract", this);
    extract->setToolTip("The selected LVS run's layout as an extracted view of its cell: its transistors as drawn, and its wiring's capacitance, or its resistance too, and the coupling between nets");
    extract->setProperty("api", "verify_extract");
    auto* how = new QMenu(extract);
    for (const auto& [text, resistance, coupling] : {std::tuple{"Capacitance", false, false}, {"Capacitance and Resistance", true, false}, {"Capacitance, Resistance and Coupling", true, true}}) {
        QAction* act = how->addAction(text, this, [this, resistance = resistance, coupling = coupling] {
            const QString run = tree_->currentItem() ? tree_->currentItem()->data(0, Qt::UserRole).toString() : QString();
            if (run.isEmpty()) details_->setText("Select an LVS run that matched, then Extract.");
            else this->extract(run, resistance, coupling);
        });
        act->setProperty("api", "verify_extract");
    }
    extract->setMenu(how);
    row->addWidget(drc);
    row->addWidget(lvs);
    row->addWidget(extract);
    layout->addLayout(row);
    auto* formal = new QHBoxLayout();
    formal->setSpacing(0);
    auto* prove = new QPushButton("Prove Properties…", this);
    prove->setToolTip("The assert statements in a design's RTL, proven for every input or broken with a waveform");
    prove->setProperty("api", "formal_prove");
    auto* equal = new QPushButton("Check Equivalence…", this);
    equal->setToolTip("A netlist against its RTL, for every input");
    equal->setProperty("api", "formal_equivalence");
    connect(prove, &QPushButton::clicked, this, [this] { if (actions_.form) actions_.form("formal_prove"); });
    connect(equal, &QPushButton::clicked, this, [this] { if (actions_.form) actions_.form("formal_equivalence"); });
    formal->addWidget(prove);
    formal->addWidget(equal);
    layout->addLayout(formal);
    tree_ = new QTreeWidget(this);
    tree_->setHeaderHidden(true);
    tree_->setAccessibleName("Verification runs");
    layout->addWidget(tree_, 1);
    details_ = new QLabel(this);
    details_->setWordWrap(true);
    details_->setContentsMargins(8, 6, 8, 6);
    details_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(details_);
    const auto activated = [this](QTreeWidgetItem* i) {
        const QString run = i->data(0, Qt::UserRole).toString();
        if (!run.isEmpty()) open(run);
    };
    connect(tree_, &QTreeWidget::itemActivated, this, activated);
    connect(tree_, &QTreeWidget::itemDoubleClicked, this, activated);
    poll_ = new QTimer(this);
    poll_->setInterval(2000);
    connect(poll_, &QTimer::timeout, this, [this] { if (isVisible()) refresh(); });
    poll_->start();
    refresh();
}

QString VerifyPanel::details() const { return details_->text(); }

void VerifyPanel::refresh() {
    const cmd::Result r = session_.call("verify_list");
    if (!r.ok) return;
    const QString keep = tree_->currentItem() ? tree_->currentItem()->data(0, Qt::UserRole).toString() : QString();
    const Theme& t = Theme::current();
    std::map<QString, QTreeWidgetItem*> groups;
    tree_->clear();
    for (const auto& v : r.value.toArray()) {
        const QJsonObject o = v.toObject();
        const QString run = o["run"].toString();
        const QString group = o.contains("cell") ? o["library"].toString() + " " + o["cell"].toString() : run.section('/', 0, 0);
        auto [it, fresh] = groups.try_emplace(group, nullptr);
        if (fresh) {
            it->second = new QTreeWidgetItem(tree_, {group});
            it->second->setExpanded(true);
        }
        const QString state = o["state"].toString();
        QString result;
        QColor colour = t.fail;
        if (state == "running") {
            result = "running";
            colour = t.via;
        } else if (o.contains("error")) {
            result = "did not finish";
        } else if (o["clean"].toBool()) {
            result = o["kind"] == "lvs" ? "matched" : "clean";
            colour = t.pass;
        } else {
            result = o["kind"] == "lvs" ? "does not match" : QString::number(o["violations"].toInt()) + " violations";
        }
        if (o["erc_violations"].toInt() > 0 || o.contains("erc_error")) {  // an LVS checks the electrical rules too
            result += o.contains("erc_error") ? QString(", ERC did not run") : QString(", %1 ERC").arg(o["erc_violations"].toInt());
            if (colour == t.pass) colour = t.warn;
        }
        auto* item = new QTreeWidgetItem(it->second, {run.section('/', 1) + "  " + result});
        item->setData(0, Qt::UserRole, run);
        item->setForeground(0, colour);
        if (run == keep) tree_->setCurrentItem(item);
    }
    for (const auto& v : session_.call("formal_list").value.toArray()) {
        const QJsonObject o = v.toObject();
        const QString run = o["run"].toString(), group = o["design"].toString() + " RTL", state = o["state"].toString();
        auto [it, fresh] = groups.try_emplace(group, nullptr);
        if (fresh) {
            it->second = new QTreeWidgetItem(tree_, {group});
            it->second->setExpanded(true);
        }
        const bool good = o["equivalent"].toBool() || o["passed"].toBool();
        const QString result = state != "done" ? state : o["kind"] == "equivalence" ? (good ? "equivalent" : "not proven equivalent") : good ? "all hold" : "not all hold";
        auto* item = new QTreeWidgetItem(it->second, {run.section('/', 1) + "  " + result});
        item->setData(0, Qt::UserRole, run);
        item->setForeground(0, state == "running" ? t.via : good ? t.pass : t.fail);
        if (run == keep) tree_->setCurrentItem(item);
    }
}

bool VerifyPanel::extract(const QString& run, bool resistance, bool coupling) {
    const cmd::Result r = session_.call("verify_extract", {{"run", run}, {"resistance", resistance}, {"coupling", coupling}});
    if (!r.ok) {
        details_->setText(r.error);
        return false;
    }
    const QJsonObject o = r.value.toObject();
    QStringList nets;
    for (const auto& n : o["nets"].toArray()) nets << QString("%1 %2 fF").arg(n.toObject()["name"].toString()).arg(n.toObject()["c_ff"].toDouble(), 0, 'f', 3);
    details_->setText(QString("Extracted to %1/%2/%3: %4 transistors as drawn, %5 fF of wiring on %6, to ground%9, and %8.\n%7.\n"
                              "To simulate it, put %3 first in a config view's viewList.")
                          .arg(o["library"].toString(), o["cell"].toString(), o["view"].toString()).arg(o["devices"].toInt()).arg(o["total_ff"].toDouble(), 0, 'f', 3)
                          .arg(QJsonDocument(o["metals"].toArray()).toVariant().toStringList().join(", "), nets.join(", "), resistance ? QString("%1 resistors along the wires").arg(o["resistors"].toInt()) : QString("no wire resistance"))
                          .arg(coupling ? QString(" (and %1 fF between nets)").arg(o["coupling_ff"].toDouble(), 0, 'f', 3) : QString()));
    return true;
}

bool VerifyPanel::open(const QString& run) {
    if (run.contains("/equivalence.") || run.contains("/properties.")) {
        const cmd::Result r = session_.call("formal_view", {{"run", run}});
        details_->setText(r.ok ? r.value.toString() : r.error);
        return r.ok;
    }
    const cmd::Result st = session_.call("verify_status", {{"run", run}});
    if (!st.ok) {
        details_->setText(st.error);
        return false;
    }
    const QJsonObject o = st.value.toObject();
    if (o["state"] == "running") {
        details_->setText("Still running");
        return false;
    }
    if (o.contains("error")) {
        details_->setText(o["error"].toString());
        return false;
    }
    if (o["kind"] == "drc") {
        const cmd::Result shown = session_.call("layout_view_markers", {{"library", o["library"]}, {"cell", o["cell"]}, {"view", o["view"]}, {"run", run}});
        details_->setText(shown.ok ? (o["clean"].toBool() ? "No violations" : QString::number(o["violations"].toInt()) + " violations, marked on the layout") : shown.error);
        return shown.ok;
    }
    QString text = QString(o["matched"].toBool() ? "Layout and schematic match" : "Layout and schematic differ") +
                   QString(": %1 devices in the layout, %2 in the schematic; %3 nets, %4; %5 mismatches.")
                       .arg(o["devices_layout"].toInt()).arg(o["devices_schematic"].toInt()).arg(o["nets_layout"].toInt()).arg(o["nets_schematic"].toInt()).arg(o["mismatches"].toInt());
    if (o.contains("erc_error")) text += "\nThe electrical rules were not checked: " + o["erc_error"].toString();
    const int erc = o["erc_violations"].toInt();
    if (o["matched"].toBool() && erc == 0) {
        details_->setText(text);
        return true;
    }
    // What differs, in words, and on the layout
    const cmd::Result report = o["matched"].toBool() ? cmd::Result{} : session_.call("verify_lvs_report", {{"run", run}});
    if (report.ok) {
        const auto side = [](const QJsonValue& v) { return v.isNull() ? QString("(none)") : v.toString(); };
        int shown = 0;
        for (const auto& cv : report.value.toObject()["circuits"].toArray())
            for (const auto& iv : cv.toObject()["items"].toArray()) {
                const QJsonObject it = iv.toObject();
                if (it["kind"] == "pin" || it["status"] == "warning" || ++shown > 12) continue;
                QStringList layout, schematic;
                for (const auto& cn : it["connections"].toArray()) {
                    if (!cn.toArray()[0].isNull()) layout << cn.toArray()[0].toString();
                    if (!cn.toArray()[1].isNull()) schematic << cn.toArray()[1].toString();
                }
                text += QString("\n%1 %2 / %3").arg(it["kind"].toString(), side(it["layout"]), side(it["schematic"]));
                if (it["kind"] == "net") text += QString(": joins %1 in the layout, %2 in the schematic").arg(layout.isEmpty() ? "nothing" : layout.join(", "), schematic.isEmpty() ? "nothing" : schematic.join(", "));
            }
        if (shown > 12) text += QString("\nand %1 more, on the layout").arg(shown - 12);
    }
    if (erc > 0) {
        text += QString("\n%1 electrical rule violation%2:").arg(erc).arg(erc == 1 ? "" : "s");
        const cmd::Result rules = session_.call("verify_erc", {{"run", run}});
        int listed = 0;
        for (const auto& rv : rules.value.toObject()["rules"].toArray())
            for (const auto& vv : rv.toObject()["violations"].toArray()) {
                const QJsonObject v = vv.toObject();
                if (++listed > 8) continue;
                text += QString("\n%1, %2%3: %4").arg(rv.toObject()["description"].toString(), v["side"].toString(), v["net"].isNull() ? QString() : ", net " + v["net"].toString(), v["detail"].toString());
            }
        if (listed > 8) text += QString("\nand %1 more, on the layout").arg(listed - 8);
        if (!rules.ok) text += "\n" + rules.error;
    }
    const cmd::Result shown = session_.call("layout_view_markers", {{"library", o["library"]}, {"cell", o["cell"]}, {"view", o["view"]}, {"run", run}});
    details_->setText(shown.ok ? text : text + "\n" + shown.error);
    return shown.ok;
}

}  // namespace app
