#include "app/coverage_view.h"

#include "app/rtl_stage.h"
#include "app/theme.h"

#include <QComboBox>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QSplitter>
#include <QTableWidget>
#include <QTextBlock>
#include <QVBoxLayout>

namespace app {

namespace {
const std::vector<std::pair<QString, QString>> kKinds{{"line", "Lines"}, {"branch", "Branches"}, {"expr", "Conditions"}, {"toggle", "Signal bits"}, {"fsm_state", "States"}, {"fsm_arc", "State changes"}, {"user", "Cover statements"}};

QString percent(const QJsonObject& coverage, const QString& kind) {
    const QJsonObject k = coverage[kind].toObject();
    return k.isEmpty() ? QString() : QString("%1 %").arg(k["percent"].toDouble(), 0, 'f', k["hit"] == k["of"] ? 0 : 1);
}

QTableWidget* tableIn(QWidget* parent, const QString& name) {
    auto* t = new QTableWidget(parent);
    t->setAccessibleName(name);
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setSelectionMode(QAbstractItemView::SingleSelection);
    t->setProperty("api", "coverage_view_show");
    t->verticalHeader()->setVisible(false);
    t->verticalHeader()->setDefaultSectionSize(24);
    t->horizontalHeader()->setStretchLastSection(true);
    return t;
}
}  // namespace

CoverageView::CoverageView(Session& session, const QStringList& runs, QWidget* parent) : QMainWindow(parent, Qt::Window), session_(session), runs_(runs) {
    setWindowTitle("Coverage: " + runs.value(0));
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(14, 10, 14, 6);
    layout->setSpacing(8);
    title_ = new QLabel(central);
    QFont big = title_->font();
    big.setPixelSize(15);
    big.setWeight(QFont::DemiBold);
    title_->setFont(big);
    summary_ = new QLabel(central);
    summary_->setWordWrap(true);
    summary_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    summary_->setAccessibleName("Summary");
    layout->addWidget(title_);
    layout->addWidget(summary_);

    auto* split = new QSplitter(Qt::Horizontal, central);
    auto* left = new QSplitter(Qt::Vertical, split);
    tests_ = new QListWidget(left);
    tests_->setAccessibleName("Tests counted");
    tests_->setProperty("api", "coverage_view");
    tests_->setToolTip("The tests of these files that counted coverage: those ticked are added up");
    modules_ = tableIn(left, "Modules");
    left->setStretchFactor(0, 1);
    left->setStretchFactor(1, 3);
    auto* right = new QSplitter(Qt::Vertical, split);
    auto* code = new QWidget(right);
    auto* codeLayout = new QVBoxLayout(code);
    codeLayout->setContentsMargins(0, 0, 0, 0);
    codeLayout->setSpacing(4);
    name_ = new QLabel(code);
    source_ = new QPlainTextEdit(code);
    source_->setReadOnly(true);
    source_->setLineWrapMode(QPlainTextEdit::NoWrap);
    source_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    source_->setAccessibleName("Source with how often each line ran");
    highlightVerilog(source_->document());
    codeLayout->addWidget(name_);
    codeLayout->addWidget(source_, 1);
    auto* never = new QWidget(right);
    auto* neverLayout = new QVBoxLayout(never);
    neverLayout->setContentsMargins(0, 0, 0, 0);
    neverLayout->setSpacing(4);
    auto* bar = new QHBoxLayout;
    bar->addWidget(new QLabel("What never happened", never));
    kind_ = new QComboBox(never);
    kind_->setAccessibleName("Kind");
    kind_->setProperty("api", "test_coverage");
    kind_->addItem("All", QString());
    for (const auto& [kind, name] : kKinds) kind_->addItem(name, kind);
    bar->addWidget(kind_);
    bar->addStretch(1);
    neverLayout->addLayout(bar);
    missed_ = tableIn(never, "What never happened");
    neverLayout->addWidget(missed_, 1);
    right->setStretchFactor(0, 3);
    right->setStretchFactor(1, 2);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 5);
    split->setSizes({360, 900});
    split->setChildrenCollapsible(false);
    layout->addWidget(split, 1);
    setCentralWidget(central);

    connect(tests_, &QListWidget::itemChanged, this, [this] {
        if (filling_) return;
        QStringList ticked;
        for (int k = 0; k < tests_->count(); ++k)
            if (tests_->item(k)->checkState() == Qt::Checked) ticked << tests_->item(k)->text();
        if (ticked.isEmpty()) return listRuns();  // one at least
        runs_ = ticked;
        refresh();
    });
    for (QTableWidget* t : {modules_, missed_})
        connect(t, &QTableWidget::itemSelectionChanged, this, [this, t] {
            const auto* item = t->currentRow() < 0 ? nullptr : t->item(t->currentRow(), 0);
            if (item && !filling_) showLine(item->data(Qt::UserRole).toString(), item->data(Qt::UserRole + 1).toInt());
        });
    connect(kind_, &QComboBox::currentIndexChanged, this, [this] {
        for (int k = 0; k < missed_->rowCount(); ++k) missed_->setRowHidden(k, !kind_->currentData().toString().isEmpty() && missed_->item(k, 0)->data(Qt::UserRole + 2) != kind_->currentData());
    });
    connect(static_cast<ThemeNotifier*>(Theme::notifier()), &ThemeNotifier::changed, this, [this] { refresh(); });
    setRuns(runs);
}

QStringList CoverageView::runs() const { return runs_; }
QString CoverageView::summary() const { return summary_->text(); }
int CoverageView::line() const { return source_->textCursor().blockNumber() + 1; }

void CoverageView::setRuns(const QStringList& runs) {
    runs_ = runs;
    listRuns();
    refresh();
}

void CoverageView::listRuns() {
    filling_ = true;
    tests_->clear();
    const QJsonArray all = session_.call("test_list").value.toArray();
    QJsonValue sources;
    for (const auto& r : all) if (r.toObject()["run"] == runs_.value(0)) sources = r.toObject()["sources"];
    for (const auto& r : all) {
        const QJsonObject o = r.toObject();
        if (!o["coverage"].toBool() || o["state"] != "done" || o["sources"] != sources) continue;
        auto* item = new QListWidgetItem(o["run"].toString(), tests_);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(runs_.contains(item->text()) ? Qt::Checked : Qt::Unchecked);
    }
    filling_ = false;
}

void CoverageView::refresh() {
    const Theme& t = Theme::current();
    const cmd::Result r = session_.call("test_coverage", {{"runs", QJsonArray::fromStringList(runs_)}, {"limit", 5000}});
    summary_->setStyleSheet(r.ok ? QString() : QString("color: %1;").arg(t.fail.name()));
    if (!r.ok) return summary_->setText(r.error);
    const QJsonObject o = r.value.toObject(), all = o["coverage"].toObject();
    title_->setText(runs_.size() == 1 ? "Coverage of " + runs_[0] : QString("Coverage of %1 tests together").arg(runs_.size()));
    QStringList parts;
    for (const auto& [kind, name] : kKinds)
        if (all.contains(kind)) parts << QString("%1 %2 (%3 of %4)").arg(name, percent(all, kind)).arg(all[kind].toObject()["hit"].toInt()).arg(all[kind].toObject()["of"].toInt());
    summary_->setText(parts.join("     "));

    filling_ = true;
    std::vector<std::pair<QString, QString>> kinds;
    for (const auto& k : kKinds) if (all.contains(k.first)) kinds.push_back(k);
    const QJsonArray modules = o["modules"].toArray(), missed = o["missed"].toArray();
    modules_->setColumnCount(int(kinds.size()) + 1);
    QStringList heads{"Module"};
    for (const auto& k : kinds) heads << k.second;
    modules_->setHorizontalHeaderLabels(heads);
    modules_->setRowCount(int(modules.size()));
    const auto lineOf = [](const QString& file, const QString& module) {  // where a module starts
        QFile f(file);
        if (!f.open(QIODevice::ReadOnly)) return 1;
        static const QRegularExpression head("^\\s*module\\s+(\\w+)");
        for (int n = 1; !f.atEnd(); ++n)
            if (head.match(QString::fromUtf8(f.readLine())).captured(1) == module) return n;
        return 1;
    };
    for (int k = 0; k < modules.size(); ++k) {
        const QJsonObject m = modules[k].toObject();
        auto* name = new QTableWidgetItem(m["module"].toString());
        name->setData(Qt::UserRole, m["file"].toString());
        name->setData(Qt::UserRole + 1, lineOf(m["file"].toString(), m["module"].toString()));
        modules_->setItem(k, 0, name);
        for (size_t c = 0; c < kinds.size(); ++c) {
            auto* cell = new QTableWidgetItem(percent(m["coverage"].toObject(), kinds[c].first));
            const double value = m["coverage"].toObject()[kinds[c].first].toObject()["percent"].toDouble();
            if (!cell->text().isEmpty()) cell->setForeground(value >= 100 ? t.pass : value >= 80 ? t.warn : t.fail);
            modules_->setItem(k, int(c) + 1, cell);
        }
    }
    modules_->resizeColumnsToContents();
    missed_->setColumnCount(3);
    missed_->setHorizontalHeaderLabels({"Where", "Module", "What"});
    missed_->setRowCount(int(missed.size()));
    for (int k = 0; k < missed.size(); ++k) {
        const QJsonObject m = missed[k].toObject();
        auto* where = new QTableWidgetItem(QString("%1:%2").arg(QFileInfo(m["file"].toString()).fileName()).arg(m["line"].toInt()));
        where->setData(Qt::UserRole, m["file"].toString());
        where->setData(Qt::UserRole + 1, m["line"].toInt());
        where->setData(Qt::UserRole + 2, m["kind"].toString());
        missed_->setItem(k, 0, where);
        missed_->setItem(k, 1, new QTableWidgetItem(m["module"].toString()));
        missed_->setItem(k, 2, new QTableWidgetItem(m["what"].toString()));
    }
    missed_->resizeColumnsToContents();
    filling_ = false;
    emit kind_->currentIndexChanged(kind_->currentIndex());
    const QString shown = file_.isEmpty() ? o["files"].toArray().at(0).toString() : file_;
    const int at = file_.isEmpty() ? 1 : line();
    file_.clear();  // its counts are new
    showLine(shown, at);
}

bool CoverageView::showLine(const QString& file, int line) {
    if (file != file_) {
        const cmd::Result r = session_.call("test_coverage", {{"runs", QJsonArray::fromStringList(runs_)}, {"file", file}, {"limit", 0}});
        QFile f(file);
        if (!r.ok || !f.open(QIODevice::ReadOnly)) return false;
        std::map<int, std::pair<double, double>> hits;
        for (const auto& l : r.value.toObject()["lines"].toArray()) hits[l.toObject()["line"].toInt()] = {l.toObject()["least"].toDouble(), l.toObject()["most"].toDouble()};
        const Theme& t = Theme::current();
        QString text;
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n');
        for (int n = 1; n <= lines.size(); ++n) {  // its number, how often it ran, the line
            const auto it = hits.find(n);
            text += QString("%1 %2  %3\n").arg(n, 5).arg(it == hits.end() ? QString() : QString::number(it->second.second, 'g', 7), 8).arg(lines[n - 1]);
        }
        source_->setPlainText(text);
        QList<QTextEdit::ExtraSelection> marks;
        for (const auto& [n, h] : hits) {
            QTextEdit::ExtraSelection s;
            QColor c = h.second <= 0 ? t.fail : h.first <= 0 ? t.warn : t.pass;
            c.setAlpha(h.second > 0 && h.first > 0 ? 28 : 70);
            s.format.setBackground(c);
            s.format.setProperty(QTextFormat::FullWidthSelection, true);
            s.cursor = QTextCursor(source_->document()->findBlockByNumber(n - 1));
            marks << s;
        }
        source_->setExtraSelections(marks);
        file_ = file;
        name_->setText(QFileInfo(file).fileName() + ":  its line, how often it ran, the source. Red never ran, orange ran in part.");
    }
    source_->setTextCursor(QTextCursor(source_->document()->findBlockByNumber(std::max(line, 1) - 1)));
    source_->centerCursor();
    return true;
}

}  // namespace app
