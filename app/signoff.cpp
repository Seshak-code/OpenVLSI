#include "app/signoff.h"

#include "app/palette.h"
#include "app/theme.h"
#include "app/ui_commands.h"

#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace app {

namespace {

QTableWidgetItem* cell(const QString& text, bool right = false) {
    auto* item = new QTableWidgetItem(text);
    if (right) item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return item;
}

QString number(double v, int digits = 3) { return QString::number(v, 'f', digits); }

}  // namespace

SignoffView::SignoffView(Session& session, const QString& run, Kind kind, QWidget* parent)
    : QMainWindow(parent, Qt::Window), session_(session), run_(run), kind_(kind) {
    setWindowTitle((kind == Kind::Timing ? "Timing: " : "Power: ") + run);
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(14, 10, 14, 6);
    layout->setSpacing(8);
    auto* top = new QHBoxLayout();
    title_ = new QLabel((kind == Kind::Timing ? "Timing of " : "Power of ") + run, central);
    QFont big = title_->font();
    big.setPixelSize(15);
    big.setWeight(QFont::DemiBold);
    title_->setFont(big);
    analyze_ = new QPushButton("Analyze", central);
    show_ = new QPushButton("Show on layout", central);
    top->addWidget(title_);
    top->addStretch(1);
    top->addWidget(show_);
    auto* set = new QPushButton("Setup…", central);
    set->setToolTip(kind == Kind::Timing ? "Modes, corners and RC derates, then analyze" : "The test whose activity to use, the corner and the supply, then analyze");
    set->setProperty("api", kind == Kind::Timing ? "timing_analyze" : "power_analyze");
    connect(set, &QPushButton::clicked, this, [this] { setup(); });
    top->addWidget(set);
    top->addWidget(analyze_);
    layout->addLayout(top);
    summary_ = new QLabel(central);
    summary_->setWordWrap(true);
    summary_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    summary_->setAccessibleName("Summary");
    layout->addWidget(summary_);
    auto* split = new QSplitter(Qt::Vertical, central);
    list_ = new QTableWidget(split);
    detail_ = new QTableWidget(split);
    for (QTableWidget* t : {list_, detail_}) {
        t->setEditTriggers(QAbstractItemView::NoEditTriggers);
        t->setSelectionBehavior(QAbstractItemView::SelectRows);
        t->setSelectionMode(QAbstractItemView::SingleSelection);
        t->verticalHeader()->setVisible(false);
        t->verticalHeader()->setDefaultSectionSize(24);
        t->horizontalHeader()->setStretchLastSection(true);
    }
    list_->setAccessibleName(kind == Kind::Timing ? "Worst paths" : "Power nets");
    detail_->setAccessibleName(kind == Kind::Timing ? "Selected path" : "Where the power goes");
    if (kind == Kind::Timing) detail_->setToolTip("Right-click a cell to change it in the finished layout");
    detail_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(detail_, &QWidget::customContextMenuRequested, this, &SignoffView::pathMenu);
    layout->addWidget(split, 1);
    setCentralWidget(central);

    connect(analyze_, &QPushButton::clicked, this, [this] {
        QJsonObject args = report_["analysis"].toObject();  // as it was last set up
        args["run"] = run_;
        args["wait"] = false;
        const cmd::Result r = session_.call(kind_ == Kind::Timing ? "timing_analyze" : "power_analyze", args);
        summary_->setText(r.ok ? "Running" : r.error);
        poll_->start();
    });
    connect(show_, &QPushButton::clicked, this, [this] { showOnLayout(); });
    connect(list_, &QTableWidget::currentCellChanged, this, [this](int row) { selectRow(row); });
    analyze_->setProperty("api", kind == Kind::Timing ? "timing_analyze" : "power_analyze");
    show_->setProperty("api", kind == Kind::Timing ? "layout_view_path" : "layout_view_power");
    poll_ = new QTimer(this);
    poll_->setInterval(1000);
    connect(poll_, &QTimer::timeout, this, [this] { refresh(); });
    connect(static_cast<ThemeNotifier*>(Theme::notifier()), &ThemeNotifier::changed, this, [this] { refresh(); });
    refresh();
}

QString SignoffView::summary() const { return summary_->text(); }

bool SignoffView::setup() {
    const QString command = kind_ == Kind::Timing ? "timing_analyze" : "power_analyze";
    const cmd::Command* c = session_.registry().find(command);
    QJsonObject prefill = report_["analysis"].toObject();
    prefill["run"] = run_;
    CommandForm form(*c, prefill, this);
    if (form.exec() != QDialog::Accepted) return false;
    QJsonObject args;
    QString error;
    if (!form.arguments(&args, &error)) {
        summary_->setText(error);
        return false;
    }
    args["wait"] = false;
    const cmd::Result r = session_.call(command, args);
    summary_->setText(r.ok ? "Running" : r.error);
    poll_->start();
    return r.ok;
}

void SignoffView::refresh() {
    const cmd::Result r = session_.call(kind_ == Kind::Timing ? "timing_report" : "power_report", {{"run", run_}});
    const Theme& t = Theme::current();
    if (!r.ok) {
        poll_->stop();
        summary_->setText("Not analyzed yet. Press Analyze.");
        summary_->setStyleSheet({});
        show_->setEnabled(false);
        return;
    }
    report_ = r.value.toObject();
    const QString state = report_["state"].toString();
    if (state == "running") {
        summary_->setText("Running");
        summary_->setStyleSheet(QString("color: %1;").arg(t.via.name()));
        if (!poll_->isActive()) poll_->start();
        return;
    }
    poll_->stop();
    if (state != "done") {
        summary_->setText("Did not finish: " + report_["error"].toString());
        summary_->setStyleSheet(QString("color: %1;").arg(t.fail.name()));
        show_->setEnabled(false);
        return;
    }
    show_->setEnabled(true);
    list_->clearContents();
    if (kind_ == Kind::Timing) {
        const bool met = report_["met"].toBool();
        QStringList clocks;
        for (const auto& c : report_["clocks"].toArray())
            clocks << QString("%1: minimum period %2 ns, %3 MHz, at %4").arg(c.toObject()["clock"].toString(), number(c.toObject()["min_period_ns"].toDouble()), number(c.toObject()["fmax_mhz"].toDouble(), 1), c.toObject()["corner"].toString());
        // One line per mode: each corner's slacks, and its RC where that is derated
        QStringList modes, lines;
        bool derated = false;
        for (const auto& c : report_["corners"].toArray()) {
            const QJsonObject o = c.toObject();
            const QJsonObject rc = o["rc"].toObject();
            const bool scaled = rc["r"].toDouble(1) != 1 || rc["c"].toDouble(1) != 1;
            derated = derated || scaled;
            const QJsonObject ocv = o["ocv"].toObject();
            const QString varied = (ocv["early"].toDouble(1) != 1 || ocv["late"].toDouble(1) != 1 ? QString(", delays ×%1 early ×%2 late").arg(ocv["early"].toDouble(1)).arg(ocv["late"].toDouble(1)) : QString()) + (o.contains("variation") ? QString(", at %1 sigma of the cells' mismatch").arg(o["variation"].toDouble()) : QString());
            if (!modes.contains(o["mode"].toString())) {
                modes << o["mode"].toString();
                lines << QString();
            }
            QString& line = lines[modes.indexOf(o["mode"].toString())];
            line += QString(line.isEmpty() ? "" : "; ") + QString("%1: setup %2 ns, hold %3 ns%4%5").arg(o["corner"].toString(), number(o["setup_slack_ns"].toDouble()), number(o["hold_slack_ns"].toDouble()),
                        scaled ? QString(", R ×%1 C ×%2").arg(rc["r"].toDouble(1)).arg(rc["c"].toDouble(1)) + varied : varied, o["met"].toBool() ? "" : ", not met");
        }
        QStringList neighbours;
        for (const auto& c : report_["corners"].toArray()) {
            const QJsonObject o = c.toObject(), x = o["crosstalk"].toObject(), noise = x["noise"].toObject();
            if (x.isEmpty()) continue;
            neighbours << QString("%1: they take %2 ns of setup and %3 ns of hold, and may bump %4 quiet net%5 past %6 % of the supply")
                              .arg(o["corner"].toString(), number(x["setup_slack_without_ns"].toDouble() - o["setup_slack_ns"].toDouble()), number(x["hold_slack_without_ns"].toDouble() - o["hold_slack_ns"].toDouble()))
                              .arg(noise["over"].toInt()).arg(noise["over"].toInt() == 1 ? "" : "s").arg(noise["limit"].toDouble() * 100);
        }
        if (!neighbours.isEmpty()) lines << "Neighbouring wires, " + neighbours.join("; ");
        for (int k = 0; k < modes.size(); ++k)
            if (modes.size() > 1) lines[k] = modes[k] + ". " + lines[k];
        summary_->setText(QString(met ? (modes.size() > 1 ? "Timing met in every mode at every corner. " : "Timing met at every corner. ") : "Timing not met. ") +
                          QString("WNS %1 ns, TNS %2 ns. ").arg(number(report_["wns_ns"].toDouble()), number(report_["tns_ns"].toDouble())) + clocks.join("; ") + ".\n" + lines.join(".\n") +
                          ". Parasitics " + report_["parasitics"].toString() + (derated ? ", derated where it says." : ", as extracted at every corner."));
        summary_->setStyleSheet(QString("color: %1;").arg((met ? t.pass : t.fail).name()));
        const QJsonArray setup = report_["setup"].toArray(), hold = report_["hold"].toArray();
        list_->setColumnCount(7);
        list_->setHorizontalHeaderLabels({"Check", "Corner", "Slack (ns)", "Arrival (ns)", "From", "To", "Mode"});
        list_->setColumnHidden(6, modes.size() < 2);
        list_->setRowCount((int)(setup.size() + hold.size()));
        int row = 0;
        for (const auto& [name, group] : {std::pair{"Setup", setup}, {"Hold", hold}})
            for (const auto& v : group) {
                const QJsonObject p = v.toObject();
                list_->setItem(row, 0, cell(name));
                list_->setItem(row, 1, cell(p["corner"].toString()));
                auto* slack = cell(number(p["slack_ns"].toDouble()), true);
                if (p["slack_ns"].toDouble() < 0) slack->setForeground(t.fail);
                list_->setItem(row, 2, slack);
                list_->setItem(row, 3, cell(number(p["arrival_ns"].toDouble()), true));
                list_->setItem(row, 4, cell(p["startpoint"].toString()));
                list_->setItem(row, 5, cell(p["endpoint"].toString()));
                list_->setItem(row, 6, cell(p["mode"].toString()));
                ++row;
            }
    } else {
        const QJsonArray nets = report_["nets"].toArray();
        double worst = 0;
        for (const auto& n : nets) worst = std::max(worst, n.toObject()["worst_drop_mv"].toDouble());
        const double percent = report_["supply_v"].toDouble() > 0 ? worst / (report_["supply_v"].toDouble() * 1e3) * 100 : 0;
        double share = 0;
        int over = 0;
        QString note;
        for (const auto& n : nets) {
            const QJsonObject em = n.toObject()["em"].toObject();
            share = std::max(share, em["worst_of_limit"].toDouble());
            over += em["over_limit"].toInt();
            if (n.toObject().contains("em_note")) note = n.toObject()["em_note"].toString();
        }
        const QJsonObject power = report_["power"].toObject();
        const QString activity = report_["activity"].toString();
        summary_->setText(QString("%1 mW with the activity of %2. ").arg(number(power["total"].toObject()["total_mw"].toDouble()), activity.startsWith("estimated") ? "an estimate (Setup… takes a gate-level test's)" : activity) +
                          QString("Worst drop %1 mV, %2 % of the %3 V supply. ").arg(number(worst, 2), number(percent, 2)).arg(report_["supply_v"].toDouble()) +
                          (!note.isEmpty() ? "Electromigration not judged: " + note + "." : over ? QString("Electromigration: %1 wires or vias over the process's limit.").arg(over) : QString("Electromigration: at most %1 % of the process's limit.").arg(number(share * 100, 1))));
        summary_->setStyleSheet(QString("color: %1;").arg((over ? t.fail : percent < 5 ? t.pass : t.warn).name()));
        list_->setColumnCount(8);
        list_->setHorizontalHeaderLabels({"Net", "Worst drop (mV)", "Average (mV)", "Worst (%)", "Largest current (mA)", "Of the current limit", "Nodes", "Worst at"});
        const QJsonObject over_time = report_["dynamic"].toObject();
        if (!over_time.isEmpty())
            summary_->setText(summary_->text() + QString(" Over time, in clock cycle %1 of the test: %2 mV, %3 % of the supply, at %4 (%5 mA at the peak).")
                                                     .arg(over_time["cycle"].toInt()).arg(number(over_time["worst_drop_mv"].toDouble(), 1), number(over_time["worst_percent"].toDouble(), 1), over_time["worst_instance"].toString(), number(over_time["peak_current_ma"].toDouble(), 1)));
        list_->setRowCount((int)nets.size() + !over_time.isEmpty());
        if (!over_time.isEmpty()) {  // Show on layout reads the first column: each cell's worst moment
            const int k = (int)nets.size();
            list_->setItem(k, 0, cell("dynamic"));
            list_->setItem(k, 1, cell(number(over_time["worst_drop_mv"].toDouble(), 3), true));
            list_->setItem(k, 2, cell(number(over_time["average_worst_mv"].toDouble(), 3), true));
            list_->setItem(k, 3, cell(number(over_time["worst_percent"].toDouble(), 3), true));
            list_->setItem(k, 4, cell(number(over_time["peak_current_ma"].toDouble(), 4), true));
            list_->setItem(k, 5, cell("not judged"));
            list_->setItem(k, 6, cell(QLocale().toString((qlonglong)over_time["nodes"].toDouble()), true));
            list_->setItem(k, 7, cell(over_time["worst_instance"].toString()));
        }
        for (int k = 0; k < (int)nets.size(); ++k) {
            const QJsonObject n = nets[k].toObject();
            list_->setItem(k, 0, cell(n["net"].toString()));
            list_->setItem(k, 1, cell(number(n["worst_drop_mv"].toDouble(), 3), true));
            list_->setItem(k, 2, cell(number(n["average_drop_mv"].toDouble(), 3), true));
            list_->setItem(k, 3, cell(number(n["worst_percent"].toDouble(), 3), true));
            list_->setItem(k, 4, cell(number(n["max_current_ma"].toDouble(), 4), true));
            const QJsonObject em = n["em"].toObject(), at = em["worst"].toObject();
            auto* limit = cell(em.isEmpty() ? QString("not judged") : QString("%1 % (%2 at %3, %4)").arg(number(em["worst_of_limit"].toDouble() * 100, 1), at["layer"].toString(), number(at["x_um"].toDouble(), 1), number(at["y_um"].toDouble(), 1)), true);
            if (em["over_limit"].toInt()) limit->setForeground(t.fail);
            list_->setItem(k, 5, limit);
            list_->setItem(k, 6, cell(QLocale().toString((qlonglong)n["nodes"].toDouble()), true));
            list_->setItem(k, 7, cell(n["worst_instance"].toString()));
        }
        // Where the power goes: by kind of cell, then the cells that take most
        detail_->clear();
        detail_->setColumnCount(5);
        detail_->setHorizontalHeaderLabels({"Cells", "Internal (mW)", "Switching (mW)", "Leakage (mW)", "Total (mW)"});
        detail_->setRowCount(0);
        const auto add = [&](const QString& name, const QJsonObject& o) {
            const int row = detail_->rowCount();
            detail_->insertRow(row);
            detail_->setItem(row, 0, cell(name));
            int c = 1;
            for (const char* key : {"internal_mw", "switching_mw", "leakage_mw", "total_mw"}) detail_->setItem(row, c++, cell(o.contains(key) ? number(o[key].toDouble(), 5) : QString(), true));
        };
        for (const auto& [key, title] : {std::pair{"clock", "Clock tree"}, {"sequential", "Registers"}, {"combinational", "Logic"}, {"macro", "Macros"}, {"pad", "Pads"}, {"total", "All"}})
            if (power.contains(key)) add(title, power[key].toObject());
        for (const auto& v : report_["highest"].toArray()) add("  " + v.toObject()["instance"].toString(), v.toObject());
        detail_->resizeColumnsToContents();
    }
    list_->resizeColumnsToContents();
    if (list_->rowCount()) selectRow(0);
}

void SignoffView::pathMenu(const QPoint& at) {
    const int row = detail_->rowAt(at.y());
    if (kind_ != Kind::Timing || row < 0) return;
    const QString pin = detail_->item(row, 0)->text(), kind = detail_->item(row, 1)->text(), net = detail_->item(row, 2)->text(), instance = pin.section('/', 0, -2);
    if (instance.isEmpty() || kind.isEmpty()) return;  // a port
    QMenu menu(this);
    menu.setAccessibleName("Change this path");
    const cmd::Result r = session_.call("flow_cell_alternatives", {{"run", run_}, {"cell", kind}});
    const QJsonArray others = r.value.toObject()["alternatives"].toArray();
    QMenu* swap = menu.addMenu("Swap " + instance + ", a " + kind + ", for");
    swap->setEnabled(!others.isEmpty());
    for (const auto& v : others) {
        const QString cell = v.toObject()["cell"].toString();
        swap->addAction(QString("%1   %2 µm²").arg(cell).arg(v.toObject()["area_um2"].toDouble()), this,
                        [this, instance, cell] { emit changeRequested(run_, {{"swap", QJsonArray{QJsonObject{{"instance", instance}, {"cell", cell}}}}}); })
            ->setProperty("api", "flow_eco");
    }
    if (!net.isEmpty()) menu.addAction("Put a buffer on " + net + "…", this, [this, net] { emit changeRequested(run_, {{"buffer", QJsonArray{QJsonObject{{"cell", ""}, {"net", net}}}}}); })->setProperty("api", "flow_eco");
    menu.exec(detail_->viewport()->mapToGlobal(at));
}

void SignoffView::selectRow(int row) {
    if (kind_ != Kind::Timing || row < 0) return;
    if (list_->currentRow() != row) {
        list_->blockSignals(true);
        list_->selectRow(row);
        list_->blockSignals(false);
    }
    const QJsonArray setup = report_["setup"].toArray(), hold = report_["hold"].toArray();
    const QJsonObject path = (row < setup.size() ? setup[row] : hold[row - setup.size()]).toObject();
    const QJsonArray steps = path["steps"].toArray();
    detail_->clear();
    detail_->setColumnCount(6);
    detail_->setHorizontalHeaderLabels({"Pin", "Cell", "Net", "Arrival (ns)", "Slew (ns)", "Where (µm)"});
    detail_->setRowCount((int)steps.size());
    for (int k = 0; k < (int)steps.size(); ++k) {
        const QJsonObject s = steps[k].toObject();
        detail_->setItem(k, 0, cell(s["pin"].toString()));
        detail_->setItem(k, 1, cell(s["cell"].toString()));
        detail_->setItem(k, 2, cell(s["net"].toString()));
        detail_->setItem(k, 3, cell(number(s["arrival_ns"].toDouble()), true));
        detail_->setItem(k, 4, cell(number(s["slew_ns"].toDouble()), true));
        detail_->setItem(k, 5, cell(QString("%1, %2").arg(number(s["x_um"].toDouble(), 2), number(s["y_um"].toDouble(), 2))));
    }
    detail_->resizeColumnsToContents();
}

bool SignoffView::showOnLayout() {
    const cmd::Result opened = session_.call("flow_open_layout", {{"run", run_}});
    if (!opened.ok) {
        summary_->setText(opened.error);
        return false;
    }
    QJsonObject args = opened.value.toObject();
    args["run"] = run_;
    if (kind_ == Kind::Timing) {
        args["index"] = std::max(0, list_->currentRow());
        return session_.call("layout_view_path", args).ok;
    }
    const int row = std::max(0, list_->currentRow());
    args["net"] = list_->item(row, 0) ? list_->item(row, 0)->text() : QString("VDD");
    return session_.call("layout_view_power", args).ok;
}

}  // namespace app
