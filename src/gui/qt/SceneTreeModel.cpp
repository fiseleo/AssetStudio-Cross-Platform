#include "SceneTreeModel.hpp"

namespace assetstudio::gui {
QModelIndex SceneTreeModel::index(int row, int column, const QModelIndex &p) const {
    if (!hasIndex(row, column, p))
        return {};
    auto &items = p.isValid() ? scene_.nodes[p.internalId()].children : scene_.roots;
    return createIndex(row, column, quintptr(items[size_t(row)]));
}

QModelIndex SceneTreeModel::parent(const QModelIndex &idx) const {
    if (!idx.isValid() || idx.model() != this)
        return {};
    auto p = scene_.nodes[idx.internalId()].parent;
    return p == SIZE_MAX ? QModelIndex{} : createIndex(int(scene_.nodes[p].row), 0, quintptr(p));
}

int SceneTreeModel::rowCount(const QModelIndex &p) const {
    if (!p.isValid())
        return int(scene_.roots.size());
    return p.model() == this && p.column() == 0 ? int(scene_.nodes[p.internalId()].children.size()) : 0;
}

QVariant SceneTreeModel::data(const QModelIndex &idx, int role) const {
    if (!idx.isValid() || idx.model() != this)
        return {};
    auto &node = scene_.nodes[idx.internalId()];
    if (role == Qt::DisplayRole)
        return QString::fromStdString(node.name);
    if (role == Qt::UserRole)
        return qulonglong(node.asset_id);
    return {};
}
void SceneTreeModel::reset(SceneHierarchy scene) {
    beginResetModel();
    scene_ = std::move(scene);
    endResetModel();
}
}
