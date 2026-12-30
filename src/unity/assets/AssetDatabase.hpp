#pragma once
#include "unity/objects/CoreObjects.hpp"
#include "core/ThreadPool.hpp"
#include <list>
#include <mutex>
#include <span>
#include "unity/addressables/AddressablesCatalog.hpp"

namespace assetstudio::unity {
struct AssetRecord {
    uint64_t asset_id = 0;
    int64_t path_id = 0;
    int32_t class_id = 0;
    std::string class_name, name, container, source_file, internal_file;
    uint64_t file_offset = 0;
    uint32_t serialized_size = 0;
    std::string unity_version;
    std::vector<int64_t> dependencies;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(AssetRecord, asset_id, path_id, class_id, class_name, name, container,
                                   source_file, internal_file, file_offset, serialized_size,
                                   unity_version, dependencies)
struct AssetQuery {
    std::string type, name_regex, container, container_regex;
    std::optional<int64_t> path_id;
    size_t limit = SIZE_MAX, offset = 0;
};
class AssetDatabase {
    using Object = std::shared_ptr<const CoreObject>;
    std::shared_ptr<const AddressablesCatalog> catalog_;
    struct Archives {
        std::mutex mutex;
        std::string source;
        std::vector<size_t> route;
        std::vector<std::shared_ptr<const BundleReader>> readers;
        std::shared_ptr<BlockCacheStats> stats = std::make_shared<BlockCacheStats>();
    };
    std::shared_ptr<Archives> archives_ = std::make_shared<Archives>();
    ResourceFile resolve_source(uint64_t id, const StreamingInfo *stream) const;
    mutable std::mutex source_mutex_;
    mutable std::mutex cache_mutex_;
    std::vector<AssetRecord> records_;
    // First asset ID of each serialized file -> directory indices from outermost archive.
    std::map<uint64_t, std::vector<size_t>> routes_;
    std::weak_ptr<const SerializedFile> last_file_;
    uint64_t last_first_ = 0;
    std::shared_ptr<io::TieredFileReader> files_ = std::make_shared<io::TieredFileReader>(65536, 64);
    core::MemoryBudget budget_;
    core::BufferPool pool_;
    std::list<std::pair<uint64_t, Object>> cache_;
    size_t cached_bytes_ = 0, index_bytes_ = 0, imported_ = 0;

    std::size_t index_limit_ = default_index_limit();

  public:
    static std::size_t default_index_limit() noexcept;
    using LoadProgress = std::function<void(std::size_t completed, std::size_t total, std::string_view current)>;
    explicit AssetDatabase(core::MemoryBudget budget = core::MemoryBudget::global(),
                           std::size_t index_limit = default_index_limit())
        : budget_(budget), pool_(budget, 16), index_limit_(index_limit) {}
    void set_index_limit(std::size_t bytes) noexcept { index_limit_ = bytes; } // Zero is unlimited.
    std::size_t index_limit() const noexcept { return index_limit_; }
    std::size_t index_bytes() const noexcept { return index_bytes_; }
    void clear();
    static core::Result<std::vector<std::filesystem::path>>
    collect_files(const std::filesystem::path &dir, const core::CancellationToken *cancel = nullptr);
    // On failure, consumed counts the committed prefix, including warning skips.
    core::VoidResult load_files(std::span<const std::filesystem::path> files,
                                const core::CancellationToken *cancel = nullptr,
                                std::size_t *consumed = nullptr,
                                LoadProgress progress = {});
    core::VoidResult load(const std::filesystem::path &, const core::CancellationToken *cancel = nullptr,
                          LoadProgress progress = {});
    // Only parse headers and metadata. Emit each report before opening more files.
    using Inspector = std::function<void(const nlohmann::json &)>;
    core::VoidResult inspect(const std::filesystem::path &, const Inspector &,
                             const core::CancellationToken *cancel = nullptr);
    const BlockCacheStats &cache_stats() const { return *archives_->stats; }
    core::VoidResult attach_addressables_catalog(const std::filesystem::path &);
    void attach_addressables_catalog(std::shared_ptr<const AddressablesCatalog> catalog) {
        catalog_ = std::move(catalog);
    }
    std::shared_ptr<const AddressablesCatalog> catalog() const { return catalog_; }
    const AddressablesCatalog::Location *address(const AssetRecord &) const;
    const auto &records() const { return records_; }
    core::Result<std::vector<const AssetRecord *>>
    query(const AssetQuery &query = {}, const core::CancellationToken *cancel = nullptr) const;
    core::Result<std::shared_ptr<const SerializedFile>> source_file(uint64_t asset_id);
    core::Result<Object> object(uint64_t asset_id);
    core::Result<ResourceFile> stream(uint64_t asset_id, const StreamingInfo &) const;
    core::VoidResult save_index(const std::filesystem::path &) const;
    core::VoidResult load_index(const std::filesystem::path &);

  private:
    template <class Enumerate>
    void process_files(bool directory_mode, Enumerate enumerate, const Inspector &output,
                       const core::CancellationToken *cancel, std::size_t *consumed,
                       std::size_t total_hint = 0, const LoadProgress &progress = {});
    core::VoidResult scan(const std::filesystem::path &, Inspector, const core::CancellationToken *,
                          const LoadProgress &progress = {});
};
} // namespace assetstudio::unity
