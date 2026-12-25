#pragma once
// A run's floorplan, to change and build again: the die, the core and the macros to scale; macros are dragged, turned and typed; the die has its size. Reads
// flow_floorplan, builds with flow_run.
#include "app/session.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QMainWindow>
#include <QWidget>

class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;

namespace app {

// A power grid's straps as one types them, TopMetal1=5/38 (width / pitch, um), and as flow_run takes them; false when the text does not read
bool strapsFrom(const QString& text, QJsonObject* grid);
QString strapsText(const QJsonObject& grid);

class FloorplanCanvas : public QWidget {
    Q_OBJECT
public:
    using QWidget::QWidget;
    void setPlan(const QJsonObject& plan);  // flow_floorplan's, as changed
    void select(int macro);
    int selected() const { return selected_; }
    QRectF macroRect(int macro) const;      // on the widget
    QSize sizeHint() const override { return {700, 480}; }

signals:
    void moved(int macro, double x, double y);  // um, its lower left corner
    void chosen(int macro);
    void turned(int macro);

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;

private:
    QTransform toWidget() const;  // um, y up
    QJsonObject plan_;
    int selected_ = -1;
    QPointF grip_;  // of the selected macro, um from its corner
};

class FloorplanView : public QMainWindow {
    Q_OBJECT
public:
    FloorplanView(Session& session, const QString& run, QWidget* parent = nullptr);
    QString run() const { return run_; }
    QJsonObject plan() const { return plan_; }  // die_um, core_um, macros, cell_area_um2 and power_grid as they stand
    bool move(const QString& instance, double x, double y, const QString& orient);  // false: no such macro
    void setDie(double width, double height);
    void setStraps(const QJsonObject& grid);  // flow_run's power_grid
    QString problem() const;  // why it cannot be built: overlaps, a macro off the core, too little room; "" when it can
    QString build(QString* error);  // the new run
    QPushButton* buildButton() const { return build_; }
    FloorplanCanvas* canvas() const { return canvas_; }

private:
    void show_();
    Session& session_;
    QString run_;
    QJsonObject plan_;
    QLineEdit* straps_;
    bool filling_ = false;
    QLabel *title_, *status_;
    QDoubleSpinBox *width_, *height_;
    FloorplanCanvas* canvas_;
    QTableWidget* macros_;
    QPushButton* build_;
};

}  // namespace app
