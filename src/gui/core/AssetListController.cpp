#include "AssetListController.hpp"
#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace assetstudio::gui {
void AssetListController::reset(const unity::AssetDatabase &db) {
    db_ = &db;
    order_.clear();
    order_.reserve(db.records().size());
    for (auto &r : db.records())
        order_.push_back(&r);
    visible_ = order_;
    selection_.clear();
    filter_ = {};
}

void AssetListController::sort(Column column, bool ascending) {
    auto by = [&](auto projection) {
        std::ranges::sort(order_, [&](auto a, auto b) {
            auto cmp = std::invoke(projection, *a) <=> std::invoke(projection, *b);
            if (cmp == 0)
                return a->asset_id < b->asset_id;
            return ascending ? cmp < 0 : cmp > 0;
        });
    };
    switch (column) {
    case Column::Name: by(&Record::name); break;
    case Column::Type: by(&Record::class_name); break;
    case Column::Container: by(&Record::container); break;
    case Column::PathID: by(&Record::path_id); break;
    case Column::Size: by(&Record::serialized_size); break;
    case Column::Version: {
        std::unordered_map<std::string_view, unity::UnityVersion> versions;
        for (auto r : order_)
            if (!versions.contains(r->unity_version))
                versions.emplace(r->unity_version, unity::UnityVersion::parse(r->unity_version).value_or(unity::UnityVersion{}));
        by([&](const Record &r) { return std::tie(versions.at(r.unity_version), r.unity_version); });
        break;
    }
    }
    filter(filter_);
}

core::VoidResult AssetListController::filter(AssetFilter f) {
    // Use the database's bounded regex implementation and retain the current sort order.
    std::vector<bool> matching;
    if (f.regex && !f.search.empty()) {
        unity::AssetQuery query;
        query.name_regex = f.search;
        query.path_id = f.path_id;
        query.type = f.type;
        auto result = db_->query(query);
        if (!result)
            return std::unexpected(result.error());
        matching.resize(order_.size() + 1);
        for (auto r : *result)
            matching[r->asset_id] = true;
    }
    auto contains = [](std::string_view haystack, std::string_view needle) {
        auto equal = [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); };
        return needle.empty() || std::search(haystack.begin(), haystack.end(), needle.begin(),
                                             needle.end(), equal) != haystack.end();
    };
    visible_.clear();
    for (auto r : order_) {
        if ((f.path_id && *f.path_id != r->path_id) || (!f.type.empty() && r->class_name != f.type) ||
            !contains(r->container, f.container))
            continue;
        if (matching.empty() ? contains(r->name, f.search) : matching[r->asset_id])
            visible_.push_back(r);
    }
    filter_ = std::move(f);
    return {};
}

std::span<const unity::AssetRecord *const> AssetListController::page(size_t offset, size_t count) const {
    if (offset >= size())
        return {};
    return {visible_.data() + offset, std::min(count, size() - offset)};
}

void AssetListController::select(uint64_t id, bool selected) {
    if (selected && id && id <= order_.size())
        selection_.insert(id);
    else
        selection_.erase(id);
}
}
