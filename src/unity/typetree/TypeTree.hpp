#pragma once
#include "io/BinaryReader.hpp"
#include <nlohmann/json.hpp>
#include <array>
#include <map>

namespace assetstudio::unity {
using Hash128 = std::array<std::byte, 16>;
struct TypeTreeNode {
    std::string type, name;
    int32_t byte_size = -1, index = 0;
    uint32_t version = 0, level = 0, flags = 0, meta_flag = 0;
    uint64_t reference = 0;
};
struct TypeTree {
    std::vector<TypeTreeNode> nodes;
    std::vector<Hash128> references;
    static core::Result<TypeTree> parse(io::BinaryReader &, uint32_t format, size_t &remaining_budget);
    core::VoidResult expand(const std::map<Hash128, TypeTree> &shared, size_t &remaining_budget);
};
struct FieldView {
    std::string_view name, type;
    std::span<const std::byte> data;
    uint32_t level;
};
struct SerializedType;
class TypeTreeSerializer {
  public:
    static core::Result<nlohmann::json> dump(const TypeTree &, io::BinaryReader, size_t depth_limit = 64,
                                             std::span<const SerializedType> refs = {},
                                             size_t memory_limit = 64u << 20);
    static const nlohmann::json *lookup(const nlohmann::json &, std::string_view path);
    static core::Result<std::vector<FieldView>> fields(const TypeTree &, io::BinaryReader);
};
} // namespace assetstudio::unity
