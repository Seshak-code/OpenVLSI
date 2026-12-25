#pragma once
// An exploration as a tab: its points on a chart of die area against top frequency (those that pass filled, the front of the best trades joined),
// and in a table with what each was built with and how it came out. Reads flow_explore_report; a double click opens the point's run.
#include "app/session.h"

#include <QJsonArray>
#include <QMainWindow>
#include <QWidget>

class QLabel;
class QPushButton;
class QTableWidget;
class QTimer;

namespace app {

class TradeChart : public QWidget {
    Q_OBJECT
public:
    explicit TradeChart(QWidget* parent = nullptr);
    void setPoints(const QJsonArray& points);  // flow_explore_report's
    void setChosen(int point);
    int pointAt(const QPointF& at) const;  // -1: none there

signals:
    void chosen(int point);

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent* e) override;

private:
    struct Dot { int point; double area, fmax; bool passes, front; QString label; };
    QPointF place(const Dot& d) const;
    QRectF area() const;
    std::vector<Dot> dots_;
    double x0_ = 0, x1_ = 1, y0_ = 0, y1_ = 1;
    int chosen_ = -1;
};

class ExploreView : public QMainWindow {
    Q_OBJECT
public:
    ExploreView(Session& session, const QString& explore, QWidget* parent = nullptr);
    QString name() const { return name_; }
    void refresh();
    QTableWidget* table() const { return table_; }
    TradeChart* chart() const { return chart_; }
    QString verdict() const;

signals:
    void openRunRequested(const QString& run);

private:
    Session& session_;
    QString name_;
    QLabel* title_;
    QLabel* verdict_;
    QPushButton* stop_;
    QPushButton* open_;
    TradeChart* chart_;
    QTableWidget* table_;
    QTimer* poll_;
};

}  // namespace app
