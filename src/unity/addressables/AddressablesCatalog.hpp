#pragma once
#include "core/Error.hpp"
#include <filesystem>
#include <map>
#include <vector>

namespace assetstudio::unity {
class AddressablesCatalog {
  public:
    struct Location {
        std::string internal_id, address, provider, resource_type, extra_data;
        std::vector<std::string> labels;
        std::vector<size_t> dependencies;
    };
    struct LayoutSummary {
        size_t groups = 0, bundles = 0, assets = 0;
    };
    std::string locator_id;
    std::vector<Location> locations;
    LayoutSummary layout;
    static core::Result<AddressablesCatalog> parse(std::string_view json);
    static core::Result<AddressablesCatalog> load(const std::filesystem::path &);
    const Location *find(std::string_view path, std::string_view bundle = {}) const;

  private:
    friend struct AddressablesCatalogAccess;
    std::map<std::string, std::vector<size_t>, std::less<>> index_;
};
} // namespace assetstudio::unity
