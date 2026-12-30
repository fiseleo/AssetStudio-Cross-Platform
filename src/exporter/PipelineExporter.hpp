#pragma once
#include "ExportOptions.hpp"
#include "texture/TextureTypes.hpp"
#include <unordered_set>
#include "unity/assets/AssetDatabase.hpp"
namespace assetstudio::exporter {
struct ExportReport {
    uint64_t exported = 0, skipped = 0, failed = 0, bytes_read = 0, bytes_written = 0,
             pass_through_count = 0, block_cache_hits = 0, block_cache_misses = 0;
    double elapsed_ms = 0;
    size_t peak_budget_bytes = 0;
    std::vector<std::string> errors;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    ExportReport, exported, skipped, failed, bytes_read, bytes_written, pass_through_count,
    block_cache_hits, block_cache_misses, elapsed_ms, peak_budget_bytes, errors)
struct ExportControl {
    const std::unordered_set<uint64_t> *selection = nullptr;
    const core::CancellationToken *cancel = nullptr;
    core::ProgressCallback progress;
};
struct ChunkedExportOptions {
    size_t max_files_per_chunk = 256;
    size_t max_index_bytes_per_chunk = 128u << 20;
    size_t index_limit_bytes = unity::AssetDatabase::default_index_limit();
    std::filesystem::path catalog_path;
};
class PipelineExporter {
  public:
    static core::Result<ExportReport> run(unity::AssetDatabase &, const ExportOptions &,
                                           const ExportControl & = {});
    static core::Result<ExportReport>
    export_directory(const std::filesystem::path &dir, const ExportOptions &opts,
                     const ChunkedExportOptions &chunk_opts = {}, const ExportControl &control = {});
    static core::Result<texture::DecodedImage> preview(unity::AssetDatabase &, const unity::AssetRecord &);
};
} // namespace assetstudio::exporter
