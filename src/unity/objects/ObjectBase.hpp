#pragma once
#include "unity/serialized/SerializedFile.hpp"
#include "unity/objects/ClassID.hpp"
#include "core/BufferPool.hpp"

namespace assetstudio::unity {
template <class T = void> struct PPtr {
    int32_t file_id = 0;
    int64_t path_id = 0;
    bool is_null() const { return path_id == 0; }
};
struct StreamingInfo {
    uint64_t offset = 0, size = 0;
    std::string path;
    core::Result<ResourceFile> resolve(const ResourceFile &source) const {
        return source.slice(offset, size);
    }
};
class ObjectReader {
    std::shared_ptr<const SerializedFile> file_;
    std::shared_ptr<const core::PooledBuffer> bytes_;
    ObjectInfo info_;
    ObjectReader(std::shared_ptr<const SerializedFile>, std::shared_ptr<const core::PooledBuffer>,
                 ObjectInfo);

  public:
    static core::Result<ObjectReader> open(std::shared_ptr<const SerializedFile>, size_t object_index,
                                           core::BufferPool &);
    const SerializedFile &file() const { return *file_; }
    const ObjectInfo &info() const { return info_; }
    const UnityVersion &version() const { return file_->version; }
    std::span<const std::byte> raw() const { return bytes_->span(); }
    io::BinaryReader reader() const { return io::BinaryReader(raw(), file_->header.endian); }
    core::Result<nlohmann::json> dump(size_t max_depth = 64) const;
};
} // namespace assetstudio::unity
