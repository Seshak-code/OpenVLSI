#include "app/jobs_panel.h"
#include "app/ui_commands.h"

#include <QFontDatabase>
#include <QHeaderView>
#include <QJsonArray>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace app {

namespace {
QString duration(double s) {
    const qint64 t = qint64(s);
    return t < 60 ? QString("%1 s").arg(t) : t < 3600 ? QString("%1 min %2 s").arg(t / 60).arg(t % 60) : QString("%1 h %2 min").arg(t / 3600).arg(t / 60 % 60);
}
}  // namespace

JobsPanel::JobsPanel(Session& session, std::function<void(const QString&, bool)> tell, QWidget* parent) : QWidget(parent), session_(session), tell_(std::move(tell)) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* split = new QSplitter(Qt::Horizontal, this);
    list_ = new QTreeWidget(split);
    list_->setHeaderLabels({"Job", "On", "State", "Time"});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAccessibleName("Jobs");
    auto* right = new QWidget(split);
    auto* column = new QVBoxLayout(right);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(0);
    log_ = new QPlainTextEdit(right);
    log_->setReadOnly(true);
    log_->setMaximumBlockCount(20000);
    log_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    log_->setAccessibleName("Job log");
    log_->setPlaceholderText("Choose a job to watch what it prints");
    stop_ = new QPushButton("Stop Job", right);
    stop_->setToolTip("Stops the chosen job, if this window started it");
    stop_->setEnabled(false);
    column->addWidget(log_);
    column->addWidget(stop_, 0, Qt::AlignRight);
    connect(stop_, &QPushButton::clicked, this, [this] {
        const cmd::Result r = session_.call("job_stop", {{"job", shown_}});
        if (!r.ok) tell_(r.error, true);
    });
    bindActions(this, {{"Stop Job", "job_stop"}});
    split->setSizes({580, 560});
    split->setChildrenCollapsible(false);
    layout->addWidget(split);
    connect(list_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
        const QString job = item ? item->data(0, Qt::UserRole).toString() : QString();
        if (job == shown_) return;
        shown_ = job;
        next_ = -1;
        log_->clear();
        stop_->setEnabled(states_.count(shown_) && states_[shown_] == "running");
        follow();
    });
    connect(list_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item) { emit opened(item->data(0, Qt::UserRole).toString()); });
    auto* poll = new QTimer(this);
    poll->setInterval(1000);
    connect(poll, &QTimer::timeout, this, [this, tick = 0]() mutable {
        if (isVisible() || ++tick % 5 == 0) refresh();  // out of sight, only to tell what started and ended
    });
    poll->start();
    refresh();
}

QString JobsPanel::logText() const { return log_->toPlainText(); }

bool JobsPanel::select(const QString& job) {
    refresh();
    for (int k = 0; k < list_->topLevelItemCount(); ++k)
        if (list_->topLevelItem(k)->data(0, Qt::UserRole) == job) {
            list_->setCurrentItem(list_->topLevelItem(k));
            return true;
        }
    return false;
}

void JobsPanel::refresh() {
    const cmd::Result r = session_.call("jobs_list");
    if (!r.ok) return;
    const QJsonArray jobs = r.value.toArray();
    int running = 0;
    const bool chosen = !shown_.isEmpty();
    QTreeWidgetItem* keep = nullptr;
    while (list_->topLevelItemCount() > jobs.size()) delete list_->takeTopLevelItem(list_->topLevelItemCount() - 1);
    list_->blockSignals(true);  // rows change under the selection; the job chosen stays chosen
    for (int k = 0; k < jobs.size(); ++k) {
        const QJsonObject j = jobs[k].toObject();
        const QString id = j["job"].toString(), state = j["state"].toString(), result = j["result"].toString(), stage = j["stage"].toString();
        auto* item = k < list_->topLevelItemCount() ? list_->topLevelItem(k) : new QTreeWidgetItem(list_);
        const QString text = state == "running" ? (stage.isEmpty() ? state : state + ": " + stage) : result.isEmpty() || state != "done" ? state : result;
        const QString cells[] = {j["kind"].toString(), j["name"].toString(), text, j.contains("elapsed_s") ? duration(j["elapsed_s"].toDouble()) : QString()};
        for (int c = 0; c < 4; ++c)
            if (item->text(c) != cells[c]) item->setText(c, cells[c]);
        item->setData(0, Qt::UserRole, id);
        const QString tip = j["error"].toString().isEmpty() ? id : id + "\n" + j["error"].toString();
        for (int c = 0; c < 4; ++c) item->setToolTip(c, tip);
        if (id == shown_) keep = item;
        running += state == "running";

        const auto was = states_.find(id);
        const bool known = was != states_.end();
        const QString what = j["kind"].toString() + " " + j["name"].toString() + " (" + id + ")";
        if (!first_ && state == "running" && (!known || was->second != "running")) tell_(what + " started", false);
        if (!first_ && state != "running" && (known ? was->second == "running" : true)) {
            const bool bad = state != "done" || result == "failed" || result == "does not match" || result == "differs";
            tell_(what + " " + (result.isEmpty() || state != "done" ? state : result) + (j.contains("elapsed_s") ? " after " + duration(j["elapsed_s"].toDouble()) : QString()) +
                      (j["error"].toString().isEmpty() ? QString() : ": " + j["error"].toString()), bad);
        }
        states_[id] = state;
    }
    if (keep) list_->setCurrentItem(keep);
    else if (!chosen && list_->topLevelItemCount()) list_->setCurrentItem(nullptr);
    list_->blockSignals(false);
    for (int c = 0; c < 4; ++c) list_->resizeColumnToContents(c);
    first_ = false;
    stop_->setEnabled(states_.count(shown_) && states_[shown_] == "running");
    if (running != running_) emit runningChanged(running_ = running);
    if (isVisible() && !shown_.isEmpty()) follow();
}

void JobsPanel::follow() {
    if (shown_.isEmpty()) return;
    QJsonObject args{{"job", shown_}};
    if (next_ >= 0) args["from"] = next_;
    const cmd::Result r = session_.call("job_log", args);
    if (!r.ok) {
        if (next_ < 0) log_->setPlainText(r.error);
        return;
    }
    const QString text = r.value.toObject()["text"].toString();
    next_ = r.value.toObject()["next"].toInteger();
    if (text.isEmpty()) return;
    QScrollBar* bar = log_->verticalScrollBar();
    const bool atEnd = bar->value() >= bar->maximum() - 2;  // reading further up is left alone
    QTextCursor end(log_->document());
    end.movePosition(QTextCursor::End);
    end.insertText(text);
    if (atEnd) bar->setValue(bar->maximum());
}

}  // namespace app
