#pragma once
#include "gui/core/GuiTaskManager.hpp"
#include "Translation.hpp"
#include <QWidget>
class QTreeWidget;
class QPushButton;

namespace assetstudio::gui {
class TaskManagerWidget final : public QWidget {
    QTreeWidget *tree_;
    QPushButton *cancel_;
  public:
    explicit TaskManagerWidget(GuiTaskManager &, QWidget *parent = nullptr);
    void display(const std::vector<JobInfo> &, const Localization &);
};
}
