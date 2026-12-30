#include "PathSanitizer.hpp"
#include "unity/Parse.hpp"
#include <cstdint>
#include <string>
namespace assetstudio::exporter {
using namespace unity::detail;
namespace fs = std::filesystem;
namespace {
std::string fold(std::string key) {
    for (char &c : key)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return key;
}
size_t utf8_seq_len(std::string_view s, size_t pos) {
    if (pos >= s.size())
        return 0;
    const auto b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80)
        return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (pos + 1 >= s.size())
            return 0;
        const auto b1 = static_cast<unsigned char>(s[pos + 1]);
        return (b1 & 0xC0) == 0x80 ? 2 : 0;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (pos + 2 >= s.size())
            return 0;
        const auto b1 = static_cast<unsigned char>(s[pos + 1]);
        const auto b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80)
            return 0;
        if (b0 == 0xE0 && b1 < 0xA0)
            return 0;
        if (b0 == 0xED && b1 >= 0xA0)
            return 0;
        return 3;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (pos + 3 >= s.size())
            return 0;
        const auto b1 = static_cast<unsigned char>(s[pos + 1]);
        const auto b2 = static_cast<unsigned char>(s[pos + 2]);
        const auto b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80)
            return 0;
        if (b0 == 0xF0 && b1 < 0x90)
            return 0;
        if (b0 == 0xF4 && b1 >= 0x90)
            return 0;
        return 4;
    }
    return 0;
}
#ifdef __APPLE__
fs::path normalize_system_root(const fs::path &p) {
    auto it = p.begin();
    if (it == p.end() || *it != "/")
        return p;
    ++it;
    if (it == p.end())
        return p;
    const auto first = it->native();
    if (first != "var" && first != "tmp" && first != "etc")
        return p;
    fs::path out = "/private";
    for (; it != p.end(); ++it)
        out /= *it;
    return out;
}
#endif
} // namespace
std::string PathSanitizer::component(std::string_view s) {
    std::string name;
    for (size_t i = 0; i < s.size();) {
        const size_t len = utf8_seq_len(s, i);
        if (len == 0) {
            if (name.size() + 1 > 180)
                break;
            name += '_';
            ++i;
        } else if (len == 1) {
            if (name.size() + 1 > 180)
                break;
            char c = s[i];
            if (static_cast<unsigned char>(c) < 32 || c == 127 ||
                std::string_view("<>:\"/\\|?*").contains(c) || (c == '.' && name.ends_with('.')))
                c = '_';
            name += c;
            ++i;
        } else {
            if (name.size() + len > 180)
                break;
            name.append(s.substr(i, len));
            i += len;
        }
    }
    while (!name.empty() && (name.back() == '.' || name.back() == ' '))
        name.pop_back();
    if (name.empty())
        return "_";
    auto key = fold(name.substr(0, name.find('.')));
    while (key.ends_with(' '))
        key.pop_back();
    if (key == "con" || key == "prn" || key == "aux" || key == "nul" || key == "conin$" ||
        key == "conout$" ||
        ((key.starts_with("com") || key.starts_with("lpt")) && key.size() == 4 && key[3] >= '0' &&
         key[3] <= '9'))
        name.insert(0, "_");
    return name;
}
fs::path PathSanitizer::utf8_path(std::string_view s) {
    std::u8string u8;
    u8.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t len = utf8_seq_len(s, i);
        if (len == 0) {
            u8.push_back(u8'_');
            ++i;
        } else {
            for (size_t j = 0; j < len; ++j)
                u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(s[i + j])));
            i += len;
        }
    }
    return fs::path(u8);
}
std::string PathSanitizer::path_to_utf8(const fs::path &p) {
    const std::u8string u8 = p.generic_u8string();
    std::string out;
    out.reserve(u8.size());
    for (char8_t ch : u8)
        out.push_back(static_cast<char>(static_cast<unsigned char>(ch)));
    return out;
}
Result<fs::path> PathSanitizer::sanitize(std::string_view s) {
    return checked([&] {
        require(!s.empty() && s.size() <= 4096 && !s.contains('\0') && !s.contains(':') &&
                    s.front() != '/' && s.front() != '\\',
                "Unsafe export path");
        fs::path p;
        while (!s.empty()) {
            auto end = s.find_first_of("/\\");
            auto part = s.substr(0, end);
            require(part != "..", "Parent path is forbidden");
            if (!part.empty() && part != ".")
                p /= utf8_path(component(part));
            if (end == s.npos)
                break;
            s.remove_prefix(end + 1);
        }
        require(!p.empty() && !p.is_absolute(), "Invalid export path");
        return p;
    });
}
VoidResult DirectoryCache::ensure(const fs::path &p) {
    return checked([&] {
        std::lock_guard lock(mutex_);
        if (created_.contains(p))
            return;
        require(!p.empty() && p.native().find(fs::path::value_type{}) == p.native().npos,
                "Invalid directory");
#ifdef __APPLE__
        const fs::path target = normalize_system_root(p);
#else
        const fs::path &target = p;
#endif
        fs::path current;
        for (const auto &part : target) {
            current /= part;
            require(!fs::is_symlink(fs::symlink_status(current)), "Refusing symlink in output path");
            if (!fs::exists(current))
                fs::create_directory(current);
            require(fs::is_directory(current), "Output is not a directory");
        }
        created_.insert(p);
    });
}
fs::path ConflictTracker::unique(const fs::path &p) {
    std::lock_guard lock(mutex_);
    auto key = fold(PathSanitizer::path_to_utf8(p));
    if (names_.try_emplace(key, 1).second)
        return p;
    const std::string stem = PathSanitizer::path_to_utf8(p.stem());
    const std::string ext = PathSanitizer::path_to_utf8(p.extension());
    for (;;) {
        auto n = names_.at(key)++;
        auto next = p.parent_path() / PathSanitizer::utf8_path(stem + "_" + std::to_string(n) + ext);
        if (names_.try_emplace(fold(PathSanitizer::path_to_utf8(next)), 1).second)
            return next;
    }
}
} // namespace assetstudio::exporter
