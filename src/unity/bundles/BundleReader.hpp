#pragma once
#include "core/MemoryBudget.hpp"
#include "io/TieredFileReader.hpp"
#include "compression/Compression.hpp"
#include <functional>
#include <atomic>

namespace assetstudio::unity {
// Copyable range handle. Subranges retain the backing file or archive cache.
class ResourceFile {
    using Read = std::function<core::Result<io::ByteBuffer>(uint64_t, size_t)>;
    Read read_;
    std::filesystem::path disk_path_;
    uint64_t disk_offset_ = 0;
    uint64_t size_ = 0;

  public:
    ResourceFile() = default;
    ResourceFile(uint64_t size, Read reader) : read_(std::move(reader)), size_(size) {}
    static core::Result<ResourceFile> open(const std::filesystem::path &,
                                           std::shared_ptr<io::TieredFileReader> reader = {});
    static ResourceFile memory(io::ByteBuffer);
    // Empty for virtual, split, or compressed ranges.
    const auto &disk_path() const { return disk_path_; }
    uint64_t disk_offset() const { return disk_offset_; }
    uint64_t size() const { return size_; }
    core::Result<io::ByteBuffer> read_range(uint64_t, size_t) const;
    core::Result<ResourceFile> slice(uint64_t, uint64_t) const;
};
struct BundleHeader {
    std::string signature, unity_version, unity_revision;
    uint32_t version = 0, flags = 0, compressed_info_size = 0, uncompressed_info_size = 0;
    uint64_t size = 0;
};
struct StorageBlock {
    uint32_t uncompressed_size = 0, compressed_size = 0;
    uint16_t flags = 0;
    uint64_t offset = 0, file_offset = 0;
};
struct DirectoryNode {
    uint64_t offset = 0, size = 0;
    uint32_t flags = 0;
    std::string path;
};
struct BlockCacheStats {
    std::atomic<uint64_t> hits{0}, misses{0};
};
class BundleReader {
    std::shared_ptr<BlockCacheStats> stats_;
    BundleReader() = default;
    ResourceFile data_;
    std::shared_ptr<const std::vector<StorageBlock>> blocks_;

  public:
    BundleHeader header;
    std::vector<DirectoryNode> nodes;
    static core::Result<BundleReader> open(ResourceFile,
                                           core::MemoryBudget budget = core::MemoryBudget::global(),
                                           size_t cache_bytes = 64 << 20);
    static core::Result<BundleReader> open(const std::filesystem::path &);
    static core::Result<BundleReader> open(ResourceFile, core::MemoryBudget, size_t cache_bytes,
                                           std::shared_ptr<BlockCacheStats>);
    const BlockCacheStats &cache_stats() const { return *stats_; }
    const std::vector<StorageBlock> &blocks() const { return *blocks_; }
    core::Result<ResourceFile> node(size_t index) const;
    core::Result<io::ByteBuffer> read_range(uint64_t offset, size_t length) const {
        return data_.read_range(offset, length);
    }
};
} // namespace assetstudio::unity
