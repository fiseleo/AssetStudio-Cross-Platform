#include "AddressablesCatalog.hpp"
#include "unity/Parse.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <functional>
#include <limits>
#include <nlohmann/json.hpp>
#include <string_view>

namespace assetstudio::unity {
using namespace detail;
struct AddressablesCatalogAccess {
    static auto &index(AddressablesCatalog &catalog) { return catalog.index_; }
    static void clear(AddressablesCatalog &catalog) { catalog.index_.clear(); }
};
namespace {
constexpr size_t max_catalog_bytes = 128u << 20;
constexpr size_t max_table_bytes = 64u << 20;
constexpr size_t max_locations = 2000000;
constexpr size_t max_buckets = 2000000;
constexpr size_t max_bucket_entries = 32000000;

struct Table {
    std::vector<uint8_t> bytes;
    size_t size() const { return bytes.size(); }
    bool empty() const { return bytes.empty(); }
    void need(uint64_t offset, uint64_t length) const {
        require(offset <= bytes.size() && length <= bytes.size() - offset,
                "Truncated Addressables catalog table");
    }
    uint8_t u8(size_t offset) const {
        need(offset, 1);
        return bytes[offset];
    }
    uint16_t u16(size_t offset) const {
        need(offset, 2);
        return uint16_t(uint16_t(bytes[offset]) | (uint16_t(bytes[offset + 1]) << 8));
    }
    uint32_t u32(size_t offset) const {
        need(offset, 4);
        return uint32_t(bytes[offset]) | (uint32_t(bytes[offset + 1]) << 8) |
               (uint32_t(bytes[offset + 2]) << 16) | (uint32_t(bytes[offset + 3]) << 24);
    }
    int32_t i32(size_t offset) const { return static_cast<int32_t>(u32(offset)); }
    uint64_t u64(size_t offset) const {
        return uint64_t(u32(offset)) | (uint64_t(u32(offset + 4)) << 32);
    }
};

int base64_value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

std::vector<uint8_t> base64(std::string_view input) {
    if (input.empty())
        return {};
    require(input.size() % 4 == 0, "Invalid base64 length",
            core::ErrorCode::CorruptData);
    require(input.size() <= max_table_bytes + max_table_bytes / 3 + 8,
            "Addressables table too large", core::ErrorCode::LimitExceeded);
    const size_t groups = input.size() / 4;
    require(groups <= (max_table_bytes + 2) / 3, "Addressables table too large",
            core::ErrorCode::LimitExceeded);
    std::vector<uint8_t> out;
    out.reserve(groups * 3);
    for (size_t i = 0; i < input.size(); i += 4) {
        const char c0 = input[i], c1 = input[i + 1], c2 = input[i + 2], c3 = input[i + 3];
        const int v0 = base64_value(c0), v1 = base64_value(c1);
        require(v0 >= 0 && v1 >= 0, "Invalid base64 character", core::ErrorCode::CorruptData);
        const bool final = i + 4 == input.size();
        const bool pad2 = c2 == '=', pad1 = c3 == '=';
        require(!(pad2 && !pad1) && !(pad1 && !final) && !(pad2 && !final),
                "Invalid base64 padding", core::ErrorCode::CorruptData);
        const int v2 = pad2 ? 0 : base64_value(c2);
        const int v3 = pad1 ? 0 : base64_value(c3);
        require(v2 >= 0 && v3 >= 0, "Invalid base64 character", core::ErrorCode::CorruptData);
        const uint32_t bits = (uint32_t(v0) << 18) | (uint32_t(v1) << 12) |
                              (uint32_t(v2) << 6) | uint32_t(v3);
        out.push_back(uint8_t(bits >> 16));
        if (!pad2)
            out.push_back(uint8_t(bits >> 8));
        if (!pad1)
            out.push_back(uint8_t(bits));
    }
    return out;
}

void append_utf8(std::string &out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(char(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
}

std::string utf16(const Table &data, size_t offset, size_t length) {
    data.need(offset, length);
    require(length % 2 == 0, "Invalid UTF-16 string length");
    std::string out;
    out.reserve(length / 2);
    for (size_t i = 0; i < length; i += 2) {
        const uint16_t first = data.u16(offset + i);
        uint32_t cp = first;
        if (first >= 0xD800 && first <= 0xDBFF) {
            require(i + 4 <= length, "Truncated UTF-16 surrogate pair");
            const uint16_t second = data.u16(offset + i + 2);
            require(second >= 0xDC00 && second <= 0xDFFF, "Invalid UTF-16 surrogate pair");
            cp = 0x10000u + ((uint32_t(first) - 0xD800u) << 10) + (uint32_t(second) - 0xDC00u);
            i += 2;
        } else {
            require(!(first >= 0xDC00 && first <= 0xDFFF), "Invalid UTF-16 low surrogate");
        }
        append_utf8(out, cp);
    }
    return out;
}

std::string ascii(const Table &data, size_t offset, size_t length) {
    data.need(offset, length);
    return std::string(reinterpret_cast<const char *>(data.bytes.data() + offset), length);
}

struct Typed {
    std::string text;
    std::string class_name;
    bool is_json = false;
};

Typed typed(const Table &data, size_t offset, unsigned depth = 0) {
    require(depth < 8, "Addressables typed object nesting too deep",
            core::ErrorCode::LimitExceeded);
    require(offset < data.size(), "Addressables typed object offset out of range");
    const uint8_t type = data.u8(offset);
    size_t pos = offset + 1;
    switch (type) {
    case 0: {
        data.need(pos, 4);
        const int32_t length = data.i32(pos);
        require(length >= 0, "Invalid Addressables string length");
        pos += 4;
        return {ascii(data, pos, size_t(length)), {}, false};
    }
    case 1: {
        data.need(pos, 4);
        const int32_t length = data.i32(pos);
        require(length >= 0, "Invalid Addressables string length");
        pos += 4;
        return {utf16(data, pos, size_t(length)), {}, false};
    }
    case 2:
        return {std::to_string(data.u16(pos)), {}, false};
    case 3:
        return {std::to_string(data.u32(pos)), {}, false};
    case 4:
        return {std::to_string(data.i32(pos)), {}, false};
    case 5:
    case 6: {
        const uint8_t length = data.u8(pos++);
        return {ascii(data, pos, length), {}, false};
    }
    case 7: {
        const uint8_t assembly_length = data.u8(pos++);
        pos += assembly_length;
        data.need(pos, 1);
        const uint8_t class_length = data.u8(pos++);
        const std::string class_name = ascii(data, pos, class_length);
        pos += class_length;
        data.need(pos, 4);
        const int32_t length = data.i32(pos);
        require(length >= 0, "Invalid Addressables string length");
        pos += 4;
        const std::string text = utf16(data, pos, size_t(length));
        Typed result{text, class_name, false};
        if (class_name.ends_with("AssetBundleRequestOptions")) {
            try {
                auto parsed = nlohmann::json::parse(text);
                (void)parsed;
            } catch (const std::exception &) {
                throw Error{core::ErrorCode::CorruptData, "Invalid Addressables bundle options"};
            }
            result.is_json = true;
        }
        return result;
    }
    default:
        throw Error{core::ErrorCode::CorruptData, "Unknown Addressables typed object"};
    }
}

bool is_guid(std::string_view key) {
    if (key.size() != 32)
        return false;
    return std::ranges::all_of(key, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

bool is_integer_string(std::string_view key) {
    if (key.empty())
        return false;
    size_t pos = 0;
    if (key.front() == '+' || key.front() == '-')
        pos = 1;
    if (pos == key.size())
        return false;
    for (; pos < key.size(); ++pos)
        if (key[pos] < '0' || key[pos] > '9')
            return false;
    int64_t value{};
    const char *begin = key.data() + (key.front() == '+' ? 1 : 0);
    auto [end, error] = std::from_chars(begin, key.data() + key.size(), value);
    return error == std::errc{} && end == key.data() + key.size();
}

char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? char(c + 32) : c;
}

std::string fold(std::string_view s) {
    std::string out(s);
    for (char &c : out)
        c = ascii_lower(c);
    return out;
}

std::string filename_of(std::string_view id) {
    const auto end = id.find_first_of("?#");
    if (end != std::string_view::npos)
        id = id.substr(0, end);
    const auto slash = id.find_last_of("/\\");
    if (slash != std::string_view::npos)
        id = id.substr(slash + 1);
    return std::string(id);
}

std::string strip_subobject(std::string_view id) {
    if (id.size() > 1 && id.back() == ']') {
        const auto bracket = id.find('[');
        if (bracket != std::string_view::npos && bracket > 0)
            return std::string(id.substr(0, bracket));
    }
    return std::string(id);
}

bool is_bundle(const AddressablesCatalog::Location &location) {
    return location.provider.find("AssetBundleProvider") != std::string::npos;
}

void add_index(AddressablesCatalog &catalog, std::string key, size_t index) {
    if (key.empty())
        return;
    auto &entries = AddressablesCatalogAccess::index(catalog)[std::move(key)];
    if (std::ranges::find(entries, index) == entries.end())
        entries.push_back(index);
}

void index_location(AddressablesCatalog &catalog, size_t index) {
    const auto &location = catalog.locations[index];
    add_index(catalog, location.internal_id, index);
    add_index(catalog, strip_subobject(location.internal_id), index);
    add_index(catalog, location.address, index);
    for (const auto &label : location.labels)
        add_index(catalog, label, index);
    if (is_bundle(location))
        add_index(catalog, filename_of(location.internal_id), index);
}

void finish_locations(AddressablesCatalog &catalog,
                      std::vector<std::vector<std::string>> &keys,
                      const std::map<std::string, std::vector<size_t>, std::less<>> &buckets,
                      const std::vector<std::string> &bucket_keys) {
    for (size_t i = 0; i < catalog.locations.size(); ++i) {
        auto &location = catalog.locations[i];
        if (location.address.empty()) {
            std::string primary;
            for (size_t b = 0; b < bucket_keys.size(); ++b) {
                auto it = buckets.find(bucket_keys[b]);
                if (it == buckets.end() || it->second.size() != 1 || it->second.front() != i)
                    continue;
                if (is_guid(bucket_keys[b]))
                    continue;
                primary = bucket_keys[b];
                break;
            }
            location.address = primary;
            if (location.address.empty() && !keys[i].empty())
                location.address = keys[i].front();
        }
        for (const auto &key : keys[i]) {
            if (key == location.address || is_guid(key) || is_integer_string(key))
                continue;
            if (std::ranges::find(location.labels, key) == location.labels.end())
                location.labels.push_back(key);
        }
    }
    for (const auto &location : catalog.locations) {
        if (is_bundle(location))
            ++catalog.layout.bundles;
    }
    catalog.layout.assets = catalog.locations.size() - catalog.layout.bundles;
    AddressablesCatalogAccess::clear(catalog);
    for (size_t i = 0; i < catalog.locations.size(); ++i)
        index_location(catalog, i);
}

std::string expand_internal_id(const std::vector<std::string> &prefixes, std::string id) {
    if (prefixes.empty())
        return id;
    const auto hash = id.rfind('#');
    if (hash == std::string::npos || hash == 0)
        return id;
    const auto index_text = std::string_view(id).substr(0, hash);
    if (index_text.empty())
        return id;
    for (char c : index_text)
        if (c < '0' || c > '9')
            return id;
    uint64_t index = 0;
    auto [end, error] = std::from_chars(index_text.data(), index_text.data() + index_text.size(), index);
    if (error != std::errc{} || end != index_text.data() + index_text.size() ||
        index >= prefixes.size())
        return id;
    return prefixes[size_t(index)] + id.substr(hash + 1);
}

AddressablesCatalog parse_json(std::string_view json) {
    using Json = nlohmann::json;
    Json root;
    try {
        root = Json::parse(json, [](int depth, Json::parse_event_t, Json &) {
            require(depth <= 64, "Addressables catalog nesting too deep",
                    core::ErrorCode::LimitExceeded);
            return true;
        });
    } catch (const Error &) {
        throw;
    } catch (const std::exception &e) {
        throw Error{core::ErrorCode::CorruptData, std::string("Invalid Addressables JSON: ") + e.what()};
    }
    require(root.is_object(), "Addressables catalog root must be an object");

    AddressablesCatalog result;
    if (!root.contains("m_InternalIds") && root.contains("references")) {
        // Addressables build layout report: summarize groups, bundles and explicit assets.
        const auto string_field = [&](const char *name) -> std::string {
            if (!root.contains(name) || !root[name].is_string())
                return {};
            return root[name].get<std::string>();
        };
        result.locator_id = string_field("BuildResultHash");
        bool counted = false;
        if (root["references"].is_object() && root["references"].contains("RefIds") &&
            root["references"]["RefIds"].is_array()) {
            for (const auto &entry : root["references"]["RefIds"]) {
                if (!entry.is_object() || !entry.contains("type") || !entry["type"].is_object())
                    continue;
                const auto &type = entry["type"];
                if (!type.contains("class") || !type["class"].is_string())
                    continue;
                const auto name = type["class"].get<std::string>();
                if (name == "BuildLayout/Group")
                    ++result.layout.groups;
                else if (name == "BuildLayout/Bundle")
                    ++result.layout.bundles;
                else if (name == "BuildLayout/ExplicitAsset")
                    ++result.layout.assets;
            }
            counted = true;
        }
        if (!counted && root.contains("Groups") && root["Groups"].is_array()) {
            result.layout.groups = root["Groups"].size();
            uint64_t assets = 0;
            for (const auto &group : root["Groups"]) {
                if (!group.is_object() || !group.contains("Bundles") || !group["Bundles"].is_array())
                    continue;
                result.layout.bundles += group["Bundles"].size();
                for (const auto &bundle : group["Bundles"]) {
                    if (bundle.is_object() && bundle.contains("AssetCount") &&
                        bundle["AssetCount"].is_number_unsigned())
                        assets += bundle["AssetCount"].get<uint64_t>();
                }
            }
            result.layout.assets = size_t(assets);
        }
        return result;
    }

    const auto string_field = [&](const char *name) -> std::string {
        if (!root.contains(name))
            return {};
        require(root[name].is_string(), "Invalid Addressables catalog field");
        return root[name].get<std::string>();
    };
    const auto string_array = [&](const char *name, bool required) -> std::vector<std::string> {
        std::vector<std::string> out;
        if (!root.contains(name)) {
            require(!required, "Invalid Addressables catalog: missing m_InternalIds");
            return out;
        }
        const auto &value = root[name];
        if (value.is_null())
            return out;
        require(value.is_array(), "Invalid Addressables catalog array");
        require(value.size() <= max_locations, "Addressables array too large",
                core::ErrorCode::LimitExceeded);
        out.reserve(value.size());
        for (const auto &item : value) {
            require(item.is_string(), "Invalid Addressables catalog string");
            out.push_back(item.get<std::string>());
        }
        return out;
    };

    require(root.contains("m_InternalIds"), "Not an Addressables catalog");
    result.locator_id = string_field("m_LocatorId");
    const bool has_old_keys = root.contains("m_Keys");
    const auto internal_ids = string_array("m_InternalIds", true);
    const auto provider_ids = string_array("m_ProviderIds", false);
    const auto prefixes = string_array("m_InternalIdPrefixes", false);
    const auto old_keys = string_array("m_Keys", false);
    const auto resource_types = [&] {
        std::vector<std::string> out;
        if (!root.contains("m_resourceTypes"))
            return out;
        const auto &types = root["m_resourceTypes"];
        if (types.is_null())
            return out;
        require(types.is_array(), "Invalid Addressables resource types");
        require(types.size() <= max_locations, "Addressables array too large",
                core::ErrorCode::LimitExceeded);
        for (const auto &item : types) {
            if (item.is_string()) {
                out.push_back(item.get<std::string>());
                continue;
            }
            require(item.is_object(), "Invalid Addressables resource type");
            if (item.contains("m_ClassName")) {
                require(item["m_ClassName"].is_string(), "Invalid Addressables resource type");
                out.push_back(item["m_ClassName"].get<std::string>());
            } else {
                out.emplace_back();
            }
        }
        return out;
    }();

    const Table bucket_data{base64(string_field("m_BucketDataString"))};
    const Table key_data{base64(string_field("m_KeyDataString"))};
    const Table entry_data{base64(string_field("m_EntryDataString"))};
    const Table extra_data{base64(string_field("m_ExtraDataString"))};

    require(entry_data.size() >= 4, "Truncated Addressables entry table");
    const int32_t entry_count_signed = entry_data.i32(0);
    require(entry_count_signed >= 0, "Invalid Addressables entry count");
    const size_t entry_count = size_t(entry_count_signed);
    require(entry_count <= max_locations, "Addressables entry table too large",
            core::ErrorCode::LimitExceeded);
    size_t entry_size = 28;
    if (entry_count) {
        const size_t remaining = entry_data.size() - 4;
        require(remaining % entry_count == 0, "Truncated Addressables entry table");
        entry_size = remaining / entry_count;
        require(entry_size >= 20 && entry_size <= 64 && entry_size % 4 == 0,
                "Invalid Addressables entry size");
        require(entry_count <= (entry_data.size() - 4) / 20, "Truncated Addressables entry table");
    }

    require(bucket_data.size() >= 4, "Truncated Addressables bucket table");
    const int32_t bucket_count_signed = bucket_data.i32(0);
    require(bucket_count_signed >= 0, "Invalid Addressables bucket count");
    const size_t bucket_count = size_t(bucket_count_signed);
    require(bucket_count <= max_buckets, "Addressables bucket table too large",
            core::ErrorCode::LimitExceeded);

    struct Bucket {
        size_t key_offset;
        std::vector<size_t> entries;
    };
    std::vector<Bucket> buckets;
    buckets.reserve(bucket_count);
    size_t cursor = 4;
    size_t total_entries = 0;
    for (size_t i = 0; i < bucket_count; ++i) {
        bucket_data.need(cursor, 8);
        const int32_t key_offset = bucket_data.i32(cursor);
        const int32_t count = bucket_data.i32(cursor + 4);
        cursor += 8;
        require(key_offset >= 0 && uint64_t(key_offset) < key_data.size(),
                "Invalid Addressables bucket key offset");
        require(count >= 0, "Invalid Addressables bucket entry count");
        const size_t n = size_t(count);
        require(n <= max_bucket_entries - total_entries, "Addressables bucket table too large",
                core::ErrorCode::LimitExceeded);
        total_entries += n;
        bucket_data.need(cursor, n * 4);
        Bucket bucket{size_t(key_offset), {}};
        bucket.entries.reserve(n);
        for (size_t j = 0; j < n; ++j) {
            const int32_t entry = bucket_data.i32(cursor + j * 4);
            require(entry >= 0 && size_t(entry) < entry_count,
                    "Addressables bucket entry out of range");
            bucket.entries.push_back(size_t(entry));
        }
        cursor += n * 4;
        buckets.push_back(std::move(bucket));
    }
    require(cursor == bucket_data.size(), "Unexpected trailing data in Addressables bucket table");

    result.locations.reserve(entry_count);
    std::vector<int32_t> dependency_keys(entry_count, -1);
    std::vector<std::vector<std::string>> location_keys(entry_count);
    for (size_t i = 0; i < entry_count; ++i) {
        const size_t base = 4 + i * entry_size;
        const auto field = [&](size_t n) -> int32_t {
            return n * 4 + 4 <= entry_size ? entry_data.i32(base + n * 4) : -1;
        };
        AddressablesCatalog::Location location;
        const int32_t internal_index = field(0);
        require(internal_index >= 0 && size_t(internal_index) < internal_ids.size(),
                "Addressables internal id index out of range");
        location.internal_id = expand_internal_id(prefixes, internal_ids[size_t(internal_index)]);
        const int32_t provider_index = field(1);
        if (provider_index >= 0) {
            require(size_t(provider_index) < provider_ids.size(),
                    "Addressables provider index out of range");
            location.provider = provider_ids[size_t(provider_index)];
        }
        dependency_keys[i] = field(2);
        require(dependency_keys[i] >= -1, "Invalid Addressables dependency key");
        const int32_t extra_index = field(4);
        if (extra_index >= 0) {
            require(size_t(extra_index) < extra_data.size(),
                    "Addressables extra data index out of range");
            location.extra_data = typed(extra_data, size_t(extra_index)).text;
        }
        const int32_t primary_index = field(5);
        if (primary_index >= 0) {
            if (has_old_keys) {
                require(size_t(primary_index) < old_keys.size(),
                        "Addressables primary key index out of range");
                location.address = old_keys[size_t(primary_index)];
            } else {
                require(size_t(primary_index) < bucket_count,
                        "Addressables primary key index out of range");
            }
        }
        const int32_t resource_index = field(6);
        if (resource_index >= 0 && size_t(resource_index) < resource_types.size())
            location.resource_type = resource_types[size_t(resource_index)];
        result.locations.push_back(std::move(location));
    }

    std::vector<std::string> bucket_keys;
    bucket_keys.reserve(bucket_count);
    std::map<std::string, std::vector<size_t>, std::less<>> bucket_index;
    for (size_t i = 0; i < bucket_count; ++i) {
        const auto &bucket = buckets[i];
        require(bucket.key_offset < key_data.size(), "Addressables bucket key offset out of range");
        std::string key = typed(key_data, bucket.key_offset).text;
        bucket_index[key] = bucket.entries;
        bucket_keys.push_back(key);
        for (size_t entry : bucket.entries) {
            require(entry < result.locations.size(), "Addressables bucket entry out of range");
            location_keys[entry].push_back(key);
        }
    }
    // Primary keys in newer catalogs are stored as an index into the bucket keys.
    for (size_t i = 0; i < entry_count; ++i) {
        const size_t base = 4 + i * entry_size;
        const int32_t primary_index =
            (6 * 4 <= entry_size) ? entry_data.i32(base + 5 * 4) : -1;
        if (primary_index >= 0 && !has_old_keys) {
            require(size_t(primary_index) < bucket_keys.size(),
                    "Addressables primary key index out of range");
            result.locations[i].address = bucket_keys[size_t(primary_index)];
        }
    }
    for (size_t i = 0; i < entry_count; ++i) {
        const int32_t dependency_key = dependency_keys[i];
        if (dependency_key < 0)
            continue;
        require(size_t(dependency_key) < buckets.size(),
                "Addressables dependency key index out of range");
        for (size_t entry : buckets[size_t(dependency_key)].entries)
            result.locations[i].dependencies.push_back(entry);
    }
    finish_locations(result, location_keys, bucket_index, bucket_keys);
    return result;
}

AddressablesCatalog parse_binary(const std::string_view input) {
    const Table data{{reinterpret_cast<const uint8_t *>(input.data()),
                      reinterpret_cast<const uint8_t *>(input.data()) + input.size()}};
    require(data.size() >= 16, "Truncated Addressables binary catalog");
    const uint32_t version_u = data.u32(4);
    require(version_u >= 1 && version_u <= 3, "Unsupported Addressables binary catalog version",
            core::ErrorCode::NotSupported);
    const int version = int(version_u);
    const uint32_t keys_offset = data.u32(8);
    const uint32_t locator_offset = data.u32(12);
    constexpr uint32_t unicode_flag = 0x80000000u;
    constexpr uint32_t dynamic_flag = 0x40000000u;
    constexpr uint32_t no_value = 0xFFFFFFFFu;
    const auto plain_string = [&](uint32_t id) -> std::string {
        const bool unicode = (id & unicode_flag) != 0;
        const uint32_t off = id & ~(unicode_flag | dynamic_flag);
        require(off >= 4 && uint64_t(off) <= data.size(),
                "Addressables string offset out of range");
        const uint32_t length = data.u32(size_t(off) - 4);
        require(uint64_t(off) + length <= data.size(), "Truncated Addressables string");
        if (unicode)
            return utf16(data, off, length);
        return ascii(data, off, length);
    };
    const auto string = [&](uint32_t id, char separator) -> std::string {
        if (id == no_value)
            return {};
        if (separator == '\0' || (id & dynamic_flag) == 0)
            return plain_string(id);
        std::vector<std::string> parts;
        uint32_t next = id;
        size_t guard = 0;
        while (next != no_value) {
            require(++guard <= 4096, "Addressables dynamic string too long",
                    core::ErrorCode::LimitExceeded);
            const uint32_t off = next & ~(unicode_flag | dynamic_flag);
            require(off >= 8 && uint64_t(off) + 4 <= data.size(),
                    "Addressables dynamic string offset out of range");
            parts.push_back(plain_string(data.u32(off)));
            next = data.u32(size_t(off) + 4);
        }
        if (version > 1)
            std::ranges::reverse(parts);
        std::string out;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i)
                out.push_back(separator);
            out += parts[i];
        }
        return out;
    };
    const auto u32_array = [&](uint32_t offset) -> std::vector<uint32_t> {
        if (offset == no_value)
            return {};
        require(offset >= 4 && uint64_t(offset) <= data.size(),
                "Addressables array offset out of range");
        const uint32_t bytes = data.u32(size_t(offset) - 4);
        require(bytes % 4 == 0, "Invalid Addressables array size");
        const size_t count = size_t(bytes / 4);
        require(count <= max_locations, "Addressables array too large",
                core::ErrorCode::LimitExceeded);
        data.need(offset, uint64_t(count) * 4);
        std::vector<uint32_t> out;
        out.reserve(count);
        for (size_t i = 0; i < count; ++i)
            out.push_back(data.u32(size_t(offset) + i * 4));
        return out;
    };
    const auto type_name = [&](uint32_t offset) -> std::string {
        if (offset == no_value)
            return {};
        data.need(offset, 8);
        return string(data.u32(size_t(offset) + 4), '.');
    };
    std::function<Typed(uint32_t)> typed_object;
    typed_object = [&](uint32_t offset) -> Typed {
        if (offset == no_value)
            return {};
        data.need(offset, 8);
        const uint32_t type_offset = data.u32(offset);
        const uint32_t value_offset = data.u32(size_t(offset) + 4);
        const std::string class_name = type_name(type_offset);
        if (class_name == "System.Int32")
            return {value_offset == no_value ? "0" : std::to_string(data.i32(value_offset)), {}, false};
        if (class_name == "System.Int64") {
            const uint64_t raw = value_offset == no_value ? 0 : data.u64(value_offset);
            return {std::to_string(static_cast<int64_t>(raw)), {}, false};
        }
        if (class_name == "System.Boolean")
            return {value_offset != no_value && data.u8(value_offset) != 0 ? "true" : "false", {}, false};
        if (class_name == "System.String") {
            if (value_offset == no_value)
                return {};
            data.need(value_offset, 6);
            const uint16_t separator = data.u16(size_t(value_offset) + 4);
            const char sep = separator <= 0xFF ? char(separator) : '\0';
            return {string(data.u32(value_offset), sep), {}, false};
        }
        if (class_name == "UnityEngine.Hash128") {
            if (value_offset == no_value)
                return {std::string(32, '0'), {}, false};
            data.need(value_offset, 16);
            static constexpr char hex[] = "0123456789abcdef";
            std::string out;
            out.reserve(32);
            for (size_t i = 0; i < 16; ++i) {
                const uint8_t b = data.u8(size_t(value_offset) + i);
                out.push_back(hex[b >> 4]);
                out.push_back(hex[b & 15]);
            }
            return {std::move(out), {}, false};
        }
        if (class_name.ends_with("AssetBundleRequestOptions")) {
            if (value_offset == no_value)
                return {};
            data.need(value_offset, 16);
            const std::string hash = [&] {
                data.need(data.u32(value_offset), 16);
                static constexpr char hex[] = "0123456789abcdef";
                std::string out;
                out.reserve(32);
                for (size_t i = 0; i < 16; ++i) {
                    const uint8_t b = data.u8(size_t(data.u32(value_offset)) + i);
                    out.push_back(hex[b >> 4]);
                    out.push_back(hex[b & 15]);
                }
                return out;
            }();
            const std::string name = string(data.u32(size_t(value_offset) + 4), '_');
            const uint32_t crc = data.u32(size_t(value_offset) + 8);
            const uint32_t size = data.u32(size_t(value_offset) + 12);
            nlohmann::json options = {{"m_Hash", hash},
                                      {"m_BundleName", name},
                                      {"m_Crc", crc},
                                      {"m_BundleSize", size}};
            return {options.dump(), class_name, true};
        }
        return {"(" + class_name + ")", class_name, false};
    };

    AddressablesCatalog result;
    result.locator_id = locator_offset == no_value ? std::string() : string(locator_offset, '\0');
    if (!(version == 1 && keys_offset == 0x20u)) {
        const uint32_t hash_offset = data.u32(28);
        if (hash_offset != no_value)
            (void)string(hash_offset, '\0');
    }

    std::map<uint32_t, size_t> by_offset;
    std::vector<std::vector<std::string>> location_keys;
    std::function<size_t(uint32_t, unsigned)> read_location;
    read_location = [&](uint32_t offset, unsigned depth) -> size_t {
        require(depth < 64, "Addressables location nesting too deep",
                core::ErrorCode::LimitExceeded);
        if (auto it = by_offset.find(offset); it != by_offset.end())
            return it->second;
        require(result.locations.size() < max_locations, "Addressables catalog too large",
                core::ErrorCode::LimitExceeded);
        data.need(offset, 28);
        AddressablesCatalog::Location location;
        const uint32_t address_id = data.u32(offset);
        const uint32_t internal_id = data.u32(size_t(offset) + 4);
        const uint32_t provider_id = data.u32(size_t(offset) + 8);
        const uint32_t dependencies = data.u32(size_t(offset) + 12);
        const uint32_t extra = data.u32(size_t(offset) + 20);
        const uint32_t resource_type = data.u32(size_t(offset) + 24);
        location.address = string(address_id, '/');
        location.internal_id = string(internal_id, '/');
        location.provider = string(provider_id, '.');
        location.resource_type = type_name(resource_type);
        if (extra != no_value)
            location.extra_data = typed_object(extra).text;
        const size_t index = result.locations.size();
        by_offset[offset] = index;
        result.locations.push_back(std::move(location));
        location_keys.emplace_back();
        if (dependencies != no_value) {
            for (uint32_t dependency : u32_array(dependencies)) {
                const size_t dep = read_location(dependency, depth + 1);
                result.locations[index].dependencies.push_back(dep);
            }
        }
        return index;
    };

    const auto key_data = u32_array(keys_offset);
    for (size_t i = 0; i + 1 < key_data.size(); i += 2) {
        const std::string key = typed_object(key_data[i]).text;
        for (uint32_t location_offset : u32_array(key_data[i + 1])) {
            const size_t index = read_location(location_offset, 0);
            location_keys[index].push_back(key);
        }
    }
    // finish_locations only uses buckets for primary key discovery; binary locations
    // already carry their primary key, and labels come from location_keys.
    std::map<std::string, std::vector<size_t>, std::less<>> empty_buckets;
    finish_locations(result, location_keys, empty_buckets, {});
    return result;
}

} // namespace

core::Result<AddressablesCatalog> AddressablesCatalog::parse(std::string_view json) {
    return checked([&] {
        require(json.size() <= max_catalog_bytes, "Addressables catalog too large",
                core::ErrorCode::LimitExceeded);
        if (json.size() >= 4) {
            const auto *p = reinterpret_cast<const uint8_t *>(json.data());
            const uint32_t magic = uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
                                   (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            if (magic == 0x0de38942u)
                return parse_binary(json);
        }
        size_t begin = 0, end = json.size();
        if (json.starts_with("\xEF\xBB\xBF"))
            begin = 3;
        const auto is_space = [](char c) {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        };
        while (begin < end && is_space(json[begin]))
            ++begin;
        while (end > begin && is_space(json[end - 1]))
            --end;
        require(begin < end && json[begin] == '{', "Not an Addressables catalog");
        return parse_json(json.substr(begin, end - begin));
    });
}

core::Result<AddressablesCatalog> AddressablesCatalog::load(const std::filesystem::path &path) {
    return checked([&] {
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        require(!ec && std::filesystem::is_regular_file(status), "Cannot open Addressables catalog",
                core::ErrorCode::IoError);
        const auto size = std::filesystem::file_size(path, ec);
        require(!ec, "Cannot read Addressables catalog", core::ErrorCode::IoError);
        require(size <= max_catalog_bytes, "Addressables catalog too large",
                core::ErrorCode::LimitExceeded);
        std::ifstream in(path, std::ios::binary);
        require(bool(in), "Cannot open Addressables catalog", core::ErrorCode::IoError);
        std::string data(static_cast<size_t>(size), '\0');
        if (!data.empty()) {
            in.read(data.data(), static_cast<std::streamsize>(data.size()));
            require(in.gcount() == static_cast<std::streamsize>(data.size()),
                    "Cannot read Addressables catalog", core::ErrorCode::IoError);
        }
        return take(parse(data));
    });
}

const AddressablesCatalog::Location *AddressablesCatalog::find(std::string_view path,
                                                              std::string_view bundle) const {
    if (path.empty())
        return nullptr;
    std::vector<size_t> matches;
    if (auto it = index_.find(path); it != index_.end())
        matches = it->second;
    const auto path_leaf = filename_of(path);
    if (matches.empty() && path_leaf != path && !path_leaf.empty())
        if (auto it = index_.find(path_leaf); it != index_.end())
            matches = it->second;
    if (matches.empty()) {
        const auto folded = fold(path);
        const auto folded_leaf = fold(path_leaf);
        const auto stripped = strip_subobject(path);
        const auto folded_stripped = fold(stripped);
        for (size_t i = 0; i < locations.size(); ++i) {
            const auto &location = locations[i];
            bool matched = fold(location.internal_id) == folded ||
                           fold(location.internal_id) == folded_leaf ||
                           fold(strip_subobject(location.internal_id)) == folded ||
                           fold(strip_subobject(location.internal_id)) == folded_stripped ||
                           fold(location.address) == folded;
            if (!matched)
                for (const auto &label : location.labels)
                    if (fold(label) == folded) {
                        matched = true;
                        break;
                    }
            if (!matched && is_bundle(location))
                matched = fold(filename_of(location.internal_id)) == folded ||
                          fold(filename_of(location.internal_id)) == folded_leaf;
            if (matched)
                matches.push_back(i);
        }
    }
    if (matches.empty())
        return nullptr;
    auto bundle_matches = [&](const Location &location, const std::string &target) {
        if (target.empty())
            return false;
        if (is_bundle(location) && fold(filename_of(location.internal_id)) == fold(target))
            return true;
        for (size_t dependency : location.dependencies)
            if (dependency < locations.size() &&
                fold(filename_of(locations[dependency].internal_id)) == fold(target))
                return true;
        return false;
    };
    if (!bundle.empty()) {
        const std::string target = filename_of(bundle);
        if (!target.empty())
            for (size_t index : matches)
                if (bundle_matches(locations[index], target))
                    return &locations[index];
    }
    // Prefer an exact internal id over a secondary key when no bundle disambiguates.
    for (size_t index : matches)
        if (locations[index].internal_id == path)
            return &locations[index];
    return &locations[matches.front()];
}

} // namespace assetstudio::unity
