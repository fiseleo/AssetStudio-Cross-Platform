#include "exporter/PipelineExporter.hpp"
#include "io/DirectoryScanner.hpp"
#include "core/OsPriority.hpp"
#include <random>
#include <fstream>
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "unity/assets/AssetDatabase.hpp"
#include <charconv>
#include <iostream>
#include <optional>

namespace {
using namespace assetstudio;
using namespace unity;
using Json = nlohmann::json;
constexpr auto usage = R"(AssetStudio Native
  assetstudio --help | --version
  assetstudio export <path> --output <dir> [--type T] [--format F] [--filter regex]
                     [--container C] [--path-id id] [--skip-existing] [--safe-sync]
                     [--catalog <catalog.json>]
  assetstudio benchmark <path> [--output <dir>]
  Export and benchmark options
      [--export-preset fast|balanced|small] [--threads N] [--io-threads N]
      [--memory-limit SIZE] [--index-limit SIZE] [--low-priority] [--json]
  assetstudio inspect <path> [--json]
  assetstudio list <path> [--type <class name or ID>] [--filter <name regex>]
                   [--container <substring>] [--container-regex <regex>]
                   [--path-id <id>] [--limit N] [--offset N] [--json]
                   [--catalog <catalog.json>] [--index-limit SIZE]
  Use --index-limit 0 for an unlimited index.
)";
template <class T> T number(std::string_view s) {
    T value{};
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (error != std::errc{} || end != s.data() + s.size())
        throw std::invalid_argument("Invalid numeric argument");
    return value;
}
std::string encode(const Json &j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}
std::string clean(std::string text) {
    for (char &c : text)
        if (static_cast<unsigned char>(c) < 32 || c == 127)
            c = ' ';
    return text;
}
void print_report(const Json &j) {
    std::cout << clean(j.at("source_file")) << "\n";
    auto archive = [](const Json &b) {
        std::cout << "  " << b["signature"] << " v" << b["version"] << " Unity " << b["unity_revision"]
                  << " size " << b["size"] << " flags 0x" << std::hex << b["flags"].get<uint32_t>()
                  << std::dec << " compression " << b["compression"] << "\n";
        std::cout << "  " << b["block_count"] << " blocks, " << b["compressed_size"] << " -> "
                  << b["uncompressed_size"] << " bytes";
        if (b.contains("block_compression"))
            std::cout << " " << b["block_compression"];
        std::cout << "\n";
        for (auto &n : b["nodes"])
            std::cout << "    " << n["path"] << " offset " << n["offset"] << " size " << n["size"]
                      << " flags " << n["flags"] << "\n";
    };
    if (j.contains("bundle"))
        archive(j["bundle"]);
    if (j.contains("nested_bundles"))
        for (auto &b : j["nested_bundles"])
            archive(b);
    for (auto &f : j.at("serialized_files"))
        std::cout << "  SerializedFile " << f["internal_file"] << " v" << f["version"] << " Unity "
                  << f["unity_version"] << " " << f["endian"] << " endian, " << f["types"] << " types, "
                  << f["objects"] << " objects, " << f["externals"] << " externals, TypeTree "
                  << f["enable_type_tree"] << "\n";
}
int error(const core::Error &e) {
    std::cerr << "assetstudio: " << clean(e.message) << " " << clean(e.context) << "\n";
    return 1;
}
size_t memory_size(std::string_view value) {
    if (value.ends_with('B') || value.ends_with('b'))
        value.remove_suffix(1);
    bool binary_suffix = value.ends_with('i') || value.ends_with('I');
    if (binary_suffix)
        value.remove_suffix(1);
    unsigned shift = 0;
    if (!value.empty()) {
        switch (value.back()) {
        case 'k':
        case 'K':
            shift = 10;
            break;
        case 'm':
        case 'M':
            shift = 20;
            break;
        case 'g':
        case 'G':
            shift = 30;
            break;
        }
    }
    if (binary_suffix && !shift)
        throw std::invalid_argument("Invalid size suffix");
    if (shift)
        value.remove_suffix(1);
    auto n = number<size_t>(value);
    if (!n || n > (SIZE_MAX >> shift))
        throw std::invalid_argument("Invalid memory limit");
    return n << shift;
}
size_t index_limit_size(std::string_view value) {
    return value == "0" ? 0 : memory_size(value);
}
using Clock = std::chrono::steady_clock;
double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
Json io_stats() {
    Json result = Json::object();
#ifdef __linux__
    std::ifstream in("/proc/self/io");
    std::string key;
    uint64_t value;
    while (in >> key >> value)
        if (key == "read_bytes:" || key == "write_bytes:")
            result[key.substr(0, key.size() - 1)] = value;
#endif
    return result;
}
struct TempOutput {
    std::filesystem::path path;
    ~TempOutput() {
        std::error_code ec;
        if (!path.empty())
            std::filesystem::remove_all(path, ec);
    }
};
int export_command(const std::filesystem::path &path, exporter::ExportOptions opts,
                   const AssetQuery &query, bool benchmark, bool json,
                   const std::filesystem::path &catalog, std::optional<size_t> index_limit) {
    namespace fs = std::filesystem;
    if (opts.low_priority)
        core::set_process_low_priority();
    opts.type_filter = query.type;
    opts.name_filter = query.name_regex;
    opts.container_filter = query.container;
    opts.path_id_filter = query.path_id;
    if (!benchmark && opts.output_dir.empty())
        throw std::invalid_argument("Missing --output");
    TempOutput temporary;
    auto before = io_stats();
    auto start = Clock::now();
    Json metrics;
    if (benchmark) {
        size_t files = 0;
        if (fs::is_directory(path)) {
            auto scan = io::DirectoryScanner{}.scan(path, [&](const io::DirEntry &e) {
                if (!e.is_dir && !e.is_symlink)
                    ++files;
            });
            if (!scan)
                return error(scan.error());
        } else if (fs::is_regular_file(path))
            ++files;
        metrics["scan_ms"] = elapsed(start);
        metrics["files"] = files;
    }
    const auto limit = index_limit.value_or(AssetDatabase::default_index_limit());
    core::Result<exporter::ExportReport> report;
    if (!benchmark && fs::is_directory(path)) {
        exporter::ChunkedExportOptions chunk_opts;
        chunk_opts.index_limit_bytes = limit;
        chunk_opts.catalog_path = catalog;
        report = exporter::PipelineExporter::export_directory(path, opts, chunk_opts);
    } else {
        auto load = Clock::now();
        AssetDatabase db(core::MemoryBudget(opts.memory_limit_bytes), limit);
        auto loaded = db.load(path);
        if (!loaded)
            return error(loaded.error());
        if (!catalog.empty()) {
            auto attached = db.attach_addressables_catalog(catalog);
            if (!attached)
                return error(attached.error());
        }
        metrics["load_ms"] = elapsed(load);
        if (benchmark) {
            auto list = Clock::now();
            auto page = db.query(query);
            if (!page)
                return error(page.error());
            metrics["list_ms"] = elapsed(list);
            metrics["assets"] = page->size();
            if (opts.output_dir.empty()) {
                auto dir = fs::temp_directory_path() /
                           ("assetstudio-benchmark-" + std::to_string(std::random_device{}()));
                if (!fs::create_directory(dir))
                    throw std::runtime_error("Cannot create benchmark directory");
                temporary.path = dir;
                opts.output_dir = dir;
            }
        }
        report = exporter::PipelineExporter::run(db, opts);
    }
    if (!report)
        return error(report.error());
    Json output = *report;
    if (benchmark) {
        metrics["export_ms"] = report->elapsed_ms;
        metrics["total_ms"] = elapsed(start);
        metrics["files_per_sec"] =
            report->elapsed_ms ? double(report->exported) * 1000 / report->elapsed_ms : 0;
#ifndef _WIN32
        struct rusage usage_data{};
        if (!getrusage(RUSAGE_SELF, &usage_data)) {
            uint64_t rss = uint64_t(usage_data.ru_maxrss);
#ifndef __APPLE__
            rss *= 1024;
#endif
            metrics["peak_rss_bytes"] = rss;
        }
#endif
        auto after = io_stats();
        for (auto &[key, val] : before.items())
            if (after.contains(key))
                metrics["io_" + key] = after[key].get<uint64_t>() - val.get<uint64_t>();
        output.update(metrics);
    }
    if (json)
        std::cout << encode(output) << '\n';
    else {
        std::cout << report->exported << " exported, " << report->skipped << " skipped, "
                  << report->failed << " failed, " << report->bytes_written << " bytes in "
                  << report->elapsed_ms << " ms\n";
        if (benchmark)
            for (auto &[key, value] : metrics.items())
                std::cout << key << "\t" << value << '\n';
        for (auto &message : report->errors)
            std::cerr << clean(message) << '\n';
    }
    return report->failed || !std::cout ? 1 : 0;
}
} // namespace
int main(int argc, char **argv) try {
    std::string_view command = argc > 1 ? argv[1] : "--help";
    if (command == "--help" || command == "-h") {
        std::cout << usage;
        return 0;
    }
    if (command == "--version") {
        std::cout << "AssetStudio Native " ASSETSTUDIO_VERSION "\n";
        return 0;
    }
    bool exporting = command == "export" || command == "benchmark";
    exporter::ExportOptions opts;
    if (argc < 3 || (!exporting && command != "list" && command != "inspect")) {
        std::cerr << usage;
        return 2;
    }
    std::filesystem::path path = argv[2];
    std::filesystem::path catalog_path;
    std::optional<size_t> index_limit;
    bool json = false;
    AssetQuery query;
    for (int i = 3; i < argc; ++i) {
        std::string_view option = argv[i];
        if (option == "--json") {
            json = true;
            continue;
        }
        if (exporting && option == "--skip-existing") {
            opts.skip_existing = true;
            continue;
        }
        if (exporting && option == "--safe-sync") {
            opts.safe_sync = true;
            continue;
        }
        if (exporting && option == "--low-priority") {
            opts.low_priority = true;
            continue;
        }
        if ((!exporting && command != "list") || ++i == argc)
            throw std::invalid_argument("Unknown or incomplete option " + std::string(option));
        std::string_view value = argv[i];
        if (exporting && option == "--output")
            opts.output_dir = value;
        else if (exporting && option == "--format")
            opts.format = value;
        else if (option == "--index-limit")
            index_limit = index_limit_size(value);
        else if (exporting && option == "--memory-limit")
            opts.memory_limit_bytes = memory_size(value);
        else if (exporting && (option == "--threads" || option == "--io-threads")) {
            auto n = number<size_t>(value);
            if (!n || n > 256)
                throw std::invalid_argument("Invalid thread count");
            (option == "--threads" ? opts.threads : opts.io_threads) = n;
        } else if (exporting && option == "--export-preset") {
            using enum exporter::ExportPreset;
            if (value == "fast")
                opts.preset = Fast;
            else if (value == "balanced")
                opts.preset = Balanced;
            else if (value == "small")
                opts.preset = Small;
            else
                throw std::invalid_argument("Unknown export preset");
        } else if (option == "--type")
            query.type = value;
        else if (option == "--filter")
            query.name_regex = value;
        else if (option == "--container")
            query.container = value;
        else if (!exporting && option == "--container-regex")
            query.container_regex = value;
        else if (option == "--path-id")
            query.path_id = number<int64_t>(value);
        else if (option == "--catalog")
            catalog_path = value;
        else if (!exporting && option == "--offset")
            query.offset = number<size_t>(value);
        else if (!exporting && option == "--limit")
            query.limit = number<size_t>(value);
        else
            throw std::invalid_argument("Unknown option " + std::string(option));
    }
    if (exporting)
        return export_command(path, opts, query, command == "benchmark", json, catalog_path, index_limit);
    AssetDatabase database;
    bool first = true;
    auto emit = [&](const Json &j) {
        if (!first)
            std::cout << ",\n";
        std::cout << encode(j);
        first = false;
    };
    if (command == "inspect") {
        bool array = json && std::filesystem::is_directory(path);
        if (array)
            std::cout << "[";
        auto result = database.inspect(path, [&](const Json &j) {
            if (json)
                emit(j);
            else
                print_report(j);
        });
        if (array)
            std::cout << "]";
        if (json)
            std::cout << "\n";
        if (!result)
            return error(result.error());
    } else {
        if (index_limit)
            database.set_index_limit(*index_limit);
        auto result = database.load(path);
        if (!result)
            return error(result.error());
        if (!catalog_path.empty()) {
            auto attached = database.attach_addressables_catalog(catalog_path);
            if (!attached)
                return error(attached.error());
        }
        auto page = database.query(query);
        if (!page)
            return error(page.error());
        const bool show_address = !catalog_path.empty();
        if (json)
            std::cout << "[";
        else
            std::cout << "ID\tPath ID\tType\tName\tContainer\tBytes\tSource\tInternal file"
                      << (show_address ? "\tAddress" : "") << "\n";
        for (auto *row : *page) {
            const auto *location = show_address ? database.address(*row) : nullptr;
            if (json) {
                if (show_address) {
                    Json value = *row;
                    value["address"] = location ? location->address : "";
                    emit(value);
                } else {
                    emit(*row);
                }
            }
            else
                std::cout << row->asset_id << '\t' << row->path_id << '\t' << row->class_name << '\t'
                          << clean(row->name) << '\t' << clean(row->container) << '\t'
                          << row->serialized_size << '\t' << clean(row->source_file) << '\t'
                          << clean(row->internal_file)
                          << (show_address
                                  ? "\t" + clean(location ? location->address : std::string())
                                  : std::string())
                          << "\n";
        }
        if (json)
            std::cout << "]\n";
    }
    return std::cout ? 0 : 1;
} catch (const std::exception &e) {
    std::cerr << "assetstudio: " << clean(e.what()) << "\n";
    return 2;
}
