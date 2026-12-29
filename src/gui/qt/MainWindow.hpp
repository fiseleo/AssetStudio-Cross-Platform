#pragma once
#include "gui/core/AppSettings.hpp"
#include "gui/core/AssetListController.hpp"
#include "gui/core/GuiTaskManager.hpp"
#include "Translation.hpp"
#include <QMainWindow>

class QComboBox;
class QCheckBox;
class QLineEdit;
class QTableView;
class QTimer;

namespace assetstudio::gui {
class AssetTableModel;
class SceneTreeModel;
class PreviewWidget;
class InspectorWidget;
class TypeTreeWidget;
class DumpViewerWidget;
class TaskManagerWidget;
class LogViewerWidget;

class MainWindow final : public QMainWindow {
  public:
    MainWindow(AppSettings, Localization, std::filesystem::path catalogs, std::filesystem::path config);
    void open(const QStringList &paths);
  private:
    void dragEnterEvent(QDragEnterEvent *) override;
    void dropEvent(QDropEvent *) override;
    void translate();
    void settings();
    void saveSettings();
    void filter();
    void restoreSelection();
    void inspect(uint64_t);
    void exportAssets();
    void poll();
    void message(const QString &);
    uint64_t run(std::string, GuiTaskManager::Job, std::function<void(const JobInfo &)>);

    AppSettings settings_;
    Localization l_;
    std::filesystem::path catalogs_, config_;
    std::shared_ptr<unity::AssetDatabase> db_ = std::make_shared<unity::AssetDatabase>();
    AssetListController list_{*db_};
    AssetTableModel *tableModel_;
    SceneTreeModel *treeModel_;
    QTableView *table_;
    QLineEdit *search_, *container_, *pathId_;
    QComboBox *type_;
    QCheckBox *regex_;
    QAction *export_;
    PreviewWidget *preview_;
    InspectorWidget *inspector_;
    TypeTreeWidget *tree_;
    DumpViewerWidget *dump_;
    TaskManagerWidget *tasks_;
    LogViewerWidget *logs_;
    QTimer *timer_;
    std::vector<std::function<void()>> translations_;
    std::map<uint64_t, std::function<void(const JobInfo &)>> pending_;
    uint64_t loading_ = 0, inspecting_ = 0, hexJob_ = 0, current_ = 0;
    // AssetDatabase's object cache is mutable. All object access uses one worker.
    GuiTaskManager jobs_{1};
};
}
