#include "AssetTableModel.hpp"

namespace assetstudio::gui {
AssetTableModel::AssetTableModel(AssetListController &list, const Localization &l, QObject *owner)
    : QAbstractTableModel(owner), list_(list), language_(l) {}

int AssetTableModel::rowCount(const QModelIndex &p) const {
    return p.isValid() ? 0 : int(std::min<size_t>(INT_MAX, list_.size()));
}
int AssetTableModel::columnCount(const QModelIndex &p) const { return p.isValid() ? 0 : 6; }

QVariant AssetTableModel::data(const QModelIndex &idx, int role) const {
    if (role != Qt::DisplayRole || !idx.isValid() || idx.model() != this || idx.row() >= rowCount())
        return {};
    auto &r = list_.at(size_t(idx.row()));
    switch (Column(idx.column())) {
    case Column::Name: return QString::fromStdString(r.name);
    case Column::Type: return QString::fromStdString(r.class_name);
    case Column::Container: return QString::fromStdString(r.container);
    case Column::PathID: return qlonglong(r.path_id);
    case Column::Size: return r.serialized_size;
    case Column::Version: return QString::fromStdString(r.unity_version);
    }
    return {};
}

QVariant AssetTableModel::headerData(int i, Qt::Orientation orientation, int role) const {
    static constexpr const char *keys[]{"column.name", "column.type", "column.container",
                                       "column.path_id", "column.size", "column.version"};
    if (role == Qt::DisplayRole && orientation == Qt::Horizontal && i >= 0 && i < 6)
        return qtext(language_, keys[i]);
    return QAbstractTableModel::headerData(i, orientation, role);
}

void AssetTableModel::sort(int column, Qt::SortOrder order) {
    if (column < 0 || column >= columnCount())
        return;
    beginResetModel();
    column_ = column;
    order_ = order;
    list_.sort(Column(column), order == Qt::AscendingOrder);
    endResetModel();
}
void AssetTableModel::reset(const unity::AssetDatabase &db) {
    beginResetModel();
    list_.reset(db);
    list_.sort(Column(column_), order_ == Qt::AscendingOrder);
    endResetModel();
}
core::VoidResult AssetTableModel::filter(AssetFilter f) {
    beginResetModel();
    auto result = list_.filter(std::move(f));
    endResetModel();
    return result;
}
}
