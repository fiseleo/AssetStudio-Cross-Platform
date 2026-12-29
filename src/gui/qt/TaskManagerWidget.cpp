#include "TaskManagerWidget.hpp"
#include <QHeaderView>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace assetstudio::gui {
TaskManagerWidget::TaskManagerWidget(GuiTaskManager &manager, QWidget *parent) : QWidget(parent) {
    auto layout = new QVBoxLayout(this);
    tree_ = new QTreeWidget;
    tree_->setColumnCount(3);
    tree_->setHeaderHidden(true);
    tree_->setRootIsDecorated(false);
    tree_->header()->setStretchLastSection(false);
    tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    cancel_ = new QPushButton;
    layout->addWidget(tree_);
    layout->addWidget(cancel_);
    connect(cancel_, &QPushButton::clicked, this, [this, &manager] {
        if (auto item = tree_->currentItem())
            manager.cancel(item->data(0, Qt::UserRole).toULongLong());
    });
}
void TaskManagerWidget::display(const std::vector<JobInfo> &jobs, const Localization &l) {
    cancel_->setText(qtext(l, "export.cancel"));
    for (auto &job : jobs) {
        auto item = tree_->topLevelItem(int(job.id - 1));
        if (!item) {
            item = new QTreeWidgetItem(tree_);
            item->setData(0, Qt::UserRole, qulonglong(job.id));
            tree_->setCurrentItem(item);
        }
        static constexpr const char *symbols[]{"…", "▶", "✓", "×", "!"};
        item->setText(0, QString::fromStdString(job.label));
        item->setText(1, QString::number(int(job.progress * 100)) + "%");
        item->setText(2, QString::fromUtf8(symbols[size_t(job.status)]) + QString::fromStdString(job.error));
        item->setToolTip(2, item->text(2));
    }
}
}
