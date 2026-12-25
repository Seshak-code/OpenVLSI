#pragma once
// A formal run as a tab. Properties: each one's verdict, its line in the source, and for one that fails (or a cover that is reached) the waveform that
// does it. Equivalence: the verdict, and the outputs and registers that differ. Reads formal_result.
#include "app/session.h"

#include <QMainWindow>

class QLabel;
class QPushButton;
class QTableWidget;
class QTimer;

namespace app {

class DigitalWaves;

class FormalView : public QMainWindow {
    Q_OBJECT
public:
    FormalView(Session& session, const QString& run, QWidget* parent = nullptr);
    QString run() const { return run_; }
    void refresh();
    QString verdict() const;
    QTableWidget* table() const { return table_; }
    DigitalWaves* waves() const { return waves_; }

private:
    void showWaves(int row);
    Session& session_;
    QString run_, shown_;
    QLabel* title_;
    QLabel* verdict_;
    QLabel* cursor_;
    QPushButton* stop_;
    QPushButton* source_;
    QTableWidget* table_;
    DigitalWaves* waves_;
    QTimer* poll_;
};

}  // namespace app
