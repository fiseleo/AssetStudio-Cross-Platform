#include "unity/assets/AssetDatabase.hpp"
#include <charconv>
#include <iostream>

namespace {
using namespace assetstudio;
using namespace unity;
using Json = nlohmann::json;
constexpr auto usage = R"(AssetStudio Native
  assetstudio --help | --version
  assetstudio inspect <path> [--json]
  assetstudio list <path> [--type <class name or ID>] [--filter <name regex>]
                   [--container <substring>] [--container-regex <regex>]
                   [--path-id <id>] [--limit N] [--offset N] [--json]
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
    if (argc < 3 || (command != "list" && command != "inspect")) {
        std::cerr << usage;
        return 2;
    }
    std::filesystem::path path = argv[2];
    bool json = false;
    AssetQuery query;
    for (int i = 3; i < argc; ++i) {
        std::string_view option = argv[i];
        if (option == "--json") {
            json = true;
            continue;
        }
        if (command != "list" || ++i == argc)
            throw std::invalid_argument("Unknown or incomplete option " + std::string(option));
        std::string_view value = argv[i];
        if (option == "--type")
            query.type = value;
        else if (option == "--filter")
            query.name_regex = value;
        else if (option == "--container")
            query.container = value;
        else if (option == "--container-regex")
            query.container_regex = value;
        else if (option == "--path-id")
            query.path_id = number<int64_t>(value);
        else if (option == "--offset")
            query.offset = number<size_t>(value);
        else if (option == "--limit")
            query.limit = number<size_t>(value);
        else
            throw std::invalid_argument("Unknown option " + std::string(option));
    }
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
        auto result = database.load(path);
        if (!result)
            return error(result.error());
        auto page = database.query(query);
        if (!page)
            return error(page.error());
        if (json)
            std::cout << "[";
        else
            std::cout << "ID\tPath ID\tType\tName\tContainer\tBytes\tSource\tInternal file\n";
        for (auto *row : *page) {
            if (json)
                emit(*row);
            else
                std::cout << row->asset_id << '\t' << row->path_id << '\t' << row->class_name << '\t'
                          << clean(row->name) << '\t' << clean(row->container) << '\t'
                          << row->serialized_size << '\t' << clean(row->source_file) << '\t'
                          << clean(row->internal_file) << "\n";
        }
        if (json)
            std::cout << "]\n";
    }
    return std::cout ? 0 : 1;
} catch (const std::exception &e) {
    std::cerr << "assetstudio: " << clean(e.what()) << "\n";
    return 2;
}
