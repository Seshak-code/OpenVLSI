#include "app/patterns_view.h"

#include "app/plot.h"
#include "app/theme.h"
#include "app/ui_commands.h"

#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QPushButton>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace app {

PatternsView::PatternsView(Session& session, const QString& run, QWidget* parent) : QMainWindow(parent, Qt::Window), session_(session), run_(run) {
    setWindowTitle("Test patterns: " + run);
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(14, 10, 14, 6);
    layout->setSpacing(8);
    auto* top = new QHBoxLayout;
    title_ = new QLabel(central);
    QFont big = title_->font();
    big.setPixelSize(15);
    big.setWeight(QFont::DemiBold);
    title_->setFont(big);
    verdict_ = new QLabel(central);
    verdict_->setAccessibleName("Verdict");
    verdict_->setWordWrap(true);
    stop_ = new QPushButton("Stop", central);
    top->addWidget(title_);
    top->addSpacing(14);
    top->addWidget(verdict_, 1);
    top->addWidget(stop_);
    layout->addLayout(top);
    summary_ = new QLabel(central);
    summary_->setWordWrap(true);
    summary_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    summary_->setAccessibleName("Summary");
    layout->addWidget(summary_);
    auto* split = new QSplitter(Qt::Vertical, central);
    plot_ = new Plot(split);
    plot_->setAccessibleName("Coverage by pattern");
    plot_->setMinimumHeight(160);
    table_ = new QTableWidget(split);
    table_->setAccessibleName("Faults not shown");
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->verticalHeader()->setVisible(false);
    table_->verticalHeader()->setDefaultSectionSize(24);
    table_->horizontalHeader()->setStretchLastSection(true);
    split->setChildrenCollapsible(false);
    layout->addWidget(split, 1);
    setCentralWidget(central);
    connect(stop_, &QPushButton::clicked, this, [this] {
        const cmd::Result r = session_.call("job_stop", {{"job", "patterns/" + run_}});
        if (!r.ok) verdict_->setText(r.error);
    });
    bindActions(this, {{"Stop", "job_stop"}});
    poll_ = new QTimer(this);
    poll_->setInterval(1000);
    connect(poll_, &QTimer::timeout, this, [this] { refresh(); });
    refresh();
}

QString PatternsView::verdict() const { return verdict_->text(); }
QString PatternsView::summary() const { return summary_->text(); }

void PatternsView::refresh() {
    const cmd::Result r = session_.call("dft_result", {{"run", run_}});
    const Theme& t = Theme::current();
    const auto say = [&](const QString& text, const QColor& colour) {
        verdict_->setText(text);
        verdict_->setStyleSheet(QString("color: %1;").arg(colour.name()));
    };
    if (!r.ok) {
        poll_->stop();
        return say(r.error, t.fail);
    }
    const QJsonObject o = r.value.toObject();
    const QString state = o["state"].toString();
    const bool running = state == "running";
    title_->setText("Test patterns for " + o["flow_run"].toString());
    stop_->setVisible(running);
    if (running != poll_->isActive()) running ? poll_->start() : poll_->stop();
    if (running) return say("Running: " + o["stage"].toString(), t.via);
    if (state != "done") return say(state == "stopped" ? "Stopped" : o["error"].toString(), t.fail);
    const double coverage = o["test_coverage"].toDouble();
    const double all = o["fault_coverage"].toDouble();
    const bool slow = o["kind"] == "transition", shorts = o["kind"] == "bridge";  // fewer can be shown: two clocks reach fewer states than a scan
    say(QString("%1 % of all faults and %2 % of those that can be shown, with %3 patterns").arg(all * 100, 0, 'f', 1).arg(coverage * 100, 0, 'f', 1).arg(o["patterns"].toInt()), all >= (slow || shorts ? 0.8 : 0.95) ? t.pass : t.warn);
    const QJsonObject checked = o["checked"].toObject();
    const QLocale l;
    if (slow) title_->setText(QString("Test patterns for %1, at speed: %2 ns from launch to capture").arg(o["flow_run"].toString()).arg(o["period_ns"].toDouble()));
    if (shorts) title_->setText(QString("Test patterns for %1: neighbours shorted, by its layout").arg(o["flow_run"].toString()));
    summary_->setText(QString((shorts ? "%1 ways that two neighbours, shorted, pull one to 0 or 1: %2 shown by the patterns, %3 by the chains," : slow ? "%1 slow rises and falls: %2 shown by the patterns, %3 by the chains," : "%1 stuck-at faults: %2 shown by the patterns, %3 by the chains and resets themselves,") + QString(" %4 that no pattern can show%10, %5 undecided. %6 registers in %7 %8, %9 clock cycles in all. "))
                          .arg(l.toString(o["faults"].toInt()), l.toString(o["detected"].toInt()), l.toString(o["by_chain_test"].toInt()), l.toString(o["untestable"].toInt()), l.toString(o["undecided"].toInt()),
                               l.toString(o["registers"].toInt()), QString::number(o["chains"].toInt()), o["chains"].toInt() == 1 ? "chain" : "chains", l.toString(qlonglong(o["cycles"].toDouble())),
                               o["untestable_behind_memory"].toInt() ? QString(" (%1 of them behind a memory, whose contents the scan does not set)").arg(l.toString(o["untestable_behind_memory"].toInt())) : QString()) +
                      (shorts ? QString("Of the %1 closest pairs; not counted are %2 ways that would feed a net back to itself, and %3 on the clock or the scan's own wires. ")
                                    .arg(l.toString(o["bridges"].toObject()["pairs"].toInt()), l.toString(o["bridges"].toObject()["loops"].toInt()), l.toString(o["bridges"].toObject()["clock_or_scan"].toInt()))
                              : QString()) +
                      (checked.isEmpty() ? QString("Not checked on the netlist.")
                                         : QString("Checked on the routed netlist in Icarus: the good chip passes, and each of %1 faults forced on it fails.").arg(checked["faults_forced"].toInt())) +
                      "\nTestbench: " + o["testbench"].toString() + (o.contains("stil") ? "\nFor a tester (STIL): " + o["stil"].toString() : QString()));
    PlotTrace trace{"coverage, % of all faults", t.pass, {}, {}};
    const QJsonArray curve = o["curve"].toArray();
    for (int k = 0; k < curve.size(); ++k) trace.x.push_back(k), trace.y.push_back(curve[k].toDouble() * 100);
    plot_->setTraces({trace}, false, "patterns");
    const QJsonArray missed = o["not_seen"].toArray();
    table_->setColumnCount(2);
    table_->setHorizontalHeaderLabels({"Fault not shown", "Why"});
    table_->setRowCount(int(missed.size()));
    for (int k = 0; k < missed.size(); ++k) {
        const QJsonObject m = missed[k].toObject();
        table_->setItem(k, 0, new QTableWidgetItem(m["fault"].toString()));
        table_->setItem(k, 1, new QTableWidgetItem(m["why"].toString()));
    }
    table_->resizeColumnsToContents();
}

}  // namespace app
