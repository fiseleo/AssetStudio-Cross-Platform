#include "io/TieredFileReader.hpp"
#include <algorithm>

namespace assetstudio::io {
using namespace core;
using Path = std::filesystem::path;

std::span<const std::byte> FileView::data() const noexcept {
    if (auto* bytes = std::get_if<ByteBuffer>(&storage_)) return *bytes;
    return std::get<MemoryMappedFile>(storage_).data();
}
void FileView::drop_pages() const noexcept {
    if (auto* map = std::get_if<MemoryMappedFile>(&storage_)) map->drop_pages();
}

Result<ByteBuffer> TieredFileReader::copy(const HandleLease& file, std::uint64_t offset,
                                           std::size_t length) const {
    constexpr std::size_t chunk = 2 * 1024 * 1024;
    if (length > ByteBuffer{}.max_size())
        return std::unexpected(Error{ErrorCode::Overflow, "Read exceeds address space"});
    try {
        thread_local ByteBuffer scratch;
        ByteBuffer output;
        bool small = length < threshold_;
        auto& dst = small ? scratch : output;
        dst.resize(length);
        for (std::size_t pos = 0; pos < length;) {
            auto count = std::min(chunk, length - pos);
            auto read = file.pread(offset + pos, std::span(dst).subspan(pos, count));
            if (!read) return std::unexpected(read.error());
            if (*read != count)
                return std::unexpected(Error{ErrorCode::EndOfFile, "File truncated during read"});
            if (!small) file.drop_pages(offset + pos, count);
            pos += count;
        }
        if (small) return ByteBuffer(scratch);
        return output;
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::LimitExceeded, "Read allocation failed"});
    }
}

Result<ByteBuffer> TieredFileReader::read_all(const Path& path, std::uint64_t limit) {
    auto file = cache_.acquire(path);
    if (!file) return std::unexpected(file.error());
    auto size = file->size();
    if (!size) return std::unexpected(size.error());
    if (*size > limit || *size > SIZE_MAX)
        return std::unexpected(Error{ErrorCode::LimitExceeded, "File exceeds read limit", path.string()});
    return copy(*file, 0, static_cast<std::size_t>(*size));
}

Result<ByteBuffer> TieredFileReader::read_range(const Path& path, std::uint64_t offset, std::size_t length) {
    auto file = cache_.acquire(path);
    if (!file) return std::unexpected(file.error());
    auto size = file->size();
    if (!size) return std::unexpected(size.error());
    if (offset > *size || length > *size - offset)
        return std::unexpected(Error{ErrorCode::BoundsError, "Range outside file", path.string()});
    return copy(*file, offset, length);
}

Result<FileView> TieredFileReader::open_view(const Path& path) {
    auto file = cache_.acquire(path);
    if (!file) return std::unexpected(file.error());
    auto size = file->size();
    if (!size) return std::unexpected(size.error());
    if (*size < threshold_) {
        auto bytes = copy(*file, 0, static_cast<std::size_t>(*size));
        if (!bytes) return std::unexpected(bytes.error());
        return FileView(std::move(*bytes));
    }
    auto map = MemoryMappedFile::map(*file);
    if (!map) return std::unexpected(map.error());
    return FileView(std::move(*map));
}
} // namespace assetstudio::io
