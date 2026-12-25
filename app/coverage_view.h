#pragma once
// What the tests exercise of a design's Verilog, as a tab: how much, by module; the source with how often each line ran; what never happened. Reads test_coverage.
#include "app/session.h"

#include <QMainWindow>

class QComboBox;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QTableWidget;

namespace app {

class CoverageView : public QMainWindow {
    Q_OBJECT
public:
    CoverageView(Session& session, const QStringList& runs, QWidget* parent = nullptr);
    QStringList runs() const;                      // the tests counted
    void setRuns(const QStringList& runs);
    QString summary() const;
    bool showLine(const QString& file, int line);  // false: not one of the design's files
    QString file() const { return file_; }
    int line() const;
    QTableWidget* missed() const { return missed_; }

private:
    void refresh();
    void listRuns();
    Session& session_;
    QStringList runs_;
    QString file_;
    bool filling_ = false;
    QLabel* title_;
    QLabel* summary_;
    QListWidget* tests_;
    QTableWidget* modules_;
    QLabel* name_;
    QPlainTextEdit* source_;
    QComboBox* kind_;
    QTableWidget* missed_;
};

}  // namespace app
