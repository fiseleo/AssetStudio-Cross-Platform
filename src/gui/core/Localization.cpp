#include "Localization.hpp"
#include <fstream>
#include <nlohmann/json.hpp>

namespace assetstudio::gui {
core::VoidResult Localization::load(const std::filesystem::path &dir, std::string_view language) {
    Catalog next;
    auto read = [&](const std::string &locale) {
        std::ifstream input(dir / (locale + ".json"));
        if (!input)
            return false;
        auto json = nlohmann::json::parse(input, nullptr, false);
        if (!json.is_object())
            return false;
        for (auto &[key, value] : json.items())
            if (value.is_string())
                next[key] = value.get<std::string>();
        return true;
    };
    if (!read("en_US"))
        return std::unexpected(core::Error{core::ErrorCode::ParseError, "Cannot load en_US.json", dir.string()});
    if (language != "en_US" && language.size() <= 32 &&
        language.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-0123456789") ==
            std::string_view::npos)
        read(std::string(language));
    messages_ = std::move(next);
    return {};
}

std::string Localization::text(std::string_view key, const Arguments &args) const {
    auto it = messages_.find(key);
    if (it == messages_.end())
        return std::string(key);
    std::string_view rest = it->second;
    std::string result;
    while (!args.empty()) {
        auto start = rest.find('{');
        if (start == rest.npos)
            break;
        auto end = rest.find('}', start);
        if (end == rest.npos)
            break;
        result += rest.substr(0, start);
        auto arg = args.find(rest.substr(start + 1, end - start - 1));
        if (arg == args.end())
            result += rest.substr(start, end - start + 1);
        else
            result += arg->second;
        rest.remove_prefix(end + 1);
    }
    result += rest;
    return result;
}
}
