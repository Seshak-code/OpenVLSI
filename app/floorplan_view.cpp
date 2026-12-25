#include "app/floorplan_view.h"

#include "app/theme.h"

#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpression>
#include <QSplitter>
#include <QTableWidget>
#include <QVBoxLayout>

#include <cmath>

namespace app {

namespace {
// a box as [x0, y0, x1, y1], um
QRectF boxOf(const QJsonValue& v) {
    const QJsonArray a = v.toArray();
    return {QPointF(a.at(0).toDouble(), a.at(1).toDouble()), QPointF(a.at(2).toDouble(), a.at(3).toDouble())};
}
QRectF macroOf(const QJsonObject& m) { return {m["x_um"].toDouble(), m["y_um"].toDouble(), m["width_um"].toDouble(), m["height_um"].toDouble()}; }
constexpr double kStep = 0.5;  // um: what a drag moves by
}  // namespace

void FloorplanCanvas::setPlan(const QJsonObject& plan) {
    plan_ = plan;
    update();
}

void FloorplanCanvas::select(int macro) {
    selected_ = macro;
    update();
}

QTransform FloorplanCanvas::toWidget() const {
    const QRectF die = boxOf(plan_["die_um"]);
    if (die.isEmpty()) return {};
    const double scale = std::min((width() - 40) / die.width(), (height() - 40) / die.height());
    QTransform t;
    t.translate(width() / 2.0, height() / 2.0);
    t.scale(scale, -scale);
    t.translate(-die.center().x(), -die.center().y());
    return t;
}

QRectF FloorplanCanvas::macroRect(int macro) const { return toWidget().mapRect(macroOf(plan_["macros"].toArray().at(macro).toObject())); }

void FloorplanCanvas::paintEvent(QPaintEvent*) {
    const Theme& t = Theme::current();
    QPainter p(this);
    p.fillRect(rect(), t.canvas);
    const QTransform to = toWidget();
    const auto box = [&](const QRectF& r, const QColor& line, const QColor& fill, double wide) {
        p.setPen(QPen(line, wide));
        p.setBrush(fill);
        p.drawRect(to.mapRect(r));
    };
    const QRectF core = boxOf(plan_["core_um"]);
    box(boxOf(plan_["die_um"]), t.canvasInk, Qt::transparent, 1.5);
    QColor rows = t.via;
    rows.setAlpha(26);
    box(core, t.via, rows, 1);
    const QJsonArray macros = plan_["macros"].toArray();
    for (int k = 0; k < macros.size(); ++k) {
        const QJsonObject m = macros[k].toObject();
        const QRectF r = macroOf(m);
        bool bad = !core.adjusted(-0.01, -0.01, 0.01, 0.01).contains(r);
        for (int j = 0; j < macros.size(); ++j) bad = bad || (j != k && r.adjusted(0.01, 0.01, -0.01, -0.01).intersects(macroOf(macros[j].toObject())));
        QColor fill = bad ? t.fail : t.warn;
        fill.setAlpha(k == selected_ ? 110 : 60);
        box(r, bad ? t.fail : t.warn, fill, k == selected_ ? 2.5 : 1.2);
        // its corner: the lower left as the macro is drawn, so turning it shows
        const QString orient = m["orient"].toString();
        const bool right = orient == "R180" || orient == "MY", top = orient == "R180" || orient == "MX";
        const QPointF corner = to.map(QPointF(right ? r.right() : r.left(), top ? r.bottom() : r.top()));
        const double s = 9;
        p.setPen(Qt::NoPen);
        p.setBrush(bad ? t.fail : t.warn);
        p.drawPolygon(QPolygonF({corner, corner + QPointF(right ? -s : s, 0), corner + QPointF(0, top ? s : -s)}));
        // where its signals leave it: that side wants room and the logic near
        p.setPen(QPen(t.canvasInk, 1));
        for (const auto& v : m["pins"].toArray()) {
            const double fx = v.toArray().at(0).toDouble(), fy = v.toArray().at(1).toDouble();
            const QPointF at = to.map(QPointF(r.left() + (right ? 1 - fx : fx) * r.width(), r.top() + (top ? 1 - fy : fy) * r.height()));
            p.drawLine(at + QPointF(0, -3), at + QPointF(0, 3));
        }
        p.setPen(t.canvasInk);
        p.drawText(to.mapRect(r), Qt::AlignCenter, p.fontMetrics().elidedText(m["instance"].toString() + "  " + orient, Qt::ElideMiddle, int(to.mapRect(r).width()) - 24));
    }
    if (hasFocus()) {
        p.setPen(QPen(t.via, 1));
        p.setBrush(Qt::NoBrush);
        p.drawRect(rect().adjusted(0, 0, -1, -1));
    }
}

void FloorplanCanvas::mousePressEvent(QMouseEvent* e) {
    const QPointF at = toWidget().inverted().map(e->position());
    const QJsonArray macros = plan_["macros"].toArray();
    int hit = -1;
    for (int k = 0; k < macros.size(); ++k)
        if (const QRectF r = macroOf(macros[k].toObject()); r.contains(at)) hit = k, grip_ = at - r.topLeft();
    select(hit);
    emit chosen(hit);
}

void FloorplanCanvas::mouseMoveEvent(QMouseEvent* e) {
    if (!(e->buttons() & Qt::LeftButton) || selected_ < 0) return;
    const QPointF to = toWidget().inverted().map(e->position()) - grip_;
    emit moved(selected_, std::round(to.x() / kStep) * kStep, std::round(to.y() / kStep) * kStep);
}

void FloorplanCanvas::keyPressEvent(QKeyEvent* e) {
    if (selected_ < 0) return QWidget::keyPressEvent(e);
    const QRectF r = macroOf(plan_["macros"].toArray().at(selected_).toObject());
    const double by = e->modifiers() & Qt::ShiftModifier ? 10 : kStep;
    switch (e->key()) {
    case Qt::Key_Left: return emit moved(selected_, r.x() - by, r.y());
    case Qt::Key_Right: return emit moved(selected_, r.x() + by, r.y());
    case Qt::Key_Up: return emit moved(selected_, r.x(), r.y() + by);
    case Qt::Key_Down: return emit moved(selected_, r.x(), r.y() - by);
    case Qt::Key_R: return emit turned(selected_);
    default: QWidget::keyPressEvent(e);
    }
}

FloorplanView::FloorplanView(Session& session, const QString& run, QWidget* parent) : QMainWindow(parent, Qt::Window), session_(session), run_(run) {
    setWindowTitle("Floorplan: " + run);
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(14, 10, 14, 6);
    layout->setSpacing(8);
    auto* top = new QHBoxLayout;
    title_ = new QLabel("Floorplan of " + run, central);
    QFont big = title_->font();
    big.setPixelSize(15);
    big.setWeight(QFont::DemiBold);
    title_->setFont(big);
    top->addWidget(title_);
    top->addSpacing(14);
    const auto size = [&](const QString& name) {
        auto* s = new QDoubleSpinBox(central);
        s->setRange(1, 1e5);
        s->setDecimals(1);
        s->setSuffix(" µm");
        s->setAccessibleName(name);
        s->setProperty("api", "floorplan_view_change");
        s->setKeyboardTracking(false);
        top->addWidget(new QLabel(name, central));
        top->addWidget(s);
        connect(s, &QDoubleSpinBox::valueChanged, this, [this] { if (!filling_) setDie(width_->value(), height_->value()); });
        return s;
    };
    width_ = size("Die width");
    height_ = size("Die height");
    straps_ = new QLineEdit(central);
    straps_->setAccessibleName("Power straps");
    straps_->setProperty("api", "floorplan_view_change");
    straps_->setPlaceholderText("the platform's, or TopMetal1=5/38 TopMetal2=5/38");
    straps_->setToolTip("The power grid's straps, by layer: width / pitch in µm. Wider and closer ones lose less voltage and leave less room for wires");
    top->addWidget(new QLabel("Power straps", central));
    straps_->setMinimumWidth(230);  // two layers' worth
    top->addWidget(straps_, 3);
    connect(straps_, &QLineEdit::editingFinished, this, [this] {
        QJsonObject grid;
        if (strapsFrom(straps_->text(), &grid)) setStraps(grid);
        else status_->setText("Power straps are LAYER=width/pitch, a space between layers: TopMetal1=5/38");
    });
    top->addStretch(1);
    build_ = new QPushButton("Build with this floorplan", central);
    build_->setProperty("api", "flow_run");
    top->addWidget(build_);
    layout->addLayout(top);
    status_ = new QLabel(central);
    status_->setWordWrap(true);
    status_->setAccessibleName("Floorplan status");
    layout->addWidget(status_);
    auto* split = new QSplitter(Qt::Horizontal, central);
    canvas_ = new FloorplanCanvas(split);
    canvas_->setFocusPolicy(Qt::StrongFocus);
    canvas_->setAccessibleName("Floorplan, to scale");
    canvas_->setToolTip("Drag a macro; the arrow keys move it by half a micron (Shift: 10), R turns it");
    macros_ = new QTableWidget(split);
    macros_->setAccessibleName("Macros");
    macros_->setProperty("api", "floorplan_view_change");
    macros_->setColumnCount(4);
    macros_->setHorizontalHeaderLabels({"Macro", "x (µm)", "y (µm)", "Turned"});
    macros_->setSelectionBehavior(QAbstractItemView::SelectRows);
    macros_->verticalHeader()->setVisible(false);
    macros_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    split->setSizes({900, 340});
    split->setChildrenCollapsible(false);
    layout->addWidget(split, 1);
    setCentralWidget(central);

    const auto name = [this](int k) { return plan_["macros"].toArray().at(k).toObject()["instance"].toString(); };
    connect(canvas_, &FloorplanCanvas::moved, this, [this, name](int k, double x, double y) { move(name(k), x, y, {}); });
    connect(canvas_, &FloorplanCanvas::turned, this, [this, name](int k) {
        static const QStringList order{"R0", "MY", "R180", "MX"};
        const QJsonObject m = plan_["macros"].toArray().at(k).toObject();
        move(name(k), m["x_um"].toDouble(), m["y_um"].toDouble(), order[(order.indexOf(m["orient"].toString()) + 1) % 4]);
    });
    connect(canvas_, &FloorplanCanvas::chosen, this, [this](int k) { if (k >= 0) macros_->selectRow(k); });
    connect(macros_, &QTableWidget::itemSelectionChanged, this, [this] { canvas_->select(macros_->currentRow()); });
    connect(macros_, &QTableWidget::itemChanged, this, [this, name](QTableWidgetItem* i) {
        if (filling_) return;
        const int k = i->row();
        const auto text = [&](int c) { return macros_->item(k, c)->text(); };
        move(name(k), text(1).toDouble(), text(2).toDouble(), text(3));
    });
    connect(build_, &QPushButton::clicked, this, [this] {
        QString error;
        const QString made = build(&error);
        if (made.isEmpty()) status_->setText(error);
        else session_.call("flow_view", {{"run", made}});
    });
    connect(static_cast<ThemeNotifier*>(Theme::notifier()), &ThemeNotifier::changed, this, [this] { show_(); });
    const cmd::Result r = session_.call("flow_floorplan", {{"run", run}});
    if (!r.ok) {
        status_->setText(r.error);
        build_->setEnabled(false);
        return;
    }
    plan_ = r.value.toObject();
    plan_["power_grid"] = session_.call("flow_status", {{"run", run}}).value.toObject()["power_grid"].toObject();
    show_();
}

void FloorplanView::setStraps(const QJsonObject& grid) {
    plan_["power_grid"] = grid;
    show_();
}

bool strapsFrom(const QString& text, QJsonObject* grid) {
    static const QRegularExpression one("^([A-Za-z0-9_]+)=([0-9.]+)/([0-9.]+)$");
    for (const QString& word : text.split(' ', Qt::SkipEmptyParts)) {
        const auto m = one.match(word);
        if (!m.hasMatch()) return false;
        (*grid)[m.captured(1)] = QJsonObject{{"width_um", m.captured(2).toDouble()}, {"pitch_um", m.captured(3).toDouble()}};
    }
    return true;
}

QString strapsText(const QJsonObject& grid) {
    QStringList out;
    for (auto it = grid.begin(); it != grid.end(); ++it) out << QString("%1=%2/%3").arg(it.key()).arg(it.value().toObject()["width_um"].toDouble()).arg(it.value().toObject()["pitch_um"].toDouble());
    return out.join(' ');
}

bool FloorplanView::move(const QString& instance, double x, double y, const QString& orient) {
    QJsonArray all = plan_["macros"].toArray();
    bool found = false;
    for (int k = 0; k < all.size(); ++k) {
        QJsonObject m = all[k].toObject();
        if (m["instance"] != instance) continue;
        m["x_um"] = x, m["y_um"] = y;
        if (QStringList{"R0", "R180", "MX", "MY"}.contains(orient)) m["orient"] = orient;
        all[k] = m;
        found = true;
    }
    plan_["macros"] = all;
    show_();
    return found;
}

void FloorplanView::setDie(double width, double height) {
    const QRectF die = boxOf(plan_["die_um"]), core = boxOf(plan_["core_um"]);
    const double margin = std::round(core.left() - die.left());
    plan_["die_um"] = QJsonArray{0, 0, width, height};
    plan_["core_um"] = QJsonArray{margin, margin, width - margin, height - margin};
    show_();
}

QString FloorplanView::problem() const {
    const QRectF core = boxOf(plan_["core_um"]).adjusted(-0.01, -0.01, 0.01, 0.01);
    const QJsonArray all = plan_["macros"].toArray();
    double taken = 0;
    for (int k = 0; k < all.size(); ++k) {
        const QJsonObject m = all[k].toObject();
        const QRectF r = macroOf(m);
        taken += r.width() * r.height();
        if (!core.contains(r)) return m["instance"].toString() + " reaches outside the core.";
        for (int j = 0; j < k; ++j)
            if (r.adjusted(0.01, 0.01, -0.01, -0.01).intersects(macroOf(all[j].toObject()))) return m["instance"].toString() + " and " + all[j].toObject()["instance"].toString() + " overlap.";
    }
    const double room = core.width() * core.height() - taken, share = plan_["cell_area_um2"].toDouble() / room;
    if (room <= 0 || share > 0.95) return QString("The standard cells (%1 µm²) do not fit beside the macros.").arg(plan_["cell_area_um2"].toDouble(), 0, 'f', 0);
    return {};
}

QString FloorplanView::build(QString* error) {
    const cmd::Result st = session_.call("flow_status", {{"run", run_}});
    if (const QString p = problem(); !p.isEmpty() || !st.ok) {
        *error = p.isEmpty() ? st.error : p;
        return {};
    }
    // The same design, settings and all, on this floorplan
    const QJsonObject was = st.value.toObject();
    QJsonObject args;
    for (const char* k : {"design", "verilog", "top", "platform", "clock_period_ns", "clock_port", "scan_chains", "clock_gating", "block", "blocks", "settings"})
        if (was.contains(k)) args[k] = was[k];
    const QRectF die = boxOf(plan_["die_um"]), core = boxOf(plan_["core_um"]);
    args["die_um"] = QJsonArray{die.width(), die.height()};
    args["core_margin_um"] = std::round(core.left() - die.left());
    QJsonArray places;
    for (const auto& v : plan_["macros"].toArray()) {
        const QJsonObject m = v.toObject();
        places.append(QJsonObject{{"instance", m["instance"]}, {"x_um", m["x_um"]}, {"y_um", m["y_um"]}, {"orient", m["orient"]}});
    }
    args["macros"] = places;
    if (const QJsonObject grid = plan_["power_grid"].toObject(); !grid.isEmpty()) args["power_grid"] = grid;
    args["wait"] = false;
    const cmd::Result r = session_.call("flow_run", args);
    if (!r.ok) *error = r.error;
    return r.ok ? r.value.toObject()["run"].toString() : QString();
}

void FloorplanView::show_() {
    const Theme& t = Theme::current();
    filling_ = true;
    const QRectF die = boxOf(plan_["die_um"]), core = boxOf(plan_["core_um"]);
    width_->setValue(die.width());
    height_->setValue(die.height());
    if (!straps_->hasFocus()) straps_->setText(strapsText(plan_["power_grid"].toObject())), straps_->setCursorPosition(0);
    const QJsonArray all = plan_["macros"].toArray();
    macros_->setRowCount(int(all.size()));
    double taken = 0;
    for (int k = 0; k < all.size(); ++k) {
        const QJsonObject m = all[k].toObject();
        taken += m["width_um"].toDouble() * m["height_um"].toDouble();
        const auto put = [&](int c, const QString& text, bool typed) {
            auto* i = macros_->item(k, c);
            if (!i) macros_->setItem(k, c, i = new QTableWidgetItem);
            i->setText(text);
            if (!typed) i->setFlags(i->flags() & ~Qt::ItemIsEditable);
        };
        put(0, m["instance"].toString(), false);
        macros_->item(k, 0)->setToolTip(m["cell"].toString() + QString(", %1 × %2 µm").arg(m["width_um"].toDouble()).arg(m["height_um"].toDouble()));
        put(1, QString::number(m["x_um"].toDouble(), 'f', 2), true);
        put(2, QString::number(m["y_um"].toDouble(), 'f', 2), true);
        put(3, m["orient"].toString(), true);
    }
    filling_ = false;
    canvas_->setPlan(plan_);
    const QString p = problem();
    const double room = core.width() * core.height() - taken;
    status_->setText(QString("Core %1 × %2 µm. ").arg(core.width(), 0, 'f', 0).arg(core.height(), 0, 'f', 0) + (all.isEmpty() ? QString() : QString("Macros take %1 % of it. ").arg(taken / (core.width() * core.height()) * 100, 0, 'f', 0)) +
                     (p.isEmpty() ? QString("The standard cells fill %1 % of the rest.").arg(plan_["cell_area_um2"].toDouble() / room * 100, 0, 'f', 0) : p));
    status_->setStyleSheet(p.isEmpty() ? QString() : QString("color: %1;").arg(t.fail.name()));
    build_->setEnabled(p.isEmpty());
}

}  // namespace app
