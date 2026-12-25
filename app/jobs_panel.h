#pragma once
// The jobs of the workspace, beside the command log: each run with its state and time, and the chosen one's output as it is printed, whoever
// started it. What starts and ends is told to `tell` (the command window's log).
#include "app/session.h"

#include <QWidget>

#include <functional>
#include <map>

class QPlainTextEdit;
class QPushButton;
class QTreeWidget;

namespace app {

class JobsPanel : public QWidget {
    Q_OBJECT
public:
    JobsPanel(Session& session, std::function<void(const QString& text, bool bad)> tell, QWidget* parent = nullptr);
    void refresh();
    bool select(const QString& job);  // false: no such job in the list
    QString logText() const;
    QTreeWidget* list() const { return list_; }

signals:
    void runningChanged(int running);
    void opened(const QString& job);  // a double click: its own view, if it has one

private:
    void follow();  // the chosen job's new output
    Session& session_;
    std::function<void(const QString&, bool)> tell_;
    QTreeWidget* list_;
    QPlainTextEdit* log_;
    QPushButton* stop_;
    QString shown_;    // the job in the log
    qint64 next_ = -1;  // where its output was read to; -1 nothing yet
    std::map<QString, QString> states_;  // job -> its last state, to tell a change
    bool first_ = true;
    int running_ = 0;
};

}  // namespace app
