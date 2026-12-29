#include <gtest/gtest.h>

#include "core/Error.hpp"
#include "exporter/ExportOptions.hpp"
#include "gui/core/AppSettings.hpp"
#include "gui/core/AssetListController.hpp"
#include "gui/core/GuiTaskManager.hpp"
#include "gui/core/InspectorModel.hpp"
#include "gui/core/Localization.hpp"
#include "gui/core/SceneHierarchyBuilder.hpp"
#include "unity/assets/AssetDatabase.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef ASSETSTUDIO_I18N_DIR
#define ASSETSTUDIO_I18N_DIR "resources/i18n"
#endif

namespace {

namespace core = assetstudio::core;
namespace exporter = assetstudio::exporter;
namespace gui = assetstudio::gui;
namespace unity = assetstudio::unity;
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// Temporary directory and file helpers
// ---------------------------------------------------------------------------

class TempDir {
  public:
    TempDir() {
        static std::atomic<uint64_t> counter{0};
        const auto now = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto thread_hash = static_cast<uint64_t>(
            std::hash<std::thread::id>{}(std::this_thread::get_id()));
        const uint64_t id =
            now ^ (counter.fetch_add(1, std::memory_order_relaxed) << 32) ^ (thread_hash << 16);
        path_ = fs::temp_directory_path() / ("assetstudio-phase4-gui-" + std::to_string(id));
        std::error_code ec;
        fs::create_directories(path_, ec);
        if (ec)
            path_.clear();
    }
    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove_all(path_, ec);
        }
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
    const fs::path &path() const { return path_; }

  private:
    fs::path path_;
};

bool write_text(const fs::path &path, std::string_view text) {
    if (path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec)
            return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return out.good();
}

bool write_bytes(const fs::path &path, std::span<const uint8_t> bytes) {
    if (path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec)
            return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char *>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

nlohmann::json read_json(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return nullptr;
    return nlohmann::json::parse(input, nullptr, false);
}

fs::path i18n_directory() { return fs::path{ASSETSTUDIO_I18N_DIR}; }

std::string replace_all(std::string text, std::string_view token, std::string_view value) {
    size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        text.replace(pos, token.size(), value);
        pos += value.size();
    }
    return text;
}

// ---------------------------------------------------------------------------
// Synthetic AssetDatabase / SerializedFile helpers
// ---------------------------------------------------------------------------

core::VoidResult load_records(unity::AssetDatabase &db, const fs::path &path,
                              const std::vector<unity::AssetRecord> &records) {
    nlohmann::json array = nlohmann::json::array();
    for (const auto &record : records)
        array.push_back(record);
    if (!write_text(path, array.dump()))
        return std::unexpected(
            core::Error{core::ErrorCode::IoError, "Cannot write test index", path.string()});
    return db.load_index(path);
}

unity::AssetRecord make_record(uint64_t id, std::string name, std::string type,
                               std::string container, int64_t path_id, uint32_t size,
                               std::string version, int32_t class_id = 0) {
    unity::AssetRecord record;
    record.asset_id = id;
    record.path_id = path_id;
    record.class_id = class_id;
    record.class_name = std::move(type);
    record.name = std::move(name);
    record.container = std::move(container);
    record.source_file = "test.assets";
    record.internal_file = "CAB-test";
    record.file_offset = 0;
    record.serialized_size = size;
    record.unity_version = std::move(version);
    return record;
}

template <class T> void put_le(Bytes &out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    for (size_t i = 0; i < sizeof(T); ++i)
        buffer[i] = static_cast<uint8_t>((static_cast<uint64_t>(value) >> (8 * i)) & 0xFFu);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

template <class T> void put_be(Bytes &out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    for (size_t i = 0; i < sizeof(T); ++i)
        buffer[i] = static_cast<uint8_t>((static_cast<uint64_t>(value) >> (8 * (sizeof(T) - 1 - i))) & 0xFFu);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

void append_zeros(Bytes &out, size_t count) { out.resize(out.size() + count, 0); }

void pad_to(Bytes &out, size_t alignment) {
    while (out.size() % alignment)
        out.push_back(0);
}

void append_cstr(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
    out.push_back(0);
}

void append_aligned_string(Bytes &out, std::string_view text) {
    put_le<uint32_t>(out, static_cast<uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    pad_to(out, 4);
}

struct TreeSpec {
    std::string type;
    std::string name;
    int32_t byte_size = -1;
    uint32_t level = 0;
};

struct TypeSpec {
    int32_t class_id = 0;
    std::vector<TreeSpec> tree;
};

struct ObjectSpec {
    int64_t path_id = 0;
    int32_t type_index = 0;
    Bytes data;
};

void append_modern_tree(Bytes &out, const std::vector<TreeSpec> &nodes) {
    std::map<std::string, uint32_t> ids;
    std::string table;
    auto intern = [&](const std::string &text) -> uint32_t {
        auto it = ids.find(text);
        if (it != ids.end())
            return it->second;
        const auto offset = static_cast<uint32_t>(table.size());
        table += text;
        table.push_back('\0');
        ids.emplace(text, offset);
        return offset;
    };
    std::vector<uint32_t> type_ids;
    std::vector<uint32_t> name_ids;
    type_ids.reserve(nodes.size());
    name_ids.reserve(nodes.size());
    for (const auto &node : nodes) {
        type_ids.push_back(intern(node.type));
        name_ids.push_back(intern(node.name));
    }
    put_le<uint32_t>(out, static_cast<uint32_t>(nodes.size()));
    put_le<uint32_t>(out, static_cast<uint32_t>(table.size()));
    for (size_t i = 0; i < nodes.size(); ++i) {
        put_le<uint16_t>(out, 0);
        out.push_back(static_cast<uint8_t>(nodes[i].level));
        out.push_back(0);
        put_le<uint32_t>(out, type_ids[i]);
        put_le<uint32_t>(out, name_ids[i]);
        put_le<int32_t>(out, nodes[i].byte_size);
        put_le<int32_t>(out, static_cast<int32_t>(i));
        put_le<uint32_t>(out, 0);
    }
    out.insert(out.end(), table.begin(), table.end());
}

Bytes build_serialized_file(std::string_view unity_version, int32_t target_platform,
                            const std::vector<TypeSpec> &types,
                            const std::vector<ObjectSpec> &objects) {
    Bytes metadata;
    append_cstr(metadata, unity_version);
    put_le<int32_t>(metadata, target_platform);
    metadata.push_back(1); // enable_type_tree
    put_le<uint32_t>(metadata, static_cast<uint32_t>(types.size()));
    for (const auto &type : types) {
        put_le<int32_t>(metadata, type.class_id);
        metadata.push_back(0); // stripped
        put_le<int16_t>(metadata, -1);
        if (type.class_id == 114)
            append_zeros(metadata, 16);
        append_zeros(metadata, 16); // old type hash
        append_modern_tree(metadata, type.tree);
    }
    put_le<uint32_t>(metadata, static_cast<uint32_t>(objects.size()));
    uint64_t cursor = 0;
    for (const auto &object : objects) {
        pad_to(metadata, 4);
        put_le<int64_t>(metadata, object.path_id);
        put_le<uint32_t>(metadata, static_cast<uint32_t>(cursor));
        put_le<uint32_t>(metadata, static_cast<uint32_t>(object.data.size()));
        put_le<int32_t>(metadata, object.type_index);
        cursor += object.data.size();
    }
    put_le<uint32_t>(metadata, 0); // scripts
    put_le<uint32_t>(metadata, 0); // externals
    append_cstr(metadata, "");     // user information

    const size_t data_offset = (20 + metadata.size() + 15) & ~size_t{15};
    const size_t file_size = data_offset + static_cast<size_t>(cursor);
    Bytes bytes;
    put_be<uint32_t>(bytes, static_cast<uint32_t>(metadata.size()));
    put_be<uint32_t>(bytes, static_cast<uint32_t>(file_size));
    put_be<uint32_t>(bytes, 17);
    put_be<uint32_t>(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(0);
    append_zeros(bytes, 3);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(data_offset, 0);
    for (const auto &object : objects)
        bytes.insert(bytes.end(), object.data.begin(), object.data.end());
    return bytes;
}

Bytes make_gameobject_data(std::string_view name) {
    Bytes out;
    put_le<uint32_t>(out, 0);   // empty component array
    put_le<int32_t>(out, 0);    // layer
    append_aligned_string(out, name);
    return out;
}

Bytes make_transform_data(int64_t owner, int64_t father) {
    Bytes out;
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, owner);
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, father);
    return out;
}

Bytes make_text_asset_data(std::string_view name, std::string_view script) {
    Bytes out;
    append_aligned_string(out, name);
    append_aligned_string(out, script);
    return out;
}

std::vector<TypeSpec> hierarchy_types() {
    TypeSpec game_object;
    game_object.class_id = 1;
    TypeSpec transform;
    transform.class_id = 4;
    transform.tree = {
        {"Transform", "Base", -1, 0},
        {"PPtr", "m_GameObject", 12, 1},
        {"PPtr", "m_Father", 12, 1},
    };
    return {game_object, transform};
}

core::VoidResult load_synthetic(unity::AssetDatabase &db, const fs::path &path,
                                const std::vector<TypeSpec> &types,
                                const std::vector<ObjectSpec> &objects) {
    const auto bytes = build_serialized_file("2022.3.10f1", 5, types, objects);
    if (!write_bytes(path, bytes))
        return std::unexpected(core::Error{core::ErrorCode::IoError, "Cannot write test file",
                                           path.string()});
    return db.load(path);
}

// ---------------------------------------------------------------------------
// Scene hierarchy validation helper
// ---------------------------------------------------------------------------

void expect_valid_hierarchy(const gui::SceneHierarchy &scene) {
    std::vector<int> seen(scene.nodes.size(), 0);
    for (size_t root_index = 0; root_index < scene.roots.size(); ++root_index) {
        const size_t root = scene.roots[root_index];
        EXPECT_LT(root, scene.nodes.size());
        if (root >= scene.nodes.size())
            continue;
        EXPECT_EQ(scene.nodes[root].parent, SIZE_MAX);
        EXPECT_EQ(scene.nodes[root].row, root_index);
        std::vector<size_t> stack{root};
        while (!stack.empty()) {
            const size_t index = stack.back();
            stack.pop_back();
            EXPECT_LT(index, scene.nodes.size());
            if (index >= scene.nodes.size())
                continue;
            EXPECT_EQ(seen[index], 0) << "node " << index << " reached more than once";
            if (seen[index])
                continue;
            seen[index] = 1;
            const auto &children = scene.nodes[index].children;
            for (size_t child_row = 0; child_row < children.size(); ++child_row) {
                const size_t child = children[child_row];
                EXPECT_LT(child, scene.nodes.size());
                if (child >= scene.nodes.size())
                    continue;
                EXPECT_EQ(scene.nodes[child].parent, index);
                EXPECT_EQ(scene.nodes[child].row, child_row);
                stack.push_back(child);
            }
        }
    }
    for (size_t i = 0; i < seen.size(); ++i)
        EXPECT_EQ(seen[i], 1) << "node " << i << " is unreachable from roots";
    for (size_t i = 0; i < scene.nodes.size(); ++i)
        EXPECT_NE(scene.nodes[i].parent, i) << "node " << i << " has itself as parent";
}

void expect_ids(const gui::AssetListController &list, std::span<const uint64_t> expected) {
    ASSERT_EQ(list.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
        EXPECT_EQ(list.at(i).asset_id, expected[i]) << "row " << i;
}

std::vector<unity::AssetRecord> controller_records() {
    return {
        make_record(1, "beta", "Texture2D", "c/b", 20, 100, "2020.3.0f1"),
        make_record(2, "alpha", "AudioClip", "c/a", 10, 300, "2022.3.10f1"),
        make_record(3, "gamma", "Texture2D", "c/a", 30, 100, "2019.4.0f1"),
        make_record(4, "alpha", "Material", "", 5, 200, "2022.3.10f1"),
        make_record(5, "delta", "AudioClip", "c/b", 40, 400, "5.6.0f1"),
        make_record(6, "BetaX", "Texture2D", "c/c", 15, 250, "2021.3.20f1"),
    };
}

template <class Predicate>
bool wait_until(Predicate &&predicate,
                std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

std::string property_value(const gui::InspectorModel &model, std::string_view name) {
    for (const auto &row : model.properties)
        if (row.name == name)
            return row.value;
    return "<missing>";
}

} // namespace

// ===========================================================================
// Localization
// ===========================================================================

TEST(LocalizationTest, LoadsShippedCatalogsWithIdenticalKeysAndFormatting) {
    const fs::path directory = i18n_directory();
    const std::array<std::string, 3> locales{"en_US", "zh_TW", "ja_JP"};
    std::array<gui::Localization, 3> localizations;
    std::set<std::string> baseline_keys;

    for (size_t i = 0; i < locales.size(); ++i) {
        auto catalog = read_json(directory / (locales[i] + ".json"));
        ASSERT_TRUE(catalog.is_object()) << locales[i];
        ASSERT_TRUE(catalog.contains("status.loading_file")) << locales[i];

        auto loaded = localizations[i].load(directory, locales[i]);
        ASSERT_TRUE(loaded) << locales[i] << ": " << loaded.error().message;

        std::set<std::string> keys;
        for (auto &[key, value] : catalog.items()) {
            ASSERT_TRUE(value.is_string()) << locales[i] << " " << key;
            keys.insert(key);
            EXPECT_EQ(localizations[i].text(key), value.get<std::string>())
                << locales[i] << " key " << key;
        }
        if (i == 0)
            baseline_keys = keys;
        else
            EXPECT_EQ(keys, baseline_keys) << locales[i];

        const auto format_case =
            [&](std::string_view key, const gui::Localization::Arguments &args,
                const std::map<std::string, std::string> &values) {
                std::string expected = catalog.at(std::string(key)).get<std::string>();
                for (const auto &[token, value] : values)
                    expected = replace_all(expected, "{" + token + "}", value);
                EXPECT_EQ(localizations[i].text(key, args), expected)
                    << locales[i] << " key " << key;
            };
        format_case("status.loading_file", {{"path", "hero.assets"}}, {{"path", "hero.assets"}});
        format_case("status.assets_loaded", {{"count", "42"}}, {{"count", "42"}});
        format_case("status.exporting", {{"count", "7"}}, {{"count", "7"}});
        format_case("error.load_failed", {{"path", "bad.dat"}, {"error", "corrupt"}},
                    {{"path", "bad.dat"}, {"error", "corrupt"}});
        format_case("error.export_failed", {{"error", "disk full"}}, {{"error", "disk full"}});
        format_case("error.invalid_path", {{"path", "C:\\bad"}}, {{"path", "C:\\bad"}});
    }

    gui::Localization en;
    ASSERT_TRUE(en.load(directory, "en_US"));
    EXPECT_EQ(en.text("status.loading_file", {{"path", "foo"}}), "Loading foo...");
    EXPECT_EQ(en.text("status.assets_loaded", {{"count", "3"}}), "Loaded 3 assets");
    EXPECT_EQ(en.text("error.load_failed", {{"path", "a"}, {"error", "boom"}}),
              "Failed to load a: boom");
    EXPECT_EQ(en.text("error.load_failed", {{"path", "a"}}), "Failed to load a: {error}");
    EXPECT_EQ(en.text("status.loading_file"), "Loading {path}...");
    EXPECT_EQ(en.text("no.such.key"), "no.such.key");
    EXPECT_EQ(en.text("no.such.key", {{"unused", "value"}}), "no.such.key");
    EXPECT_EQ(en.text(""), "");

    gui::Localization zh;
    ASSERT_TRUE(zh.load(directory, "zh_TW"));
    EXPECT_NE(zh.text("menu.file"), "File");
    gui::Localization ja;
    ASSERT_TRUE(ja.load(directory, "ja_JP"));
    EXPECT_NE(ja.text("menu.file"), "File");
}

TEST(LocalizationTest, FallsBackToEnglishAndPreservesRawKeys) {
    const fs::path directory = i18n_directory();
    gui::Localization fallback;
    ASSERT_TRUE(fallback.load(directory, "fr_FR"));

    auto english_json = read_json(directory / "en_US.json");
    ASSERT_TRUE(english_json.is_object());
    for (const auto &[key, value] : english_json.items()) {
        ASSERT_TRUE(value.is_string());
        EXPECT_EQ(fallback.text(key), value.get<std::string>()) << key;
    }

    // Unsafe or oversized locale names are ignored and leave the en_US catalog active.
    for (const std::string &language :
         {std::string("../evil"), std::string("en/US"), std::string(33, 'a'), std::string(),
          std::string("zh TW")}) {
        gui::Localization local;
        auto loaded = local.load(directory, language);
        ASSERT_TRUE(loaded) << language;
        EXPECT_EQ(local.text("menu.file"), "File") << language;
    }

    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    ASSERT_TRUE(write_text(temp.path() / "en_US.json",
                           R"({"only.en":"Only English","shared":"English shared","num":5})"));
    ASSERT_TRUE(write_text(temp.path() / "fr_FR.json",
                           R"({"shared":"Francais","extra":"Bonus"})"));
    gui::Localization partial;
    ASSERT_TRUE(partial.load(temp.path(), "fr_FR"));
    EXPECT_EQ(partial.text("only.en"), "Only English");
    EXPECT_EQ(partial.text("shared"), "Francais");
    EXPECT_EQ(partial.text("extra"), "Bonus");
    EXPECT_EQ(partial.text("num"), "num"); // non-string catalog entries are ignored

    // Malformed locale files are ignored; en_US remains intact.
    ASSERT_TRUE(write_text(temp.path() / "de_DE.json", "{not valid json"));
    auto malformed_locale = partial.load(temp.path(), "de_DE");
    ASSERT_TRUE(malformed_locale);
    EXPECT_EQ(partial.text("shared"), "English shared");
    EXPECT_EQ(partial.text("extra"), "extra");

    // Malformed or missing en_US is a hard load failure.
    ASSERT_TRUE(write_text(temp.path() / "en_US.json", "{broken"));
    auto bad = partial.load(temp.path(), "en_US");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code, core::ErrorCode::ParseError);
    EXPECT_NE(bad.error().message.find("en_US.json"), std::string::npos);
    EXPECT_EQ(bad.error().context, temp.path().string());

    TempDir empty;
    ASSERT_FALSE(empty.path().empty());
    auto missing = partial.load(empty.path(), "en_US");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, core::ErrorCode::ParseError);
}

// ===========================================================================
// AssetListController
// ===========================================================================

TEST(AssetListControllerTest, SortsEveryColumnAscendingAndDescending) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_records(db, temp.path() / "index.json", controller_records());
    ASSERT_TRUE(loaded) << loaded.error().message;
    gui::AssetListController list(db);
    ASSERT_EQ(list.size(), size_t{6});

    const std::array<uint64_t, 6> name_asc{6, 2, 4, 1, 5, 3};
    const std::array<uint64_t, 6> name_desc{3, 5, 1, 2, 4, 6};
    list.sort(gui::Column::Name, true);
    expect_ids(list, name_asc);
    list.sort(gui::Column::Name, false);
    expect_ids(list, name_desc);

    const std::array<uint64_t, 6> type_asc{2, 5, 4, 1, 3, 6};
    const std::array<uint64_t, 6> type_desc{1, 3, 6, 4, 2, 5};
    list.sort(gui::Column::Type, true);
    expect_ids(list, type_asc);
    list.sort(gui::Column::Type, false);
    expect_ids(list, type_desc);

    const std::array<uint64_t, 6> container_asc{4, 2, 3, 1, 5, 6};
    const std::array<uint64_t, 6> container_desc{6, 1, 5, 2, 3, 4};
    list.sort(gui::Column::Container, true);
    expect_ids(list, container_asc);
    list.sort(gui::Column::Container, false);
    expect_ids(list, container_desc);

    const std::array<uint64_t, 6> path_asc{4, 2, 6, 1, 3, 5};
    const std::array<uint64_t, 6> path_desc{5, 3, 1, 6, 2, 4};
    list.sort(gui::Column::PathID, true);
    expect_ids(list, path_asc);
    list.sort(gui::Column::PathID, false);
    expect_ids(list, path_desc);

    const std::array<uint64_t, 6> size_asc{1, 3, 4, 6, 2, 5};
    const std::array<uint64_t, 6> size_desc{5, 2, 6, 4, 1, 3};
    list.sort(gui::Column::Size, true);
    expect_ids(list, size_asc);
    list.sort(gui::Column::Size, false);
    expect_ids(list, size_desc);

    const std::array<uint64_t, 6> version_asc{5, 3, 1, 6, 2, 4};
    const std::array<uint64_t, 6> version_desc{2, 4, 6, 1, 3, 5};
    list.sort(gui::Column::Version, true);
    expect_ids(list, version_asc);
    list.sort(gui::Column::Version, false);
    expect_ids(list, version_desc);

    // Sorting retains the active filter and re-applies it in the new order.
    gui::AssetFilter filter;
    filter.type = "Texture2D";
    ASSERT_TRUE(list.filter(filter));
    list.sort(gui::Column::PathID, true);
    const std::array<uint64_t, 3> filtered_path_asc{6, 1, 3};
    expect_ids(list, filtered_path_asc);
    list.sort(gui::Column::Size, false);
    const std::array<uint64_t, 3> filtered_size_desc{6, 1, 3};
    expect_ids(list, filtered_size_desc);
    // Ties in Size (ids 1 and 3) stay ordered by asset_id ascending.
    EXPECT_EQ(list.at(1).serialized_size, 100u);
    EXPECT_EQ(list.at(2).serialized_size, 100u);
    EXPECT_LT(list.at(1).asset_id, list.at(2).asset_id);
}

TEST(AssetListControllerTest, FiltersBySubstringRegexTypeContainerAndPathID) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_records(db, temp.path() / "index.json", controller_records());
    ASSERT_TRUE(loaded) << loaded.error().message;
    gui::AssetListController list(db);

    const std::array<uint64_t, 2> alpha_ids{2, 4};
    gui::AssetFilter filter;
    filter.search = "PHA";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, alpha_ids);

    const std::array<uint64_t, 2> beta_ids{1, 6};
    filter = {};
    filter.search = "beta";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, beta_ids);

    const std::array<uint64_t, 3> texture_ids{1, 3, 6};
    filter = {};
    filter.type = "Texture2D";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, texture_ids);

    filter = {};
    filter.type = "texture2d"; // type matching is exact and case-sensitive
    ASSERT_TRUE(list.filter(filter));
    EXPECT_EQ(list.size(), size_t{0});

    const std::array<uint64_t, 2> container_b_ids{1, 5};
    filter = {};
    filter.container = "C/B"; // container matching is case-insensitive substring
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, container_b_ids);

    const std::array<uint64_t, 5> container_slash_ids{1, 2, 3, 5, 6};
    filter = {};
    filter.container = "c/";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, container_slash_ids);

    const std::array<uint64_t, 1> path_id_ids{2};
    filter = {};
    filter.path_id = int64_t{10};
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, path_id_ids);

    filter = {};
    filter.path_id = int64_t{999};
    ASSERT_TRUE(list.filter(filter));
    EXPECT_EQ(list.size(), size_t{0});

    const std::array<uint64_t, 3> regex_alpha_beta{1, 2, 4};
    filter = {};
    filter.regex = true;
    filter.search = "^(alpha|beta)$";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, regex_alpha_beta);

    const std::array<uint64_t, 1> regex_case_sensitive{6};
    filter = {};
    filter.regex = true;
    filter.search = "^Beta";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, regex_case_sensitive);

    const std::array<uint64_t, 1> regex_type_combined{4};
    filter = {};
    filter.regex = true;
    filter.search = "^alpha$";
    filter.type = "Material";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, regex_type_combined);

    const std::array<uint64_t, 1> regex_path_combined{1};
    filter = {};
    filter.regex = true;
    filter.search = ".*";
    filter.path_id = int64_t{20};
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, regex_path_combined);

    const std::array<uint64_t, 2> regex_container_combined{2, 3};
    filter = {};
    filter.regex = true;
    filter.search = ".*";
    filter.container = "c/a";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, regex_container_combined);

    // Empty regex search falls back to the non-regex path while other filters still apply.
    filter = {};
    filter.regex = true;
    filter.type = "Texture2D";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, texture_ids);

    const std::array<uint64_t, 1> combined{3};
    filter = {};
    filter.type = "Texture2D";
    filter.container = "c/a";
    filter.search = "MM";
    ASSERT_TRUE(list.filter(filter));
    expect_ids(list, combined);

    // Regex off treats metacharacters as literal substring text.
    filter = {};
    filter.search = "[";
    ASSERT_TRUE(list.filter(filter));
    EXPECT_EQ(list.size(), size_t{0});

    // An invalid regex reports an error and leaves the visible list untouched.
    ASSERT_TRUE(list.filter([] {
        gui::AssetFilter f;
        f.type = "Texture2D";
        return f;
    }()));
    ASSERT_EQ(list.size(), size_t{3});
    filter = {};
    filter.regex = true;
    filter.search = "[";
    auto invalid = list.filter(filter);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, core::ErrorCode::InvalidArgument);
    EXPECT_EQ(list.size(), size_t{3});

    // A new empty filter replaces the previous one.
    ASSERT_TRUE(list.filter(gui::AssetFilter{}));
    const std::array<uint64_t, 6> all_ids{1, 2, 3, 4, 5, 6};
    expect_ids(list, all_ids);
}

TEST(AssetListControllerTest, PaginatesVisibleRowsAndSelectionState) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_records(db, temp.path() / "index.json", controller_records());
    ASSERT_TRUE(loaded) << loaded.error().message;
    gui::AssetListController list(db);
    list.sort(gui::Column::PathID, true); // order: 4, 2, 6, 1, 3, 5

    auto first = list.page(0, 2);
    ASSERT_EQ(first.size(), size_t{2});
    EXPECT_EQ(first[0]->asset_id, uint64_t{4});
    EXPECT_EQ(first[1]->asset_id, uint64_t{2});
    EXPECT_EQ(first[0], &list.at(0));
    EXPECT_EQ(first[1], &list.at(1));

    auto middle = list.page(2, 2);
    ASSERT_EQ(middle.size(), size_t{2});
    EXPECT_EQ(middle[0]->asset_id, uint64_t{6});
    EXPECT_EQ(middle[1]->asset_id, uint64_t{1});

    auto tail = list.page(4, 10);
    ASSERT_EQ(tail.size(), size_t{2});
    EXPECT_EQ(tail[0]->asset_id, uint64_t{3});
    EXPECT_EQ(tail[1]->asset_id, uint64_t{5});

    EXPECT_TRUE(list.page(6, 1).empty());
    EXPECT_TRUE(list.page(7, 5).empty());
    auto zero = list.page(0, 0);
    EXPECT_TRUE(zero.empty());
    EXPECT_EQ(zero.data(), list.page(0, 1).data());

    gui::AssetFilter filter;
    filter.type = "Texture2D";
    ASSERT_TRUE(list.filter(filter)); // path order: 6, 1, 3
    auto filtered = list.page(0, 2);
    ASSERT_EQ(filtered.size(), size_t{2});
    EXPECT_EQ(filtered[0]->asset_id, uint64_t{6});
    EXPECT_EQ(filtered[1]->asset_id, uint64_t{1});
    auto filtered_tail = list.page(2, 5);
    ASSERT_EQ(filtered_tail.size(), size_t{1});
    EXPECT_EQ(filtered_tail[0]->asset_id, uint64_t{3});
    EXPECT_TRUE(list.page(3, 1).empty());

    EXPECT_TRUE(list.selection().empty());
    list.select(1);
    list.select(2);
    list.select(3);
    EXPECT_EQ(list.selection().size(), size_t{3});
    EXPECT_TRUE(list.selection().contains(1));
    list.select(2, false);
    EXPECT_FALSE(list.selection().contains(2));
    EXPECT_EQ(list.selection().size(), size_t{2});
    list.select(0);
    list.select(99);
    list.select(0, false);
    EXPECT_FALSE(list.selection().contains(0));
    EXPECT_FALSE(list.selection().contains(99));
    EXPECT_EQ(list.selection().size(), size_t{2});
    list.select(6);
    EXPECT_TRUE(list.selection().contains(6));
    list.clear_selection();
    EXPECT_TRUE(list.selection().empty());

    list.select(1);
    list.sort(gui::Column::Name, false);
    ASSERT_TRUE(list.filter(gui::AssetFilter{}));
    EXPECT_TRUE(list.selection().contains(1));
    EXPECT_EQ(list.selection().size(), size_t{1});

    list.reset(db);
    EXPECT_TRUE(list.selection().empty());
    EXPECT_EQ(list.size(), size_t{6});
    EXPECT_EQ(list.at(0).asset_id, uint64_t{1});
    EXPECT_EQ(list.at(5).asset_id, uint64_t{6});
}

TEST(AssetListControllerTest, HandlesEmptyDatabaseAndOutOfRangeAccess) {
    unity::AssetDatabase db;
    gui::AssetListController list(db);
    EXPECT_EQ(list.size(), size_t{0});
    EXPECT_TRUE(list.selection().empty());

    const std::array<gui::Column, 6> columns{
        gui::Column::Name,      gui::Column::Type,    gui::Column::Container,
        gui::Column::PathID,    gui::Column::Size,    gui::Column::Version,
    };
    for (auto column : columns) {
        list.sort(column, true);
        EXPECT_EQ(list.size(), size_t{0});
        list.sort(column, false);
        EXPECT_EQ(list.size(), size_t{0});
    }

    gui::AssetFilter filter;
    filter.search = "anything";
    EXPECT_TRUE(list.filter(filter));
    EXPECT_EQ(list.size(), size_t{0});
    filter = {};
    filter.regex = true;
    filter.search = ".*";
    EXPECT_TRUE(list.filter(filter));
    EXPECT_EQ(list.size(), size_t{0});
    filter.regex = true;
    filter.search = "[";
    auto invalid = list.filter(filter);
    EXPECT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, core::ErrorCode::InvalidArgument);

    EXPECT_TRUE(list.page(0, 1).empty());
    EXPECT_TRUE(list.page(0, 0).empty());
    EXPECT_TRUE(list.page(5, 10).empty());
    EXPECT_THROW(list.at(0), std::out_of_range);

    list.select(1);
    list.select(0);
    list.select(1, false);
    EXPECT_TRUE(list.selection().empty());
    list.clear_selection();
    list.reset(db);
    EXPECT_EQ(list.size(), size_t{0});
}

// ===========================================================================
// SceneHierarchyBuilder
// ===========================================================================

TEST(SceneHierarchyBuilderTest, BuildsParentChildNestingAndRows) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_synthetic(
        db, temp.path() / "scene.assets", hierarchy_types(),
        {
            {1, 0, make_gameobject_data("Root")},
            {2, 0, make_gameobject_data("Child")},
            {3, 0, make_gameobject_data("Grandchild")},
            {4, 0, make_gameobject_data("Sibling")},
            {101, 1, make_transform_data(1, 0)},
            {102, 1, make_transform_data(2, 101)},
            {103, 1, make_transform_data(3, 102)},
            {104, 1, make_transform_data(4, 101)},
        });
    ASSERT_TRUE(loaded) << loaded.error().message;

    const auto scene = gui::SceneHierarchyBuilder::build(db);
    ASSERT_EQ(scene.nodes.size(), size_t{4});
    ASSERT_EQ(scene.roots.size(), size_t{1});
    expect_valid_hierarchy(scene);

    EXPECT_EQ(scene.roots[0], size_t{0});
    EXPECT_EQ(scene.nodes[0].name, "Root");
    EXPECT_EQ(scene.nodes[0].asset_id, uint64_t{1});
    EXPECT_EQ(scene.nodes[0].parent, SIZE_MAX);
    EXPECT_EQ(scene.nodes[0].children.size(), size_t{2});
    EXPECT_EQ(scene.nodes[0].children[0], size_t{1});
    EXPECT_EQ(scene.nodes[0].children[1], size_t{3});

    EXPECT_EQ(scene.nodes[1].name, "Child");
    EXPECT_EQ(scene.nodes[1].asset_id, uint64_t{2});
    EXPECT_EQ(scene.nodes[1].parent, size_t{0});
    EXPECT_EQ(scene.nodes[1].row, size_t{0});
    ASSERT_EQ(scene.nodes[1].children.size(), size_t{1});
    EXPECT_EQ(scene.nodes[1].children[0], size_t{2});

    EXPECT_EQ(scene.nodes[2].name, "Grandchild");
    EXPECT_EQ(scene.nodes[2].asset_id, uint64_t{3});
    EXPECT_EQ(scene.nodes[2].parent, size_t{1});
    EXPECT_EQ(scene.nodes[2].row, size_t{0});
    EXPECT_TRUE(scene.nodes[2].children.empty());

    EXPECT_EQ(scene.nodes[3].name, "Sibling");
    EXPECT_EQ(scene.nodes[3].asset_id, uint64_t{4});
    EXPECT_EQ(scene.nodes[3].parent, size_t{0});
    EXPECT_EQ(scene.nodes[3].row, size_t{1});
    EXPECT_TRUE(scene.nodes[3].children.empty());
}

TEST(SceneHierarchyBuilderTest, HandlesMissingParentsAndOwnerlessTransforms) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_synthetic(
        db, temp.path() / "missing.assets", hierarchy_types(),
        {
            {1, 0, make_gameobject_data("Orphan")},
            {3, 0, make_gameobject_data("ChildOfOrphan")},
            {21, 1, make_transform_data(1, 999)}, // father path ID does not exist
            {22, 1, make_transform_data(0, 0)},   // no GameObject owner
            {23, 1, make_transform_data(3, 21)},  // parent is transform 21
        });
    ASSERT_TRUE(loaded) << loaded.error().message;

    const auto scene = gui::SceneHierarchyBuilder::build(db);
    ASSERT_EQ(scene.nodes.size(), size_t{3});
    ASSERT_EQ(scene.roots.size(), size_t{2});
    expect_valid_hierarchy(scene);

    EXPECT_EQ(scene.nodes[0].name, "Orphan");
    EXPECT_EQ(scene.nodes[0].parent, SIZE_MAX);
    EXPECT_EQ(scene.nodes[1].name, "ChildOfOrphan");
    EXPECT_EQ(scene.nodes[1].parent, size_t{0});
    EXPECT_EQ(scene.nodes[2].name, "Transform 22");
    EXPECT_EQ(scene.nodes[2].parent, SIZE_MAX);
    ASSERT_EQ(scene.nodes[0].children.size(), size_t{1});
    EXPECT_EQ(scene.nodes[0].children[0], size_t{1});
    EXPECT_TRUE(scene.nodes[2].children.empty());
}

TEST(SceneHierarchyBuilderTest, BreaksCyclesAndSelfParentReferences) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_synthetic(
        db, temp.path() / "cycles.assets", hierarchy_types(),
        {
            {1, 0, make_gameobject_data("A")},
            {2, 0, make_gameobject_data("B")},
            {3, 0, make_gameobject_data("C")},
            {4, 0, make_gameobject_data("Self")},
            {11, 1, make_transform_data(1, 12)}, // A -> B
            {12, 1, make_transform_data(2, 11)}, // B -> A
            {13, 1, make_transform_data(3, 11)}, // C -> A
            {14, 1, make_transform_data(4, 14)}, // Self -> Self
        });
    ASSERT_TRUE(loaded) << loaded.error().message;

    const auto scene = gui::SceneHierarchyBuilder::build(db);
    ASSERT_EQ(scene.nodes.size(), size_t{4});
    EXPECT_EQ(scene.roots.size(), size_t{2});
    expect_valid_hierarchy(scene);
    for (size_t i = 0; i < scene.nodes.size(); ++i)
        EXPECT_NE(scene.nodes[i].parent, i);
    // Two disconnected cycles each leave one root; all four nodes remain reachable.
    EXPECT_TRUE(std::ranges::find(scene.roots, size_t{0}) != scene.roots.end() ||
                std::ranges::find(scene.roots, size_t{1}) != scene.roots.end());
    EXPECT_TRUE(std::ranges::find(scene.roots, size_t{3}) != scene.roots.end());
}

TEST(SceneHierarchyBuilderTest, HonoursCancellationToken) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_synthetic(
        db, temp.path() / "cancel.assets", hierarchy_types(),
        {
            {1, 0, make_gameobject_data("Root")},
            {2, 1, make_transform_data(1, 0)},
        });
    ASSERT_TRUE(loaded) << loaded.error().message;

    core::CancellationToken token;
    ASSERT_TRUE(token.cancel());
    const auto scene = gui::SceneHierarchyBuilder::build(db, &token);
    EXPECT_TRUE(scene.nodes.empty());
    EXPECT_TRUE(scene.roots.empty());
}

// ===========================================================================
// InspectorModel
// ===========================================================================

TEST(InspectorModelTest, BuildsPropertyRowsTypeTreeJsonAndHexDump) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    TypeSpec text_asset;
    text_asset.class_id = 49;
    text_asset.tree = {
        {"TextAsset", "Base", -1, 0},
        {"string", "m_Name", -1, 1},
        {"string", "m_Script", -1, 1},
    };
    auto loaded = load_synthetic(
        db, temp.path() / "inspector.assets", {text_asset},
        {{7, 0, make_text_asset_data("Hello", "World\n")}});
    ASSERT_TRUE(loaded) << loaded.error().message;
    ASSERT_EQ(db.records().size(), size_t{1});
    const auto &record = db.records()[0];
    EXPECT_EQ(record.name, "Hello");
    EXPECT_EQ(record.class_name, "TextAsset");
    EXPECT_EQ(record.serialized_size, 24u);

    const auto model = gui::InspectorModel::build(record, &db);
    EXPECT_TRUE(model.diagnostic.empty()) << model.diagnostic;
    EXPECT_FALSE(model.json.empty());
    EXPECT_FALSE(model.hex.empty());
    EXPECT_EQ(model.properties.size(), size_t{14});
    EXPECT_EQ(property_value(model, "asset_id"), "1");
    EXPECT_EQ(property_value(model, "path_id"), "7");
    EXPECT_EQ(property_value(model, "class_name"), "TextAsset");
    EXPECT_EQ(property_value(model, "name"), "Hello");
    EXPECT_EQ(property_value(model, "dependencies"), "[0]");
    EXPECT_EQ(property_value(model, "m_Name"), "Hello");
    EXPECT_EQ(property_value(model, "m_Script"), "World\n");

    ASSERT_EQ(model.tree.size(), size_t{3});
    EXPECT_EQ(model.tree[0].parent, SIZE_MAX);
    EXPECT_EQ(model.tree[0].field.type, "TextAsset");
    EXPECT_EQ(model.tree[0].field.name, "Base");
    EXPECT_EQ(model.tree[1].parent, size_t{0});
    EXPECT_EQ(model.tree[1].field.type, "string");
    EXPECT_EQ(model.tree[1].field.name, "m_Name");
    EXPECT_EQ(model.tree[2].parent, size_t{0});
    EXPECT_EQ(model.tree[2].field.type, "string");
    EXPECT_EQ(model.tree[2].field.name, "m_Script");

    auto json = nlohmann::json::parse(model.json);
    EXPECT_EQ(json.at("name"), "Hello");
    EXPECT_EQ(json.at("class_name"), "TextAsset");
    EXPECT_EQ(json.at("object").at("m_Name"), "Hello");
    EXPECT_EQ(json.at("object").at("m_Script"), "World\n");

    EXPECT_EQ(model.hex.find("00000000  "), size_t{0});
    EXPECT_NE(model.hex.find("05 00 00 00 48 65 6c 6c 6f 00 00 00 06 00 00 00"),
              std::string::npos);
    EXPECT_NE(model.hex.find("00000010  "), std::string::npos);
    EXPECT_NE(model.hex.find("57 6f 72 6c 64 0a 00 00"), std::string::npos);
    EXPECT_NE(model.hex.find("World"), std::string::npos);

    auto first_page = gui::InspectorModel::hex_page(db, record, 0, 8);
    ASSERT_TRUE(first_page) << first_page.error().message;
    EXPECT_EQ(first_page->find("00000000  05 00 00 00 48 65 6c 6c"), size_t{0});
    EXPECT_NE(first_page->find("....Hell"), std::string::npos);
    EXPECT_EQ(std::ranges::count(*first_page, '\n'), 1);

    auto middle_page = gui::InspectorModel::hex_page(db, record, 4, 8);
    ASSERT_TRUE(middle_page) << middle_page.error().message;
    EXPECT_EQ(middle_page->find("00000004  48 65 6c 6c 6f 00 00 00"), size_t{0});
    EXPECT_NE(middle_page->find("Hello..."), std::string::npos);

    auto tail_page = gui::InspectorModel::hex_page(db, record, 16, 100);
    ASSERT_TRUE(tail_page) << tail_page.error().message;
    EXPECT_EQ(tail_page->find("00000010  57 6f 72 6c 64 0a 00 00"), size_t{0});
    EXPECT_EQ(std::ranges::count(*tail_page, '\n'), 1);

    auto out_of_bounds =
        gui::InspectorModel::hex_page(db, record, size_t{record.serialized_size} + 1);
    ASSERT_FALSE(out_of_bounds);
    EXPECT_EQ(out_of_bounds.error().code, core::ErrorCode::BoundsError);
}

TEST(InspectorModelTest, BuildsWithoutDatabaseAndDegradesWhenSourceIsMissing) {
    auto record = make_record(1, "Notes", "TextAsset", "assets/notes", 7, 24, "2022.3.10f1", 49);
    const auto bare = gui::InspectorModel::build(record, nullptr);
    EXPECT_TRUE(bare.hex.empty());
    EXPECT_TRUE(bare.tree.empty());
    EXPECT_TRUE(bare.diagnostic.empty());
    EXPECT_EQ(bare.properties.size(), size_t{12});
    EXPECT_EQ(property_value(bare, "name"), "Notes");
    EXPECT_EQ(property_value(bare, "serialized_size"), "24");
    auto json = nlohmann::json::parse(bare.json);
    EXPECT_EQ(json.at("name"), "Notes");
    EXPECT_FALSE(json.contains("object"));

    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    unity::AssetDatabase db;
    auto loaded = load_records(db, temp.path() / "index.json", {record});
    ASSERT_TRUE(loaded) << loaded.error().message;
    const auto model = gui::InspectorModel::build(db.records()[0], &db);
    EXPECT_FALSE(model.diagnostic.empty());
    EXPECT_TRUE(model.hex.empty());
    EXPECT_TRUE(model.tree.empty());
    auto index_json = nlohmann::json::parse(model.json);
    EXPECT_EQ(index_json.at("name"), "Notes");
}

// ===========================================================================
// GuiTaskManager
// ===========================================================================

TEST(GuiTaskManagerTest, ExecutesJobsReportsProgressAndRecordsHistory) {
    gui::GuiTaskManager manager(2, 8);
    const auto main_thread = std::this_thread::get_id();
    std::atomic<bool> release{false};
    std::atomic<bool> started{false};
    std::thread::id worker_thread{};

    auto gated = manager.submit("gated", [&](const core::CancellationToken &,
                                             const gui::GuiTaskManager::Report &report) {
        worker_thread = std::this_thread::get_id();
        started = true;
        report(0.25, "quarter");
        report(std::numeric_limits<double>::quiet_NaN(), "ignored");
        report(0.5, "half");
        report(0.5, "");
        report(-1.0, "clamped-low");
        report(2.0, "clamped-high");
        while (!release.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    ASSERT_EQ(gated, uint64_t{1});

    ASSERT_TRUE(wait_until([&] {
        return started.load(std::memory_order_acquire) &&
               manager.history().front().progress == 1.0;
    }));
    const auto intermediate = manager.history();
    ASSERT_EQ(intermediate.size(), size_t{1});
    EXPECT_EQ(intermediate[0].status, gui::JobStatus::Running);
    EXPECT_EQ(intermediate[0].progress, 1.0);
    EXPECT_EQ(intermediate[0].label, "clamped-high");
    EXPECT_NE(worker_thread, main_thread);

    release.store(true, std::memory_order_release);
    manager.wait();

    auto success = manager.submit("success", [](const core::CancellationToken &,
                                                const gui::GuiTaskManager::Report &report) {
        report(0.75, "finishing");
    });
    auto core_error = manager.submit("core-error", [](const core::CancellationToken &,
                                                      const gui::GuiTaskManager::Report &) {
        throw core::Error{core::ErrorCode::IoError, "disk failed"};
    });
    auto std_error = manager.submit("std-error", [](const core::CancellationToken &,
                                                    const gui::GuiTaskManager::Report &) {
        throw std::runtime_error("runtime failed");
    });
    auto empty_error = manager.submit("empty-error", [](const core::CancellationToken &,
                                                        const gui::GuiTaskManager::Report &) {
        throw std::runtime_error("");
    });
    auto unknown_error = manager.submit("unknown-error", [](const core::CancellationToken &,
                                                            const gui::GuiTaskManager::Report &) {
        throw 42;
    });
    ASSERT_EQ(success, uint64_t{2});
    ASSERT_EQ(core_error, uint64_t{3});
    ASSERT_EQ(std_error, uint64_t{4});
    ASSERT_EQ(empty_error, uint64_t{5});
    ASSERT_EQ(unknown_error, uint64_t{6});
    manager.wait();

    const auto history = manager.history();
    ASSERT_EQ(history.size(), size_t{6});
    EXPECT_EQ(history[0].id, uint64_t{1});
    EXPECT_EQ(history[0].label, "clamped-high");
    EXPECT_EQ(history[0].progress, 1.0);
    EXPECT_EQ(history[0].status, gui::JobStatus::Completed);
    EXPECT_TRUE(history[0].error.empty());

    EXPECT_EQ(history[1].id, uint64_t{2});
    EXPECT_EQ(history[1].label, "finishing");
    EXPECT_EQ(history[1].progress, 1.0);
    EXPECT_EQ(history[1].status, gui::JobStatus::Completed);

    EXPECT_EQ(history[2].status, gui::JobStatus::Failed);
    EXPECT_EQ(history[2].error, "disk failed");
    EXPECT_EQ(history[3].status, gui::JobStatus::Failed);
    EXPECT_EQ(history[3].error, "runtime failed");
    EXPECT_EQ(history[4].status, gui::JobStatus::Failed);
    EXPECT_EQ(history[4].error, "Unknown error");
    EXPECT_EQ(history[5].status, gui::JobStatus::Failed);
    EXPECT_EQ(history[5].error, "Unknown exception");
}

TEST(GuiTaskManagerTest, CancelsQueuedAndRunningJobs) {
    gui::GuiTaskManager queued_manager(1, 8);
    std::atomic<bool> blocker_started{false};
    std::atomic<bool> release_blocker{false};
    auto blocker = queued_manager.submit(
        "blocker", [&](const core::CancellationToken &, const gui::GuiTaskManager::Report &) {
            blocker_started.store(true, std::memory_order_release);
            while (!release_blocker.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });
    ASSERT_TRUE(wait_until([&] { return blocker_started.load(std::memory_order_acquire); }));

    std::atomic<bool> queued_ran{false};
    auto queued = queued_manager.submit(
        "queued", [&](const core::CancellationToken &, const gui::GuiTaskManager::Report &) {
            queued_ran.store(true, std::memory_order_release);
        });
    ASSERT_EQ(blocker, uint64_t{1});
    ASSERT_EQ(queued, uint64_t{2});
    EXPECT_TRUE(queued_manager.cancel(queued));
    EXPECT_FALSE(queued_manager.cancel(queued));
    EXPECT_FALSE(queued_manager.cancel(0));
    EXPECT_FALSE(queued_manager.cancel(999));
    release_blocker.store(true, std::memory_order_release);
    queued_manager.wait();

    const auto queued_history = queued_manager.history();
    ASSERT_EQ(queued_history.size(), size_t{2});
    EXPECT_EQ(queued_history[0].status, gui::JobStatus::Completed);
    EXPECT_EQ(queued_history[1].status, gui::JobStatus::Cancelled);
    EXPECT_FALSE(queued_ran.load(std::memory_order_acquire));

    gui::GuiTaskManager running_manager(1, 8);
    std::atomic<bool> running_started{false};
    std::atomic<bool> observed_cancel{false};
    auto running = running_manager.submit(
        "running", [&](const core::CancellationToken &token,
                       const gui::GuiTaskManager::Report &report) {
            running_started.store(true, std::memory_order_release);
            for (int i = 0; i < 500 && !token.is_cancelled(); ++i) {
                report(static_cast<double>(i) / 500.0, "step");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            observed_cancel.store(token.is_cancelled(), std::memory_order_release);
        });
    ASSERT_TRUE(wait_until([&] { return running_started.load(std::memory_order_acquire); }));
    EXPECT_TRUE(running_manager.cancel(running));
    EXPECT_FALSE(running_manager.cancel(running));
    running_manager.wait();

    const auto running_history = running_manager.history();
    ASSERT_EQ(running_history.size(), size_t{1});
    EXPECT_EQ(running_history[0].status, gui::JobStatus::Cancelled);
    EXPECT_TRUE(observed_cancel.load(std::memory_order_acquire));
}

TEST(GuiTaskManagerTest, BoundsLogRingBufferAndEvictsOldestEntries) {
    gui::GuiTaskManager bounded(1, 3);
    bounded.log("zero");
    bounded.log("one");
    EXPECT_EQ(bounded.logs(), (std::vector<std::string>{"zero", "one"}));
    bounded.log("two");
    bounded.log("three");
    bounded.log("four");
    const std::vector<std::string> expected{"two", "three", "four"};
    EXPECT_EQ(bounded.logs(), expected);
    EXPECT_EQ(bounded.logs().front(), "two");
    EXPECT_EQ(bounded.logs().back(), "four");

    // Returned snapshots are copies and cannot mutate the internal buffer.
    auto snapshot = bounded.logs();
    snapshot.push_back("mutated");
    EXPECT_EQ(bounded.logs(), expected);

    // A zero-capacity manager discards all log entries.
    gui::GuiTaskManager disabled(1, 0);
    disabled.log("ignored");
    disabled.log("also ignored");
    EXPECT_TRUE(disabled.logs().empty());
}

// ===========================================================================
// AppSettings
// ===========================================================================

TEST(AppSettingsTest, HasExpectedDefaultsAndBuildsExportOptions) {
    const gui::AppSettings defaults;
    EXPECT_EQ(defaults.theme, gui::Theme::System);
    EXPECT_EQ(defaults.language, "en_US");
    EXPECT_EQ(defaults.preset, exporter::ExportPreset::Balanced);
    EXPECT_EQ(defaults.threads, size_t{0});
    EXPECT_EQ(defaults.io_threads, size_t{2});
    EXPECT_EQ(defaults.memory_limit_bytes, size_t{512} << 20);
    EXPECT_FALSE(defaults.low_priority);
    EXPECT_FALSE(defaults.skip_existing);

    const auto options = defaults.options(fs::path("/tmp/export-out"));
    EXPECT_EQ(options.output_dir, fs::path("/tmp/export-out"));
    EXPECT_EQ(options.preset, exporter::ExportPreset::Balanced);
    EXPECT_EQ(options.threads, size_t{0});
    EXPECT_EQ(options.io_threads, size_t{2});
    EXPECT_EQ(options.memory_limit_bytes, size_t{512} << 20);
    EXPECT_FALSE(options.low_priority);
    EXPECT_FALSE(options.skip_existing);
    EXPECT_TRUE(options.format.empty());
    EXPECT_TRUE(options.type_filter.empty());
    EXPECT_TRUE(options.container_filter.empty());
    EXPECT_TRUE(options.name_filter.empty());
    EXPECT_FALSE(options.path_id_filter.has_value());
}

TEST(AppSettingsTest, SavesAndLoadsJsonRoundTripAcrossEnums) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    struct Case {
        gui::Theme theme;
        const char *theme_name;
        exporter::ExportPreset preset;
        const char *preset_name;
        std::string language;
    };
    const std::array<Case, 3> cases{{
        {gui::Theme::Light, "Light", exporter::ExportPreset::Fast, "fast", "en_US"},
        {gui::Theme::Dark, "Dark", exporter::ExportPreset::Balanced, "balanced", "zh_TW"},
        {gui::Theme::System, "System", exporter::ExportPreset::Small, "small", "ja_JP"},
    }};
    size_t index = 0;
    for (const auto &test_case : cases) {
        gui::AppSettings settings;
        settings.theme = test_case.theme;
        settings.language = test_case.language;
        settings.preset = test_case.preset;
        settings.threads = 4 + index;
        settings.io_threads = 3 + index;
        settings.memory_limit_bytes = (size_t{128} + index * 64) << 20;
        settings.low_priority = (index % 2) == 0;
        settings.skip_existing = (index % 2) == 1;

        const fs::path path = temp.path() / "nested" / std::to_string(index) / "settings.json";
        auto saved = settings.save(path);
        ASSERT_TRUE(saved) << saved.error().message;
        ASSERT_TRUE(fs::is_regular_file(path));

        auto file_json = read_json(path);
        ASSERT_TRUE(file_json.is_object());
        EXPECT_EQ(file_json.at("theme"), test_case.theme_name);
        EXPECT_EQ(file_json.at("preset"), test_case.preset_name);
        EXPECT_EQ(file_json.at("language"), test_case.language);
        EXPECT_EQ(file_json.at("memory_limit_bytes"), settings.memory_limit_bytes);

        auto loaded = gui::AppSettings::load(path);
        ASSERT_TRUE(loaded) << loaded.error().message;
        EXPECT_EQ(*loaded, settings);
        EXPECT_EQ(loaded->options(path.parent_path()).output_dir, path.parent_path());
        ++index;
    }

    // All saved files live alongside only the settings file (no temp leftovers).
    size_t entries = 0;
    for (const auto &entry : fs::directory_iterator(temp.path() / "nested" / "0")) {
        (void)entry;
        ++entries;
    }
    EXPECT_EQ(entries, size_t{1});

    // A second save replaces the existing file.
    const fs::path replace_path = temp.path() / "replace.json";
    gui::AppSettings first;
    first.theme = gui::Theme::Light;
    ASSERT_TRUE(first.save(replace_path));
    gui::AppSettings second;
    second.theme = gui::Theme::Dark;
    second.threads = 7;
    ASSERT_TRUE(second.save(replace_path));
    auto replaced = gui::AppSettings::load(replace_path);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(*replaced, second);

    // Missing fields fall back to defaults.
    const fs::path partial_path = temp.path() / "partial.json";
    ASSERT_TRUE(write_text(partial_path, R"({"theme":"Dark","skip_existing":true})"));
    auto partial = gui::AppSettings::load(partial_path);
    ASSERT_TRUE(partial) << partial.error().message;
    gui::AppSettings expected;
    expected.theme = gui::Theme::Dark;
    expected.skip_existing = true;
    EXPECT_EQ(*partial, expected);
}

TEST(AppSettingsTest, RejectsInvalidValuesAndCorruptJsonGracefully) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());

    auto missing = gui::AppSettings::load(temp.path() / "does-not-exist.json");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, core::ErrorCode::IoError);
    EXPECT_EQ(missing.error().message, "Cannot read settings");

    const std::array<std::string, 14> invalid_documents{
        "{not json",
        "",
        "[]",
        "null",
        R"({"theme":"Neon"})",
        R"({"preset":"ultra"})",
        R"({"threads":-1})",
        R"({"threads":257})",
        R"({"io_threads":0})",
        R"({"memory_limit_bytes":0})",
        R"({"language":""})",
        R"({"language":"012345678901234567890123456789012"})",
        R"({"low_priority":"yes"})",
        R"({"threads":1.5})",
    };
    size_t index = 0;
    for (const auto &document : invalid_documents) {
        const fs::path path = temp.path() / ("invalid-" + std::to_string(index++) + ".json");
        ASSERT_TRUE(write_text(path, document)) << document;
        auto loaded = gui::AppSettings::load(path);
        ASSERT_FALSE(loaded) << document;
        EXPECT_EQ(loaded.error().code, core::ErrorCode::ParseError) << document;
        EXPECT_EQ(loaded.error().context, path.string()) << document;
        // The UI fallback pattern yields defaults instead of aborting.
        const gui::AppSettings fallback = loaded.value_or(gui::AppSettings{});
        EXPECT_EQ(fallback, gui::AppSettings{}) << document;
    }

    const std::array<gui::AppSettings, 5> invalid_settings{[] {
                                                               gui::AppSettings s;
                                                               s.threads = 257;
                                                               return s;
                                                           }(),
                                                           [] {
                                                               gui::AppSettings s;
                                                               s.io_threads = 0;
                                                               return s;
                                                           }(),
                                                           [] {
                                                               gui::AppSettings s;
                                                               s.memory_limit_bytes = 0;
                                                               return s;
                                                           }(),
                                                           [] {
                                                               gui::AppSettings s;
                                                               s.language.clear();
                                                               return s;
                                                           }(),
                                                           [] {
                                                               gui::AppSettings s;
                                                               s.language = std::string(33, 'x');
                                                               return s;
                                                           }()};
    size_t save_index = 0;
    for (const auto &settings : invalid_settings) {
        const fs::path path = temp.path() / ("save-invalid-" + std::to_string(save_index++) + ".json");
        auto saved = settings.save(path);
        ASSERT_FALSE(saved);
        EXPECT_EQ(saved.error().code, core::ErrorCode::InvalidArgument);
        EXPECT_FALSE(fs::exists(path));
    }
}
