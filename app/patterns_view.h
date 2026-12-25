#pragma once
// Manufacturing test patterns as a tab: the coverage, how it grows with the patterns, and the faults they do not show and why. Reads dft_result.
#include "app/session.h"

#include <QMainWindow>

class QLabel;
class QPushButton;
class QTableWidget;
class QTimer;

namespace app {

class Plot;

class PatternsView : public QMainWindow {
    Q_OBJECT
public:
    PatternsView(Session& session, const QString& run, QWidget* parent = nullptr);
    QString run() const { return run_; }
    void refresh();
    QString verdict() const;
    QString summary() const;
    QTableWidget* table() const { return table_; }
    Plot* plot() const { return plot_; }

private:
    Session& session_;
    QString run_;
    QLabel* title_;
    QLabel* verdict_;
    QLabel* summary_;
    QPushButton* stop_;
    Plot* plot_;
    QTableWidget* table_;
    QTimer* poll_;
};

}  // namespace app
