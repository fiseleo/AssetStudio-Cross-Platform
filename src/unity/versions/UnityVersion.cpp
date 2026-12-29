#include "UnityVersion.hpp"
#include <charconv>
#include <tuple>
namespace assetstudio::unity {
constexpr std::string_view stages = "abcfp";
std::strong_ordering UnityVersion::operator<=>(const UnityVersion &other) const {
    auto key = [](const UnityVersion &v) {
        return std::tuple(v.major, v.minor, v.build, stages.find(v.release_type), v.revision);
    };
    return key(*this) <=> key(other);
}
core::Result<UnityVersion> UnityVersion::parse(std::string_view s) {
    auto number = [&](int &value) {
        if (s.empty() || s.front() < '0' || s.front() > '9')
            return false;
        auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), value);
        s.remove_prefix(static_cast<size_t>(end - s.data()));
        return err == std::errc{};
    };
    auto dot = [&] {
        if (!s.starts_with('.'))
            return false;
        s.remove_prefix(1);
        return true;
    };
    UnityVersion v;
    if (number(v.major) && dot() && number(v.minor) && (s.empty() || (dot() && number(v.build)))) {
        if (s.empty())
            return v;
        if (stages.contains(s.front())) {
            v.release_type = s.front();
            s.remove_prefix(1);
            if (number(v.revision) && s.empty())
                return v;
        }
    }
    return std::unexpected(core::Error{core::ErrorCode::ParseError, "Invalid Unity version"});
}
} // namespace assetstudio::unity
