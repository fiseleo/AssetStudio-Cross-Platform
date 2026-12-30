#include "SerializedFile.hpp"
#include "unity/Parse.hpp"
#include <set>
#include "core/Logging.hpp"
namespace assetstudio::unity {
using namespace detail;
namespace {
struct Metadata {
    SerializedFile &file;
    Cursor r;
    uint32_t format;
    size_t tree_budget = 128 << 20;
    const std::filesystem::path &origin;
    bool searched = false;
    std::map<std::string, ResourceFile> extracted;
    TypeTree blob(Bytes bytes) {
        // The parent cursor has already consumed the entire declared record.
        io::BinaryReader input(bytes, file.header.endian);
        auto tree = take(TypeTree::parse(input, format, tree_budget));
        if (input.remaining())
            logging::warn("Skipping {} trailing TypeTree bytes", input.remaining());
        return tree;
    }
    TypeTree load_extracted(const Hash128 &hash) {
        namespace fs = std::filesystem;
        if (!searched && !origin.empty()) {
            searched = true;
            auto adjacent = origin;
            adjacent += ".typetreedata";
            for (const auto &path : {adjacent, origin.parent_path() / "AssetBundle.typetreedata"}) {
                std::error_code ec;
                if (!fs::is_regular_file(fs::symlink_status(path, ec)))
                    continue;
                auto archive = BundleReader::open(path);
                if (!archive) {
                    logging::warn("Invalid TypeTree archive {}", path.string());
                    continue;
                }
                for (size_t i = 0; i < archive->nodes.size(); ++i) {
                    auto &node = archive->nodes[i];
                    if (node.path.size() == 32 && node.size <= (16u << 20))
                        extracted.try_emplace(node.path, take(archive->node(i)));
                }
            }
        }
        std::string lower, upper;
        for (auto byte : hash) {
            auto id = std::to_integer<unsigned>(byte);
            for (auto digit : {id >> 4, id & 15}) {
                lower += "0123456789abcdef"[digit];
                upper += "0123456789ABCDEF"[digit];
            }
        }
        auto read = [&](const ResourceFile &data) {
            require(data.size() <= (16u << 20) && data.size() <= tree_budget,
                    "Extracted TypeTree limit", ErrorCode::LimitExceeded);
            tree_budget -= data.size();
            return blob(take(data.read_range(0, data.size())));
        };
        for (const auto &key : {lower, upper})
            if (auto it = extracted.find(key); it != extracted.end())
                return read(it->second);
        if (!origin.empty()) {
            for (const auto &key : {lower, upper}) {
                auto path = origin.parent_path() / key;
                std::error_code ec;
                if (fs::is_regular_file(fs::symlink_status(path, ec)))
                    return read(take(ResourceFile::open(path)));
            }
        }
        logging::warn("Missing extracted TypeTree {} for {}", lower, origin.string());
        return {};
    }
    TypeTree read_tree(const Hash128 &hash) {
        auto size = r.u32();
        return size ? blob(r.bytes(size)) : load_extracted(hash);
    }
    void types(bool reference) {
        auto &output = reference ? file.ref_types : file.types;
        for (auto n = r.count(4, 65536); n; --n) {
            auto &t = output.emplace_back();
            t.class_id = r.i32();
            if (format >= 16)
                t.is_stripped = r.boolean();
            if (format >= 17)
                t.script_type_index = r.get<int16_t>();
            if (format >= 13) {
                if ((reference && t.script_type_index >= 0) ||
                    (format < 16 ? t.class_id < 0 : t.class_id == 114))
                    t.script_id = r.hash();
                t.old_type_hash = r.hash();
            }
            if (!file.enable_type_tree)
                continue;
            if (format >= 23) {
                t.type_tree_hash = r.hash();
                t.tree = read_tree(t.type_tree_hash);
            } else
                t.tree = take(TypeTree::parse(r.r, format, tree_budget));
            if (format >= 21) {
                if (reference) {
                    t.class_name = r.str();
                    t.name_space = r.str();
                    t.assembly = r.str();
                } else
                    t.type_dependencies = take(r.r.read_array<int32_t>(r.u32()));
            }
        }
    }
    void parse() {
        file.unity_version = format >= 7 ? r.str(256) : "2.5.0f5";
        file.version = UnityVersion::parse(file.unity_version).value_or(UnityVersion{});
        if (!file.unity_version.empty() && !file.version.major && !file.version.minor &&
            !file.version.build)
            logging::warn("Invalid Unity version '{}'", file.unity_version);
        if (format >= 8)
            file.target_platform = r.i32();
        if (format >= 13)
            file.enable_type_tree = r.boolean();
        types(false);
        bool big = format >= 7 && format < 14 && r.i32() != 0;
        std::map<int32_t, size_t> classes;
        if (format < 16)
            for (size_t i = 0; i < file.types.size(); ++i)
                classes.try_emplace(file.types[i].class_id, i);
        auto &h = file.header;
        auto end = format >= 9 ? h.file_size : h.file_size - h.metadata_size;
        std::set<int64_t> paths;
        for (auto count = r.count(16); count; --count) {
            auto &obj = file.objects.emplace_back();
            if (format >= 14)
                r.align();
            obj.path_id = big || format >= 14 ? r.get<int64_t>() : r.i32();
            require(paths.insert(obj.path_id).second, "Duplicate path ID");
            uint64_t offset = format >= 22 ? r.get<uint64_t>() : r.u32();
            obj.byte_size = r.u32();
            range(offset, obj.byte_size, end - h.data_offset);
            obj.byte_start = h.data_offset + offset;
            require(obj.byte_start >= 16, "Object overlaps file header");
            obj.type_id = r.i32();
            if (format < 16) {
                obj.class_id = r.get<uint16_t>();
                if (auto it = classes.find(obj.type_id); it != classes.end())
                    obj.type_index = it->second;
            } else {
                obj.type_index = static_cast<size_t>(obj.type_id);
                require(obj.type_index < file.types.size(), "Invalid object type index");
                obj.class_id = file.types[obj.type_index].class_id;
            }
            if (format < 11)
                r.skip(2);
            else if (format < 17) {
                obj.script_type_index = r.get<int16_t>();
                if (obj.type_index < file.types.size())
                    file.types[obj.type_index].script_type_index = obj.script_type_index;
            }
            if (format == 15 || format == 16)
                obj.stripped = r.boolean();
        }
        if (format >= 11)
            for (auto n = r.count(8); n; --n) {
                auto index = r.i32();
                if (format >= 14)
                    r.align();
                file.scripts.push_back({index, format >= 14 ? r.get<int64_t>() : r.i32()});
            }
        for (auto n = r.count(21, 65536); n; --n) {
            if (format >= 6)
                r.str();
            file.externals.push_back({r.hash(), r.i32(), r.str()});
        }
        if (format >= 20)
            types(true);
        if (format >= 23 && file.enable_type_tree) {
            std::map<Hash128, TypeTree> shared;
            // Before format 26 the table is optional and user information follows directly.
            bool table = format >= 26;
            if (!table && r.r.remaining() >= 25) {
                auto probe = r;
                auto count = probe.u32();
                table = count && count <= (probe.r.remaining() - 1) / 20;
            }
            if (table) {
                for (auto n = r.count(20, 65536); n; --n) {
                    auto hash = r.hash();
                    require(shared.emplace(hash, read_tree(hash)).second, "Duplicate shared tree");
                }
            }
            for (auto *list : {&file.types, &file.ref_types}) {
                for (auto &t : *list) {
                    if (std::ranges::none_of(t.tree.nodes, [](const auto &node) {
                            return node.flags & 0x20;
                        }))
                        continue;
                    auto result = t.tree.expand(shared, tree_budget);
                    if (!result) {
                        if (result.error().code != ErrorCode::CorruptData)
                            throw result.error();
                        logging::warn("Dropping TypeTree for class {}: {}", t.class_id,
                                      result.error().message);
                        t.tree = {};
                    }
                }
            }
        }
        file.user_information = r.str(1 << 20);
    }
};
} // namespace
Result<SerializedFile> SerializedFile::open(const std::filesystem::path &path) {
    return checked([&] { return take(parse(take(ResourceFile::open(path)), path)); });
}
Result<SerializedFile> SerializedFile::parse(ResourceFile source, const std::filesystem::path &origin) {
    return checked([&] {
        SerializedFile file;
        file.source = source;
        auto &h = file.header;
        auto bytes = take(source.read_range(0, std::min<uint64_t>(48, source.size())));
        Cursor header(bytes, std::endian::big);
        h.metadata_size = header.u32();
        h.file_size = header.u32();
        h.version = header.u32();
        h.data_offset = header.u32();
        require(h.version >= 5 && h.version <= 32, "Unsupported serialized format",
                ErrorCode::NotSupported);
        uint8_t endian = 0;
        if (h.version >= 9) {
            endian = header.byte();
            header.skip(3);
        }
        if (h.version >= 22) {
            h.metadata_size = header.u32();
            h.file_size = header.get<uint64_t>();
            h.data_offset = header.get<uint64_t>();
            header.skip(8);
        }
        require(h.file_size == source.size() && h.metadata_size && h.metadata_size <= (64u << 20),
                "Invalid serialized file size");
        range(header.r.pos(), h.metadata_size, h.file_size);
        auto start = h.version < 9 ? h.file_size - h.metadata_size : header.r.pos();
        require(h.version < 9
                    ? h.data_offset <= start
                    : (h.data_offset >= start + h.metadata_size && h.data_offset <= h.file_size),
                "Invalid data offset");
        auto metadata = take(source.read_range(start, h.metadata_size));
        Bytes input = metadata;
        if (h.version < 9) {
            endian = std::to_integer<uint8_t>(input.front());
            input = input.subspan(1);
        }
        require(endian <= 1, "Invalid byte order");
        h.endian = endian ? std::endian::big : std::endian::little;
        if (h.version > 26)
            logging::warn("Reading serialized format {} using format 26 layout", h.version);
        Metadata{file, Cursor(input, h.endian), std::min(h.version, 26u), 128 << 20, origin, false, {}}
            .parse();
        return file;
    });
}
} // namespace assetstudio::unity
