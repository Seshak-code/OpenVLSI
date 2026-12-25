#include "app/explore.h"

#include "app/theme.h"
#include "app/ui_commands.h"

#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace app {

namespace {
QString number(double v) { return std::abs(v) >= 1000 ? QLocale().toString(v, 'f', 0) : QString::number(v, 'g', 4); }
}  // namespace

// ---- TradeChart

TradeChart::TradeChart(QWidget* parent) : QWidget(parent) {
    setMinimumHeight(180);
    setAccessibleName("Area against frequency");
    connect(static_cast<ThemeNotifier*>(Theme::notifier()), &ThemeNotifier::changed, this, [this] { update(); });
}

void TradeChart::setPoints(const QJsonArray& points) {
    dots_.clear();
    for (int k = 0; k < points.size(); ++k) {
        const QJsonObject p = points[k].toObject();
        if (!p.contains("fmax_mhz")) continue;
        QStringList values;
        const QJsonObject v = p["values"].toObject();
        for (auto it = v.begin(); it != v.end(); ++it) values << it.value().toVariant().toString();
        dots_.push_back({k, p["die_area_um2"].toDouble(), p["fmax_mhz"].toDouble(), p["passes"].toBool(), p["front"].toBool(), values.join(", ")});
    }
    if (!dots_.empty()) {
        const auto [ax, bx] = std::minmax_element(dots_.begin(), dots_.end(), [](const Dot& a, const Dot& b) { return a.area < b.area; });
        const auto [ay, by] = std::minmax_element(dots_.begin(), dots_.end(), [](const Dot& a, const Dot& b) { return a.fmax < b.fmax; });
        const auto padded = [](double lo, double hi) { const double pad = hi > lo ? 0.12 * (hi - lo) : 0.05 * std::max(1e-9, std::abs(hi)); return std::pair{lo - pad, hi + pad}; };
        std::tie(x0_, x1_) = padded(ax->area, bx->area);
        std::tie(y0_, y1_) = padded(ay->fmax, by->fmax);
    }
    setAccessibleDescription(QString("%1 points").arg(dots_.size()));
    update();
}

void TradeChart::setChosen(int point) {
    if (chosen_ == point) return;
    chosen_ = point;
    update();
}

QRectF TradeChart::area() const { return QRectF(rect()).adjusted(70, 12, -18, -40); }

QPointF TradeChart::place(const Dot& d) const {
    const QRectF r = area();
    return {r.left() + (d.area - x0_) / (x1_ - x0_) * r.width(), r.bottom() - (d.fmax - y0_) / (y1_ - y0_) * r.height()};
}

int TradeChart::pointAt(const QPointF& at) const {
    int best = -1;
    double near = 12;
    for (const Dot& d : dots_)
        if (const double gap = QLineF(place(d), at).length(); gap < near) near = gap, best = d.point;
    return best;
}

void TradeChart::mousePressEvent(QMouseEvent* e) {
    if (const int k = pointAt(e->position()); k >= 0) emit chosen(k);
}

void TradeChart::paintEvent(QPaintEvent*) {
    const Theme& t = Theme::current();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r = area();
    QFont small = font();
    small.setPixelSize(11);
    p.setFont(small);
    if (dots_.empty()) {
        p.setPen(t.muted);
        p.drawText(rect(), Qt::AlignCenter, "Each run appears here when it finishes");
        return;
    }
    for (int k = 0; k <= 4; ++k) {
        const double fx = x0_ + (x1_ - x0_) * k / 4, fy = y0_ + (y1_ - y0_) * k / 4, x = r.left() + r.width() * k / 4, y = r.bottom() - r.height() * k / 4;
        p.setPen(QPen(t.line, 1));
        p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
        p.setPen(t.muted);
        p.drawText(QRectF(0, y - 8, r.left() - 8, 16), Qt::AlignRight | Qt::AlignVCenter, number(fy));
        p.drawText(QRectF(x - 40, r.bottom() + 4, 80, 14), Qt::AlignHCenter, number(fx));
    }
    p.drawText(QRectF(r.left(), r.bottom() + 20, r.width(), 16), Qt::AlignHCenter, "Die area, µm²");
    p.save();
    p.translate(12, r.center().y());
    p.rotate(-90);
    p.drawText(QRectF(-r.height() / 2, -8, r.height(), 16), Qt::AlignCenter, "Top frequency, MHz");
    p.restore();
    std::vector<QPointF> front;
    for (const Dot& d : dots_)
        if (d.front) front.push_back(place(d));
    std::sort(front.begin(), front.end(), [](const QPointF& a, const QPointF& b) { return a.x() < b.x(); });
    p.setPen(QPen(t.pass, 1, Qt::DashLine));
    for (size_t k = 1; k < front.size(); ++k) p.drawLine(front[k - 1], front[k]);
    for (const Dot& d : dots_) {
        const QPointF at = place(d);
        // passing is a filled dot, not only a green one
        p.setPen(QPen(d.passes ? t.pass : t.fail, 1.6));
        p.setBrush(d.passes ? QBrush(t.pass) : Qt::NoBrush);
        p.drawEllipse(at, 5, 5);
        if (d.point == chosen_) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(t.ink, 1.5));
            p.drawEllipse(at, 9, 9);
        }
        p.setPen(d.point == chosen_ ? t.ink : t.muted);
        const bool left = at.x() > r.right() - 110;
        p.drawText(QRectF(left ? at.x() - 210 : at.x() + 10, at.y() - 8, 200, 16), (left ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter, d.label);
    }
}

// ---- ExploreView

ExploreView::ExploreView(Session& session, const QString& explore, QWidget* parent) : QMainWindow(parent, Qt::Window), session_(session), name_(explore) {
    setWindowTitle("Explore: " + explore);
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
    stop_ = new QPushButton("Stop", central);
    open_ = new QPushButton("Open Run", central);
    top->addWidget(title_);
    top->addSpacing(14);
    top->addWidget(verdict_, 1);
    top->addWidget(stop_);
    top->addWidget(open_);
    layout->addLayout(top);
    auto* split = new QSplitter(Qt::Vertical, central);
    chart_ = new TradeChart(split);
    table_ = new QTableWidget(split);
    table_->setAccessibleName("Points");
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->verticalHeader()->setDefaultSectionSize(24);
    split->setChildrenCollapsible(false);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 3);
    layout->addWidget(split, 1);
    setCentralWidget(central);

    const auto openChosen = [this] {
        const auto* item = table_->item(table_->currentRow(), 0);
        if (const QString run = item ? item->data(Qt::UserRole).toString() : QString(); !run.isEmpty()) emit openRunRequested(run);
    };
    connect(open_, &QPushButton::clicked, this, openChosen);
    connect(table_, &QTableWidget::cellDoubleClicked, this, openChosen);
    connect(table_, &QTableWidget::currentCellChanged, this, [this](int row) {
        chart_->setChosen(row);
        const auto* item = table_->item(row, 0);
        open_->setEnabled(item && !item->data(Qt::UserRole).toString().isEmpty());
    });
    connect(chart_, &TradeChart::chosen, this, [this](int point) { table_->setCurrentCell(point, 0); });
    connect(stop_, &QPushButton::clicked, this, [this] {
        const cmd::Result r = session_.call("job_stop", {{"job", "implementation/" + name_}});
        if (!r.ok) verdict_->setText(r.error);
    });
    bindActions(this, {{"Stop", "job_stop"}, {"Open Run", "flow_view"}});
    open_->setEnabled(false);
    poll_ = new QTimer(this);
    poll_->setInterval(2000);
    connect(poll_, &QTimer::timeout, this, [this] { refresh(); });
    refresh();
}

QString ExploreView::verdict() const { return verdict_->text(); }

void ExploreView::refresh() {
    const cmd::Result r = session_.call("flow_explore_report", {{"explore", name_}});
    if (!r.ok) {
        poll_->stop();
        verdict_->setText(r.error);
        return;
    }
    const Theme& t = Theme::current();
    const QJsonObject rep = r.value.toObject(), best = rep["best"].toObject();
    const QJsonArray points = rep["points"].toArray();
    const bool running = rep["state"] == "running";
    title_->setText(name_ + " on " + rep["platform"].toString());
    stop_->setVisible(running);
    chart_->setPoints(points);

    const QStringList swept = rep["sweep"].toObject().keys();
    struct Column { const char* key; const char* title; };
    static const Column kColumns[] = {{"fmax_mhz", "Top frequency, MHz"}, {"setup_slack_ns", "Setup slack, ns"}, {"die_area_um2", "Die area, µm²"}, {"area_um2", "Cell area, µm²"}, {"power_w", "Power, mW"},
                                      {"energy_pj", "Energy a cycle, pJ"}, {"wirelength_um", "Wires, µm"}, {"drc_violations", "DRC"}, {"lvs", "LVS"}};
    QStringList headers = swept;
    headers << "Outcome";
    for (const Column& c : kColumns) headers << c.title;
    const int chosen = table_->currentRow();
    table_->setColumnCount(int(headers.size()));
    table_->setRowCount(int(points.size()));
    table_->setHorizontalHeaderLabels(headers);
    int over = 0, passing = 0;
    for (int row = 0; row < points.size(); ++row) {
        const QJsonObject p = points[row].toObject();
        const QString state = p["state"].toString(), run = p["run"].toString();
        over += state != "running" && state != "pending";
        passing += p["passes"].toBool();
        QStringList good;
        for (const auto& [key, word] : {std::pair{"fastest", "fastest"}, {"smallest", "smallest"}, {"least_energy", "least energy"}})
            if (!run.isEmpty() && best[key].toString() == run) good << word;
        const QString outcome = state == "running" ? "running: " + p["stage"].toString() : state != "done" ? state : !p["passes"].toBool() ? (p["setup_slack_ns"].toDouble() < 0 ? "misses timing" : "does not pass")
                                : good.isEmpty() ? "passes" : "passes, " + good.join(", ");
        QStringList cells;
        for (const QString& s : swept) cells << p["values"].toObject()[s].toVariant().toString();
        cells << outcome;
        for (const Column& c : kColumns) {
            const QJsonValue v = p[c.key];
            cells << (v.isDouble() ? number(v.toDouble() * (qstrcmp(c.key, "power_w") == 0 ? 1e3 : 1)) : v.toString());
        }
        QStringList why;
        for (const auto& w : p["not_clean"].toArray()) why << w.toString();
        if (p["error"].isString()) why << p["error"].toString();
        for (int c = 0; c < cells.size(); ++c) {
            auto* item = table_->item(row, c);
            if (!item) table_->setItem(row, c, item = new QTableWidgetItem);
            item->setText(cells[c]);
            item->setTextAlignment((c < swept.size() || c > swept.size() ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
            item->setToolTip(why.join("\n"));
            if (c == swept.size()) item->setForeground(p["passes"].toBool() ? t.pass : state == "running" ? t.via : state == "pending" ? t.muted : t.fail);
        }
        table_->item(row, 0)->setData(Qt::UserRole, run);
    }
    table_->resizeColumnsToContents();
    if (chosen >= 0) chart_->setChosen(chosen);
    verdict_->setText(QString("%1 of %2 runs finished, %3 pass").arg(over).arg(points.size()).arg(passing) + (running ? "" : rep["state"] == "done" ? "" : ", " + rep["state"].toString()));
    if (running != poll_->isActive()) running ? poll_->start() : poll_->stop();
}

}  // namespace app
