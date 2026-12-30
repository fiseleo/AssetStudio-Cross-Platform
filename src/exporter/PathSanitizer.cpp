#include "PathSanitizer.hpp"
#include "unity/Parse.hpp"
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
    for (char c : s) {
        if (name.size() >= 180)
            break;
        if (static_cast<unsigned char>(c) < 32 || c == 127 ||
            std::string_view("<>:\"/\\|?*").contains(c) || (c == '.' && name.ends_with('.')))
            c = '_';
        name += c;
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
                p /= component(part);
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
    auto key = fold(p.generic_string());
    if (names_.try_emplace(key, 1).second)
        return p;
    for (;;) {
        auto n = names_.at(key)++;
        auto next =
            p.parent_path() / (p.stem().string() + "_" + std::to_string(n) + p.extension().string());
        if (names_.try_emplace(fold(next.generic_string()), 1).second)
            return next;
    }
}
} // namespace assetstudio::exporter
