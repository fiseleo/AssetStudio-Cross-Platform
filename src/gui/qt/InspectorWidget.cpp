#include "InspectorWidget.hpp"
#include <QHeaderView>

namespace assetstudio::gui {
InspectorWidget::InspectorWidget(QWidget *parent) : QTreeWidget(parent) {
    setColumnCount(2);
    setHeaderHidden(true);
    setRootIsDecorated(false);
    setAlternatingRowColors(true);
    header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
}
void InspectorWidget::display(const InspectorModel &model) {
    clear();
    for (auto &row : model.properties) {
        auto item = new QTreeWidgetItem(this, {QString::fromStdString(row.name), QString::fromStdString(row.value)});
        item->setToolTip(1, item->text(1));
    }
    if (!model.diagnostic.empty())
        new QTreeWidgetItem(this, {"!", QString::fromStdString(model.diagnostic)});
}
}
