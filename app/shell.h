#pragma once
// The one window: a rail of the design's stages, their navigators, the open tools in tabs, and the command window below.
// Tools are the same widgets the rest of the app uses; the shell hosts them through Ciw::setHost, and merges the active
// tool's menus into the menu bar, so only that tool's keys are live. It adds a command palette over the registry and
// keeps the commands a script needs to drive it (ui_theme, ui_tabs, ui_show).
#include "app/ciw.h"
#include "app/theme.h"

#include <QMainWindow>
#include <QPointer>

#include <map>

class QLabel;
class QMenu;
class QSplitter;
class QStackedWidget;
class QTabWidget;
class QToolButton;
class QVBoxLayout;

namespace app {

class CommandForm;
class Console;
class CommandPalette;
class JobsPanel;
class ImplementPanel;
class TestPanel;
class VerifyPanel;
class RtlPanel;
class Navigator;

class Shell : public QMainWindow {
    Q_OBJECT
public:
    explicit Shell(Session& session, QWidget* parent = nullptr);
    Ciw* ciw() const { return ciw_; }
    JobsPanel* jobs() const { return jobs_; }
    void showJobs(const QString& job = {});  // the bottom panel's Jobs tab, one chosen when named; throws when it is not there
    QTabWidget* tabs() const { return tabs_; }
    Navigator* navigator() const { return design_; }
    Navigator* simulations() const { return simulate_; }
    ImplementPanel* implementPanel() const { return implement_; }
    TestPanel* testPanel() const { return test_; }
    VerifyPanel* verifyPanel() const { return verify_; }
    RtlPanel* rtlPanel() const { return rtl_; }
    int stageIndex(const QString& name) const;
    QWidget* current() const;              // the active tool; null on the start page
    QStringList tabTitles() const;
    QMenu* themeMenu() const { return themeMenu_; }
    CommandPalette* newPalette();          // what Cmd+K shows
    bool runForm(const QString& command, const QJsonObject& prefill = {});  // no parameters: runs it; else its form
    void showConsole(bool on);
    QString stageName() const;
    bool sidePanelVisible() const;
    void setSidePanelVisible(bool on);
    void closeTabAt(int index, bool discard = false) {
        letGo(discard);
        closeTab(index);
        letGo(false);
    }
    void letGo(bool discard) { discard_ = discard; }  // unsaved text goes without asking
    static bool unsaved(QWidget* tool);  // it holds text typed and not saved
    void showLibraryManager();
    QJsonObject currentContext() const { return context(); }
    QString apiEndpoint() const;
    QWidget* railButton(const QString& stage) const;
    QWidget* consoleRailButton() const;
    bool consoleVisible() const;
    void showStage(int stage);             // 0 design, 1 rtl, 2 simulate, 3 implement, 4 verify, 5 test (kStages)
    QStringList recentViews() const;
    QStringList menuTitles() const;
    // Menu items of the user's own, kept beside the workspace (<workspace>.menus.json): {menu, text, command, arguments, key, form}. In a menu that is there
    // always (File, Tools, Options, Window, Help), or in one of their own before Tools
    QJsonArray menuItems() const { return menuItems_; }
    void setMenuItem(const QJsonObject& item);  // in place of one of the same menu and text; throws what is wrong with it
    void removeMenuItem(const QString& menu, const QString& text);

protected:
    void closeEvent(QCloseEvent* e) override;

private:
    std::map<QString, QPointer<Console>> consoles_;  // "tcl", "python"
    void host(QWidget* tool);
    void adopt(QWidget* tool);
    void closeTab(int index);
    bool discard_ = false;
    bool mayClose(QWidget* tool);
    void rebuildMenus();
    void refreshIcons();
    void refreshStart();
    void updateCrumb();
    void openPalette();
    void noteRecent(const QString& path);
    void loadMenuItems();
    void saveMenuItems();
    void addMenuItems();
    void runMenuItem(const QJsonObject& item);
    QJsonObject context() const;  // the selection, for prefilling a form

    Session& session_;
    Ciw* ciw_;
    QTabWidget* bottom_ = nullptr;  // the command window and the jobs
    JobsPanel* jobs_ = nullptr;
    QTabWidget* tabs_;
    QStackedWidget* panels_;
    Navigator *design_, *simulate_;
    ImplementPanel* implement_ = nullptr;
    TestPanel* test_ = nullptr;
    VerifyPanel* verify_ = nullptr;
    RtlPanel* rtl_ = nullptr;
    class ApiServer* api_ = nullptr;
    QSplitter *outer_, *inner_;
    QWidget* start_;
    QVBoxLayout* recentList_;
    QLabel *crumb_, *startWorkspace_;
    std::vector<QToolButton*> stages_;
    QToolButton *consoleButton_, *search_;
    QJsonArray menuItems_;
    std::vector<QPointer<QAction>> menuActions_;  // theirs, and
    std::vector<QPointer<QMenu>> ownMenus_;       // the menus made for them
    QMenu *fileMenu_, *viewMenu_, *goMenu_, *themeMenu_, *toolsMenu_, *optionsMenu_, *helpMenu_;
};

}  // namespace app
