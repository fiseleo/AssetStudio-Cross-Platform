#pragma once
#include "gui/core/AssetListController.hpp"
#include "Translation.hpp"
#include <QAbstractTableModel>

namespace assetstudio::gui {
class AssetTableModel final : public QAbstractTableModel {
    AssetListController &list_;
    const Localization &language_;
    int column_ = 0;
    Qt::SortOrder order_ = Qt::AscendingOrder;
  public:
    AssetTableModel(AssetListController &, const Localization &, QObject *);
    int rowCount(const QModelIndex & = {}) const override;
    int columnCount(const QModelIndex & = {}) const override;
    QVariant data(const QModelIndex &, int role = Qt::DisplayRole) const override;
    QVariant headerData(int, Qt::Orientation, int role = Qt::DisplayRole) const override;
    void sort(int, Qt::SortOrder) override;
    void reset(const unity::AssetDatabase &);
    core::VoidResult filter(AssetFilter);
    void translate() { emit headerDataChanged(Qt::Horizontal, 0, 5); }
};
}
