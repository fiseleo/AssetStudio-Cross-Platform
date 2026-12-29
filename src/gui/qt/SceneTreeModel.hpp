#pragma once
#include "gui/core/SceneHierarchyBuilder.hpp"
#include <QAbstractItemModel>

namespace assetstudio::gui {
class SceneTreeModel final : public QAbstractItemModel {
    SceneHierarchy scene_;
  public:
    using QAbstractItemModel::QAbstractItemModel;
    QModelIndex index(int, int, const QModelIndex & = {}) const override;
    QModelIndex parent(const QModelIndex &) const override;
    int rowCount(const QModelIndex & = {}) const override;
    int columnCount(const QModelIndex & = {}) const override { return 1; }
    QVariant data(const QModelIndex &, int role = Qt::DisplayRole) const override;
    void reset(SceneHierarchy);
};
}
