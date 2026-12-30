#include "BundleReader.hpp"
#include "unity/Parse.hpp"
#include "unity/versions/UnityVersion.hpp"
#include <list>
#include <mutex>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace assetstudio::unity {
using namespace detail;
using io::ByteBuffer;
namespace fs = std::filesystem;
using compression::CompressionType;
using compression::unity_codec;
constexpr size_t info_limit = 32 << 20;

Result<ResourceFile> ResourceFile::open(const fs::path &path,
                                        std::shared_ptr<io::TieredFileReader> reader) {
    return checked([&] {
#ifdef _WIN32
        require(fs::is_regular_file(path), "Expected a regular file", ErrorCode::IoError);
#else
        struct stat info{};
        require(::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0,
                "Expected a regular file", ErrorCode::IoError);
#endif
        if (!reader)
            reader = std::make_shared<io::TieredFileReader>();
        if (path.extension() != ".split0") {
#ifdef _WIN32
            auto size = fs::file_size(path);
#else
            auto size = uint64_t(info.st_size);
#endif
            ResourceFile result(size, [reader, path](uint64_t off, size_t len) {
                return reader->read_range(path, off, len);
            });
            result.disk_path_ = path;
            return result;
        }
        struct Part {
            fs::path path;
            uint64_t end;
        };
        auto parts = std::make_shared<std::vector<Part>>();
        uint64_t total = 0;
        for (size_t i = 0;; ++i) {
            auto part = path;
            part.replace_extension(".split" + std::to_string(i));
            if (i && !fs::exists(part))
                break;
            require(i < 4096 && !fs::is_symlink(part), "Invalid split file");
            auto n = fs::file_size(part);
            range(total, n, UINT64_MAX);
            total += n;
            parts->push_back({part, total});
        }
        return ResourceFile(total, [reader, parts](uint64_t off, size_t len) {
            return checked([&] {
                ByteBuffer out;
                out.reserve(len);
                uint64_t start = 0;
                for (auto &part : *parts) {
                    if (!len)
                        break;
                    if (off < part.end) {
                        auto n = std::min<uint64_t>(len, part.end - off);
                        auto b = take(reader->read_range(part.path, off - start, n));
                        out.insert(out.end(), b.begin(), b.end());
                        off += n;
                        len -= n;
                    }
                    start = part.end;
                }
                return out;
            });
        });
    });
}
ResourceFile ResourceFile::memory(ByteBuffer b) {
    auto data = std::make_shared<ByteBuffer>(std::move(b));
    return ResourceFile(data->size(), [data](uint64_t off, size_t len) -> Result<ByteBuffer> {
        auto s = Bytes(*data).subspan(off, len);
        return ByteBuffer(s.begin(), s.end());
    });
}
Result<ByteBuffer> ResourceFile::read_range(uint64_t off, size_t len) const {
    return checked([&] {
        range(off, len, size_);
        require(len <= compression::default_limit, "Read limit exceeded", ErrorCode::LimitExceeded);
        if (!len)
            return ByteBuffer{};
        auto bytes = take(read_(off, len));
        require(bytes.size() == len, "Short range read");
        return bytes;
    });
}
Result<ResourceFile> ResourceFile::slice(uint64_t off, uint64_t len) const {
    return checked([&] {
        range(off, len, size_);
        ResourceFile result(len, [file = *this, off](uint64_t start, size_t n) {
            return file.read_range(off + start, n);
        });
        result.disk_path_ = disk_path_;
        result.disk_offset_ = disk_offset_ + off;
        return result;
    });
}
namespace {
struct Cache {
    struct Entry {
        uint64_t offset;
        MemoryReservation charge;
        ByteBuffer data;
    };
    ResourceFile file;
    MemoryBudget budget;
    std::shared_ptr<BlockCacheStats> stats;
    size_t limit, used = 0;
    std::list<Entry> recent;
    std::mutex mutex;
    Cache(ResourceFile f, MemoryBudget b, size_t cap) : file(std::move(f)), budget(b), limit(cap) {}
    void evict() {
        used -= recent.back().data.size();
        recent.pop_back();
    }
    void copy(const StorageBlock &block, size_t start, std::span<std::byte> dest) {
        auto codec = take(unity_codec(block.flags));
        if (codec == CompressionType::None) {
            auto bytes = take(file.read_range(block.file_offset + start, dest.size()));
            std::ranges::copy(bytes, dest.begin());
            return;
        }
        std::lock_guard lock(mutex);
        auto hit = std::ranges::find(recent, block.offset, &Entry::offset);
        if (hit == recent.end()) {
            ++stats->misses;
            auto size = block.uncompressed_size;
            while (!recent.empty() &&
                   (recent.size() >= 128 || used > limit - std::min<size_t>(limit, size)))
                evict();
            size_t needed = size_t(size) + block.compressed_size;
            auto reservation = budget.try_acquire(needed);
            while (!reservation && !recent.empty()) {
                evict();
                reservation = budget.try_acquire(needed);
            }
            auto charge = take(std::move(reservation));
            auto bytes = take(compression::decompress(
                codec, take(file.read_range(block.file_offset, block.compressed_size)), size));
            take(charge.shrink(size));
            recent.push_front({block.offset, std::move(charge), std::move(bytes)});
            used += size;
        } else {
            ++stats->hits;
            recent.splice(recent.begin(), recent, hit);
        }
        std::ranges::copy(Bytes(recent.front().data).subspan(start, dest.size()), dest.begin());
        if (used > limit)
            evict();
    }
};
ResourceFile storage(ResourceFile file, std::shared_ptr<const std::vector<StorageBlock>> blocks,
                     uint64_t total, MemoryBudget budget, size_t limit, const std::shared_ptr<BlockCacheStats> &stats) {
    auto cache = std::make_shared<Cache>(std::move(file), budget, limit);
    cache->stats = stats;
    return ResourceFile(total, [blocks, cache](uint64_t off, size_t len) {
        return checked([&] {
            ByteBuffer out(len);
            auto it = std::ranges::upper_bound(*blocks, off, {}, &StorageBlock::offset);
            require(it != blocks->begin(), "Missing storage block");
            --it;
            size_t done = 0;
            while (done < len) {
                require(it != blocks->end(), "Short block table");
                auto start = off - it->offset;
                auto n = std::min<uint64_t>(len - done, it->uncompressed_size - start);
                cache->copy(*it, start, std::span(out).subspan(done, n));
                off += n;
                done += n;
                ++it;
            }
            return out;
        });
    });
}
} // namespace
Result<BundleReader> BundleReader::open(const fs::path &path) {
    return checked([&] { return take(open(take(ResourceFile::open(path)))); });
}
Result<ResourceFile> BundleReader::node(size_t i) const {
    if (i >= nodes.size())
        return std::unexpected(Error{ErrorCode::BoundsError, "Invalid node index"});
    return data_.slice(nodes[i].offset, nodes[i].size);
}
Result<BundleReader> BundleReader::open(ResourceFile file, MemoryBudget budget, size_t cache_bytes) {
    return open(std::move(file), budget, cache_bytes, std::make_shared<BlockCacheStats>());
}
Result<BundleReader> BundleReader::open(ResourceFile file, MemoryBudget budget, size_t cache_bytes,
                                        std::shared_ptr<BlockCacheStats> stats) {
    return checked([&] {
        BundleReader result;
        result.stats_ = stats ? std::move(stats) : std::make_shared<BlockCacheStats>();
        auto blocks = std::make_shared<std::vector<StorageBlock>>();
        result.blocks_ = blocks;
        auto &nodes = result.nodes;
        auto &h = result.header;
        h.size = file.size();
        auto prefix = take(file.read_range(0, std::min<uint64_t>(file.size(), 4096)));
        Cursor r(prefix, std::endian::big);
        h.signature = r.str(32);
        if (h.signature == "UnityWebData1.0") {
            auto end = take(r.r.read_le<uint32_t>());
            require(end >= 20 && end <= info_limit, "Invalid WebFile directory");
            auto bytes = take(file.read_range(20, end - 20));
            Cursor dir(bytes);
            while (dir.r.remaining()) {
                require(nodes.size() < 100000, "Too many WebFile entries");
                DirectoryNode node{dir.u32(), dir.u32(), 0, {}};
                node.path = take(dir.r.read_string(dir.u32(), 4096));
                require(node.offset >= end, "Overlapping WebFile header");
                range(node.offset, node.size, file.size());
                nodes.push_back(std::move(node));
            }
            result.data_ = file;
            return result;
        }
        bool fs_format = h.signature == "UnityFS";
        require(fs_format || h.signature == "UnityRaw" || h.signature == "UnityWeb",
                "Unknown bundle signature");
        h.version = r.u32();
        h.unity_version = r.str(256);
        h.unity_revision = r.str(256);
        if (!fs_format && h.version < 6) {
            if (h.version >= 4)
                r.skip(20);
            r.skip(4);
            auto start = r.u32();
            r.skip(4);
            auto levels = r.count(8);
            require(levels > 0, "Missing legacy level");
            r.skip((levels - 1) * 8);
            auto packed = r.u32(), size = r.u32();
            if (h.version >= 2)
                r.skip(4);
            auto directory = h.version >= 3 ? r.u32() : std::min<uint32_t>(size, 1 << 20);
            require(start >= r.r.pos() && directory <= info_limit, "Invalid legacy header");
            range(start, packed, file.size());
            bool web = h.signature == "UnityWeb";
            require(web || size == packed, "Invalid raw size");
            require(!web || (size <= compression::default_limit && packed <= compression::default_limit),
                    "Oversized web block");
            blocks->push_back({size, packed, uint16_t(web), 0, start});
            result.data_ = storage(file, blocks, size, budget, cache_bytes, result.stats_);
            auto bytes = take(result.data_.read_range(0, directory));
            Cursor dir(bytes, std::endian::big);
            for (auto n = dir.count(9, 100000); n; --n) {
                auto path = dir.str();
                DirectoryNode node{dir.u32(), dir.u32(), 0, std::move(path)};
                range(node.offset, node.size, size);
                nodes.push_back(std::move(node));
            }
            return result;
        }
        require(h.version >= 6 && h.version <= 9, "Unsupported UnityFS version", ErrorCode::NotSupported);
        h.size = r.get<uint64_t>();
        h.compressed_info_size = r.u32();
        h.uncompressed_info_size = r.u32();
        h.flags = r.u32();
        if (!fs_format)
            r.skip(1);
        if (h.version >= 7)
            r.align(16);
        const auto header_end = r.r.pos();
        size_t padding = 0;
        if (h.version == 6 && fs_format && !(h.flags & 0x80) && h.flags != 0x40 &&
            UnityVersion::parse(h.unity_revision).value_or(UnityVersion{}).at_least(2019, 4)) {
            auto length = (16 - header_end % 16) % 16;
            if (length <= r.r.remaining() &&
                std::ranges::all_of(r.bytes(length), [](std::byte b) { return b == std::byte{}; }))
                padding = length;
        }
        require(h.size <= file.size() && h.compressed_info_size <= info_limit &&
                    h.uncompressed_info_size <= info_limit,
                "Invalid archive size");
        auto read_directory = [&](uint64_t offset) {
            uint64_t start = offset;
            range(start, h.compressed_info_size, h.size);
            bool at_end = h.flags & 0x80;
            auto end = at_end ? h.size - h.compressed_info_size : h.size;
            auto info_charge =
                take(budget.try_acquire(size_t(h.compressed_info_size) + h.uncompressed_info_size));
            auto packed = take(file.read_range(at_end ? end : start, h.compressed_info_size));
            if (!at_end)
                start += h.compressed_info_size;
            if (h.flags & 0x200)
                start = (start + 15) & ~uint64_t(15);
            range(start, 0, end);
            auto bytes = take(compression::decompress(take(unity_codec(h.flags)), packed,
                                                      h.uncompressed_info_size, info_limit));
            Cursor dir(bytes, std::endian::big);
            dir.skip(16);
            const auto payload_start = start;
            uint64_t total = 0;
            for (auto n = dir.count(h.version >= 9 ? 18 : 10); n; --n) {
                StorageBlock b{dir.u32(), dir.u32(), dir.get<uint16_t>(), total, start};
                if (h.version >= 9) {
                    auto relative = dir.get<uint64_t>();
                    range(payload_start, relative, end);
                    b.file_offset = payload_start + relative;
                }
                auto codec = take(unity_codec(b.flags));
                require(b.uncompressed_size && b.compressed_size && b.file_offset >= start,
                        "Invalid storage block");
                if (codec == CompressionType::None)
                    require(b.compressed_size == b.uncompressed_size, "Raw size mismatch");
                else
                    require(b.uncompressed_size <= compression::default_limit &&
                                b.compressed_size <= compression::default_limit,
                            "Oversized compressed block");
                range(b.file_offset, b.compressed_size, end);
                start = b.file_offset + b.compressed_size;
                total += b.uncompressed_size;
                blocks->push_back(b);
            }
            for (auto n = dir.count(21, 100000); n; --n) {
                DirectoryNode node{dir.get<uint64_t>(), dir.get<uint64_t>(), dir.u32(), dir.str()};
                range(node.offset, node.size, total);
                nodes.push_back(std::move(node));
            }
            if (padding && offset == header_end)
                require(!dir.r.remaining(), "Incomplete unpadded directory");
            result.data_ = storage(file, blocks, total, budget, cache_bytes, result.stats_);
        };
        // An unpadded directory can itself start with a zero-filled hash.
        if (padding) {
            try {
                read_directory(header_end);
                return result;
            } catch (const Error &) {
                blocks->clear();
                nodes.clear();
            }
        }
        read_directory(header_end + padding);
        return result;
    });
}
} // namespace assetstudio::unity
