#pragma once
#include <optional>
#include "unity/bundles/BundleReader.hpp"
namespace assetstudio::exporter::detail {
struct Output {
    std::vector<uint8_t> bytes;
    std::optional<unity::ResourceFile> raw;
    uint64_t size() const { return bytes.size() + (raw ? raw->size() : 0); }
};
// Atomically publish a sibling temporary file. False means an existing file
// won the race.
core::Result<bool> write_output(const std::filesystem::path &, const Output &, bool skip_existing,
                                bool safe_sync);
} // namespace assetstudio::exporter::detail
