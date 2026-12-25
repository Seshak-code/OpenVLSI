#include "app/formal_view.h"

#include "app/test_stage.h"
#include "app/theme.h"
#include "app/ui_commands.h"

#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QPushButton>
#include <QRegularExpression>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace app {

FormalView::FormalView(Session& session, const QString& run, QWidget* parent) : QMainWindow(parent, Qt::Window), session_(session), run_(run) {
    setWindowTitle("Formal: " + run);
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
    verdict_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    cursor_ = new QLabel(central);
    stop_ = new QPushButton("Stop", central);
    source_ = new QPushButton("Show Source", central);
    source_->setEnabled(false);
    top->addWidget(title_);
    top->addSpacing(14);
    top->addWidget(verdict_, 1);
    top->addWidget(cursor_);
    top->addWidget(stop_);
    top->addWidget(source_);
    layout->addLayout(top);
    auto* split = new QSplitter(Qt::Vertical, central);
    table_ = new QTableWidget(split);
    table_->setAccessibleName("Results");
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->verticalHeader()->setDefaultSectionSize(24);
    table_->horizontalHeader()->setStretchLastSection(true);
    waves_ = new DigitalWaves(split);
    waves_->setVisible(false);
    split->setChildrenCollapsible(false);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 3);
    layout->addWidget(split, 1);
    setCentralWidget(central);
    const auto showSource = [this] {
        const auto* item = table_->item(table_->currentRow(), 0);
        if (!item) return;
        static const QRegularExpression place("^(.*):([0-9]+)[.]");
        const auto m = place.match(item->data(Qt::UserRole).toString());
        if (!m.hasMatch()) return;
        const cmd::Result r = session_.call("rtl_open", {{"file", m.captured(1)}, {"line", m.captured(2).toInt()}});
        if (!r.ok) verdict_->setText(r.error);
    };
    connect(source_, &QPushButton::clicked, this, showSource);
    connect(table_, &QTableWidget::cellDoubleClicked, this, showSource);
    connect(table_, &QTableWidget::currentCellChanged, this, [this](int row) { showWaves(row); });
    connect(stop_, &QPushButton::clicked, this, [this] {
        const cmd::Result r = session_.call("job_stop", {{"job", "formal/" + run_}});
        if (!r.ok) verdict_->setText(r.error);
    });
    connect(waves_, &DigitalWaves::cursorMoved, this, [this](qint64 time) { cursor_->setText(QString("cycle %1").arg(time / 10 + 1)); });  // the prover's trace: 10 ns a cycle
    bindActions(this, {{"Stop", "job_stop"}, {"Show Source", "rtl_open"}});
    poll_ = new QTimer(this);
    poll_->setInterval(1000);
    connect(poll_, &QTimer::timeout, this, [this] { refresh(); });
    refresh();
}

QString FormalView::verdict() const { return verdict_->text(); }

void FormalView::showWaves(int row) {
    const auto* item = table_->item(row, 0);
    const QString file = item ? item->data(Qt::UserRole + 1).toString() : QString();
    source_->setEnabled(item && !item->data(Qt::UserRole).toString().isEmpty());
    if (file == shown_) return;
    shown_ = file;
    waves_->setVisible(!file.isEmpty());
    cursor_->clear();
    if (file.isEmpty()) return;
    try {
        const flow::Vcd vcd = flow::readVcd(file.toStdString());
        waves_->load(vcd);
        // the design's own signals, its top's first; the prover's bookkeeping (each property's enable) is left out
        int rows = 0;
        for (const int depth : {1, 2, 3})
            for (const auto& s : vcd.vars) {
                const QString name = QString::fromStdString(s.name);
                if (rows >= 24 || name.count('.') != depth || name.endsWith("_EN") || name.contains('$')) continue;
                rows += waves_->show(name);
            }
        waves_->fit();
    } catch (const std::exception& e) {
        verdict_->setText(e.what());
    }
}

void FormalView::refresh() {
    const cmd::Result r = session_.call("formal_result", {{"run", run_}});
    if (!r.ok) {
        poll_->stop();
        verdict_->setText(r.error);
        return;
    }
    const Theme& t = Theme::current();
    const QJsonObject o = r.value.toObject();
    const QString state = o["state"].toString();
    const bool running = state == "running", equivalence = o["kind"] == "equivalence";
    title_->setText(equivalence ? o["design"].toString() + ": netlist against RTL" : o["design"].toString() + ": properties");
    stop_->setVisible(running);
    source_->setVisible(!equivalence);
    if (running != poll_->isActive()) running ? poll_->start() : poll_->stop();
    const auto say = [&](const QString& text, const QColor& colour) {
        verdict_->setText(text);
        verdict_->setStyleSheet(QString("color: %1;").arg(colour.name()));
    };
    if (running) return say("Running: " + o["stage"].toString(), t.via);
    if (state != "done") return say(state == "stopped" ? "Stopped" : o["error"].toString(), t.fail);
    const auto fill = [&](const QStringList& headers, int rows) {
        table_->setColumnCount(int(headers.size()));
        table_->setHorizontalHeaderLabels(headers);
        table_->setRowCount(rows);
    };
    const auto cell = [&](int row, int column, const QString& text, const QColor& colour = {}) {
        auto* item = new QTableWidgetItem(text);
        if (colour.isValid()) item->setForeground(colour);
        table_->setItem(row, column, item);
        return item;
    };
    if (equivalence) {
        const int differ = o["differ_count"].toInt(), open = o["undecided_count"].toInt();
        const QString size = QString("%1 points compared, %2 registers matched").arg(o["points"].toInteger()).arg(o["registers_matched"].toInteger());
        if (o["equivalent"].toBool()) say("Equivalent for every input. " + size, t.pass);
        else say((differ ? QString("Not equivalent: %1 %2. ").arg(differ).arg(differ == 1 ? "point differs" : "points differ") : QString("Not proven: %1 undecided in the time given. ").arg(open)) + size, t.fail);
        const QJsonArray points = o["differ"].toArray(), undecided = o["undecided"].toArray();
        fill({"Point", "What it is", "Outcome"}, int(points.size() + undecided.size()));
        for (int k = 0; k < table_->rowCount(); ++k) {
            const bool differs = k < points.size();
            const QString name = differs ? points[k].toString() : undecided[k - points.size()].toString();
            static const QRegularExpression pin("^(.*)\\.([cdrv])$");
            const auto m = pin.match(name);
            cell(k, 0, m.hasMatch() ? m.captured(1) : name);
            const QString what = !m.hasMatch() ? "an output, or a memory's input" : m.captured(2) == "d" ? "a register's next value" : m.captured(2) == "c" ? "a register's clock" : "a register's reset";
            cell(k, 1, what);
            cell(k, 2, differs ? "differs" : "undecided", differs ? t.fail : t.warn);
        }
    } else {
        const QJsonArray all = o["properties"].toArray();
        int good = 0;
        for (const auto& v : all) good += v.toObject()["state"] == "proven" || v.toObject()["state"] == "covered";
        say(QString("%1 of %2 hold").arg(good).arg(all.size()), good == all.size() ? t.pass : t.fail);
        fill({"Property", "Kind", "Outcome", "Cycles", "Source"}, int(all.size()));
        int first = -1;
        for (int k = 0; k < all.size(); ++k) {
            const QJsonObject x = all[k].toObject();
            const QString st = x["state"].toString();
            static const std::map<QString, QString> words = {{"proven", "proven, for every input and for ever"}, {"fails", "fails"}, {"vacuous", "vacuous: its condition never happens"}, {"covered", "reached"},
                                                            {"unreachable", "can never be reached"}, {"undecided", "undecided in the time given"}};
            auto* name = cell(k, 0, x["name"].toString());
            name->setData(Qt::UserRole, x["source"]);
            name->setData(Qt::UserRole + 1, x["vcd"].toString());
            cell(k, 1, x["kind"].toString());
            cell(k, 2, words.count(st) ? words.at(st) : st, st == "proven" || st == "covered" ? t.pass : st == "undecided" ? t.warn : t.fail);
            cell(k, 3, x.contains("vcd") ? QString::number(x["cycles"].toInt()) : QString());
            const QString source = x["source"].toString();
            cell(k, 4, QFileInfo(source.section(':', 0, 0)).fileName() + ":" + source.section(':', 1).section('.', 0, 0));
            if (first < 0 && st == "fails") first = k;
        }
        if (first >= 0 && table_->currentRow() < 0) table_->setCurrentCell(first, 0);  // what went wrong, at once
    }
    table_->resizeColumnsToContents();
}

}  // namespace app
