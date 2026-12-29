#pragma once
#include "unity/bundles/BundleReader.hpp"
#include "unity/versions/UnityVersion.hpp"
#include "unity/typetree/TypeTree.hpp"
#include <optional>

namespace assetstudio::unity {
struct SerializedFileHeader {
    uint32_t metadata_size = 0, version = 0;
    uint64_t file_size = 0, data_offset = 0;
    std::endian endian = std::endian::little;
};
struct SerializedType {
    int32_t class_id = 0;
    bool is_stripped = false;
    int16_t script_type_index = -1;
    std::optional<Hash128> script_id;
    Hash128 old_type_hash{}, type_tree_hash{};
    TypeTree tree;
    std::vector<int32_t> type_dependencies;
    std::string class_name, name_space, assembly;
};
struct ObjectInfo {
    int64_t path_id = 0;
    uint64_t byte_start = 0;
    uint32_t byte_size = 0;
    int32_t type_id = 0, class_id = 0;
    size_t type_index = SIZE_MAX;
    int16_t script_type_index = -1;
    bool stripped = false;
};
struct ScriptType {
    int32_t file_index;
    int64_t local_id;
};
struct FileIdentifier {
    Hash128 guid;
    int32_t type;
    std::string path;
};
struct SerializedFile {
    ResourceFile source;
    SerializedFileHeader header;
    std::string unity_version, user_information;
    UnityVersion version;
    int32_t target_platform = -2;
    bool enable_type_tree = true;
    std::vector<SerializedType> types, ref_types;
    std::vector<ObjectInfo> objects;
    std::vector<ScriptType> scripts;
    std::vector<FileIdentifier> externals;
    static core::Result<SerializedFile> parse(ResourceFile, const std::filesystem::path &origin = {});
    static core::Result<SerializedFile> open(const std::filesystem::path &);
    const TypeTree *tree(const ObjectInfo &obj) const {
        return obj.type_index < types.size() ? &types[obj.type_index].tree : nullptr;
    }
};
} // namespace assetstudio::unity
