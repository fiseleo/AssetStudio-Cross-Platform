#include "ShaderInspector.hpp"
#include "ShaderDecompiler.hpp"
#include "unity/Parse.hpp"
namespace assetstudio::shader {
using namespace unity::detail;
using Json = nlohmann::json;
namespace {
Json blob(Bytes b) {
    require(b.size() <= 64u << 20, "Shader blob too large");
    std::string_view s(reinterpret_cast<const char *>(b.data()), b.size());
    std::string_view kind =
        s.contains("DXBC")                                                           ? "DXBC"
        : s.contains("\x03\x02\x23\x07")                                             ? "SPIR-V"
        : s.contains("#version") || s.contains("gl_Position")                        ? "GLSL"
        : s.contains("@vertex") || s.contains("@fragment") || s.contains("@compute") ? "WGSL"
        : s.find('\0') == s.npos                                                     ? "text"
                                                                                     : "binary";
    Json j = {{"format", kind}, {"size", b.size()}};
    if (kind == "DXBC" || kind == "SPIR-V") {
        auto glsl = kind == "DXBC" ? decompile_dxbc_to_glsl(b) : spirv_to_glsl(b);
        if (glsl) {
            j["glsl"] = std::move(*glsl);
            j["decompiled"] = true;
        } else {
            j["decompile_error"] = glsl.error().message;
        }
    }
    if (kind == "text" || kind == "GLSL" || kind == "WGSL")
        j["text"] = s;
    else {
        constexpr char hex[] = "0123456789abcdef";
        std::string h;
        h.reserve(b.size() * 2);
        for (auto x : b) {
            auto n = unsigned(x);
            h += hex[n >> 4];
            h += hex[n & 15];
        }
        j["hex"] = std::move(h);
    }
    return j;
}
Json info(const unity::Shader &s) {
    Json j = {{"name", s.name},
              {"properties", s.properties},
              {"sub_shader_count", s.sub_shader_count},
              {"passes", Json::array()},
              {"subprograms", Json::array()}};
    if (!s.script.empty())
        j["script"] = blob(s.script);
    return j;
}
std::vector<unsigned> table(unity::FieldView f, bool nested, std::endian endian) {
    Cursor r(f.data, endian);
    std::vector<unsigned> out;
    for (auto n = r.count(4, 4096); n; n--) {
        auto len = nested ? r.count(4, 4096) : 1u;
        require(out.size() + len <= 4096, "Shader table too large");
        while (len--)
            out.push_back(r.u32());
    }
    return out;
}
void passes(const unity::CoreObject &o, unity::FieldView f, Json &j) {
    auto &nodes = o.reader.file().tree(o.reader.info())->nodes;
    auto start = std::ranges::find(nodes, "m_SubShaders", &unity::TypeTreeNode::name);
    require(start != nodes.end(), "Missing shader layout");
    unity::TypeTree tree;
    for (auto it = start; it != nodes.end() && (it == start || it->level > start->level); ++it) {
        tree.nodes.push_back(*it);
        tree.nodes.back().level -= start->level;
    }
    auto shaders = take(
        unity::TypeTreeSerializer::dump(tree, io::BinaryReader(f.data, o.reader.file().header.endian)));
    for (auto &shader : shaders)
        if (shader.contains("m_Passes"))
            for (auto &pass : shader["m_Passes"]) {
                Json item = {{"name", pass.value("m_Name", "")}, {"type", pass.value("m_Type", 0)}};
                for (auto &[stage, program] : pass.items())
                    if (program.contains("m_SubPrograms"))
                        for (auto &sub : program["m_SubPrograms"]) {
                            item["programs"].push_back({{"stage", stage},
                                                        {"blob_index", sub.value("m_BlobIndex", 0u)},
                                                        {"gpu_type", sub.value("m_GpuProgramType", 0)}});
                        }
                j["passes"].push_back(std::move(item));
            }
}
Json program(Bytes b) {
    Cursor r(b);
    auto version = r.u32();
    require(version >= 201000000 && version < 210000000, "No shader program");
    auto type = r.u32();
    r.skip(version >= 201608170 ? 16 : 12);
    Json words = Json::array();
    auto keywords = [&] {
        for (auto n = r.count(4, 4096); n; n--)
            words.push_back(r.aligned());
    };
    keywords();
    if (version >= 201806140 && version < 202012090)
        keywords();
    auto j = blob(r.bytes(r.u32()));
    j["keywords"] = std::move(words);
    j["version"] = version;
    j["type"] = type;
    return j;
}
void programs(Bytes b, bool segmented, Json &j) {
    auto parsed = checked([&] {
        Cursor r(b);
        auto count = r.count(segmented ? 12 : 8, 65536);
        require(count != 0, "Empty program table");
        Json entries = Json::array();
        size_t used = 0;
        for (unsigned i = 0; i < count; i++) {
            auto offset = r.u32(), len = r.u32();
            if (segmented && r.u32() != 0)
                continue;
            range(offset, len, b.size());
            used += len;
            require(used <= b.size(), "Invalid program ranges");
            auto bytes = b.subspan(offset, len);
            auto sub = checked([&] { return program(bytes); });
            if (sub) {
                (*sub)["index"] = i;
                entries.push_back(std::move(*sub));
            }
        }
        require(!entries.empty(), "No programs");
        return entries;
    });
    if (parsed)
        for (auto &entry : *parsed)
            j["subprograms"].push_back(std::move(entry));
    else
        j["subprograms"].push_back(blob(b));
}
} // namespace
Result<size_t> ShaderInspector::decoded_size(const unity::CoreObject &o) {
    return checked([&] {
        const auto &file = o.reader.file();
        auto tree = file.tree(o.reader.info());
        size_t bytes = 0;
        if (tree && !tree->nodes.empty()) {
            for (auto f : take(unity::TypeTreeSerializer::fields(*tree, o.reader.reader()))) {
                if (f.name != "decompressedLengths")
                    continue;
                for (auto n : table(f, file.version.at_least(2019, 3), file.header.endian)) {
                    range(bytes, n, compression::default_limit);
                    bytes += n;
                }
            }
        }
        return bytes;
    });
}
Result<Json> ShaderInspector::inspect(const unity::Shader &s) {
    return checked([&] {
        auto j = info(s);
        if (!s.compressed_blob.empty())
            j["subprograms"].push_back(blob(s.compressed_blob));
        return j;
    });
}
Result<Json> ShaderInspector::inspect(const unity::CoreObject &o, size_t limit) {
    return checked([&] {
        auto &s = std::get<unity::Shader>(o.value);
        auto j = info(s);
        auto &file = o.reader.file();
        auto tree = file.tree(o.reader.info());
        std::vector<unsigned> offsets, sizes, decoded;
        bool nested = file.version.at_least(2019, 3);
        if (tree && !tree->nodes.empty())
            for (auto f : take(unity::TypeTreeSerializer::fields(*tree, o.reader.reader()))) {
                if (f.name == "m_SubShaders")
                    passes(o, f, j);
                if (f.name == "offsets")
                    offsets = table(f, nested, file.header.endian);
                if (f.name == "compressedLengths")
                    sizes = table(f, nested, file.header.endian);
                if (f.name == "decompressedLengths")
                    decoded = table(f, nested, file.header.endian);
            }
        require(offsets.size() == sizes.size() && sizes.size() == decoded.size(),
                "Shader table length mismatch");
        for (size_t i = 0; i < offsets.size(); i++) {
            range(offsets[i], sizes[i], s.compressed_blob.size());
            require(decoded[i] <= limit, "Shader decompression limit");
            limit -= decoded[i];
            if (!decoded[i])
                continue;
            auto bytes = take(compression::decompress(compression::CompressionType::LZ4,
                                                      s.compressed_blob.subspan(offsets[i], sizes[i]),
                                                      decoded[i]));
            programs(bytes, file.version.at_least(2019, 3), j);
        }
        if (offsets.empty() && !s.compressed_blob.empty())
            j["subprograms"].push_back(blob(s.compressed_blob));
        if ((!tree || tree->nodes.empty()) && s.script.empty())
            j["serialized_blob"] = blob(o.reader.raw());
        return j;
    });
}
Result<std::string> ShaderInspector::dump(const unity::CoreObject &o, bool json, size_t limit) {
    return checked([&] {
        auto j = take(inspect(o, limit));
        auto encode = [](const Json &v) {
            return v.dump(2, ' ', false, Json::error_handler_t::replace);
        };
        if (json)
            return encode(j);
        auto text = "Shader " + encode(j["name"]) + "\nProperties " + encode(j["properties"]) +
                    "\nPasses " + encode(j["passes"]) + "\n";
        auto append = [&](const Json &v) {
            text += "\n// " + v.value("format", "") + "\n";
            const auto *key = v.contains("glsl") ? "glsl" : v.contains("text") ? "text" : "hex";
            text += v.at(key).get_ref<const std::string &>();
            text += '\n';
        };
        if (j.contains("script"))
            append(j["script"]);
        if (j.contains("serialized_blob"))
            append(j["serialized_blob"]);
        for (auto &v : j["subprograms"])
            append(v);
        return text;
    });
}
} // namespace assetstudio::shader
