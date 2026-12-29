#pragma once
#include "gui/core/InspectorModel.hpp"
#include <QTreeWidget>

namespace assetstudio::gui {
class TypeTreeWidget final : public QTreeWidget {
  public:
    explicit TypeTreeWidget(QWidget *parent = nullptr);
    void display(const InspectorModel &);
};
}
