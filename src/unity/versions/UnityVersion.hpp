#pragma once
#include "core/Error.hpp"
#include <compare>
#include <string_view>

namespace assetstudio::unity {
struct UnityVersion {
    int major = 0, minor = 0, build = 0;
    char release_type = 'f';
    int revision = 0;
    static core::Result<UnityVersion> parse(std::string_view);
    std::strong_ordering operator<=>(const UnityVersion &) const;
    bool operator==(const UnityVersion &) const = default;
    bool at_least(int year, int update = 0, int patch = 0, char stage = 'a', int rev = 0) const {
        return *this >= UnityVersion{year, update, patch, stage, rev};
    }
};
} // namespace assetstudio::unity
