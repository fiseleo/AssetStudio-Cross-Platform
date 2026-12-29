#include "TypeTreeWidget.hpp"

namespace assetstudio::gui {
TypeTreeWidget::TypeTreeWidget(QWidget *parent) : QTreeWidget(parent) {
    setColumnCount(2);
    setHeaderHidden(true);
    setUniformRowHeights(true);
    setColumnWidth(0, 240);
}
void TypeTreeWidget::display(const InspectorModel &model) {
    clear();
    std::vector<QTreeWidgetItem *> items;
    for (auto &node : model.tree) {
        auto parentItem = node.parent < items.size() ? items[node.parent] : invisibleRootItem();
        auto &f = node.field;
        items.push_back(new QTreeWidgetItem(parentItem, {QString::fromStdString(f.type + " " + f.name),
                                                        QString::number(f.byte_size)}));
    }
    expandToDepth(0);
}
}
