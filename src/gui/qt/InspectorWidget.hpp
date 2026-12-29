#pragma once
#include "gui/core/InspectorModel.hpp"
#include <QTreeWidget>

namespace assetstudio::gui {
class InspectorWidget final : public QTreeWidget {
  public:
    explicit InspectorWidget(QWidget *parent = nullptr);
    void display(const InspectorModel &);
};
}
