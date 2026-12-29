#pragma once
#include "unity/assets/AssetDatabase.hpp"
#include <unordered_set>

namespace assetstudio::gui {
enum class Column { Name, Type, Container, PathID, Size, Version };
struct AssetFilter {
    std::string search, type, container;
    std::optional<int64_t> path_id;
    bool regex = false;
};

class AssetListController {
    using Record = unity::AssetRecord;
    const unity::AssetDatabase *db_;
    std::vector<const Record *> order_, visible_;
    std::unordered_set<uint64_t> selection_;
    AssetFilter filter_;
  public:
    // The database must remain alive and unchanged until the next reset.
    explicit AssetListController(const unity::AssetDatabase &db) { reset(db); }
    void reset(const unity::AssetDatabase &);
    void sort(Column, bool ascending = true);
    core::VoidResult filter(AssetFilter);
    size_t size() const { return visible_.size(); }
    const Record &at(size_t row) const { return *visible_.at(row); }
    std::span<const Record *const> page(size_t offset, size_t count) const;
    void select(uint64_t id, bool selected = true);
    void clear_selection() { selection_.clear(); }
    const auto &selection() const { return selection_; }
};
}
