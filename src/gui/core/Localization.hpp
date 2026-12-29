#pragma once
#include "core/Error.hpp"
#include <filesystem>
#include <map>

namespace assetstudio::gui {
class Localization {
    using Catalog = std::map<std::string, std::string, std::less<>>;
    Catalog messages_;
  public:
    using Arguments = std::map<std::string, std::string, std::less<>>;
    core::VoidResult load(const std::filesystem::path &directory, std::string_view language);
    std::string text(std::string_view key, const Arguments &args = {}) const;
};
}
