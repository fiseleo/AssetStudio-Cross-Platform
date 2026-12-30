#include <gtest/gtest.h>

#include "compression/Compression.hpp"
#include "core/BufferPool.hpp"
#include "core/Error.hpp"
#include "core/MemoryBudget.hpp"
#include "core/ThreadPool.hpp"
#include "io/BinaryReader.hpp"
#include "io/Endian.hpp"
#include "unity/assets/AssetDatabase.hpp"
#include "unity/bundles/BundleReader.hpp"
#include "unity/objects/ClassID.hpp"
#include "unity/objects/CoreObjects.hpp"
#include "unity/objects/ObjectBase.hpp"
#include "unity/serialized/SerializedFile.hpp"
#include "unity/typetree/TypeTree.hpp"
#include "unity/versions/UnityVersion.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#ifndef ASSETSTUDIO_TESTDATA_DIR
#define ASSETSTUDIO_TESTDATA_DIR "testdata"
#endif

namespace {

namespace core = assetstudio::core;
namespace compression = assetstudio::compression;
namespace io = assetstudio::io;
namespace unity = assetstudio::unity;
namespace fs = std::filesystem;
using core::ErrorCode;
using Json = nlohmann::json;

using ByteVec = std::vector<std::byte>;

constexpr std::size_t kKiB = std::size_t{1024};
constexpr std::size_t kMiB = std::size_t{1024} * kKiB;
constexpr std::size_t kCacheLimit = std::size_t{64} << 20;

std::span<const std::byte> view(const ByteVec& bytes) {
    return std::span<const std::byte>(bytes.data(), bytes.size());
}

ByteVec to_bytes(std::string_view text) {
    ByteVec out;
    out.reserve(text.size());
    for (char c : text) out.push_back(static_cast<std::byte>(c));
    return out;
}

void append_text(ByteVec& out, std::string_view text) {
    for (char c : text) out.push_back(static_cast<std::byte>(c));
}

void put_cstr(ByteVec& out, std::string_view text) {
    append_text(out, text);
    out.push_back(std::byte{0});
}

template <class T>
void append_be(ByteVec& out, T value) {
    std::array<std::byte, sizeof(T)> buffer{};
    io::write_be(buffer.data(), value);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

template <class T>
void append_le(ByteVec& out, T value) {
    std::array<std::byte, sizeof(T)> buffer{};
    io::write_le(buffer.data(), value);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

void put_be16(ByteVec& out, uint16_t value) { append_be(out, value); }
void put_be32(ByteVec& out, uint32_t value) { append_be(out, value); }
void put_be64(ByteVec& out, uint64_t value) { append_be(out, value); }
void put_le16(ByteVec& out, uint16_t value) { append_le(out, value); }
void put_le32(ByteVec& out, uint32_t value) { append_le(out, value); }
void put_le64(ByteVec& out, uint64_t value) { append_le(out, value); }
void put_le_i16(ByteVec& out, int16_t value) {
    put_le16(out, static_cast<uint16_t>(value));
}
void put_le_i32(ByteVec& out, int32_t value) {
    put_le32(out, static_cast<uint32_t>(value));
}
void put_le_i64(ByteVec& out, int64_t value) {
    put_le64(out, static_cast<uint64_t>(value));
}

void append_zeros(ByteVec& out, std::size_t count) {
    out.resize(out.size() + count, std::byte{0});
}

void align_to(ByteVec& out, std::size_t alignment) {
    const auto remainder = out.size() % alignment;
    if (remainder) append_zeros(out, alignment - remainder);
}

uint64_t align_up(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

ByteVec make_pattern(std::size_t size, uint32_t seed = 0x12345678u) {
    ByteVec data(size);
    uint32_t state = seed ? seed : 0x9e3779b9u;
    for (std::size_t i = 0; i < size; ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        data[i] = static_cast<std::byte>(state & 0xFFu);
    }
    return data;
}

ByteVec make_repeated(std::size_t size, std::byte value) {
    return ByteVec(size, value);
}

void expect_bytes_equal(std::span<const std::byte> actual,
                        std::span<const std::byte> expected) {
    ASSERT_EQ(actual.size(), expected.size());
    EXPECT_TRUE(std::equal(actual.begin(), actual.end(), expected.begin()));
}

std::string unique_id() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto thread_hash = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    return std::to_string(now) + "_" + std::to_string(counter.fetch_add(1)) + "_" +
           std::to_string(thread_hash);
}

class TempDir {
  public:
    TempDir() : path_(fs::temp_directory_path() / ("assetstudio_unity_tests_" + unique_id())) {
        std::error_code ec;
        fs::create_directories(path_, ec);
    }
    ~TempDir() {
        if (path_.empty()) return;
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const fs::path& path() const { return path_; }
  private:
    fs::path path_;
};

fs::path write_binary_file(const fs::path& path, std::span<const std::byte> data) {
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return {};
    if (!data.empty()) {
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
    out.close();
    return out.good() ? path : fs::path{};
}

const fs::path& testdata_root() {
    static const fs::path root{ASSETSTUDIO_TESTDATA_DIR};
    return root;
}

bool path_exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

// ---------------------------------------------------------------------------
// Raw LZMA1 fixtures (5-byte properties followed by a raw LZMA1 stream).
// Generated with liblzma-compatible LZMA1 properties: lc=3, lp=0, pb=2,
// dictionary size 64 KiB.
// ---------------------------------------------------------------------------

constexpr std::array<unsigned char, 64> kLzmaFixture = {
    0x5d, 0x00, 0x00, 0x01, 0x00, 0x00, 0x2a, 0x1a, 0x08, 0xa2, 0x03, 0x25,
    0x66, 0xf1, 0x4b, 0x78, 0xc5, 0xa2, 0x05, 0xff, 0x2e, 0xe6, 0xd9, 0xd2,
    0x20, 0x1a, 0xad, 0x34, 0xf8, 0xe2, 0x1d, 0xe8, 0x41, 0x36, 0xfa, 0xdc,
    0x06, 0x69, 0xbb, 0x3c, 0xe4, 0x10, 0x34, 0x27, 0x09, 0xeb, 0xb3, 0x66,
    0xe3, 0xed, 0x37, 0x98, 0xed, 0x92, 0x5f, 0x6b, 0x27, 0x32, 0x3f, 0xff,
    0xe9, 0xac, 0x60, 0x00,
};

constexpr std::array<unsigned char, 57> kWebLzmaFixture = {
    0x5d, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x67, 0xfe, 0xa8, 0xe4, 0xd2,
    0x5f, 0x58, 0xff, 0xca, 0xf8, 0xe2, 0x7b, 0xec, 0x54, 0x80, 0x99, 0xd9,
    0x44, 0xb1, 0xab, 0x6b, 0x85, 0xe1, 0xad, 0x11, 0x03, 0xac, 0xb7, 0x24,
    0x30, 0x83, 0xfc, 0xbf, 0x8c, 0x4a, 0xa8, 0x3f, 0xce, 0x2b, 0x91, 0xdf,
    0x88, 0xea, 0x01, 0xff, 0xff, 0xbf, 0xae, 0x00, 0x00,
};

template <std::size_t N>
std::span<const std::byte> fixture_view(const std::array<unsigned char, N>& data) {
    return {reinterpret_cast<const std::byte*>(data.data()), data.size()};
}

std::string lzma_fixture_payload() {
    std::string text;
    for (int i = 0; i < 8; ++i) text += "The quick brown fox jumps over the lazy dog. ";
    return text;
}

ByteVec compress_checked(compression::CompressionType codec,
                         std::span<const std::byte> input, int level = -1) {
    auto result = compression::compress(codec, input, level);
    if (!result) throw std::runtime_error("Synthetic fixture compression failed: " +
                                          result.error().message);
    return std::move(*result);
}

// ---------------------------------------------------------------------------
// Synthetic UnityFS builder
// ---------------------------------------------------------------------------

struct FsOptions {
    uint32_t version = 8;
    compression::CompressionType info_codec = compression::CompressionType::None;
    bool info_at_end = false;
    bool header_padding = false;
    bool padding = false;
    std::string unity_version = "5.x.x";
    std::string unity_revision = "2022.3.10f1";
};

struct RawBlock {
    ByteVec stored;
    uint32_t uncompressed_size = 0;
    uint32_t compressed_size = 0;
    uint16_t flags = 0;
    std::optional<uint64_t> relative_offset;
};

struct RawNode {
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t flags = 0;
    std::string path;
};

struct BuiltFs {
    ByteVec bytes;
    uint64_t header_size = 0;
    uint64_t info_offset = 0;
    uint64_t payload_start = 0;
    uint64_t total_size = 0;
    uint32_t flags = 0;
    uint32_t compressed_info_size = 0;
    uint32_t uncompressed_info_size = 0;
    std::size_t size_field_offset = 0;
    std::size_t compressed_info_field_offset = 0;
    std::size_t uncompressed_info_field_offset = 0;
    std::size_t flags_field_offset = 0;
};

BuiltFs build_unityfs(const FsOptions& opt, std::span<const RawBlock> blocks,
                      std::span<const RawNode> nodes) {
    ByteVec directory(16, std::byte{0});
    put_be32(directory, static_cast<uint32_t>(blocks.size()));
    uint64_t relative = 0;
    for (const auto& block : blocks) {
        put_be32(directory, block.uncompressed_size);
        put_be32(directory, block.compressed_size);
        put_be16(directory, block.flags);
        if (opt.version >= 9) {
            put_be64(directory, block.relative_offset.value_or(relative));
        }
        relative += static_cast<uint64_t>(block.stored.size());
    }
    put_be32(directory, static_cast<uint32_t>(nodes.size()));
    for (const auto& node : nodes) {
        put_be64(directory, node.offset);
        put_be64(directory, node.size);
        put_be32(directory, node.flags);
        put_cstr(directory, node.path);
    }

    const int info_level = opt.info_codec == compression::CompressionType::LZ4HC ? 9 : -1;
    auto packed_info = compress_checked(opt.info_codec, view(directory), info_level);
    uint32_t flags = static_cast<uint32_t>(opt.info_codec);
    if (opt.info_at_end) flags |= 0x80u;
    if (opt.padding) flags |= 0x200u;

    ByteVec header;
    put_cstr(header, "UnityFS");
    put_be32(header, opt.version);
    put_cstr(header, opt.unity_version);
    put_cstr(header, opt.unity_revision);
    const auto size_field_offset = header.size();
    put_be64(header, 0);
    const auto compressed_info_field_offset = header.size();
    put_be32(header, static_cast<uint32_t>(packed_info.size()));
    const auto uncompressed_info_field_offset = header.size();
    put_be32(header, static_cast<uint32_t>(directory.size()));
    const auto flags_field_offset = header.size();
    put_be32(header, flags);
    if (opt.version >= 7 || (opt.version == 6 && opt.header_padding)) align_to(header, 16);

    uint64_t payload_size = 0;
    for (const auto& block : blocks) payload_size += static_cast<uint64_t>(block.stored.size());

    const uint64_t header_size = static_cast<uint64_t>(header.size());
    uint64_t info_offset = 0;
    uint64_t payload_start = 0;
    uint64_t total_size = 0;
    if (opt.info_at_end) {
        payload_start = opt.padding ? align_up(header_size, 16) : header_size;
        info_offset = payload_start + payload_size;
        total_size = info_offset + static_cast<uint64_t>(packed_info.size());
    } else {
        info_offset = header_size;
        payload_start = info_offset + static_cast<uint64_t>(packed_info.size());
        if (opt.padding) payload_start = align_up(payload_start, 16);
        total_size = payload_start + payload_size;
    }

    io::write_be<uint64_t>(header.data() + size_field_offset, total_size);
    ByteVec bytes(static_cast<std::size_t>(total_size), std::byte{0});
    std::copy(header.begin(), header.end(), bytes.begin());
    std::copy(packed_info.begin(), packed_info.end(),
              bytes.begin() + static_cast<std::ptrdiff_t>(info_offset));
    uint64_t cursor = payload_start;
    for (const auto& block : blocks) {
        std::copy(block.stored.begin(), block.stored.end(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(cursor));
        cursor += static_cast<uint64_t>(block.stored.size());
    }

    BuiltFs built;
    built.bytes = std::move(bytes);
    built.header_size = header_size;
    built.info_offset = info_offset;
    built.payload_start = payload_start;
    built.total_size = total_size;
    built.flags = flags;
    built.compressed_info_size = static_cast<uint32_t>(packed_info.size());
    built.uncompressed_info_size = static_cast<uint32_t>(directory.size());
    built.size_field_offset = size_field_offset;
    built.compressed_info_field_offset = compressed_info_field_offset;
    built.uncompressed_info_field_offset = uncompressed_info_field_offset;
    built.flags_field_offset = flags_field_offset;
    return built;
}

struct BundleNodeSpec {
    std::string path;
    ByteVec data;
    uint32_t flags = 0;
};

struct BundleNodesOptions {
    FsOptions fs;
    compression::CompressionType block_codec = compression::CompressionType::None;
    std::size_t block_size = 0;
    int level = -1;
};

BuiltFs build_fs_nodes(std::span<const BundleNodeSpec> nodes, const BundleNodesOptions& opt) {
    ByteVec storage;
    std::vector<RawNode> raw_nodes;
    raw_nodes.reserve(nodes.size());
    for (const auto& node : nodes) {
        const uint64_t offset = static_cast<uint64_t>(storage.size());
        storage.insert(storage.end(), node.data.begin(), node.data.end());
        raw_nodes.push_back({offset, static_cast<uint64_t>(node.data.size()), node.flags, node.path});
    }
    std::vector<RawBlock> blocks;
    const std::size_t chunk_size =
        opt.block_size ? opt.block_size : std::max<std::size_t>(1, storage.size());
    int level = opt.level;
    if (level < 0 && opt.block_codec == compression::CompressionType::LZ4HC) level = 9;
    if (level < 0 && opt.block_codec == compression::CompressionType::Zstd) level = 3;
    for (std::size_t offset = 0; offset < storage.size(); offset += chunk_size) {
        const std::size_t count = std::min(chunk_size, storage.size() - offset);
        auto encoded = compress_checked(opt.block_codec, view(storage).subspan(offset, count), level);
        RawBlock block;
        block.stored = std::move(encoded);
        block.uncompressed_size = static_cast<uint32_t>(count);
        block.compressed_size = static_cast<uint32_t>(block.stored.size());
        block.flags = static_cast<uint16_t>(opt.block_codec);
        blocks.push_back(std::move(block));
    }
    return build_unityfs(opt.fs, blocks, raw_nodes);
}

core::Result<unity::BundleReader>
open_bundle_memory(const ByteVec& bytes, core::MemoryBudget budget = core::MemoryBudget::global(),
                   std::size_t cache_bytes = kCacheLimit) {
    return unity::BundleReader::open(unity::ResourceFile::memory(bytes), std::move(budget),
                                     cache_bytes);
}

// ---------------------------------------------------------------------------
// Synthetic SerializedFile / TypeTree builders
// ---------------------------------------------------------------------------

struct TreeNodeSpec {
    std::string type;
    std::string name;
    int32_t byte_size = -1;
    int32_t index = 0;
    uint32_t version = 0;
    uint32_t level = 0;
    uint32_t flags = 0;
    uint32_t meta_flag = 0;
    uint64_t reference = 0;
};

void append_modern_tree(ByteVec& out, uint32_t format, std::span<const TreeNodeSpec> nodes,
                        std::size_t reference_count = 0) {
    std::map<std::string, uint32_t> ids;
    std::string table;
    auto intern = [&](const std::string& text) -> uint32_t {
        auto it = ids.find(text);
        if (it != ids.end()) return it->second;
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
    for (const auto& node : nodes) {
        type_ids.push_back(intern(node.type));
        name_ids.push_back(intern(node.name));
    }

    if (format >= 23) {
        append_text(out, "mhtt");
        put_le32(out, 0);
    }
    put_le32(out, static_cast<uint32_t>(nodes.size()));
    put_le32(out, static_cast<uint32_t>(table.size()));
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto& node = nodes[i];
        put_le16(out, static_cast<uint16_t>(node.version));
        out.push_back(static_cast<std::byte>(node.level));
        out.push_back(static_cast<std::byte>(node.flags));
        put_le32(out, type_ids[i]);
        put_le32(out, name_ids[i]);
        put_le_i32(out, node.byte_size);
        put_le_i32(out, node.index);
        put_le32(out, node.meta_flag);
        if (format >= 19) put_le64(out, node.reference);
    }
    append_text(out, table);
    if (format >= 26) {
        put_le32(out, static_cast<uint32_t>(reference_count));
        for (std::size_t i = 0; i < reference_count * 16; ++i)
            out.push_back(static_cast<std::byte>(0xAB));
    }
}

struct SynthType {
    int32_t class_id = 1;
    bool is_stripped = false;
    int16_t script_type_index = -1;
    std::vector<TreeNodeSpec> tree;
};

struct SynthObject {
    int64_t path_id = 1;
    int32_t type_id = 0;
    ByteVec data;
    std::optional<uint32_t> offset_override;
};

struct SynthSerializedOptions {
    std::string unity_version = "2022.3.10f1";
    int32_t target_platform = 5;
    bool enable_type_tree = true;
    std::vector<SynthType> types;
    std::vector<SynthObject> objects;
};

struct BuiltSerialized {
    ByteVec bytes;
    uint32_t metadata_size = 0;
    uint64_t data_offset = 0;
    uint32_t file_size = 0;
};

BuiltSerialized build_serialized(const SynthSerializedOptions& opt) {
    std::vector<uint64_t> offsets(opt.objects.size());
    uint64_t data_cursor = 0;
    for (std::size_t i = 0; i < opt.objects.size(); ++i) {
        offsets[i] = opt.objects[i].offset_override
                         ? static_cast<uint64_t>(*opt.objects[i].offset_override)
                         : data_cursor;
        data_cursor += static_cast<uint64_t>(opt.objects[i].data.size());
    }

    ByteVec metadata;
    put_cstr(metadata, opt.unity_version);
    put_le_i32(metadata, opt.target_platform);
    metadata.push_back(static_cast<std::byte>(opt.enable_type_tree ? 1 : 0));
    put_le32(metadata, static_cast<uint32_t>(opt.types.size()));
    for (const auto& type : opt.types) {
        put_le_i32(metadata, type.class_id);
        metadata.push_back(static_cast<std::byte>(type.is_stripped ? 1 : 0));
        put_le_i16(metadata, type.script_type_index);
        if (type.class_id == 114) append_zeros(metadata, 16);
        append_zeros(metadata, 16);
        if (opt.enable_type_tree) append_modern_tree(metadata, 17, type.tree);
    }
    put_le32(metadata, static_cast<uint32_t>(opt.objects.size()));
    for (std::size_t i = 0; i < opt.objects.size(); ++i) {
        align_to(metadata, 4);
        const auto& object = opt.objects[i];
        put_le_i64(metadata, object.path_id);
        put_le32(metadata, static_cast<uint32_t>(offsets[i]));
        put_le32(metadata, static_cast<uint32_t>(object.data.size()));
        put_le_i32(metadata, object.type_id);
    }
    put_le32(metadata, 0); // scripts
    put_le32(metadata, 0); // externals
    put_cstr(metadata, ""); // user information

    const uint64_t data_offset = align_up(20 + static_cast<uint64_t>(metadata.size()), 16);
    const uint64_t file_size = data_offset + data_cursor;
    if (file_size > std::numeric_limits<uint32_t>::max())
        throw std::runtime_error("Synthetic SerializedFile too large");

    ByteVec bytes;
    put_be32(bytes, static_cast<uint32_t>(metadata.size()));
    put_be32(bytes, static_cast<uint32_t>(file_size));
    put_be32(bytes, 17);
    put_be32(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(std::byte{0});
    append_zeros(bytes, 3);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(static_cast<std::size_t>(data_offset), std::byte{0});
    for (const auto& object : opt.objects) {
        bytes.insert(bytes.end(), object.data.begin(), object.data.end());
    }

    BuiltSerialized built;
    built.bytes = std::move(bytes);
    built.metadata_size = static_cast<uint32_t>(metadata.size());
    built.data_offset = data_offset;
    built.file_size = static_cast<uint32_t>(file_size);
    return built;
}

unity::TypeTreeNode make_tree_node(uint32_t level, std::string type, std::string name,
                                   int32_t byte_size = -1, uint32_t flags = 0,
                                   uint64_t reference = 0) {
    unity::TypeTreeNode node;
    node.level = level;
    node.type = std::move(type);
    node.name = std::move(name);
    node.byte_size = byte_size;
    node.flags = flags;
    node.reference = reference;
    return node;
}

unity::TypeTree make_tree(std::vector<unity::TypeTreeNode> nodes) {
    unity::TypeTree tree;
    for (std::size_t i = 0; i < nodes.size(); ++i)
        nodes[i].index = static_cast<int32_t>(i);
    tree.nodes = std::move(nodes);
    return tree;
}

} // namespace

// ===========================================================================
// Compression
// ===========================================================================

TEST(CompressionTest, NamesAndUnityCodecMapping) {
    using C = compression::CompressionType;
    EXPECT_EQ(compression::name(C::None), "None");
    EXPECT_EQ(compression::name(C::LZMA), "LZMA");
    EXPECT_EQ(compression::name(C::LZ4), "LZ4");
    EXPECT_EQ(compression::name(C::LZ4HC), "LZ4HC");
    EXPECT_EQ(compression::name(C::LZHAM), "LZHAM");
    EXPECT_EQ(compression::name(C::Zstd), "Zstd");
    EXPECT_EQ(compression::name(C::Zlib), "Zlib");
    EXPECT_EQ(compression::name(C::Deflate), "Deflate");
    EXPECT_EQ(compression::name(C::GZip), "GZip");
    EXPECT_EQ(compression::name(static_cast<C>(200)), "Unknown");

    auto codec = [](uint32_t flags) {
        auto result = compression::unity_codec(flags);
        EXPECT_TRUE(result.has_value()) << "flags=" << flags;
        return result.value_or(C::None);
    };
    EXPECT_EQ(codec(0), C::None);
    EXPECT_EQ(codec(1), C::LZMA);
    EXPECT_EQ(codec(2), C::LZ4);
    EXPECT_EQ(codec(3), C::LZ4HC);
    EXPECT_EQ(codec(5), C::Zstd);
    EXPECT_EQ(codec(0x80000002u), C::LZ4);
    EXPECT_EQ(codec(0x43u), C::LZ4HC);
    EXPECT_EQ(codec(0x40u), C::None);

    for (uint32_t flags : {4u, 6u, 7u, 63u}) {
        auto result = compression::unity_codec(flags);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::NotSupported);
    }
}

TEST(CompressionTest, RoundTripsAllCompressibleCodecs) {
    using C = compression::CompressionType;
    const std::array<C, 7> codecs = {C::None, C::LZ4, C::LZ4HC, C::Zstd,
                                     C::Zlib, C::Deflate, C::GZip};
    const std::array<ByteVec, 4> payloads = {
        ByteVec{},
        to_bytes("hello compression"),
        make_repeated(16 * kKiB, std::byte{0x5A}),
        make_pattern(32 * kKiB, 0xABCDEF01u),
    };
    for (auto codec : codecs) {
        for (const auto& payload : payloads) {
            const auto label = std::string(compression::name(codec));
            auto compressed = compression::compress(codec, view(payload));
            ASSERT_TRUE(compressed.has_value())
                << label << ": " << compressed.error().message;
            auto decompressed = compression::decompress(codec, view(*compressed), payload.size());
            ASSERT_TRUE(decompressed.has_value())
                << label << " size=" << payload.size() << ": "
                << decompressed.error().message;
            EXPECT_EQ(*decompressed, payload) << label << " size=" << payload.size();
        }
    }
}

TEST(CompressionTest, SupportsCompressionLevels) {
    using C = compression::CompressionType;
    const auto payload = make_repeated(24 * kKiB, std::byte{0x31});
    const std::array<std::pair<C, std::array<int, 3>>, 3> cases = {{
        {C::LZ4, {1, 6, 12}},
        {C::LZ4HC, {1, 9, 12}},
        {C::Zstd, {1, 3, 12}},
    }};
    for (const auto& [codec, levels] : cases) {
        for (int level : levels) {
            auto compressed = compression::compress(codec, view(payload), level);
            ASSERT_TRUE(compressed.has_value()) << compression::name(codec) << " level " << level;
            auto decompressed =
                compression::decompress(codec, view(*compressed), payload.size());
            ASSERT_TRUE(decompressed.has_value())
                << compression::name(codec) << " level " << level;
            EXPECT_EQ(*decompressed, payload);
        }
    }
    for (int level : {-1, 0, 1, 6, 9}) {
        auto compressed = compression::compress(C::Zlib, view(payload), level);
        ASSERT_TRUE(compressed.has_value()) << "zlib level " << level;
        auto decompressed = compression::decompress(C::Zlib, view(*compressed), payload.size());
        ASSERT_TRUE(decompressed.has_value());
        EXPECT_EQ(*decompressed, payload);
    }
    for (auto codec : {C::LZMA, C::LZHAM, static_cast<C>(99)}) {
        auto result = compression::compress(codec, view(payload));
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::NotSupported);
    }
}

TEST(CompressionTest, DecompressesUnityRawLzma1Fixture) {
    using C = compression::CompressionType;
    const std::string expected = lzma_fixture_payload();
    ASSERT_EQ(expected.size(), 360u);
    auto result = compression::decompress(C::LZMA, fixture_view(kLzmaFixture), expected.size());
    ASSERT_TRUE(result.has_value()) << result.error().message;
    expect_bytes_equal(view(*result), view(to_bytes(expected)));

    EXPECT_FALSE(compression::decompress(C::LZMA, fixture_view(kLzmaFixture), 359).has_value());
    EXPECT_FALSE(compression::decompress(C::LZMA, fixture_view(kLzmaFixture), 361).has_value());

    ByteVec truncated(fixture_view(kLzmaFixture).begin(),
                      fixture_view(kLzmaFixture).begin() + 4);
    auto short_result = compression::decompress(C::LZMA, view(truncated), expected.size());
    ASSERT_FALSE(short_result.has_value());
    EXPECT_EQ(short_result.error().code, ErrorCode::DecompressionError);

    ByteVec corrupt(fixture_view(kLzmaFixture).begin(), fixture_view(kLzmaFixture).end());
    corrupt[10] = static_cast<std::byte>(
        std::to_integer<unsigned>(corrupt[10]) ^ 0xFFu);
    auto corrupt_result = compression::decompress(C::LZMA, view(corrupt), expected.size());
    ASSERT_FALSE(corrupt_result.has_value());
    EXPECT_EQ(corrupt_result.error().code, ErrorCode::DecompressionError);

    ByteVec bad_props(5 + 64, std::byte{0});
    bad_props[0] = static_cast<std::byte>(0xFF);
    auto bad_props_result = compression::decompress(C::LZMA, view(bad_props), expected.size());
    ASSERT_FALSE(bad_props_result.has_value());
    EXPECT_EQ(bad_props_result.error().code, ErrorCode::DecompressionError);

    ByteVec huge_dict = {std::byte{0x5d}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
                         std::byte{0xff}};
    append_zeros(huge_dict, 64);
    auto huge_dict_result = compression::decompress(C::LZMA, view(huge_dict), 64);
    ASSERT_FALSE(huge_dict_result.has_value());
    EXPECT_EQ(huge_dict_result.error().code, ErrorCode::DecompressionError);
}

TEST(CompressionTest, RejectsCorruptTruncatedAndWrongSizeData) {
    using C = compression::CompressionType;
    const std::array<C, 7> codecs = {C::None, C::LZ4, C::LZ4HC, C::Zstd,
                                     C::Zlib, C::Deflate, C::GZip};
    const auto payload = make_repeated(4 * kKiB, std::byte{0x42});
    const ByteVec garbage = {std::byte{0xFF}, std::byte{0xFE}, std::byte{0x00},
                             std::byte{0x13}, std::byte{0x37}};
    for (auto codec : codecs) {
        const auto label = std::string(compression::name(codec));
        auto bad = compression::decompress(codec, view(garbage), 64);
        ASSERT_FALSE(bad.has_value()) << label;
        EXPECT_EQ(bad.error().code, ErrorCode::DecompressionError) << label;

        auto compressed = compression::compress(codec, view(payload));
        ASSERT_TRUE(compressed.has_value()) << label;
        if (compressed->size() > 1) {
            ByteVec truncated(compressed->begin(), compressed->end() - 1);
            auto truncated_result =
                compression::decompress(codec, view(truncated), payload.size());
            ASSERT_FALSE(truncated_result.has_value()) << label;
            EXPECT_EQ(truncated_result.error().code, ErrorCode::DecompressionError) << label;
        }
        auto too_small =
            compression::decompress(codec, view(*compressed), payload.size() - 1);
        ASSERT_FALSE(too_small.has_value()) << label;
        EXPECT_EQ(too_small.error().code, ErrorCode::DecompressionError) << label;
        auto too_large =
            compression::decompress(codec, view(*compressed), payload.size() + 1);
        ASSERT_FALSE(too_large.has_value()) << label;
        EXPECT_EQ(too_large.error().code, ErrorCode::DecompressionError) << label;
    }

    auto unsupported = compression::decompress(C::LZHAM, view(garbage), 64);
    ASSERT_FALSE(unsupported.has_value());
    EXPECT_EQ(unsupported.error().code, ErrorCode::NotSupported);
    auto unknown = compression::decompress(static_cast<C>(77), view(garbage), 64);
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error().code, ErrorCode::NotSupported);
}

TEST(CompressionTest, EnforcesOutputLimitsAndRejectsBombs) {
    using C = compression::CompressionType;
    const ByteVec small = to_bytes("12345678");
    auto over_limit = compression::decompress(C::None, view(small), small.size(), 7);
    ASSERT_FALSE(over_limit.has_value());
    EXPECT_EQ(over_limit.error().code, ErrorCode::LimitExceeded);

    const std::size_t int_max = static_cast<std::size_t>(std::numeric_limits<int>::max());
    auto int_limit = compression::decompress(C::None, view(small), int_max, int_max + 1);
    ASSERT_FALSE(int_limit.has_value());
    EXPECT_EQ(int_limit.error().code, ErrorCode::LimitExceeded);

    const auto zeros = make_repeated(kMiB, std::byte{0});
    for (auto codec : {C::LZ4, C::Zstd}) {
        auto compressed = compression::compress(codec, view(zeros));
        ASSERT_TRUE(compressed.has_value());
        auto ok = compression::decompress(codec, view(*compressed), zeros.size());
        ASSERT_TRUE(ok.has_value());
        EXPECT_EQ(*ok, zeros);

        auto bomb = compression::decompress(codec, view(*compressed), zeros.size(), 64 * kKiB);
        ASSERT_FALSE(bomb.has_value());
        EXPECT_EQ(bomb.error().code, ErrorCode::LimitExceeded);

        auto wrong_size = compression::decompress(codec, view(*compressed), 1024);
        ASSERT_FALSE(wrong_size.has_value());
        EXPECT_EQ(wrong_size.error().code, ErrorCode::DecompressionError);
    }
}

// ===========================================================================
// UnityVersion
// ===========================================================================

namespace {

unity::UnityVersion parse_version(std::string_view text) {
    auto result = unity::UnityVersion::parse(text);
    EXPECT_TRUE(result.has_value()) << "Failed to parse '" << text << "'";
    return result.value_or(unity::UnityVersion{});
}

} // namespace

TEST(UnityVersionTest, ParsesHistoricalAndModernVersions) {
    {
        const auto v = parse_version("2.5.0f5");
        EXPECT_EQ(v.major, 2);
        EXPECT_EQ(v.minor, 5);
        EXPECT_EQ(v.build, 0);
        EXPECT_EQ(v.release_type, 'f');
        EXPECT_EQ(v.revision, 5);
    }
    {
        const auto v = parse_version("5.3");
        EXPECT_EQ(v.major, 5);
        EXPECT_EQ(v.minor, 3);
        EXPECT_EQ(v.build, 0);
        EXPECT_EQ(v.release_type, 'f');
        EXPECT_EQ(v.revision, 0);
    }
    {
        const auto v = parse_version("2021.3.20f1");
        EXPECT_EQ(v.major, 2021);
        EXPECT_EQ(v.minor, 3);
        EXPECT_EQ(v.build, 20);
        EXPECT_EQ(v.release_type, 'f');
        EXPECT_EQ(v.revision, 1);
    }
    {
        const auto v = parse_version("6000.7.0b2");
        EXPECT_EQ(v.major, 6000);
        EXPECT_EQ(v.minor, 7);
        EXPECT_EQ(v.build, 0);
        EXPECT_EQ(v.release_type, 'b');
        EXPECT_EQ(v.revision, 2);
        EXPECT_EQ(v, (unity::UnityVersion{6000, 7, 0, 'b', 2}));
    }
    const std::array<std::tuple<std::string_view, char, int>, 5> stages = {{
        {"2023.1.0a16", 'a', 16},
        {"2023.1.0b11", 'b', 11},
        {"2023.1.0c1", 'c', 1},
        {"2023.1.0f1", 'f', 1},
        {"2023.1.0p2", 'p', 2},
    }};
    for (const auto& [text, stage, revision] : stages) {
        const auto v = parse_version(text);
        EXPECT_EQ(v.release_type, stage) << text;
        EXPECT_EQ(v.revision, revision) << text;
    }
    const auto default_build = parse_version("2022.3");
    EXPECT_EQ(default_build, (unity::UnityVersion{2022, 3, 0, 'f', 0}));
    const auto default_stage = parse_version("2022.3.10");
    EXPECT_EQ(default_stage, (unity::UnityVersion{2022, 3, 10, 'f', 0}));
}

TEST(UnityVersionTest, RejectsInvalidVersionStrings) {
    const std::array<std::string_view, 27> invalid = {
        "",           " ",          "2",          "2.",          ".3",
        "2..3",       "2.3.",       "2.3.4.",     "2.3.4f",      "2.3.4f1x",
        "2.3.4g1",    "2.3.4F1",    "2.3.4c",     "2.3.4-1",     "-2.3.4",
        "2.-3.4",     "2.3.-4",     "2.3.4f-1",   "2.3.4f1.2",   "2.3.4.5",
        " 2.3.4f1",   "2.3.4f1 ",   "2.3.4a 1",   "2.x.1",       "x.3.1",
        "2.3.4ff1",   "999999999999999999999999.0.0",
    };
    for (auto text : invalid) {
        auto result = unity::UnityVersion::parse(text);
        ASSERT_FALSE(result.has_value()) << "Unexpectedly parsed '" << text << "'";
        EXPECT_EQ(result.error().code, ErrorCode::ParseError) << text;
    }
}

TEST(UnityVersionTest, OrdersVersionsAndImplementsAtLeast) {
    auto less = [](std::string_view a, std::string_view b) {
        return parse_version(a) < parse_version(b);
    };
    EXPECT_TRUE(less("2.5.0f5", "2.6.0f1"));
    EXPECT_TRUE(less("2019.4.0f1", "2020.1.0a1"));
    EXPECT_TRUE(less("2020.1.0a1", "2020.1.0f1"));
    EXPECT_TRUE(less("2020.1.0f1", "2020.1.1f1"));
    EXPECT_TRUE(less("2020.1.0f1", "2020.2.0f1"));
    EXPECT_TRUE(less("2020.3.0a1", "2020.3.0b2"));
    EXPECT_TRUE(less("2020.3.0b2", "2020.3.0c1"));
    EXPECT_TRUE(less("2020.3.0c1", "2020.3.0f1"));
    EXPECT_TRUE(less("2020.3.0f1", "2020.3.0p1"));
    EXPECT_TRUE(less("2020.3.0f1", "2020.3.0f2"));
    EXPECT_TRUE(less("6000.7.0a1", "6000.7.0b2"));
    EXPECT_TRUE(parse_version("2022.3.10f1") == parse_version("2022.3.10f1"));
    EXPECT_TRUE(parse_version("2022.3.10f1") != parse_version("2022.3.10f2"));
    EXPECT_TRUE(parse_version("2023.1.0a16") > parse_version("2022.3.10f1"));

    const auto v = parse_version("2022.3.10f1");
    EXPECT_TRUE(v.at_least(2022));
    EXPECT_TRUE(v.at_least(2021, 12));
    EXPECT_TRUE(v.at_least(2022, 3));
    EXPECT_TRUE(v.at_least(2022, 3, 10));
    EXPECT_TRUE(v.at_least(2022, 3, 10, 'f', 1));
    EXPECT_FALSE(v.at_least(2022, 3, 10, 'f', 2));
    EXPECT_FALSE(v.at_least(2022, 3, 10, 'p'));
    EXPECT_FALSE(v.at_least(2022, 3, 11));
    EXPECT_FALSE(v.at_least(2023));

    const auto prerelease = parse_version("6000.7.0b2");
    EXPECT_TRUE(prerelease.at_least(6000, 7));
    EXPECT_TRUE(prerelease.at_least(6000, 7, 0, 'b', 2));
    EXPECT_FALSE(prerelease.at_least(6000, 7, 0, 'b', 3));
    EXPECT_FALSE(prerelease.at_least(6000, 7, 0, 'c'));
    EXPECT_FALSE(prerelease.at_least(6000, 7, 0, 'f'));
}

// ===========================================================================
// Synthetic UnityFS bundles
// ===========================================================================

namespace {

core::MemoryBudget test_budget(std::size_t bytes = 128 * kMiB) {
    return core::MemoryBudget(bytes);
}

} // namespace

TEST(UnityFsSyntheticTest, LoadsUncompressedArchiveWithMultipleNodes) {
    const ByteVec first = make_pattern(257, 0x11111111u);
    const ByteVec second = to_bytes("hello from the second directory node");
    const std::array<BundleNodeSpec, 2> nodes = {{
        {"first.bin", first, 0},
        {"nested/second.txt", second, 4},
    }};
    BundleNodesOptions opt;
    const auto built = build_fs_nodes(nodes, opt);
    auto budget = test_budget();
    auto reader = open_bundle_memory(built.bytes, budget);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;

    EXPECT_EQ(reader->header.signature, "UnityFS");
    EXPECT_EQ(reader->header.version, 8u);
    EXPECT_EQ(reader->header.unity_version, "5.x.x");
    EXPECT_EQ(reader->header.unity_revision, "2022.3.10f1");
    EXPECT_EQ(reader->header.size, built.total_size);
    EXPECT_EQ(reader->header.flags, 0u);
    EXPECT_EQ(reader->header.compressed_info_size, built.compressed_info_size);
    EXPECT_EQ(reader->header.uncompressed_info_size, built.uncompressed_info_size);
    ASSERT_EQ(reader->blocks().size(), 1u);
    EXPECT_EQ(reader->blocks()[0].flags, 0u);
    EXPECT_EQ(reader->blocks()[0].uncompressed_size, first.size() + second.size());
    EXPECT_EQ(reader->blocks()[0].compressed_size, first.size() + second.size());
    EXPECT_EQ(reader->blocks()[0].offset, 0u);
    ASSERT_EQ(reader->nodes.size(), 2u);
    EXPECT_EQ(reader->nodes[0].path, "first.bin");
    EXPECT_EQ(reader->nodes[1].path, "nested/second.txt");
    EXPECT_EQ(reader->nodes[1].flags, 4u);
    EXPECT_EQ(reader->nodes[0].size, first.size());
    EXPECT_EQ(reader->nodes[1].offset, first.size());

    auto node0 = reader->node(0);
    ASSERT_TRUE(node0.has_value());
    auto data0 = node0->read_range(0, static_cast<std::size_t>(node0->size()));
    ASSERT_TRUE(data0.has_value());
    expect_bytes_equal(view(*data0), view(first));
    auto node1 = reader->node(1);
    ASSERT_TRUE(node1.has_value());
    auto data1 = node1->read_range(0, static_cast<std::size_t>(node1->size()));
    ASSERT_TRUE(data1.has_value());
    expect_bytes_equal(view(*data1), view(second));

    auto missing = reader->node(2);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code, ErrorCode::BoundsError);
    const auto total_size = first.size() + second.size();
    auto out_of_range = reader->read_range(total_size, 1);
    ASSERT_FALSE(out_of_range.has_value());
    EXPECT_EQ(out_of_range.error().code, ErrorCode::BoundsError);
}

TEST(UnityFsSyntheticTest, LoadsLz4AndLz4HcCompressedArchives) {
    using C = compression::CompressionType;
    const ByteVec payload = make_repeated(32 * kKiB, std::byte{0x6B});
    const std::array<BundleNodeSpec, 1> nodes = {{"blob.bin", payload, 0}};
    for (auto codec : {C::LZ4, C::LZ4HC}) {
        const auto label = std::string(compression::name(codec));
        BundleNodesOptions opt;
        opt.fs.info_codec = codec;
        opt.block_codec = codec;
        opt.level = codec == C::LZ4HC ? 9 : -1;
        const auto built = build_fs_nodes(nodes, opt);
        auto reader = open_bundle_memory(built.bytes, test_budget());
        ASSERT_TRUE(reader.has_value()) << label << ": " << reader.error().message;
        EXPECT_EQ(reader->header.flags, static_cast<uint32_t>(codec)) << label;
        ASSERT_EQ(reader->blocks().size(), 1u) << label;
        EXPECT_EQ(reader->blocks()[0].flags, static_cast<uint16_t>(codec)) << label;
        EXPECT_EQ(reader->blocks()[0].uncompressed_size, payload.size()) << label;
        EXPECT_LT(reader->blocks()[0].compressed_size, reader->blocks()[0].uncompressed_size)
            << label;
        auto node = reader->node(0);
        ASSERT_TRUE(node.has_value()) << label;
        auto data = node->read_range(0, static_cast<std::size_t>(node->size()));
        ASSERT_TRUE(data.has_value()) << label << ": " << data.error().message;
        expect_bytes_equal(view(*data), view(payload));
    }
}

TEST(UnityFsSyntheticTest, SupportsInfoAtEndAndPayloadPadding) {
    const ByteVec payload = make_repeated(12 * kKiB, std::byte{0x77});
    const std::array<BundleNodeSpec, 2> nodes = {{
        {"at-end.bin", payload, 0},
        {"small.txt", to_bytes("tail node"), 0},
    }};
    {
        BundleNodesOptions opt;
        opt.fs.info_at_end = true;
        opt.fs.info_codec = compression::CompressionType::LZ4;
        opt.block_codec = compression::CompressionType::LZ4;
        const auto built = build_fs_nodes(nodes, opt);
        EXPECT_NE(built.flags & 0x80u, 0u);
        EXPECT_GT(built.info_offset, built.payload_start);
        EXPECT_EQ(built.info_offset + built.compressed_info_size, built.total_size);
        auto reader = open_bundle_memory(built.bytes, test_budget());
        ASSERT_TRUE(reader.has_value()) << reader.error().message;
        EXPECT_EQ(reader->header.flags & 0x80u, 0x80u);
        ASSERT_EQ(reader->nodes.size(), 2u);
        auto data = reader->node(1);
        ASSERT_TRUE(data.has_value());
        auto bytes = data->read_range(0, static_cast<std::size_t>(data->size()));
        ASSERT_TRUE(bytes.has_value());
        expect_bytes_equal(view(*bytes), view(nodes[1].data));
    }
    {
        BundleNodesOptions opt;
        opt.fs.padding = true;
        opt.block_codec = compression::CompressionType::None;
        const auto built = build_fs_nodes(nodes, opt);
        EXPECT_NE(built.flags & 0x200u, 0u);
        EXPECT_EQ(built.payload_start % 16u, 0u);
        EXPECT_GT(built.payload_start, built.info_offset + built.compressed_info_size);
        auto reader = open_bundle_memory(built.bytes, test_budget());
        ASSERT_TRUE(reader.has_value()) << reader.error().message;
        EXPECT_EQ(reader->header.flags & 0x200u, 0x200u);
        ASSERT_EQ(reader->nodes.size(), 2u);
        auto data = reader->node(0);
        ASSERT_TRUE(data.has_value());
        auto bytes = data->read_range(0, static_cast<std::size_t>(data->size()));
        ASSERT_TRUE(bytes.has_value());
        expect_bytes_equal(view(*bytes), view(nodes[0].data));
    }
}

TEST(UnityFsSyntheticTest, ParsesVersion9RelativeBlockOffsets) {
    const ByteVec payload = make_pattern(5 * kKiB, 0x55AA55AAu);
    const std::array<BundleNodeSpec, 1> nodes = {{"v9.bin", payload, 0}};
    BundleNodesOptions opt;
    opt.fs.version = 9;
    opt.fs.info_codec = compression::CompressionType::Zstd;
    opt.block_codec = compression::CompressionType::Zstd;
    opt.block_size = 2 * kKiB;
    const auto built = build_fs_nodes(nodes, opt);
    auto reader = open_bundle_memory(built.bytes, test_budget());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_EQ(reader->header.version, 9u);
    EXPECT_GE(reader->blocks().size(), 3u);
    auto data = reader->node(0);
    ASSERT_TRUE(data.has_value());
    auto bytes = data->read_range(0, static_cast<std::size_t>(data->size()));
    ASSERT_TRUE(bytes.has_value());
    expect_bytes_equal(view(*bytes), view(payload));
}

TEST(UnityFsSyntheticTest, KeepsDecompressionCacheWithinMemoryBudget) {
    using C = compression::CompressionType;
    constexpr std::size_t block_size = 16 * kKiB;
    std::array<ByteVec, 4> payloads;
    std::array<BundleNodeSpec, 4> nodes;
    for (std::size_t i = 0; i < payloads.size(); ++i) {
        payloads[i] = make_repeated(block_size, std::byte{static_cast<unsigned char>(0x20 + i)});
        nodes[i] = BundleNodeSpec{"node" + std::to_string(i) + ".bin", payloads[i], 0};
    }
    BundleNodesOptions opt;
    opt.block_codec = C::LZ4;
    opt.block_size = block_size;
    const auto built = build_fs_nodes(nodes, opt);
    EXPECT_LT(built.uncompressed_info_size, 4096u);

    core::MemoryBudget budget(64 * kKiB);
    auto reader = open_bundle_memory(built.bytes, budget, block_size);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_EQ(budget.used_bytes(), 0u);
    EXPECT_LT(budget.peak_bytes(), 4096u);
    ASSERT_EQ(reader->blocks().size(), 4u);

    for (std::size_t i = 0; i < nodes.size(); ++i) {
        auto node = reader->node(i);
        ASSERT_TRUE(node.has_value());
        auto bytes = node->read_range(0, static_cast<std::size_t>(node->size()));
        ASSERT_TRUE(bytes.has_value()) << bytes.error().message;
        expect_bytes_equal(view(*bytes), view(payloads[i]));
        EXPECT_LE(budget.used_bytes(), block_size) << "node " << i;
        EXPECT_LE(budget.peak_bytes(), budget.max_bytes()) << "node " << i;
    }
    EXPECT_LE(budget.used_bytes(), block_size);
    EXPECT_LT(budget.peak_bytes(), 2 * block_size);
}

TEST(UnityFsSyntheticTest, FailsBlockReadWhenMemoryBudgetIsExhausted) {
    using C = compression::CompressionType;
    const ByteVec payload = make_repeated(32 * kKiB, std::byte{0x33});
    const std::array<BundleNodeSpec, 1> nodes = {{"large.bin", payload, 0}};
    BundleNodesOptions opt;
    opt.block_codec = C::LZ4;
    const auto built = build_fs_nodes(nodes, opt);

    core::MemoryBudget budget(4 * kKiB);
    auto reader = open_bundle_memory(built.bytes, budget);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_EQ(budget.used_bytes(), 0u);
    auto node = reader->node(0);
    ASSERT_TRUE(node.has_value());
    auto bytes = node->read_range(0, static_cast<std::size_t>(node->size()));
    ASSERT_FALSE(bytes.has_value());
    EXPECT_EQ(bytes.error().code, ErrorCode::LimitExceeded);
    EXPECT_EQ(budget.used_bytes(), 0u);
}

TEST(UnityFsSyntheticTest, DoesNotDecompressBlocksUntilNodeRead) {
    using C = compression::CompressionType;
    RawBlock block;
    block.uncompressed_size = 128;
    block.compressed_size = 8;
    block.flags = static_cast<uint16_t>(C::LZ4);
    block.stored = ByteVec(8, std::byte{0xFF});
    const std::array<RawBlock, 1> blocks = {block};
    const std::array<RawNode, 1> nodes = {
        RawNode{0, 128, 0, "corrupt.bin"},
    };
    FsOptions opts;
    const auto built = build_unityfs(opts, blocks, nodes);
    auto reader = open_bundle_memory(built.bytes, test_budget());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    auto node = reader->node(0);
    ASSERT_TRUE(node.has_value());
    auto bytes = node->read_range(0, 128);
    ASSERT_FALSE(bytes.has_value());
    EXPECT_EQ(bytes.error().code, ErrorCode::DecompressionError);
}

TEST(UnityFsSyntheticTest, RejectsOversizedBlocksAndDecompressionBombs) {
    using C = compression::CompressionType;
    {
        RawBlock block;
        block.uncompressed_size = static_cast<uint32_t>(compression::default_limit + 1);
        block.compressed_size = 4;
        block.flags = static_cast<uint16_t>(C::LZ4);
        block.stored = ByteVec(4, std::byte{0});
        const std::array<RawBlock, 1> blocks = {block};
        const std::array<RawNode, 1> nodes = {RawNode{0, 0, 0, "bomb"}};
        const auto built = build_unityfs(FsOptions{}, blocks, nodes);
        auto reader = open_bundle_memory(built.bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
    {
        RawBlock block;
        block.uncompressed_size = 16;
        block.compressed_size = static_cast<uint32_t>(compression::default_limit + 1);
        block.flags = static_cast<uint16_t>(C::Zstd);
        block.stored = ByteVec(4, std::byte{0});
        const std::array<RawBlock, 1> blocks = {block};
        const std::array<RawNode, 1> nodes = {RawNode{0, 16, 0, "bomb"}};
        const auto built = build_unityfs(FsOptions{}, blocks, nodes);
        auto reader = open_bundle_memory(built.bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
    {
        const ByteVec zeros = make_repeated(64 * kKiB, std::byte{0});
        for (auto codec : {C::LZ4, C::Zstd}) {
            auto compressed = compression::compress(codec, view(zeros));
            ASSERT_TRUE(compressed.has_value());
            RawBlock block;
            block.uncompressed_size = 64;
            block.compressed_size = static_cast<uint32_t>(compressed->size());
            block.flags = static_cast<uint16_t>(codec);
            block.stored = *compressed;
            const std::array<RawBlock, 1> blocks = {block};
            const std::array<RawNode, 1> nodes = {RawNode{0, 64, 0, "bomb"}};
            const auto built = build_unityfs(FsOptions{}, blocks, nodes);
            auto reader = open_bundle_memory(built.bytes, test_budget());
            ASSERT_TRUE(reader.has_value()) << reader.error().message;
            auto node = reader->node(0);
            ASSERT_TRUE(node.has_value());
            auto bytes = node->read_range(0, 64);
            ASSERT_FALSE(bytes.has_value());
            EXPECT_EQ(bytes.error().code, ErrorCode::DecompressionError);
        }
    }
}

TEST(UnityFsSyntheticTest, RejectsInfoDecompressionBombAndOversizedInfo) {
    const ByteVec payload = make_repeated(8 * kKiB, std::byte{0x11});
    const std::array<BundleNodeSpec, 1> nodes = {{"info.bin", payload, 0}};
    BundleNodesOptions opt;
    opt.fs.info_codec = compression::CompressionType::LZ4;
    opt.block_codec = compression::CompressionType::LZ4;
    const auto built = build_fs_nodes(nodes, opt);
    {
        auto bytes = built.bytes;
        io::write_be<uint32_t>(bytes.data() + built.uncompressed_info_field_offset,
                               built.uncompressed_info_size + 1);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::DecompressionError);
    }
    {
        auto bytes = built.bytes;
        io::write_be<uint32_t>(bytes.data() + built.compressed_info_field_offset,
                               64u * 1024u * 1024u);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
    {
        auto bytes = built.bytes;
        io::write_be<uint32_t>(bytes.data() + built.uncompressed_info_field_offset,
                               64u * 1024u * 1024u);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
}

TEST(UnityFsSyntheticTest, RejectsTruncatedAndMalformedHeaders) {
    const ByteVec payload = make_repeated(4 * kKiB, std::byte{0x22});
    const std::array<BundleNodeSpec, 1> nodes = {{"data.bin", payload, 0}};
    const auto built = build_fs_nodes(nodes, BundleNodesOptions{});

    {
        auto bytes = built.bytes;
        bytes.resize(bytes.size() - 8);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec bytes(built.bytes.begin(), built.bytes.begin() + 20);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
    }
    {
        ByteVec bytes = to_bytes("BadSignature");
        bytes.resize(64, std::byte{0});
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec empty;
        auto reader = open_bundle_memory(empty, test_budget());
        ASSERT_FALSE(reader.has_value());
    }
    {
        auto bytes = built.bytes;
        io::write_be<uint32_t>(bytes.data() + 8, 10);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::NotSupported);
    }
    {
        auto bytes = built.bytes;
        io::write_be<uint32_t>(bytes.data() + 8, 5);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::NotSupported);
    }
    {
        auto bytes = built.bytes;
        io::write_be<uint64_t>(bytes.data() + built.size_field_offset, built.total_size + 10);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
}

// ---------------------------------------------------------------------------
// WebFile / legacy UnityRaw / UnityWeb / split files
// ---------------------------------------------------------------------------

namespace {

ByteVec build_web_file(std::span<const BundleNodeSpec> nodes, ByteVec& storage_out) {
    ByteVec directory;
    const uint32_t header_size =
        20u + static_cast<uint32_t>(nodes.size() * 12u) + [&] {
            uint32_t total = 0;
            for (const auto& node : nodes) total += static_cast<uint32_t>(node.path.size());
            return total;
        }();
    uint32_t cursor = header_size;
    for (const auto& node : nodes) {
        put_le32(directory, cursor);
        put_le32(directory, static_cast<uint32_t>(node.data.size()));
        put_le32(directory, static_cast<uint32_t>(node.path.size()));
        append_text(directory, node.path);
        cursor += static_cast<uint32_t>(node.data.size());
    }
    ByteVec bytes;
    put_cstr(bytes, "UnityWebData1.0");
    put_le32(bytes, header_size);
    bytes.insert(bytes.end(), directory.begin(), directory.end());
    storage_out.clear();
    for (const auto& node : nodes) {
        storage_out.insert(storage_out.end(), node.data.begin(), node.data.end());
    }
    bytes.insert(bytes.end(), storage_out.begin(), storage_out.end());
    return bytes;
}

struct BuiltLegacyBundle {
    ByteVec bytes;
};

BuiltLegacyBundle build_legacy_bundle(std::string_view signature, uint32_t version,
                                      std::span<const std::byte> stored_payload,
                                      uint32_t uncompressed_size, uint32_t directory_size) {
    ByteVec header;
    put_cstr(header, signature);
    put_be32(header, version);
    put_cstr(header, "5.x.x");
    put_cstr(header, "2019.4.0f1");
    if (version >= 4) append_zeros(header, 20);
    append_zeros(header, 4);
    const auto start_field = header.size();
    put_be32(header, 0);
    append_zeros(header, 4);
    put_be32(header, 1); // level count
    put_be32(header, static_cast<uint32_t>(stored_payload.size()));
    put_be32(header, uncompressed_size);
    if (version >= 2) append_zeros(header, 4);
    put_be32(header, directory_size);
    const uint64_t start = align_up(static_cast<uint64_t>(header.size()), 16);
    if (start > std::numeric_limits<uint32_t>::max())
        throw std::runtime_error("Legacy bundle header too large");
    io::write_be<uint32_t>(header.data() + start_field, static_cast<uint32_t>(start));
    header.resize(static_cast<std::size_t>(start), std::byte{0});
    header.insert(header.end(), stored_payload.begin(), stored_payload.end());
    return {std::move(header)};
}

} // namespace

TEST(WebFileSyntheticTest, ParsesUnityWebDataDirectory) {
    const std::array<BundleNodeSpec, 2> entries = {{
        {"first.txt", to_bytes("alpha payload"), 0},
        {"dir/second.bin", make_pattern(97, 0xCAFEBABEu), 0},
    }};
    ByteVec storage;
    const ByteVec bytes = build_web_file(entries, storage);
    auto reader = open_bundle_memory(bytes, test_budget());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_EQ(reader->header.signature, "UnityWebData1.0");
    EXPECT_EQ(reader->header.version, 0u);
    EXPECT_TRUE(reader->blocks().empty());
    ASSERT_EQ(reader->nodes.size(), 2u);
    EXPECT_EQ(reader->nodes[0].path, "first.txt");
    EXPECT_EQ(reader->nodes[1].path, "dir/second.bin");
    EXPECT_EQ(reader->nodes[1].offset, 20u + 2u * 12u + 9u + 14u + 13u);
    auto node = reader->node(1);
    ASSERT_TRUE(node.has_value());
    auto data = node->read_range(0, static_cast<std::size_t>(node->size()));
    ASSERT_TRUE(data.has_value());
    expect_bytes_equal(view(*data), view(entries[1].data));
    auto invalid = reader->node(2);
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error().code, ErrorCode::BoundsError);
}

TEST(WebFileSyntheticTest, RejectsMalformedDirectories) {
    {
        ByteVec bytes;
        put_cstr(bytes, "UnityWebData1.0");
        put_le32(bytes, 16); // end < 20
        append_zeros(bytes, 16);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec bytes;
        put_cstr(bytes, "UnityWebData1.0");
        const uint32_t header_size = 20u + 12u + 5u;
        put_le32(bytes, header_size);
        put_le32(bytes, 4); // overlaps header (< end)
        put_le32(bytes, 1);
        put_le32(bytes, 5);
        append_text(bytes, "a.txt");
        append_zeros(bytes, 8);
        auto reader = open_bundle_memory(bytes, test_budget());
        ASSERT_FALSE(reader.has_value());
        EXPECT_EQ(reader.error().code, ErrorCode::CorruptData);
    }
}

TEST(LegacyBundleSyntheticTest, LoadsRawLegacyBundle) {
    const ByteVec node_data = to_bytes("legacy raw node payload");
    ByteVec directory;
    put_be32(directory, 1);
    put_cstr(directory, "legacy.node");
    put_be32(directory, static_cast<uint32_t>(4 + 12 + 4 + 4));
    put_be32(directory, static_cast<uint32_t>(node_data.size()));
    ByteVec storage = directory;
    storage.insert(storage.end(), node_data.begin(), node_data.end());
    const auto bundle = build_legacy_bundle("UnityRaw", 4, view(storage),
                                            static_cast<uint32_t>(storage.size()),
                                            static_cast<uint32_t>(directory.size()));
    auto reader = open_bundle_memory(bundle.bytes, test_budget());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_EQ(reader->header.signature, "UnityRaw");
    EXPECT_EQ(reader->header.version, 4u);
    ASSERT_EQ(reader->blocks().size(), 1u);
    EXPECT_EQ(reader->blocks()[0].flags, 0u);
    ASSERT_EQ(reader->nodes.size(), 1u);
    EXPECT_EQ(reader->nodes[0].path, "legacy.node");
    auto node = reader->node(0);
    ASSERT_TRUE(node.has_value());
    auto data = node->read_range(0, static_cast<std::size_t>(node->size()));
    ASSERT_TRUE(data.has_value());
    expect_bytes_equal(view(*data), view(node_data));
}

TEST(LegacyBundleSyntheticTest, LoadsUnityWebBundleWithRawLzma1Block) {
    const auto stored = fixture_view(kWebLzmaFixture);
    const auto bundle =
        build_legacy_bundle("UnityWeb", 4, stored, 46, 20);
    auto reader = open_bundle_memory(bundle.bytes, test_budget());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_EQ(reader->header.signature, "UnityWeb");
    ASSERT_EQ(reader->blocks().size(), 1u);
    EXPECT_EQ(reader->blocks()[0].flags, 1u);
    ASSERT_EQ(reader->nodes.size(), 1u);
    EXPECT_EQ(reader->nodes[0].path, "CAB-web");
    EXPECT_EQ(reader->nodes[0].size, 26u);
    auto node = reader->node(0);
    ASSERT_TRUE(node.has_value());
    auto data = node->read_range(0, static_cast<std::size_t>(node->size()));
    ASSERT_TRUE(data.has_value()) << data.error().message;
    const ByteVec expected = to_bytes("synthetic-unityweb-payload");
    expect_bytes_equal(view(*data), view(expected));

    ByteVec corrupt(stored.begin(), stored.end());
    corrupt[0] = static_cast<std::byte>(0xFF);
    const auto corrupt_bundle = build_legacy_bundle("UnityWeb", 4, view(corrupt), 46, 20);
    auto corrupt_reader = open_bundle_memory(corrupt_bundle.bytes, test_budget());
    ASSERT_FALSE(corrupt_reader.has_value());
    EXPECT_EQ(corrupt_reader.error().code, ErrorCode::DecompressionError);
}

TEST(ResourceFileTest, MemorySliceAndRangeChecks) {
    const ByteVec bytes = to_bytes("0123456789abcdef");
    auto file = unity::ResourceFile::memory(bytes);
    EXPECT_EQ(file.size(), bytes.size());
    auto all = file.read_range(0, file.size());
    ASSERT_TRUE(all.has_value());
    expect_bytes_equal(view(*all), view(bytes));

    auto slice = file.slice(4, 8);
    ASSERT_TRUE(slice.has_value());
    EXPECT_EQ(slice->size(), 8u);
    auto middle = slice->read_range(2, 4);
    ASSERT_TRUE(middle.has_value());
    expect_bytes_equal(view(*middle), view(to_bytes("6789")));

    auto bad_range = file.read_range(12, 8);
    ASSERT_FALSE(bad_range.has_value());
    EXPECT_EQ(bad_range.error().code, ErrorCode::BoundsError);
    auto bad_slice = file.slice(17, 1);
    ASSERT_FALSE(bad_slice.has_value());
    EXPECT_EQ(bad_slice.error().code, ErrorCode::BoundsError);
    auto zero = file.read_range(file.size(), 0);
    ASSERT_TRUE(zero.has_value());
    EXPECT_TRUE(zero->empty());
}

TEST(ResourceFileTest, EnforcesReadLimitWithoutInvokingCallback) {
    bool called = false;
    unity::ResourceFile file(compression::default_limit + 1,
                             [&](uint64_t, std::size_t) {
                                 called = true;
                                 return core::Result<io::ByteBuffer>(io::ByteBuffer{});
                             });
    auto result = file.read_range(0, compression::default_limit + 1);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, ErrorCode::LimitExceeded);
    EXPECT_FALSE(called);
}

TEST(ResourceFileTest, OpensMissingFileWithIoError) {
    TempDir temp;
    ASSERT_TRUE(fs::is_directory(temp.path()));
    auto result = unity::ResourceFile::open(temp.path() / "does-not-exist.bin");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, ErrorCode::IoError);
}

TEST(SplitFileTest, ReadsAcrossSplitPartsAndLoadsBundle) {
    const ByteVec payload = make_repeated(24 * kKiB, std::byte{0x44});
    const std::array<BundleNodeSpec, 1> nodes = {{"split.bin", payload, 0}};
    BundleNodesOptions opt;
    opt.block_codec = compression::CompressionType::LZ4;
    const auto built = build_fs_nodes(nodes, opt);
    TempDir temp;
    ASSERT_TRUE(fs::is_directory(temp.path()));

    const std::size_t first_cut = built.bytes.size() / 3;
    const std::size_t second_cut = built.bytes.size() * 2 / 3;
    const std::array<std::span<const std::byte>, 3> parts = {{
        view(built.bytes).subspan(0, first_cut),
        view(built.bytes).subspan(first_cut, second_cut - first_cut),
        view(built.bytes).subspan(second_cut),
    }};
    fs::path split_path;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto path = temp.path() / ("bundle.split" + std::to_string(i));
        auto written = write_binary_file(path, parts[i]);
        ASSERT_FALSE(written.empty()) << path;
        if (i == 0) split_path = path;
    }

    auto file = unity::ResourceFile::open(split_path);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    EXPECT_EQ(file->size(), built.bytes.size());
    auto all = file->read_range(0, static_cast<std::size_t>(file->size()));
    ASSERT_TRUE(all.has_value());
    expect_bytes_equal(view(*all), view(built.bytes));
    auto cross = file->read_range(first_cut - 3, 10);
    ASSERT_TRUE(cross.has_value());
    expect_bytes_equal(view(*cross), view(built.bytes)
                                            .subspan(first_cut - 3, 10));

    auto bundle = unity::BundleReader::open(split_path);
    ASSERT_TRUE(bundle.has_value()) << bundle.error().message;
    ASSERT_EQ(bundle->nodes.size(), 1u);
    auto node = bundle->node(0);
    ASSERT_TRUE(node.has_value());
    auto data = node->read_range(0, static_cast<std::size_t>(node->size()));
    ASSERT_TRUE(data.has_value());
    expect_bytes_equal(view(*data), view(payload));

    auto missing = unity::ResourceFile::open(temp.path() / "missing.split0");
    ASSERT_FALSE(missing.has_value());
}

// ===========================================================================
// SerializedFile / TypeTree
// ===========================================================================

TEST(SerializedFileSyntheticTest, ParsesUnknownClassIdAndDumpsFields) {
    SynthType type;
    type.class_id = 123456789;
    type.tree = {
        {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_Value", 4, 0, 0, 1, 0, 0, 0},
    };
    SynthObject object;
    object.path_id = 777;
    object.type_id = 0;
    object.data = {std::byte{0x2A}, std::byte{0}, std::byte{0}, std::byte{0}};
    SynthSerializedOptions opt;
    opt.types = {type};
    opt.objects = {object};
    const auto built = build_serialized(opt);
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(built.bytes));
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_EQ(parsed->header.version, 17u);
    EXPECT_EQ(parsed->unity_version, "2022.3.10f1");
    EXPECT_TRUE(parsed->enable_type_tree);
    ASSERT_EQ(parsed->types.size(), 1u);
    EXPECT_EQ(parsed->types[0].class_id, 123456789);
    ASSERT_EQ(parsed->types[0].tree.nodes.size(), 2u);
    EXPECT_EQ(parsed->types[0].tree.nodes[1].name, "m_Value");
    ASSERT_EQ(parsed->objects.size(), 1u);
    EXPECT_EQ(parsed->objects[0].path_id, 777);
    EXPECT_EQ(parsed->objects[0].class_id, 123456789);
    EXPECT_EQ(parsed->objects[0].byte_size, 4u);
    EXPECT_EQ(unity::class_name(123456789), "UnknownType");
    ASSERT_NE(parsed->tree(parsed->objects[0]), nullptr);

    auto shared = std::make_shared<const unity::SerializedFile>(std::move(*parsed));
    core::MemoryBudget budget(4 * kMiB);
    core::BufferPool pool(budget);
    auto reader_result = unity::ObjectReader::open(shared, 0, pool);
    ASSERT_TRUE(reader_result.has_value()) << reader_result.error().message;
    EXPECT_EQ(reader_result->raw().size(), 4u);
    auto object_result = unity::parse_object(std::move(*reader_result));
    ASSERT_TRUE(object_result.has_value()) << object_result.error().message;
    EXPECT_TRUE(std::holds_alternative<unity::UnknownObject>(object_result->value));
    const auto& unknown = std::get<unity::UnknownObject>(object_result->value);
    EXPECT_EQ(unknown.bytes.size(), 4u);

    auto dump = object_result->dump();
    ASSERT_TRUE(dump.has_value()) << dump.error().message;
    EXPECT_EQ((*dump)["m_Value"], 42);
    auto name = unity::object_name(*shared, shared->objects[0]);
    ASSERT_TRUE(name.has_value());
    EXPECT_TRUE(name->empty());

    auto invalid_index = unity::ObjectReader::open(shared, 1, pool);
    ASSERT_FALSE(invalid_index.has_value());
    EXPECT_EQ(invalid_index.error().code, ErrorCode::BoundsError);
}

TEST(SerializedFileSyntheticTest, DumpsUnknownClassIdWithoutTypeTree) {
    SynthType type;
    type.class_id = 987654321;
    SynthObject object;
    object.path_id = 55;
    object.type_id = 0;
    object.data = {std::byte{1}, std::byte{2}, std::byte{3}};
    SynthSerializedOptions opt;
    opt.enable_type_tree = false;
    opt.types = {type};
    opt.objects = {object};
    const auto built = build_serialized(opt);
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(built.bytes));
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_FALSE(parsed->enable_type_tree);
    ASSERT_EQ(parsed->types.size(), 1u);
    EXPECT_TRUE(parsed->types[0].tree.nodes.empty());

    auto shared = std::make_shared<const unity::SerializedFile>(std::move(*parsed));
    core::MemoryBudget budget(4 * kMiB);
    core::BufferPool pool(budget);
    auto reader = unity::ObjectReader::open(shared, 0, pool);
    ASSERT_TRUE(reader.has_value());
    auto object_result = unity::parse_object(std::move(*reader));
    ASSERT_TRUE(object_result.has_value());
    EXPECT_TRUE(std::holds_alternative<unity::UnknownObject>(object_result->value));
    auto dump = object_result->dump();
    ASSERT_TRUE(dump.has_value());
    EXPECT_EQ((*dump)["note"], "TypeTree disabled");
    EXPECT_EQ((*dump)["class_id"], 987654321);
    EXPECT_EQ((*dump)["path_id"], 55);
    EXPECT_EQ((*dump)["size"], 3);
}

TEST(SerializedFileSyntheticTest, RejectsInvalidHeadersAndOffsets) {
    SynthType type;
    type.class_id = 1;
    SynthObject object;
    object.data = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    SynthSerializedOptions base_opt;
    base_opt.enable_type_tree = false;
    base_opt.types = {type};
    base_opt.objects = {object};
    const auto base = build_serialized(base_opt);
    {
        auto bytes = base.bytes;
        io::write_be<uint32_t>(bytes.data() + 12, 0);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        auto bytes = base.bytes;
        io::write_be<uint32_t>(bytes.data() + 4, base.file_size - 1);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        auto bytes = base.bytes;
        io::write_be<uint32_t>(bytes.data(), 0);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        auto bytes = base.bytes;
        io::write_be<uint32_t>(bytes.data() + 8, 4);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::NotSupported);
        io::write_be<uint32_t>(bytes.data() + 8, 33);
        parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::NotSupported);
    }
    {
        auto bytes = base.bytes;
        bytes[16] = static_cast<std::byte>(2);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec truncated(base.bytes.begin(), base.bytes.begin() + 10);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(truncated));
        ASSERT_FALSE(parsed.has_value());
    }
    {
        SynthSerializedOptions opt = base_opt;
        opt.objects[0].offset_override = 0x100000u;
        const auto built = build_serialized(opt);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(built.bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::BoundsError);
    }
    {
        SynthSerializedOptions opt = base_opt;
        opt.objects[0].type_id = 5;
        const auto built = build_serialized(opt);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(built.bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        SynthSerializedOptions opt = base_opt;
        SynthObject duplicate = opt.objects[0];
        duplicate.data = {std::byte{5}};
        opt.objects.push_back(duplicate);
        const auto built = build_serialized(opt);
        auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(built.bytes));
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
}

TEST(SerializedFileSyntheticTest, RejectsOversizedObjectRead) {
    unity::SerializedFile file;
    file.source = unity::ResourceFile::memory(ByteVec(16, std::byte{0}));
    unity::ObjectInfo info;
    info.path_id = 1;
    info.byte_size = static_cast<uint32_t>(compression::default_limit + 1);
    file.objects.push_back(info);
    auto shared = std::make_shared<const unity::SerializedFile>(std::move(file));
    core::MemoryBudget budget(4 * kMiB);
    core::BufferPool pool(budget);
    auto reader = unity::ObjectReader::open(shared, 0, pool);
    ASSERT_FALSE(reader.has_value());
    EXPECT_EQ(reader.error().code, ErrorCode::LimitExceeded);
}

TEST(TypeTreeTest, ParsesModernFormatAndSharedReferences) {
    const std::array<TreeNodeSpec, 2> nodes = {{
        {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_Value", 4, 0, 0, 1, 0, 0, 0},
    }};
    {
        ByteVec blob;
        append_modern_tree(blob, 17, nodes);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto tree = unity::TypeTree::parse(reader, 17, budget);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(reader.remaining(), 0u);
        ASSERT_EQ(tree->nodes.size(), 2u);
        EXPECT_EQ(tree->nodes[0].type, "Object");
        EXPECT_EQ(tree->nodes[0].name, "Base");
        EXPECT_EQ(tree->nodes[1].type, "int");
        EXPECT_EQ(tree->nodes[1].name, "m_Value");
        EXPECT_EQ(tree->nodes[1].level, 1u);
        EXPECT_EQ(tree->nodes[1].byte_size, 4);
        EXPECT_TRUE(tree->references.empty());
    }
    {
        ByteVec blob;
        append_modern_tree(blob, 26, nodes, 2);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto tree = unity::TypeTree::parse(reader, 26, budget);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(reader.remaining(), 0u);
        ASSERT_EQ(tree->references.size(), 2u);
        for (const auto& hash : tree->references) {
            for (auto byte : hash) EXPECT_EQ(byte, std::byte{0xAB});
        }
    }
}

TEST(TypeTreeTest, RejectsMalformedBlobsAndEnforcesBudget) {
    const std::array<TreeNodeSpec, 2> nodes = {{
        {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_Value", 4, 0, 0, 1, 0, 0, 0},
    }};
    {
        ByteVec bad = to_bytes("xxxx");
        put_le32(bad, 0);
        put_le32(bad, 0);
        put_le32(bad, 0);
        io::BinaryReader reader(view(bad));
        std::size_t budget = 1 * kMiB;
        auto result = unity::TypeTree::parse(reader, 23, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec blob;
        put_le32(blob, 5);
        put_le32(blob, 0);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto result = unity::TypeTree::parse(reader, 17, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec blob;
        append_modern_tree(blob, 17, nodes);
        io::write_le<uint32_t>(blob.data() + 12, 99999);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto result = unity::TypeTree::parse(reader, 17, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::BoundsError);
    }
    {
        const std::array<TreeNodeSpec, 2> nested = {{
            {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
            {"int", "m_Value", 4, 0, 0, 2, 0, 0, 0},
        }};
        ByteVec blob;
        append_modern_tree(blob, 17, nested);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto result = unity::TypeTree::parse(reader, 17, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
    {
        const std::array<TreeNodeSpec, 1> too_deep = {{
            {"Object", "Base", -1, 0, 0, 65, 0, 0, 0},
        }};
        ByteVec blob;
        append_modern_tree(blob, 17, too_deep);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto result = unity::TypeTree::parse(reader, 17, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
    {
        ByteVec blob;
        append_modern_tree(blob, 17, nodes);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 0;
        auto result = unity::TypeTree::parse(reader, 17, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::LimitExceeded);
    }
    {
        ByteVec blob;
        append_modern_tree(blob, 26, nodes, 1);
        blob.resize(blob.size() - 8);
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto result = unity::TypeTree::parse(reader, 26, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
}

TEST(TypeTreeTest, RejectsExcessiveLegacyRecursionDepth) {
    ByteVec blob;
    std::function<void(int)> add_node = [&](int level) {
        put_cstr(blob, "int");
        put_cstr(blob, "node");
        put_le_i32(blob, 4);
        put_le_i32(blob, 0);
        put_le32(blob, 0);
        put_le32(blob, 0);
        put_le32(blob, 0);
        if (level < 65) {
            put_le32(blob, 1);
            add_node(level + 1);
        } else {
            put_le32(blob, 0);
        }
    };
    add_node(0);
    io::BinaryReader reader(view(blob));
    std::size_t budget = 128 * kMiB;
    auto result = unity::TypeTree::parse(reader, 11, budget);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
}

TEST(TypeTreeTest, ExpandsSharedSubtreesAndRejectsBadReferences) {
    unity::Hash128 hash1{};
    hash1[0] = std::byte{0x11};
    unity::Hash128 hash2{};
    hash2[0] = std::byte{0x22};

    auto make_parent = [&] {
        auto parent = make_tree({
            make_tree_node(0, "Object", "Base"),
            make_tree_node(1, "Sub", "m_Sub", -1, 32, 0),
        });
        parent.references.push_back(hash1);
        return parent;
    };
    auto make_shared = [&] {
        return make_tree({
            make_tree_node(0, "Sub", "SubBase"),
            make_tree_node(1, "int", "m_X", 4),
        });
    };
    {
        auto parent = make_parent();
        std::map<unity::Hash128, unity::TypeTree> shared;
        shared.emplace(hash1, make_shared());
        std::size_t budget = 1 * kMiB;
        const auto before = budget;
        ASSERT_TRUE(parent.expand(shared, budget).has_value());
        ASSERT_EQ(parent.nodes.size(), 3u);
        EXPECT_EQ(parent.nodes[0].name, "Base");
        EXPECT_EQ(parent.nodes[1].name, "m_Sub");
        EXPECT_EQ(parent.nodes[1].level, 1u);
        EXPECT_EQ(parent.nodes[1].flags & 32u, 0u);
        EXPECT_EQ(parent.nodes[2].name, "m_X");
        EXPECT_EQ(parent.nodes[2].type, "int");
        EXPECT_EQ(parent.nodes[2].level, 2u);
        EXPECT_EQ(parent.nodes[2].index, 2);
        EXPECT_LT(budget, before);
    }
    {
        auto parent = make_parent();
        parent.references.clear();
        std::map<unity::Hash128, unity::TypeTree> shared;
        std::size_t budget = 1 * kMiB;
        auto result = parent.expand(shared, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
    {
        auto parent = make_parent();
        std::map<unity::Hash128, unity::TypeTree> shared;
        std::size_t budget = 1 * kMiB;
        auto result = parent.expand(shared, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
    {
        auto parent = make_parent();
        std::map<unity::Hash128, unity::TypeTree> shared;
        shared.emplace(hash1, make_shared());
        std::size_t budget = 10;
        auto result = parent.expand(shared, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::LimitExceeded);
    }
    {
        auto parent = make_parent();
        auto cyclic = make_tree({
            make_tree_node(0, "Sub", "CycleRoot"),
            make_tree_node(1, "Sub", "CycleChild", -1, 32, 0),
        });
        cyclic.references.push_back(hash1);
        std::map<unity::Hash128, unity::TypeTree> shared;
        shared.emplace(hash1, cyclic);
        std::size_t budget = 1 * kMiB;
        auto result = parent.expand(shared, budget);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
    }
}

TEST(TypeTreeTest, SerializerDumpsFieldsAndEnforcesDepthAndBounds) {
    const auto tree = make_tree({
        make_tree_node(0, "Object", "Base"),
        make_tree_node(1, "int", "m_Int", 4),
        make_tree_node(1, "string", "m_String"),
    });
    ByteVec data;
    put_le_i32(data, 7);
    put_le32(data, 3);
    append_text(data, "abc");
    data.push_back(std::byte{0});

    {
        io::BinaryReader reader(view(data));
        auto dump = unity::TypeTreeSerializer::dump(tree, reader);
        ASSERT_TRUE(dump.has_value()) << dump.error().message;
        EXPECT_EQ((*dump)["m_Int"], 7);
        EXPECT_EQ((*dump)["m_String"], "abc");
    }
    {
        io::BinaryReader reader(view(data));
        auto fields = unity::TypeTreeSerializer::fields(tree, reader);
        ASSERT_TRUE(fields.has_value()) << fields.error().message;
        auto find_field = [&](std::string_view name) -> const unity::FieldView* {
            for (const auto& field : *fields)
                if (field.name == name) return &field;
            return nullptr;
        };
        const auto* root = find_field("Base");
        ASSERT_NE(root, nullptr);
        EXPECT_EQ(root->type, "Object");
        EXPECT_EQ(root->level, 0u);
        EXPECT_EQ(root->data.size(), data.size());
        const auto* integer = find_field("m_Int");
        ASSERT_NE(integer, nullptr);
        EXPECT_EQ(integer->type, "int");
        EXPECT_EQ(integer->level, 1u);
        ASSERT_EQ(integer->data.size(), 4u);
        EXPECT_EQ(io::read_le<int32_t>(integer->data.data()), 7);
        const auto* text = find_field("m_String");
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->type, "string");
        ASSERT_GE(text->data.size(), 8u);
        EXPECT_EQ(io::read_le<uint32_t>(text->data.data()), 3u);
    }
    {
        const auto deep = make_tree({
            make_tree_node(0, "Object", "Base"),
            make_tree_node(1, "Object", "Nested"),
            make_tree_node(2, "int", "m_Value", 4),
        });
        io::BinaryReader reader(view(data));
        auto dump = unity::TypeTreeSerializer::dump(deep, reader, 1);
        ASSERT_FALSE(dump.has_value());
        EXPECT_EQ(dump.error().code, ErrorCode::LimitExceeded);
    }
    {
        io::BinaryReader reader{std::span<const std::byte>{}};
        auto dump = unity::TypeTreeSerializer::dump(tree, reader);
        ASSERT_FALSE(dump.has_value());
        EXPECT_EQ(dump.error().code, ErrorCode::EndOfFile);
    }
    {
        const auto incomplete_array = make_tree({
            make_tree_node(0, "Object", "Base"),
            make_tree_node(1, "Array", "m_Items"),
        });
        io::BinaryReader reader{std::span<const std::byte>{}};
        auto dump = unity::TypeTreeSerializer::dump(incomplete_array, reader);
        ASSERT_FALSE(dump.has_value());
        EXPECT_EQ(dump.error().code, ErrorCode::CorruptData);
    }
    {
        const unity::TypeTree empty;
        io::BinaryReader reader{std::span<const std::byte>{}};
        auto fields = unity::TypeTreeSerializer::fields(empty, reader);
        ASSERT_FALSE(fields.has_value());
        EXPECT_EQ(fields.error().code, ErrorCode::CorruptData);
    }
    {
        io::BinaryReader reader{std::span<const std::byte>{}};
        auto fields = unity::TypeTreeSerializer::fields(tree, reader);
        ASSERT_FALSE(fields.has_value());
        EXPECT_EQ(fields.error().code, ErrorCode::EndOfFile);
    }
}

TEST(TypeTreeTest, LookupNavigatesObjectsAndArrays) {
    const Json root = {
        {"a", {{"b", 42}}},
        {"arr", {1, 2, {{"x", 3}}}},
    };
    const auto* value = unity::TypeTreeSerializer::lookup(root, "a.b");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 42);
    value = unity::TypeTreeSerializer::lookup(root, "a/b");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 42);
    value = unity::TypeTreeSerializer::lookup(root, "arr.1");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 2);
    value = unity::TypeTreeSerializer::lookup(root, "arr/2/x");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 3);
    EXPECT_EQ(unity::TypeTreeSerializer::lookup(root, "a.missing"), nullptr);
    EXPECT_EQ(unity::TypeTreeSerializer::lookup(root, "arr.9"), nullptr);
    EXPECT_EQ(unity::TypeTreeSerializer::lookup(root, "arr.x"), nullptr);
    EXPECT_EQ(unity::TypeTreeSerializer::lookup(root, "arr.0.deep"), nullptr);
    EXPECT_EQ(unity::TypeTreeSerializer::lookup(root, ""), &root);
}

// ===========================================================================
// AssetDatabase and real testdata integration
// ===========================================================================

namespace {

ByteVec make_synthetic_text_asset(std::string_view name, std::string_view script) {
    ByteVec data;
    put_le32(data, static_cast<uint32_t>(name.size()));
    append_text(data, name);
    align_to(data, 4);
    put_le32(data, static_cast<uint32_t>(script.size()));
    append_text(data, script);
    align_to(data, 4);
    return data;
}

const fs::path& assetbundle_2019_path() {
    static const fs::path path =
        testdata_root() / "AssetBundles" / "2019.4.0f1" / "assetbundle";
    return path;
}

#define REQUIRE_ASSETBUNDLE_2019()                                           \
    do {                                                                     \
        if (!path_exists(assetbundle_2019_path()))                           \
            GTEST_SKIP() << "Missing testdata file "                         \
                         << assetbundle_2019_path();                         \
    } while (0)

} // namespace

TEST(AssetDatabaseSyntheticTest, DefaultIndexLimitIsClampedToSafeRange) {
    const auto limit = static_cast<uint64_t>(unity::AssetDatabase::default_index_limit());
    EXPECT_GE(limit, uint64_t{2} << 30);
    EXPECT_LE(limit, uint64_t{16} << 30);

    unity::AssetDatabase db;
    EXPECT_EQ(static_cast<uint64_t>(db.index_limit()), limit);
}

TEST(AssetDatabaseSyntheticTest, IndexLimitEnforcedAndPreservedAcrossClear) {
    SynthType type;
    type.class_id = 49;
    SynthObject first;
    first.path_id = 11;
    first.type_id = 0;
    first.data = make_synthetic_text_asset("First", "first payload");
    SynthObject second;
    second.path_id = 12;
    second.type_id = 0;
    second.data = make_synthetic_text_asset("Second", "second payload");
    SynthSerializedOptions opt;
    opt.enable_type_tree = false;
    opt.types = {type};
    opt.objects = {first, second};
    const auto built = build_serialized(opt);

    TempDir temp;
    ASSERT_TRUE(fs::is_directory(temp.path()));
    const auto input_dir = temp.path() / "input";
    std::error_code ec;
    fs::create_directories(input_dir, ec);
    ASSERT_FALSE(ec);
    const auto file = input_dir / "synthetic.assets";
    ASSERT_FALSE(write_binary_file(file, view(built.bytes)).empty());

    constexpr std::size_t small_limit = 128;
    constexpr std::size_t sufficient_limit = std::size_t{1} << 20;
    {
        unity::AssetDatabase db;
        db.set_index_limit(small_limit);
        EXPECT_EQ(db.index_limit(), small_limit);

        auto single = db.load(file);
        ASSERT_FALSE(single.has_value());
        EXPECT_EQ(single.error().code, ErrorCode::LimitExceeded);
        EXPECT_TRUE(db.records().empty());
        EXPECT_EQ(db.index_bytes(), 0u);

        auto directory = db.load(input_dir);
        ASSERT_FALSE(directory.has_value());
        EXPECT_EQ(directory.error().code, ErrorCode::LimitExceeded);
        EXPECT_TRUE(db.records().empty());
        EXPECT_EQ(db.index_bytes(), 0u);
        EXPECT_EQ(db.index_limit(), small_limit);
    }
    {
        unity::AssetDatabase db;
        db.set_index_limit(sufficient_limit);
        auto loaded = db.load(file);
        ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
        ASSERT_EQ(db.records().size(), 2u);
        EXPECT_EQ(db.records()[0].name, "First");
        EXPECT_EQ(db.records()[1].name, "Second");
        EXPECT_GT(db.index_bytes(), 0u);
        EXPECT_LE(db.index_bytes(), sufficient_limit);
        EXPECT_EQ(db.index_limit(), sufficient_limit);

        db.clear();
        EXPECT_TRUE(db.records().empty());
        EXPECT_EQ(db.index_bytes(), 0u);
        EXPECT_EQ(db.index_limit(), sufficient_limit);
    }
    {
        unity::AssetDatabase db;
        db.set_index_limit(0);
        auto loaded = db.load(input_dir);
        ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
        ASSERT_EQ(db.records().size(), 2u);
        EXPECT_EQ(db.records()[0].name, "First");
        EXPECT_EQ(db.records()[1].name, "Second");
        EXPECT_GT(db.index_bytes(), 0u);
        EXPECT_EQ(db.index_limit(), 0u);

        db.clear();
        EXPECT_TRUE(db.records().empty());
        EXPECT_EQ(db.index_bytes(), 0u);
        EXPECT_EQ(db.index_limit(), 0u);
    }
}

TEST(AssetDatabaseRealTest, LoadsRecordsAndOpensObjects) {
    REQUIRE_ASSETBUNDLE_2019();
    unity::AssetDatabase db;
    auto loaded = db.load(assetbundle_2019_path());
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    const auto& records = db.records();
    ASSERT_GT(records.size(), 100u);
    std::size_t containers = 0;
    std::size_t dependencies = 0;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& record = records[i];
        EXPECT_EQ(record.asset_id, i + 1);
        EXPECT_EQ(record.class_name, unity::class_name(record.class_id));
        EXPECT_EQ(record.source_file, assetbundle_2019_path().string());
        EXPECT_EQ(record.unity_version, "2019.4.0f1");
        EXPECT_FALSE(record.internal_file.empty());
        EXPECT_LT(record.file_offset, fs::file_size(assetbundle_2019_path()));
        EXPECT_GT(record.serialized_size, 0u);
        if (!record.container.empty()) ++containers;
        if (!record.dependencies.empty()) ++dependencies;
    }
    EXPECT_GT(containers, 100u);
    EXPECT_GT(dependencies, 0u);

    const unity::Texture2D* texture = nullptr;
    const unity::Material* material = nullptr;
    const unity::AssetBundle* bundle = nullptr;
    std::shared_ptr<const unity::CoreObject> kept_objects[3];
    for (const auto& record : records) {
        if (!texture && record.class_id == static_cast<int32_t>(unity::ClassIDType::Texture2D)) {
            auto object = db.object(record.asset_id);
            ASSERT_TRUE(object.has_value()) << object.error().message;
            EXPECT_EQ((*object)->reader.info().path_id, record.path_id);
            EXPECT_EQ((*object)->reader.info().class_id, record.class_id);
            EXPECT_EQ((*object)->reader.raw().size(), record.serialized_size);
            texture = &std::get<unity::Texture2D>((*object)->value);
            kept_objects[0] = *object;
        } else if (!material &&
                   record.class_id == static_cast<int32_t>(unity::ClassIDType::Material)) {
            auto object = db.object(record.asset_id);
            ASSERT_TRUE(object.has_value()) << object.error().message;
            material = &std::get<unity::Material>((*object)->value);
            kept_objects[1] = *object;
        } else if (!bundle &&
                   record.class_id == static_cast<int32_t>(unity::ClassIDType::AssetBundle)) {
            auto object = db.object(record.asset_id);
            ASSERT_TRUE(object.has_value()) << object.error().message;
            bundle = &std::get<unity::AssetBundle>((*object)->value);
            kept_objects[2] = *object;
        }
        if (texture && material && bundle) break;
    }
    ASSERT_NE(texture, nullptr);
    ASSERT_NE(material, nullptr);
    ASSERT_NE(bundle, nullptr);
    EXPECT_FALSE(texture->name.empty());
    EXPECT_GT(texture->width, 0);
    EXPECT_GT(texture->height, 0);
    EXPECT_FALSE(material->name.empty());
    EXPECT_FALSE(bundle->name.empty());

    auto dump = kept_objects[0]->dump();
    ASSERT_TRUE(dump.has_value()) << dump.error().message;
    EXPECT_TRUE(dump->is_object());
    auto missing = db.object(0);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code, ErrorCode::NotFound);
    auto too_large = db.object(records.size() + 1);
    ASSERT_FALSE(too_large.has_value());
    EXPECT_EQ(too_large.error().code, ErrorCode::NotFound);
}

TEST(AssetDatabaseRealTest, QuerySupportsPaginationAndFilters) {
    REQUIRE_ASSETBUNDLE_2019();
    unity::AssetDatabase db;
    ASSERT_TRUE(db.load(assetbundle_2019_path()).has_value());
    const auto& records = db.records();
    ASSERT_FALSE(records.empty());

    {
        auto all = db.query();
        ASSERT_TRUE(all.has_value());
        EXPECT_EQ(all->size(), records.size());
        std::vector<uint64_t> paginated;
        constexpr std::size_t page_size = 7;
        for (std::size_t offset = 0; offset < records.size() + page_size;
             offset += page_size) {
            unity::AssetQuery query;
            query.limit = page_size;
            query.offset = offset;
            auto page = db.query(query);
            ASSERT_TRUE(page.has_value());
            EXPECT_LE(page->size(), page_size);
            for (const auto* record : *page) paginated.push_back(record->asset_id);
        }
        ASSERT_EQ(paginated.size(), records.size());
        for (std::size_t i = 0; i < paginated.size(); ++i)
            EXPECT_EQ(paginated[i], records[i].asset_id);
    }
    {
        unity::AssetQuery query;
        query.type = "GameObject";
        auto page = db.query(query);
        ASSERT_TRUE(page.has_value());
        ASSERT_FALSE(page->empty());
        for (const auto* record : *page) {
            EXPECT_EQ(record->class_name, "GameObject");
            EXPECT_EQ(record->class_id, 1);
        }
        unity::AssetQuery by_id;
        by_id.type = "1";
        auto id_page = db.query(by_id);
        ASSERT_TRUE(id_page.has_value());
        EXPECT_EQ(id_page->size(), page->size());

        unity::AssetQuery absent;
        absent.type = "NoSuchType";
        auto none = db.query(absent);
        ASSERT_TRUE(none.has_value());
        EXPECT_TRUE(none->empty());
    }
    {
        unity::AssetQuery query;
        query.name_regex = "^Left_Hand$";
        auto page = db.query(query);
        ASSERT_TRUE(page.has_value());
        ASSERT_FALSE(page->empty());
        for (const auto* record : *page) EXPECT_EQ(record->name, "Left_Hand");

        unity::AssetQuery invalid;
        invalid.name_regex = "(";
        auto bad = db.query(invalid);
        ASSERT_FALSE(bad.has_value());
        EXPECT_EQ(bad.error().code, ErrorCode::InvalidArgument);

        unity::AssetQuery too_long;
        too_long.name_regex = std::string(513, 'a');
        auto long_result = db.query(too_long);
        ASSERT_FALSE(long_result.has_value());
        EXPECT_EQ(long_result.error().code, ErrorCode::CorruptData);
    }
    {
        const auto* sample = static_cast<const unity::AssetRecord*>(nullptr);
        for (const auto& record : records) {
            if (record.class_name == "GameObject" && !record.container.empty() &&
                !record.name.empty()) {
                sample = &record;
                break;
            }
        }
        ASSERT_NE(sample, nullptr);
        unity::AssetQuery query;
        query.container = sample->container;
        auto page = db.query(query);
        ASSERT_TRUE(page.has_value());
        ASSERT_FALSE(page->empty());
        for (const auto* record : *page) {
            EXPECT_TRUE(record->container.find(sample->container) != std::string::npos);
        }
        unity::AssetQuery regex_query;
        regex_query.container_regex = "robot_basic\\.fbx$";
        auto regex_page = db.query(regex_query);
        ASSERT_TRUE(regex_page.has_value());
        ASSERT_FALSE(regex_page->empty());
        for (const auto* record : *regex_page) {
            EXPECT_TRUE(record->container.ends_with("robot_basic.fbx"));
        }
        unity::AssetQuery missing_container;
        missing_container.container = "definitely-not-a-container";
        auto none = db.query(missing_container);
        ASSERT_TRUE(none.has_value());
        EXPECT_TRUE(none->empty());

        unity::AssetQuery path_query;
        path_query.path_id = sample->path_id;
        auto path_page = db.query(path_query);
        ASSERT_TRUE(path_page.has_value());
        ASSERT_FALSE(path_page->empty());
        for (const auto* record : *path_page) {
            EXPECT_EQ(record->path_id, sample->path_id);
            EXPECT_EQ(record->name, sample->name);
        }
        unity::AssetQuery absent_path;
        absent_path.path_id = std::numeric_limits<int64_t>::max();
        auto absent_page = db.query(absent_path);
        ASSERT_TRUE(absent_page.has_value());
        EXPECT_TRUE(absent_page->empty());

        unity::AssetQuery combined;
        combined.type = sample->class_name;
        combined.container = sample->container;
        combined.name_regex = "^" + sample->name + "$";
        combined.path_id = sample->path_id;
        auto combined_page = db.query(combined);
        ASSERT_TRUE(combined_page.has_value());
        ASSERT_EQ(combined_page->size(), 1u);
        EXPECT_EQ((*combined_page)[0]->asset_id, sample->asset_id);
    }
}

TEST(AssetDatabaseRealTest, SupportsCancellation) {
    REQUIRE_ASSETBUNDLE_2019();
    core::CancellationToken token;
    EXPECT_TRUE(token.cancel());
    EXPECT_TRUE(token.is_cancelled());
    {
        unity::AssetDatabase db;
        auto loaded = db.load(assetbundle_2019_path(), &token);
        ASSERT_FALSE(loaded.has_value());
        EXPECT_EQ(loaded.error().code, ErrorCode::Cancelled);
        EXPECT_TRUE(db.records().empty());
    }
    {
        unity::AssetDatabase db;
        ASSERT_TRUE(db.load(assetbundle_2019_path()).has_value());
        auto query = db.query({}, &token);
        ASSERT_FALSE(query.has_value());
        EXPECT_EQ(query.error().code, ErrorCode::Cancelled);
    }
}

TEST(AssetDatabaseRealTest, SavesAndLoadsJsonIndexRoundTrip) {
    REQUIRE_ASSETBUNDLE_2019();
    TempDir temp;
    ASSERT_TRUE(fs::is_directory(temp.path()));
    const auto index_path = temp.path() / "index.json";

    unity::AssetDatabase db;
    ASSERT_TRUE(db.load(assetbundle_2019_path()).has_value());
    ASSERT_FALSE(db.records().empty());
    ASSERT_TRUE(db.save_index(index_path).has_value());
    ASSERT_TRUE(fs::is_regular_file(index_path));

    unity::AssetDatabase loaded;
    ASSERT_TRUE(loaded.load_index(index_path).has_value());
    ASSERT_EQ(loaded.records().size(), db.records().size());
    for (std::size_t i = 0; i < db.records().size(); ++i) {
        EXPECT_EQ(Json(db.records()[i]), Json(loaded.records()[i]));
        EXPECT_EQ(loaded.records()[i].asset_id, i + 1);
    }

    unity::AssetQuery query;
    query.type = "Texture2D";
    auto original_page = db.query(query);
    auto loaded_page = loaded.query(query);
    ASSERT_TRUE(original_page.has_value());
    ASSERT_TRUE(loaded_page.has_value());
    ASSERT_EQ(original_page->size(), loaded_page->size());
    for (std::size_t i = 0; i < original_page->size(); ++i) {
        EXPECT_EQ((*original_page)[i]->asset_id, (*loaded_page)[i]->asset_id);
        EXPECT_EQ((*original_page)[i]->name, (*loaded_page)[i]->name);
    }

    auto saved_object = loaded.object(1);
    ASSERT_FALSE(saved_object.has_value());
    EXPECT_EQ(saved_object.error().code, ErrorCode::NotSupported);

    const auto bad_index_path = temp.path() / "bad.json";
    ASSERT_FALSE(write_binary_file(bad_index_path, view(to_bytes("not json"))).empty());
    unity::AssetDatabase bad;
    auto bad_result = bad.load_index(bad_index_path);
    ASSERT_FALSE(bad_result.has_value());
    EXPECT_TRUE(bad.records().empty());
}

TEST(RealTestdataTest, LoadsAssetBundleVersionsAndObjects) {
    const auto root = testdata_root() / "AssetBundles";
    if (!path_exists(root)) GTEST_SKIP() << "Missing testdata directory " << root;
    std::vector<fs::path> version_dirs;
    for (const auto& entry : fs::directory_iterator(root)) {
        if (entry.is_directory()) version_dirs.push_back(entry.path());
    }
    ASSERT_FALSE(version_dirs.empty());
    std::sort(version_dirs.begin(), version_dirs.end());
    for (const auto& dir : version_dirs) {
        const auto version_name = dir.filename().string();
        const std::array<std::string, 2> names = {"assetbundle", "scenes"};
        bool saw_any = false;
        for (const auto& name : names) {
            const auto path = dir / name;
            if (!path_exists(path)) continue;
            saw_any = true;
            {
                auto bundle = unity::BundleReader::open(path);
                ASSERT_TRUE(bundle.has_value())
                    << path << ": " << bundle.error().message;
                EXPECT_EQ(bundle->header.signature, "UnityFS");
                EXPECT_EQ(bundle->header.unity_revision, version_name);
                EXPECT_FALSE(bundle->blocks().empty());
                EXPECT_FALSE(bundle->nodes.empty());
            }
            unity::AssetDatabase db;
            auto loaded = db.load(path);
            ASSERT_TRUE(loaded.has_value())
                << path << ": " << loaded.error().message;
            ASSERT_FALSE(db.records().empty()) << path;
            for (const auto& record : db.records()) {
                EXPECT_EQ(record.unity_version, version_name) << path;
                EXPECT_EQ(record.source_file, path.string()) << path;
            }
            std::size_t opened = 0;
            for (const auto& record : db.records()) {
                if (opened >= 3) break;
                auto object = db.object(record.asset_id);
                ASSERT_TRUE(object.has_value())
                    << path << " asset " << record.asset_id << ": "
                    << object.error().message;
                EXPECT_EQ((*object)->reader.info().path_id, record.path_id);
                EXPECT_EQ((*object)->reader.info().class_id, record.class_id);
                auto dump = (*object)->dump();
                ASSERT_TRUE(dump.has_value())
                    << path << " asset " << record.asset_id << ": "
                    << dump.error().message;
                ++opened;
            }
            EXPECT_GT(opened, 0u) << path;
        }
        EXPECT_TRUE(saw_any) << dir;
    }
}

TEST(RealTestdataTest, LoadsVersion26SerializedFilesWithTypeTrees) {
    const auto dir = testdata_root() / "PlayerWithTypeTreesV26";
    if (!path_exists(dir)) GTEST_SKIP() << "Missing testdata directory " << dir;
    const std::array<std::string, 7> names = {
        "globalgamemanagers", "globalgamemanagers.assets", "level0",
        "level1", "resources.assets", "sharedassets0.assets",
        "sharedassets1.assets",
    };
    for (const auto& name : names) {
        const auto path = dir / name;
        ASSERT_TRUE(fs::is_regular_file(path)) << path;
        auto parsed = unity::SerializedFile::open(path);
        ASSERT_TRUE(parsed.has_value()) << path << ": " << parsed.error().message;
        EXPECT_EQ(parsed->header.version, 26u) << path;
        EXPECT_EQ(parsed->unity_version, "6000.7.0b2") << path;
        EXPECT_EQ(parsed->version.major, 6000) << path;
        EXPECT_EQ(parsed->version.minor, 7) << path;
        EXPECT_EQ(parsed->version.build, 0) << path;
        EXPECT_EQ(parsed->version.release_type, 'b') << path;
        EXPECT_EQ(parsed->version.revision, 2) << path;
        EXPECT_TRUE(parsed->version.at_least(6000, 7, 0, 'b', 2)) << path;
        EXPECT_TRUE(parsed->enable_type_tree) << path;
        EXPECT_EQ(parsed->header.endian, std::endian::little) << path;
        EXPECT_FALSE(parsed->types.empty()) << path;
        EXPECT_FALSE(parsed->objects.empty()) << path;
        std::size_t trees = 0;
        for (const auto& type : parsed->types)
            if (!type.tree.nodes.empty()) ++trees;
        EXPECT_GT(trees, 0u) << path;

        auto shared = std::make_shared<const unity::SerializedFile>(std::move(*parsed));
        core::MemoryBudget budget(64 * kMiB);
        core::BufferPool pool(budget);
        const std::size_t limit = std::min<std::size_t>(shared->objects.size(), 4);
        for (std::size_t i = 0; i < limit; ++i) {
            auto reader = unity::ObjectReader::open(shared, i, pool);
            ASSERT_TRUE(reader.has_value())
                << path << " object " << i << ": " << reader.error().message;
            auto object = unity::parse_object(std::move(*reader));
            ASSERT_TRUE(object.has_value())
                << path << " object " << i << ": " << object.error().message;
            auto dump = object->dump();
            ASSERT_TRUE(dump.has_value())
                << path << " object " << i << ": " << dump.error().message;
        }
    }
}

TEST(RealTestdataTest, InvalidFileFailsGracefully) {
    const auto path = testdata_root() / "invalidfile";
    if (!path_exists(path)) GTEST_SKIP() << "Missing testdata file " << path;
    EXPECT_NO_THROW({
        auto file = unity::ResourceFile::open(path);
        EXPECT_TRUE(file.has_value());
        auto serialized = unity::SerializedFile::open(path);
        EXPECT_FALSE(serialized.has_value());
        auto bundle = unity::BundleReader::open(path);
        EXPECT_FALSE(bundle.has_value());
        unity::AssetDatabase db;
        auto loaded = db.load(path);
        EXPECT_FALSE(loaded.has_value());
        EXPECT_TRUE(db.records().empty());
        unity::AssetDatabase inspect_db;
        std::size_t reports = 0;
        auto inspected = inspect_db.inspect(path, [&](const Json&) { ++reports; });
        EXPECT_FALSE(inspected.has_value());
        EXPECT_EQ(reports, 0u);
    });
}

TEST(RealTestdataTest, LoadsLocalUnityFsV8BundlesAndObjects) {
    const auto dir = testdata_root() / "local";
    if (!path_exists(dir)) GTEST_SKIP() << "Missing testdata directory " << dir;
    std::vector<fs::path> bundles;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".bundle")
            bundles.push_back(entry.path());
    }
    if (bundles.empty()) GTEST_SKIP() << "No local .bundle fixtures in " << dir;
    std::sort(bundles.begin(), bundles.end());
    for (const auto& path : bundles) {
        auto bundle = unity::BundleReader::open(path);
        ASSERT_TRUE(bundle.has_value()) << path << ": " << bundle.error().message;
        EXPECT_EQ(bundle->header.signature, "UnityFS") << path;
        EXPECT_EQ(bundle->header.version, 8u) << path;
        EXPECT_GE(bundle->header.flags & 63u, 2u) << path;
        EXPECT_FALSE(bundle->blocks().empty()) << path;
        EXPECT_FALSE(bundle->nodes.empty()) << path;
        auto version = unity::UnityVersion::parse(bundle->header.unity_revision);
        ASSERT_TRUE(version.has_value()) << path << ": " << bundle->header.unity_revision;
        EXPECT_TRUE(version->at_least(6000)) << path;

        bool parsed_serialized = false;
        for (std::size_t i = 0; i < bundle->nodes.size(); ++i) {
            const auto& node = bundle->nodes[i];
            if (!node.path.starts_with("CAB-")) continue;
            auto node_file = bundle->node(i);
            ASSERT_TRUE(node_file.has_value()) << path;
            auto serialized = unity::SerializedFile::parse(*node_file, path);
            ASSERT_TRUE(serialized.has_value())
                << path << " [" << node.path << "]: " << serialized.error().message;
            EXPECT_EQ(serialized->header.version, 22u) << path;
            EXPECT_TRUE(serialized->enable_type_tree) << path;
            EXPECT_FALSE(serialized->objects.empty()) << path;
            parsed_serialized = true;
            break;
        }
        EXPECT_TRUE(parsed_serialized) << path;

        unity::AssetDatabase db;
        auto loaded = db.load(path);
        ASSERT_TRUE(loaded.has_value()) << path << ": " << loaded.error().message;
        ASSERT_GT(db.records().size(), 1u) << path;
        const auto& first = db.records().front();
        auto object = db.object(first.asset_id);
        ASSERT_TRUE(object.has_value())
            << path << " asset " << first.asset_id << ": " << object.error().message;
        EXPECT_EQ((*object)->reader.info().path_id, first.path_id);
        EXPECT_EQ((*object)->reader.info().class_id, first.class_id);
        EXPECT_EQ((*object)->reader.raw().size(), first.serialized_size);
        auto dump = (*object)->dump();
        ASSERT_TRUE(dump.has_value())
            << path << " asset " << first.asset_id << ": " << dump.error().message;
        EXPECT_FALSE(dump->is_null()) << path;
    }
}

TEST(RealTestdataTest, LoadsPlayerDataCompressedWithoutTypeTrees) {
    const auto path = testdata_root() / "PlayerDataCompressed" / "data.unity3d";
    if (!path_exists(path)) GTEST_SKIP() << "Missing testdata file " << path;
    auto bundle = unity::BundleReader::open(path);
    ASSERT_TRUE(bundle.has_value()) << bundle.error().message;
    EXPECT_EQ(bundle->header.signature, "UnityFS");
    EXPECT_EQ(bundle->header.version, 8u);
    EXPECT_FALSE(bundle->blocks().empty());

    bool parsed = false;
    for (std::size_t i = 0; i < bundle->nodes.size(); ++i) {
        if (bundle->nodes[i].path != "globalgamemanagers") continue;
        auto node = bundle->node(i);
        ASSERT_TRUE(node.has_value());
        auto serialized = unity::SerializedFile::parse(*node, path);
        ASSERT_TRUE(serialized.has_value()) << serialized.error().message;
        EXPECT_EQ(serialized->header.version, 22u);
        EXPECT_FALSE(serialized->enable_type_tree);
        ASSERT_FALSE(serialized->objects.empty());
        auto shared = std::make_shared<const unity::SerializedFile>(std::move(*serialized));
        core::MemoryBudget budget(16 * kMiB);
        core::BufferPool pool(budget);
        auto reader = unity::ObjectReader::open(shared, 0, pool);
        ASSERT_TRUE(reader.has_value()) << reader.error().message;
        auto object = unity::parse_object(std::move(*reader));
        ASSERT_TRUE(object.has_value()) << object.error().message;
        auto dump = object->dump();
        ASSERT_TRUE(dump.has_value()) << dump.error().message;
        EXPECT_EQ((*dump)["note"], "TypeTree disabled");
        parsed = true;
        break;
    }
    EXPECT_TRUE(parsed);
}

TEST(RealTestdataTest, LoadsWebBundlesRealFixture) {
    const auto dir = testdata_root() / "WebBundles";
    const auto path = dir / "HelloWorld.data";
    if (!path_exists(path)) GTEST_SKIP() << "Missing testdata file " << path;
    auto file = unity::ResourceFile::open(path);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    auto web = unity::BundleReader::open(*file);
    ASSERT_TRUE(web.has_value()) << web.error().message;
    EXPECT_EQ(web->header.signature, "UnityWebData1.0");
    EXPECT_FALSE(web->nodes.empty());
    bool found_nested = false;
    for (std::size_t i = 0; i < web->nodes.size(); ++i) {
        if (web->nodes[i].path != "data.unity3d") continue;
        auto node = web->node(i);
        ASSERT_TRUE(node.has_value());
        auto nested = unity::BundleReader::open(*node);
        ASSERT_TRUE(nested.has_value()) << nested.error().message;
        EXPECT_EQ(nested->header.signature, "UnityFS");
        EXPECT_EQ(nested->header.version, 8u);
        EXPECT_FALSE(nested->nodes.empty());
        bool has_serialized = false;
        for (std::size_t j = 0; j < nested->nodes.size(); ++j) {
            if (nested->nodes[j].path != "globalgamemanagers") continue;
            auto serialized_file = nested->node(j);
            ASSERT_TRUE(serialized_file.has_value());
            auto serialized = unity::SerializedFile::parse(*serialized_file, path);
            ASSERT_TRUE(serialized.has_value()) << serialized.error().message;
            EXPECT_EQ(serialized->header.version, 22u);
            EXPECT_FALSE(serialized->objects.empty());
            has_serialized = true;
            break;
        }
        EXPECT_TRUE(has_serialized);
        found_nested = true;
        break;
    }
    EXPECT_TRUE(found_nested);
}

namespace {

unity::Hash128 test_hash(uint8_t start) {
    unity::Hash128 hash{};
    for (std::size_t i = 0; i < hash.size(); ++i)
        hash[i] = static_cast<std::byte>(static_cast<uint8_t>(start + i));
    return hash;
}

std::string hex_upper(const unity::Hash128& hash) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(32);
    for (const auto byte : hash) {
        const auto value = std::to_integer<unsigned>(byte);
        out.push_back(digits[value >> 4]);
        out.push_back(digits[value & 15]);
    }
    return out;
}

void append_hash(ByteVec& out, const unity::Hash128& hash) {
    out.insert(out.end(), hash.begin(), hash.end());
}

struct ModernTypeSpec {
    int32_t class_id = 1;
    unity::Hash128 hash{};
    std::optional<ByteVec> tree;
};

struct ModernSharedSpec {
    unity::Hash128 hash{};
    std::optional<ByteVec> tree;
};

ByteVec build_modern_serialized(uint32_t format, std::string_view unity_version,
                                std::span<const ModernTypeSpec> types,
                                std::span<const ModernSharedSpec> shared = {}) {
    ByteVec metadata;
    put_cstr(metadata, unity_version);
    put_le_i32(metadata, 5);
    metadata.push_back(std::byte{1}); // enable_type_tree
    put_le32(metadata, static_cast<uint32_t>(types.size()));
    for (const auto& type : types) {
        put_le_i32(metadata, type.class_id);
        metadata.push_back(std::byte{0}); // stripped
        put_le_i16(metadata, -1);
        append_zeros(metadata, 16); // old type hash
        append_hash(metadata, type.hash);
        if (type.tree) {
            put_le32(metadata, static_cast<uint32_t>(type.tree->size()));
            metadata.insert(metadata.end(), type.tree->begin(), type.tree->end());
        } else {
            put_le32(metadata, 0);
        }
        put_le32(metadata, 0); // type dependencies
    }
    put_le32(metadata, 0); // objects
    put_le32(metadata, 0); // scripts
    put_le32(metadata, 0); // externals
    put_le32(metadata, 0); // reference types
    if (format >= 26) {
        put_le32(metadata, static_cast<uint32_t>(shared.size()));
        for (const auto& entry : shared) {
            append_hash(metadata, entry.hash);
            if (entry.tree) {
                put_le32(metadata, static_cast<uint32_t>(entry.tree->size()));
                metadata.insert(metadata.end(), entry.tree->begin(), entry.tree->end());
            } else {
                put_le32(metadata, 0);
            }
        }
    }
    put_cstr(metadata, ""); // user information

    const uint64_t data_offset = align_up(48 + static_cast<uint64_t>(metadata.size()), 16);
    const uint64_t file_size = data_offset;
    ByteVec bytes;
    put_be32(bytes, static_cast<uint32_t>(metadata.size()));
    put_be32(bytes, static_cast<uint32_t>(file_size));
    put_be32(bytes, format);
    put_be32(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(std::byte{0});
    append_zeros(bytes, 3);
    put_be32(bytes, static_cast<uint32_t>(metadata.size()));
    put_be64(bytes, file_size);
    put_be64(bytes, data_offset);
    append_zeros(bytes, 8);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(static_cast<std::size_t>(data_offset), std::byte{0});
    return bytes;
}

} // namespace

TEST(UnityFsSyntheticTest, LoadsFormat6BundleWithHeaderPadding) {
    const ByteVec payload = make_pattern(513, 0x5A5A1234u);
    const std::array<BundleNodeSpec, 1> nodes = {{"padded.bin", payload, 0}};
    BundleNodesOptions opt;
    opt.fs.version = 6;
    opt.fs.unity_revision = "2019.4.0f1";
    opt.fs.header_padding = true;
    const auto built = build_fs_nodes(nodes, opt);
    EXPECT_EQ(built.flags & 0x80u, 0u);
    EXPECT_NE(built.flags, 0x40u);
    ASSERT_GT(built.header_size, std::size_t{49});
    EXPECT_EQ(built.header_size - 49, std::size_t{15});
    for (std::size_t i = 49; i < built.header_size; ++i)
        EXPECT_EQ(built.bytes[i], std::byte{0}) << i;

    auto bundle = open_bundle_memory(built.bytes);
    ASSERT_TRUE(bundle.has_value()) << bundle.error().message;
    EXPECT_EQ(bundle->header.signature, "UnityFS");
    EXPECT_EQ(bundle->header.version, 6u);
    ASSERT_EQ(bundle->nodes.size(), 1u);
    EXPECT_EQ(bundle->nodes[0].path, "padded.bin");
    auto node = bundle->node(0);
    ASSERT_TRUE(node.has_value()) << node.error().message;
    auto data = node->read_range(0, payload.size());
    ASSERT_TRUE(data.has_value()) << data.error().message;
    expect_bytes_equal(view(*data), view(payload));
}

TEST(TypeTreeTest, ParsesFormat23And25ReferenceListsAndResyncsTrailingBytes) {
    const std::array<TreeNodeSpec, 2> nodes = {{
        {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_Value", 4, 0, 0, 1, 0, 0, 0},
    }};
    for (const uint32_t format : {23u, 25u}) {
        ByteVec blob;
        append_modern_tree(blob, format, nodes);
        put_le32(blob, 2);
        for (std::size_t i = 0; i < 32; ++i)
            blob.push_back(static_cast<std::byte>(0x40 + i));
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto tree = unity::TypeTree::parse(reader, format, budget);
        ASSERT_TRUE(tree.has_value()) << format << ": " << tree.error().message;
        EXPECT_EQ(reader.remaining(), 0u);
        ASSERT_EQ(tree->references.size(), 2u);
        EXPECT_EQ(tree->references[0][0], std::byte{0x40});
        EXPECT_EQ(tree->references[1][15], std::byte{0x5F});
    }
    {
        ByteVec blob;
        append_modern_tree(blob, 23, nodes);
        blob[0] = std::byte{'t'};
        blob[1] = std::byte{'t'};
        blob[2] = std::byte{'h'};
        blob[3] = std::byte{'m'};
        put_le32(blob, 1);
        for (std::size_t i = 0; i < 16; ++i) blob.push_back(std::byte{0x7A});
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto tree = unity::TypeTree::parse(reader, 23, budget);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(reader.remaining(), 0u);
        ASSERT_EQ(tree->references.size(), 1u);
        EXPECT_EQ(tree->references[0][0], std::byte{0x7A});
    }
    {
        ByteVec blob;
        append_modern_tree(blob, 25, nodes);
        const std::string_view extra = "TRASH";
        for (char c : extra) blob.push_back(static_cast<std::byte>(c));
        io::BinaryReader reader(view(blob));
        std::size_t budget = 1 * kMiB;
        auto tree = unity::TypeTree::parse(reader, 25, budget);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(tree->nodes.size(), 2u);
        EXPECT_EQ(reader.remaining(), extra.size());
    }
}

TEST(TypeTreeTest, SharedSubtreeSpliceReplacesStaleChildrenAndCopiesFlags) {
    const unity::Hash128 hash = test_hash(0xB0);
    auto parent = make_tree({
        make_tree_node(0, "Object", "Base"),
        make_tree_node(1, "Sub", "m_Sub", -1, 32, 0),
        make_tree_node(2, "int", "m_Stale", 4),
    });
    parent.references.push_back(hash);
    const auto shared_tree = make_tree({
        make_tree_node(0, "Shared", "SharedRoot", -1, 0x10),
        make_tree_node(1, "int", "m_Child", 4),
    });
    std::map<unity::Hash128, unity::TypeTree> shared;
    shared.emplace(hash, shared_tree);
    std::size_t budget = 1 * kMiB;
    ASSERT_TRUE(parent.expand(shared, budget).has_value());
    ASSERT_EQ(parent.nodes.size(), 3u);
    EXPECT_EQ(parent.nodes[0].name, "Base");
    EXPECT_EQ(parent.nodes[1].name, "m_Sub");
    EXPECT_EQ(parent.nodes[1].flags, 0x10u);
    EXPECT_EQ(parent.nodes[1].flags & 0x20u, 0u);
    EXPECT_EQ(parent.nodes[1].level, 1u);
    EXPECT_EQ(parent.nodes[2].name, "m_Child");
    EXPECT_EQ(parent.nodes[2].level, 2u);
    EXPECT_EQ(parent.nodes[2].index, 2);
    for (const auto& node : parent.nodes) EXPECT_NE(node.name, "m_Stale");
}

TEST(SerializedFileSyntheticTest, ResyncsFormat23TreeRecordsWithTrailingBytes) {
    const std::array<TreeNodeSpec, 2> nodes_a = {{
        {"Object", "BaseA", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_A", 4, 0, 0, 1, 0, 0, 0},
    }};
    const std::array<TreeNodeSpec, 2> nodes_b = {{
        {"Object", "BaseB", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_B", 4, 0, 0, 1, 0, 0, 0},
    }};
    ByteVec blob_a;
    append_modern_tree(blob_a, 23, nodes_a);
    blob_a[0] = std::byte{'t'};
    blob_a[1] = std::byte{'t'};
    blob_a[2] = std::byte{'h'};
    blob_a[3] = std::byte{'m'};
    for (char c : std::string_view("TRAILING")) blob_a.push_back(static_cast<std::byte>(c));
    ByteVec blob_b;
    append_modern_tree(blob_b, 23, nodes_b);
    put_le32(blob_b, 1);
    append_hash(blob_b, test_hash(0xE0));

    const std::array<ModernTypeSpec, 2> types = {{
        {1, test_hash(0xB0), blob_a},
        {2, test_hash(0xC0), blob_b},
    }};
    const ByteVec bytes = build_modern_serialized(23, "6000.6.0a1", types);
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_EQ(parsed->types.size(), 2u);
    ASSERT_EQ(parsed->types[0].tree.nodes.size(), 2u);
    EXPECT_EQ(parsed->types[0].tree.nodes[0].name, "BaseA");
    ASSERT_EQ(parsed->types[1].tree.nodes.size(), 2u);
    EXPECT_EQ(parsed->types[1].tree.nodes[0].name, "BaseB");
    ASSERT_EQ(parsed->types[1].tree.references.size(), 1u);
    EXPECT_EQ(parsed->types[1].tree.references[0][0], std::byte{0xE0});
}

TEST(SerializedFileSyntheticTest, ResolvesUppercaseHexSidecarTypeTrees) {
    const std::array<TreeNodeSpec, 2> nodes = {{
        {"Object", "SidecarBase", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_Value", 4, 0, 0, 1, 0, 0, 0},
    }};
    for (const uint32_t format : {23u, 26u}) {
        TempDir temp;
        const unity::Hash128 hash = test_hash(0xB0);
        const std::string sidecar_name = hex_upper(hash);
        ASSERT_EQ(sidecar_name.size(), 32u);
        ByteVec sidecar;
        append_modern_tree(sidecar, format, nodes);
        const std::array<ModernTypeSpec, 1> types = {{
            {1, hash, std::nullopt},
        }};
        const ByteVec bytes =
            build_modern_serialized(format, format == 23 ? "6000.6.0a1" : "6000.7.0b2", types);
        const fs::path file =
            temp.path() / ("sidecar_" + std::to_string(format) + ".assets");
        ASSERT_FALSE(write_binary_file(file, view(bytes)).empty());
        ASSERT_FALSE(write_binary_file(temp.path() / sidecar_name, view(sidecar)).empty());
        auto parsed = unity::SerializedFile::open(file);
        ASSERT_TRUE(parsed.has_value()) << format << ": " << parsed.error().message;
        ASSERT_EQ(parsed->types.size(), 1u);
        ASSERT_EQ(parsed->types[0].tree.nodes.size(), 2u);
        EXPECT_EQ(parsed->types[0].tree.nodes[0].name, "SidecarBase");
        EXPECT_EQ(parsed->types[0].tree.nodes[1].name, "m_Value");
    }
}

TEST(SerializedFileSyntheticTest, ToleratesZeroSizedSharedSubtreeRecord) {
    const std::array<TreeNodeSpec, 2> normal_nodes = {{
        {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
        {"int", "m_Value", 4, 0, 0, 1, 0, 0, 0},
    }};
    const std::array<TreeNodeSpec, 2> ref_nodes = {{
        {"Object", "Base", -1, 0, 0, 0, 0, 0, 0},
        {"Sub", "m_Sub", -1, 0, 0, 1, 0x20, 0, 0},
    }};
    const unity::Hash128 shared_hash = test_hash(0xD0);
    ByteVec normal_blob;
    append_modern_tree(normal_blob, 26, normal_nodes);
    ByteVec ref_blob;
    append_modern_tree(ref_blob, 26, ref_nodes, 1);
    ASSERT_GE(ref_blob.size(), 16u);
    std::copy(shared_hash.begin(), shared_hash.end(), ref_blob.end() - 16);

    const std::array<ModernTypeSpec, 2> types = {{
        {1, test_hash(0xB0), normal_blob},
        {2, test_hash(0xC0), ref_blob},
    }};
    const std::array<ModernSharedSpec, 1> shared = {{
        {shared_hash, std::nullopt},
    }};
    const ByteVec bytes = build_modern_serialized(26, "6000.7.0b2", types, shared);
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(bytes));
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_EQ(parsed->types.size(), 2u);
    ASSERT_EQ(parsed->types[0].tree.nodes.size(), 2u);
    EXPECT_EQ(parsed->types[0].tree.nodes[1].name, "m_Value");
    EXPECT_TRUE(parsed->types[1].tree.nodes.empty());
}

TEST(AssetDatabaseSyntheticTest, StreamResolvesBareCahResourcesAndRejectsUnsafeNames) {
    TempDir temp;
    auto name_object = [](std::string_view name) {
        ByteVec out;
        put_le32(out, static_cast<uint32_t>(name.size()));
        append_text(out, name);
        align_to(out, 4);
        return out;
    };
    SynthType texture_type;
    texture_type.class_id = 28;
    SynthType audio_type;
    audio_type.class_id = 83;
    SynthObject texture_object;
    texture_object.path_id = 101;
    texture_object.type_id = 0;
    texture_object.data = name_object("StreamTexture");
    SynthObject audio_object;
    audio_object.path_id = 102;
    audio_object.type_id = 1;
    audio_object.data = name_object("StreamAudio");
    SynthSerializedOptions opt;
    opt.enable_type_tree = false;
    opt.types = {texture_type, audio_type};
    opt.objects = {texture_object, audio_object};
    const auto built = build_serialized(opt);
    const fs::path source = temp.path() / "resources.assets";
    ASSERT_FALSE(write_binary_file(source, view(built.bytes)).empty());

    unity::AssetDatabase db(core::MemoryBudget(64 * kMiB));
    auto loaded = db.load(source);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    ASSERT_EQ(db.records().size(), 2u);
    const auto& texture_record = db.records()[0];
    const auto& audio_record = db.records()[1];
    EXPECT_EQ(texture_record.class_id, 28);
    EXPECT_EQ(audio_record.class_id, 83);

    auto stream_info = [](std::string path) {
        unity::StreamingInfo stream;
        stream.path = std::move(path);
        stream.offset = 0;
        stream.size = 4;
        return stream;
    };
    auto expect_stream = [&](uint64_t id, const ByteVec& expected) {
        auto file = db.stream(id, stream_info("cah:/BareData"));
        ASSERT_TRUE(file.has_value()) << file.error().message;
        EXPECT_EQ(file->size(), 4u);
        auto data = file->read_range(0, 4);
        ASSERT_TRUE(data.has_value()) << data.error().message;
        expect_bytes_equal(view(*data), view(expected));
    };

    const ByteVec res_s = to_bytes("S123");
    const ByteVec res = to_bytes("R456");
    const ByteVec bare = to_bytes("B789");
    const fs::path res_s_path = temp.path() / "BareData.resS";
    const fs::path res_path = temp.path() / "BareData.resource";
    const fs::path bare_path = temp.path() / "BareData";
    ASSERT_FALSE(write_binary_file(res_s_path, view(res_s)).empty());
    ASSERT_FALSE(write_binary_file(res_path, view(res)).empty());
    expect_stream(texture_record.asset_id, res_s);
    expect_stream(audio_record.asset_id, res);

    std::error_code ec;
    fs::remove(res_s_path, ec);
    ASSERT_FALSE(ec);
    expect_stream(texture_record.asset_id, res);
    fs::remove(res_path, ec);
    ASSERT_FALSE(ec);
    ASSERT_FALSE(write_binary_file(bare_path, view(bare)).empty());
    expect_stream(texture_record.asset_id, bare);
    expect_stream(audio_record.asset_id, bare);

    for (const char* bad : {"cah:/..", "cah:/bad:leaf"}) {
        auto rejected = db.stream(texture_record.asset_id, stream_info(bad));
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code, ErrorCode::CorruptData);
    }
    std::string with_nul = "cah:/bad";
    with_nul.push_back('\0');
    with_nul += "leaf";
    auto nul_rejected = db.stream(texture_record.asset_id, stream_info(with_nul));
    ASSERT_FALSE(nul_rejected.has_value());
    EXPECT_EQ(nul_rejected.error().code, ErrorCode::CorruptData);

    fs::remove(bare_path, ec);
    ASSERT_FALSE(ec);
    const fs::path target = temp.path() / "symlink-target.bin";
    ASSERT_FALSE(write_binary_file(target, view(res_s)).empty());
    fs::create_symlink(target, res_s_path, ec);
    if (!ec) {
        auto symlink_rejected = db.stream(texture_record.asset_id, stream_info("cah:/BareData"));
        ASSERT_FALSE(symlink_rejected.has_value());
        EXPECT_EQ(symlink_rejected.error().code, ErrorCode::NotFound);
    }
}

TEST(AssetDatabaseSyntheticTest, LoadFilesReportsMonotonicProgress) {
    SynthType type;
    type.class_id = 49;
    SynthObject obj;
    obj.path_id = 1;
    obj.type_id = 0;
    obj.data = make_synthetic_text_asset("Item", "payload");
    SynthSerializedOptions opt;
    opt.enable_type_tree = false;
    opt.types = {type};
    opt.objects = {obj};
    const auto built = build_serialized(opt);

    TempDir temp;
    ASSERT_TRUE(fs::is_directory(temp.path()));
    std::vector<fs::path> files;
    for (int i = 0; i < 4; ++i) {
        const auto file = temp.path() / ("part_" + std::to_string(i) + ".assets");
        ASSERT_FALSE(write_binary_file(file, view(built.bytes)).empty());
        files.push_back(file);
    }

    std::vector<std::pair<std::size_t, std::size_t>> events;
    unity::AssetDatabase db;
    auto loaded = db.load_files(
        files, nullptr, nullptr,
        [&](std::size_t completed, std::size_t total, std::string_view current) {
            EXPECT_FALSE(current.empty());
            events.emplace_back(completed, total);
        });
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    EXPECT_EQ(db.records().size(), files.size());
    ASSERT_EQ(events.size(), files.size());
    for (std::size_t i = 0; i < files.size(); ++i) {
        EXPECT_EQ(events[i].first, i + 1);
        EXPECT_EQ(events[i].second, files.size());
    }
}
