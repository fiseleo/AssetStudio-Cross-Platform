#include "AssetDatabase.hpp"
#include "unity/Parse.hpp"
#include "core/Logging.hpp"
#include "io/DirectoryScanner.hpp"
#include <algorithm>
#include <charconv>
#include <deque>
#include <fstream>
#include <limits>
#include <thread>
#include <unordered_map>
#ifdef _WIN32
#include <regex>
#else
#include <regex.h>
#endif

namespace assetstudio::unity {
using namespace detail;
namespace fs = std::filesystem;
using Json = nlohmann::json;
namespace {
void checkpoint(const CancellationToken *token) {
    require(!token || !token->is_cancelled(), "Cancelled", ErrorCode::Cancelled);
}
bool resource(std::string_view path) {
    return path.ends_with(".resS") || path.ends_with(".resource");
}
void charge(size_t &used, size_t n, size_t limit) {
    require(n <= std::numeric_limits<size_t>::max() - used, "Index allocation limit",
            ErrorCode::LimitExceeded);
    if (limit)
        require(used <= limit && n <= limit - used, "Index allocation limit", ErrorCode::LimitExceeded);
    used += n;
}
struct Batch {
    Json report;
    std::map<size_t, std::vector<size_t>> routes;
    std::vector<AssetRecord> records;
    size_t bytes = 0;
};
void index_file(Batch &batch, std::shared_ptr<SerializedFile> file, const std::string &source,
                const std::string &internal, BufferPool &pool, const CancellationToken *cancel,
                size_t limit) {
    auto first = batch.records.size();
    std::unordered_map<int64_t, size_t> ids;
    ids.reserve(file->objects.size());
    auto &records = batch.records;
    if (const auto needed = records.size() + file->objects.size(); needed > records.capacity())
        records.reserve(std::max(needed, records.capacity() + records.capacity() / 2 + 64));
    for (auto &info : file->objects) {
        checkpoint(cancel);
        auto name = object_name(*file, info).value_or("");
        charge(batch.bytes, sizeof(AssetRecord) + name.size() + source.size() + internal.size() +
                                file->unity_version.size(), limit);
        ids.emplace(info.path_id, records.size());
        records.push_back({0,
                           info.path_id,
                           info.class_id,
                           std::string(class_name(info.class_id)),
                           std::move(name),
                           {},
                           source,
                           internal,
                           info.byte_start,
                           info.byte_size,
                           file->unity_version,
                           {}});
    }
    size_t work = 4000000;
    for (size_t i = 0; i < file->objects.size(); ++i) {
        if (file->objects[i].class_id != 142)
            continue;
        checkpoint(cancel);
        auto parsed =
            checked([&] { return take(parse_object(take(ObjectReader::open(file, i, pool)))); });
        if (!parsed) {
            logging::warn("{}: AssetBundle: {}", source, parsed.error().message);
            continue;
        }
        auto &bundle = std::get<AssetBundle>(parsed->value);
        for (auto &[path, info] : bundle.container) {
            checkpoint(cancel);
            auto find = [&](PPtr<> ptr) -> AssetRecord * {
                auto it = ids.find(ptr.path_id);
                return ptr.file_id == 0 && it != ids.end() ? &records[it->second] : nullptr;
            };
            auto assign = [&](AssetRecord *target) {
                if (target && target->container.empty()) {
                    charge(batch.bytes, path.size(), limit);
                    target->container = path;
                }
            };
            auto target = find(info.asset);
            if (target) {
                if (path.size() > target->container.size())
                    charge(batch.bytes, path.size() - target->container.size(), limit);
                target->container = path;
            }
            for (int32_t k = 0; k < info.preload_size; ++k) {
                require(work > 0, "Excessive preload references");
                --work;
                auto ptr = bundle.preload[size_t(info.preload_index) + size_t(k)];
                assign(find(ptr));
                if (target && !ptr.file_id && ptr.path_id != target->path_id) {
                    charge(batch.bytes, sizeof(int64_t), limit);
                    target->dependencies.push_back(ptr.path_id);
                }
            }
        }
        records[first + i].name = bundle.name;
    }
}
Json summary(const SerializedFile &f, const std::string &name) {
    return {
        {"internal_file", name},
        {"version", f.header.version},
        {"unity_version", f.unity_version},
        {"metadata_size", f.header.metadata_size},
        {"file_size", f.header.file_size},
        {"data_offset", f.header.data_offset},
        {"endian", f.header.endian == std::endian::little ? "little" : "big"},
        {"target_platform", f.target_platform},
        {"enable_type_tree", f.enable_type_tree},
        {"types", f.types.size()},
        {"trees", std::ranges::count_if(f.types, [](auto &type) { return !type.tree.nodes.empty(); })},
        {"objects", f.objects.size()},
        {"externals", f.externals.size()}};
}
Json archive(const BundleReader &b) {
    auto &h = b.header;
    Json j = {{"signature", h.signature},
              {"version", h.version},
              {"unity_version", h.unity_version},
              {"unity_revision", h.unity_revision},
              {"size", h.size},
              {"flags", h.flags},
              {"compression", compression::name(take(compression::unity_codec(h.flags)))},
              {"compressed_info_size", h.compressed_info_size},
              {"uncompressed_info_size", h.uncompressed_info_size},
              {"block_count", b.blocks().size()},
              {"nodes", Json::array()}};
    uint64_t packed = 0, total = 0;
    for (auto &block : b.blocks()) {
        packed += block.compressed_size;
        total += block.uncompressed_size;
        auto key = std::string(compression::name(take(compression::unity_codec(block.flags))));
        auto &count = j["block_compression"][key];
        count = count.is_null() ? 1 : count.get<size_t>() + 1;
    }
    j["compressed_size"] = packed;
    j["uncompressed_size"] = total;
    for (auto &n : b.nodes)
        j["nodes"].push_back(
            {{"path", n.path}, {"offset", n.offset}, {"size", n.size}, {"flags", n.flags}});
    return j;
}
bool is_bundle(const ResourceFile &file) {
    auto sig = take(file.read_range(0, std::min<uint64_t>(16, file.size())));
    if (sig.empty())
        return false;
    std::string_view s(reinterpret_cast<const char *>(sig.data()), sig.size());
    return s.starts_with("UnityFS") || s.starts_with("UnityWeb") || s.starts_with("UnityRaw");
}
Batch process(const fs::path &path, bool inspect, std::shared_ptr<io::TieredFileReader> files,
              MemoryBudget budget, BufferPool &pool, const CancellationToken *cancel,
              size_t limit) {
    checkpoint(cancel);
    Batch result;
    auto source = path.string();
    if (inspect)
        result.report = {{"source_file", source}, {"serialized_files", Json::array()}};
    std::vector<size_t> route;
    size_t entries_left = 100000;
    auto visit = [&](auto &self, ResourceFile data, const std::string &internal, unsigned depth) -> void {
        checkpoint(cancel);
        if (is_bundle(data)) {
            require(depth < 4, "Archive nesting limit");
            auto bundle = take(BundleReader::open(data, budget));
            require(bundle.nodes.size() <= entries_left, "Too many nested entries",
                    ErrorCode::LimitExceeded);
            entries_left -= bundle.nodes.size();
            if (inspect) {
                if (!depth)
                    result.report["bundle"] = archive(bundle);
                else
                    result.report["nested_bundles"].push_back(archive(bundle));
            }
            for (size_t i = 0; i < bundle.nodes.size(); ++i) {
                auto &node = bundle.nodes[i];
                if (resource(node.path) || node.size < 16)
                    continue;
                if (!(node.flags & 4) &&
                    (node.path.ends_with(".json") || node.path.ends_with(".config") ||
                     node.path.ends_with(".dat") || path.extension() == ".typetreedata"))
                    continue;
                route.push_back(i);
                auto child = checked([&] { self(self, take(bundle.node(i)), node.path, depth + 1); });
                route.pop_back();
                if (!child) {
                    if (child.error().code == ErrorCode::Cancelled ||
                        child.error().code == ErrorCode::LimitExceeded)
                        throw child.error();
                    logging::warn("{} [{}]: {}", source, node.path, child.error().message);
                }
            }
        } else {
            auto file = std::make_shared<SerializedFile>(take(SerializedFile::parse(data, path)));
            if (inspect)
                result.report["serialized_files"].push_back(summary(*file, internal));
            else if (!file->objects.empty()) {
                result.routes.emplace(result.records.size(), route);
                index_file(result, file, source, internal, pool, cancel, limit);
            }
        }
    };
    visit(visit, take(ResourceFile::open(path, files)), {}, 0);
    return result;
}
class Pattern {
#ifdef _WIN32
    std::regex pattern;
#else
    regex_t pattern{};
#endif
    bool active;

  public:
    explicit Pattern(const std::string &s) : active(!s.empty()) {
        if (!active)
            return;
        require(s.size() <= 512 && s.find('\0') == s.npos, "Invalid regex length");
#ifdef _WIN32
        try {
            pattern = std::regex(s, std::regex::extended | std::regex::nosubs);
        } catch (const std::regex_error &) {
            throw Error{ErrorCode::InvalidArgument, "Invalid regular expression"};
        }
#else
        require(regcomp(&pattern, s.c_str(), REG_EXTENDED | REG_NOSUB) == 0, "Invalid regular expression",
                ErrorCode::InvalidArgument);
#endif
    }
    Pattern(const Pattern &) = delete;
    ~Pattern() {
#ifndef _WIN32
        if (active)
            regfree(&pattern);
#endif
    }
    bool matches(const std::string &s) const {
        if (!active)
            return true;
#ifdef _WIN32
        return std::regex_search(s, pattern);
#else
        return regexec(&pattern, s.c_str(), 0, nullptr, 0) == 0;
#endif
    }
};
template <class Callback>
void scan_directory(const fs::path &dir, Callback callback, const CancellationToken *cancel) {
    take(io::DirectoryScanner{}.scan(
        dir,
        [&](const io::DirEntry &entry) {
            if (!entry.is_regular)
                return;
            auto ext = entry.path.extension().string();
            if (resource(ext) || ext == ".md" || ext == ".manifest" ||
                (ext.starts_with(".split") && ext != ".split0"))
                return;
            callback(entry.path);
        },
        cancel));
}
} // namespace
size_t AssetDatabase::default_index_limit() noexcept {
    uint64_t total = core::detect_system_total_ram();
    if (!total)
        total = core::detect_system_available_ram();
    const auto limit = std::clamp(total / 2, uint64_t{2} << 30, uint64_t{16} << 30);
    return static_cast<size_t>(std::min<uint64_t>(limit, std::numeric_limits<size_t>::max()));
}
void AssetDatabase::clear() {
    {
        std::lock_guard lock(cache_mutex_);
        cache_.clear();
        cached_bytes_ = 0;
        records_.clear();
        routes_.clear();
        index_bytes_ = imported_ = 0;
    }
    {
        std::lock_guard lock(source_mutex_);
        last_file_.reset();
        last_first_ = 0;
    }
    {
        std::lock_guard lock(archives_->mutex);
        archives_->readers.clear();
        archives_->source.clear();
        archives_->route.clear();
    }
}
Result<std::vector<fs::path>> AssetDatabase::collect_files(const fs::path &dir,
                                                          const CancellationToken *cancel) {
    return checked([&] {
        std::vector<fs::path> files;
        scan_directory(dir, [&](const fs::path &path) { files.push_back(path); }, cancel);
        std::ranges::sort(files);
        checkpoint(cancel);
        return files;
    });
}
VoidResult AssetDatabase::load(const fs::path &path, const CancellationToken *cancel,
                               LoadProgress progress) {
    return scan(path, {}, cancel, progress);
}
VoidResult AssetDatabase::inspect(const fs::path &path, const Inspector &output,
                                  const CancellationToken *cancel) {
    return scan(path, output, cancel);
}
VoidResult AssetDatabase::scan(const fs::path &path, Inspector output, const CancellationToken *cancel,
                               const LoadProgress &progress) {
    return checked([&] {
        checkpoint(cancel);
        const bool directory = fs::is_directory(path);
        auto enumerate = [&](auto queue) {
            if (directory)
                scan_directory(path, queue, cancel);
            else
                queue(path);
        };
        process_files(directory, enumerate, output, cancel, nullptr, directory ? 0 : 1, progress);
    });
}
VoidResult AssetDatabase::load_files(std::span<const fs::path> files, const CancellationToken *cancel,
                                     size_t *consumed, LoadProgress progress) {
    if (consumed)
        *consumed = 0;
    return checked([&] {
        checkpoint(cancel);
        auto enumerate = [&](auto queue) {
            for (const auto &part : files)
                queue(part);
        };
        process_files(true, enumerate, {}, cancel, consumed, files.size(), progress);
    });
}
template <class Enumerate>
void AssetDatabase::process_files(bool directory_mode, Enumerate enumerate, const Inspector &output,
                                  const CancellationToken *cancel, size_t *consumed,
                                  size_t total_hint, const LoadProgress &progress) {
    const std::size_t hw = std::max<std::size_t>(1, std::thread::hardware_concurrency());
    const std::size_t worker_count = directory_mode ? std::clamp<std::size_t>(hw, 2, 12) : 1;
    const std::size_t queue_depth = directory_mode ? worker_count * 4 : 1;
    ThreadPool workers(worker_count, queue_depth);
    std::deque<std::pair<fs::path, std::future<Result<Batch>>>> pending;
    std::size_t done = 0;
    auto consume = [&] {
        auto [name, job] = std::move(pending.front());
        pending.pop_front();
        auto batch = job.get();
        checkpoint(cancel);
        if (!batch) {
            if (!directory_mode || batch.error().code == ErrorCode::Cancelled ||
                batch.error().code == ErrorCode::LimitExceeded)
                throw batch.error();
            logging::warn("{}: {}", name.string(), batch.error().message);
        } else if (output)
            output(batch->report);
        else {
            auto used = index_bytes_;
            charge(used, batch->bytes, index_limit_);
            if (const auto needed = records_.size() + batch->records.size(); needed > records_.capacity())
                records_.reserve(std::max(needed, records_.capacity() + records_.capacity() / 2 + 1024));
            for (auto &[first, route] : batch->routes)
                routes_.emplace(records_.size() + 1 + first, std::move(route));
            for (auto &record : batch->records) {
                record.asset_id = records_.size() + 1;
                records_.push_back(std::move(record));
            }
            index_bytes_ = used;
        }
        ++done;
        if (consumed)
            ++*consumed;
        if (progress)
            progress(done, total_hint, name.filename().string());
    };
    auto queue = [&](fs::path p) {
        checkpoint(cancel);
        pending.emplace_back(p, workers.submit([this, p, inspect = bool(output), cancel] {
            return checked([&] { return process(p, inspect, files_, budget_, pool_, cancel, index_limit_); });
        }));
        if (pending.size() >= queue_depth)
            consume();
    };
    enumerate(queue);
    while (!pending.empty())
        consume();
}
Result<std::vector<const AssetRecord *>> AssetDatabase::query(const AssetQuery &q,
                                                              const CancellationToken *cancel) const {
    return checked([&] {
        checkpoint(cancel);
        Pattern names(q.name_regex), containers(q.container_regex);
        std::optional<int32_t> numeric_type;
        if (!q.type.empty()) {
            int32_t id = 0;
            auto [end, error] =
                std::from_chars(q.type.data(), q.type.data() + q.type.size(), id);
            if (error == std::errc{} && end == q.type.data() + q.type.size())
                numeric_type = id;
        }
        std::vector<const AssetRecord *> page;
        auto skip = q.offset;
        for (auto &a : records_) {
            checkpoint(cancel);
            if (page.size() == q.limit)
                break;
            if (q.path_id && a.path_id != *q.path_id)
                continue;
            if (!q.type.empty() && q.type != a.class_name &&
                (!numeric_type || a.class_id != *numeric_type))
                continue;
            const AddressablesCatalog::Location *location = nullptr;
            auto address_location = [&]() -> const AddressablesCatalog::Location * {
                if (!catalog_)
                    return nullptr;
                if (!location)
                    location = address(a);
                return location;
            };
            if (!a.container.contains(q.container) &&
                !(address_location() && address_location()->address.contains(q.container)))
                continue;
            if (!names.matches(a.name) ||
                (!containers.matches(a.container) &&
                 !(address_location() && containers.matches(address_location()->address))))
                continue;
            if (skip) {
                --skip;
                continue;
            }
            page.push_back(&a);
        }
        return page;
    });
}
Result<std::shared_ptr<const SerializedFile>> AssetDatabase::source_file(uint64_t id) {
    return checked([&] {
        require(id > imported_ && id <= records_.size(), "Missing asset source", ErrorCode::NotFound);
        auto &a = records_[id - 1];
        auto route = std::prev(routes_.upper_bound(id));
        std::shared_ptr<const SerializedFile> file;
        {
            std::lock_guard lock(source_mutex_);
            file = last_first_ == route->first ? last_file_.lock() : nullptr;
        }
        if (!file) {
            auto data = resolve_source(id, nullptr);
            file = std::make_shared<SerializedFile>(take(SerializedFile::parse(data, a.source_file)));
            std::lock_guard lock(source_mutex_);
            last_first_ = route->first;
            last_file_ = file;
        }
        size_t index = id - route->first;
        require(index < file->objects.size(), "Stale object index");
        auto it = file->objects.data() + index;
        require(it->path_id == a.path_id && it->byte_start == a.file_offset &&
                    it->byte_size == a.serialized_size && it->class_id == a.class_id,
                "Stale asset index");
        return file;
    });
}
Result<AssetDatabase::Object> AssetDatabase::object(uint64_t id) {
    return checked([&]() -> Object {
        require(id && id <= records_.size(), "Unknown asset ID", ErrorCode::NotFound);
        require(id > imported_, "Saved indexes are metadata only", ErrorCode::NotSupported);
        {
            std::lock_guard lock(cache_mutex_);
            auto hit = std::ranges::find_if(cache_, [&](auto &item) { return item.first == id; });
            if (hit != cache_.end()) {
                cache_.splice(cache_.begin(), cache_, hit);
                return cache_.front().second;
            }
        }
        auto &a = records_[id - 1];
        auto file = take(source_file(id));
        size_t index = id - std::prev(routes_.upper_bound(id))->first;
        auto size = a.serialized_size + uint64_t(file->header.metadata_size);
        auto reader = take(ObjectReader::open(file, index, pool_));
        auto object = std::make_shared<CoreObject>(take(parse_object(reader)));
        {
            std::lock_guard lock(cache_mutex_);
            auto hit = std::ranges::find_if(cache_, [&](auto &item) { return item.first == id; });
            if (hit != cache_.end()) {
                cache_.splice(cache_.begin(), cache_, hit);
                return cache_.front().second;
            }
            while (!cache_.empty() &&
                   (cache_.size() >= 8 || cached_bytes_ + size > (64u << 20))) {
                auto &old = cache_.back().second->reader;
                cached_bytes_ -= old.raw().size() + old.file().header.metadata_size;
                cache_.pop_back();
            }
            if (size <= (64u << 20)) {
                cache_.emplace_front(id, object);
                cached_bytes_ += size;
            }
        }
        return object;
    });
}
VoidResult AssetDatabase::attach_addressables_catalog(const fs::path &path) {
    return checked([&] {
        catalog_ = std::make_shared<AddressablesCatalog>(take(AddressablesCatalog::load(path)));
    });
}
const AddressablesCatalog::Location *AssetDatabase::address(const AssetRecord &a) const {
    if (!catalog_)
        return nullptr;
    if (auto match = catalog_->find(a.container, a.source_file))
        return match;
    return catalog_->find(a.class_id == 142 ? a.source_file : a.name, a.source_file);
}
ResourceFile AssetDatabase::resolve_source(uint64_t id, const StreamingInfo *stream) const {
    const auto &source = records_[id - 1].source_file;
    const auto &route = std::prev(routes_.upper_bound(id))->second;
    auto leaf = [](std::string_view name) { return name.substr(name.find_last_of("/\\") + 1); };
    std::vector<std::string> candidates;
    if (stream) {
        auto name = leaf(stream->path);
        require(!name.empty() && name != "." && !name.contains("..") && !name.contains(':') &&
                    !stream->path.contains(char(0)),
                "Invalid resource name");
        if (!resource(name)) {
            auto class_id = records_[id - 1].class_id;
            bool media = class_id == 83 || class_id == 329;
            candidates.emplace_back(std::string(name) + (media ? ".resource" : ".resS"));
            candidates.emplace_back(std::string(name) + (media ? ".resS" : ".resource"));
        }
        candidates.emplace_back(name);
    }
    // Sibling nodes share the same block cache. Keep only the current archive chain.
    ResourceFile data;
    if (!route.empty()) {
        auto &cache = *archives_;
        std::lock_guard lock(cache.mutex);
        if (cache.source != source) {
            cache.readers.clear();
            cache.source = source;
        }
        for (size_t depth = 0; depth < route.size(); ++depth) {
            if (depth && cache.route[depth - 1] != route[depth - 1])
                cache.readers.resize(depth);
            if (depth == cache.readers.size()) {
                if (!depth)
                    data = take(ResourceFile::open(source, files_));
                auto cap = std::min<size_t>(64u << 20, budget_.max_bytes() / 4);
                auto reader = take(BundleReader::open(data, budget_, cap, cache.stats));
                cache.readers.push_back(std::make_shared<BundleReader>(std::move(reader)));
            }
            cache.route.resize(cache.readers.size());
            cache.route[depth] = route[depth];
            auto &bundle = *cache.readers[depth];
            data = take(bundle.node(route[depth]));
        }
        for (const auto &name : candidates) {
            for (size_t depth = 0; depth < route.size(); ++depth) {
                const auto &bundle = *cache.readers[depth];
                for (size_t i = 0; i < bundle.nodes.size(); ++i)
                    if (leaf(bundle.nodes[i].path) == name)
                        return take(stream->resolve(take(bundle.node(i))));
            }
        }
    }
    if (!stream)
        return route.empty() ? take(ResourceFile::open(source, files_)) : data;
    // Never follow directory components supplied by an asset.
    for (const auto &name : candidates) {
        auto sibling = name == ".resS" ? fs::path(source + ".resS")
                                       : fs::path(source).parent_path() / name;
        std::error_code ec;
        if (fs::is_regular_file(fs::symlink_status(sibling, ec)))
            return take(stream->resolve(take(ResourceFile::open(sibling, files_))));
    }
    throw Error{ErrorCode::NotFound, "Resource not found"};
}
Result<ResourceFile> AssetDatabase::stream(uint64_t id, const StreamingInfo &stream) const {
    return checked([&] {
        require(id > imported_ && id <= records_.size(), "Missing asset source", ErrorCode::NotFound);
        return resolve_source(id, &stream);
    });
}
VoidResult AssetDatabase::save_index(const fs::path &path) const {
    return checked([&] {
        std::ofstream out(path, std::ios::binary);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out << "[";
        for (auto &a : records_)
            out << (a.asset_id == 1 ? "" : ",") << "\n"
                << Json(a).dump(-1, ' ', false, Json::error_handler_t::replace);
        out << "\n]\n";
        out.close();
    });
}
VoidResult AssetDatabase::load_index(const fs::path &path) {
    return checked([&] {
        auto bytes = take(files_->read_all(
            path, index_limit_ ? index_limit_ : std::numeric_limits<size_t>::max()));
        std::vector<AssetRecord> records;
        size_t used = 0, elements = 0;
        auto root = Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json &value) {
            require(depth <= 3, "Invalid index depth");
            if (event == Json::parse_event_t::array_start)
                require(depth == 0 || depth == 2, "Invalid index array");
            if (event == Json::parse_event_t::object_start) {
                require(depth == 1, "Invalid record");
                elements = 0;
            }
            if (event == Json::parse_event_t::value) {
                require(++elements <= 4000020, "Too many record fields");
                require(value.is_string() || value.is_number_integer(), "Invalid index value");
                if (depth == 3)
                    require(value.is_number_integer(), "Invalid dependency");
                if (value.is_number_unsigned() && depth == 3)
                    require(value.get<uint64_t>() <= INT64_MAX, "Invalid dependency ID");
            }
            if (event == Json::parse_event_t::object_end && depth == 1) {
                auto integer = [&]<class T>(const char *key) {
                    auto &v = value.at(key);
                    require(v.is_number_integer() &&
                                (v.is_number_unsigned() ? std::in_range<T>(v.get<uint64_t>())
                                                        : std::in_range<T>(v.get<int64_t>())),
                            "Index number out of range");
                };
                integer.operator()<uint64_t>("asset_id");
                integer.operator()<int64_t>("path_id");
                integer.operator()<int32_t>("class_id");
                integer.operator()<uint64_t>("file_offset");
                integer.operator()<uint32_t>("serialized_size");
                auto a = value.get<AssetRecord>();
                range(a.file_offset, a.serialized_size, UINT64_MAX);
                require(a.asset_id == records.size() + 1, "Invalid asset ID");
                charge(used, sizeof(AssetRecord) + a.class_name.size() + a.name.size() +
                                 a.container.size() + a.source_file.size() + a.internal_file.size() +
                                 a.unity_version.size() + a.dependencies.size() * sizeof(int64_t),
                       index_limit_);
                records.push_back(std::move(a));
                return false;
            }
            require(depth != 1 || event != Json::parse_event_t::value, "Invalid index entry");
            return true;
        });
        require(root.is_array() && root.empty(), "Invalid index");
        clear();
        records_ = std::move(records);
        index_bytes_ = used;
        imported_ = records_.size();
    });
}
} // namespace assetstudio::unity
