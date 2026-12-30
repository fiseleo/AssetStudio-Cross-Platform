#include "ShaderInspector.hpp"
#include "ShaderDecompiler.hpp"
#include "unity/Parse.hpp"
#include <set>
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
// ShaderCompilerPlatform IDs differ from BuildTarget IDs.
bool supports(unsigned platform, int gpu) {
    switch (platform) {
    case 0: return gpu == 1;
    case 1: return gpu >= 9 && gpu <= 12;
    case 4: return gpu >= 15 && gpu <= 22;
    case 5: return gpu == 5;
    case 8: return gpu == 13 || gpu == 14;
    case 9: return gpu >= 2 && gpu <= 4;
    case 14: return gpu == 23 || gpu == 24;
    case 15: return gpu >= 6 && gpu <= 8;
    case 18: return gpu == 25;
    case 24: return gpu == 32;
    default:
        return gpu >= 26 && gpu <= 30 &&
               (platform == 2 || platform == 3 || (platform >= 10 && platform <= 12) ||
                platform == 16 || platform == 17 || (platform >= 19 && platform <= 23));
    }
}
using Parameters = std::set<std::pair<int, uint32_t>>;
Parameters passes(const unity::Shader &s, Json &j) {
    Parameters parameters;
    for (const auto &pass : s.passes) {
        Json item = {{"name", pass.name}, {"type", pass.type}};
        for (const auto &p : pass.programs) {
            auto append = [&](const unity::ShaderSubProgram &sub, bool player) {
                item["programs"].push_back({{"stage", p.stage}, {"blob_index", sub.blob_index},
                                            {"gpu_type", sub.gpu_type}, {"hardware_tier", sub.hardware_tier},
                                            {"player", player}});
            };
            for (const auto &sub : p.sub_programs)
                append(sub, false);
            for (const auto &tier : p.player_sub_programs)
                for (const auto &sub : tier)
                    append(sub, true);
            for (size_t t = 0; t < p.parameter_blob_indices.size(); ++t) {
                const auto &row = p.parameter_blob_indices[t];
                for (size_t k = 0; k < row.size(); ++k) {
                    int platform = -1;
                    if (t < p.player_sub_programs.size() && k < p.player_sub_programs[t].size()) {
                        auto gpu = p.player_sub_programs[t][k].gpu_type;
                        auto it = std::ranges::find_if(s.platforms, [&](auto id) { return supports(id, gpu); });
                        if (it != s.platforms.end())
                            platform = int(it - s.platforms.begin());
                    }
                    parameters.emplace(platform, row[k]);
                }
            }
        }
        j["passes"].push_back(std::move(item));
    }
    return parameters;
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
void programs(const unity::Shader &s, size_t platform, const std::vector<compression::Buffer> &segments,
              const Parameters &parameters, Json &j) {
    if (segments.empty() || segments.front().empty())
        return;
    Cursor r(segments.front());
    auto count = r.count(s.segmented ? 12 : 8, 65536);
    std::vector<size_t> used(segments.size());
    for (unsigned i = 0; i < count; ++i) {
        auto offset = r.u32(), len = r.u32();
        auto segment = s.segmented ? r.u32() : 0;
        if (parameters.contains({-1, i}) || parameters.contains({int(platform), i}))
            continue;
        require(segment < segments.size(), "Invalid shader segment");
        Bytes data = segments[segment];
        range(offset, len, data.size());
        range(used[segment], len, data.size());
        used[segment] += len;
        auto sub = checked([&] { return program(data.subspan(offset, len)); });
        if (!sub)
            continue;
        (*sub)["index"] = i;
        (*sub)["platform_index"] = platform;
        if (!s.platforms.empty())
            (*sub)["platform"] = s.platforms[platform];
        (*sub)["segment"] = segment;
        j["subprograms"].push_back(std::move(*sub));
    }
}
Json inspect_shader(const unity::Shader &s, size_t limit) {
    auto j = info(s);
    auto parameters = passes(s, j);
    if (s.offsets.empty() && !s.compressed_blob.empty() && parameters.empty())
        j["subprograms"].push_back(blob(s.compressed_blob));
    require(s.offsets.size() == s.compressed_lengths.size() &&
                s.offsets.size() == s.decompressed_lengths.size() &&
                (s.platforms.empty() || s.platforms.size() == s.offsets.size()),
            "Shader platform count mismatch");
    for (size_t p = 0; p < s.offsets.size(); ++p) {
        const auto &offsets = s.offsets[p];
        const auto &sizes = s.compressed_lengths[p];
        const auto &decoded = s.decompressed_lengths[p];
        require(offsets.size() == sizes.size() && sizes.size() == decoded.size(),
                "Shader segment count mismatch");
        std::vector<compression::Buffer> segments(offsets.size());
        for (size_t i = 0; i < offsets.size(); ++i) {
            range(offsets[i], sizes[i], s.compressed_blob.size());
            require(decoded[i] <= limit, "Shader decompression limit", ErrorCode::LimitExceeded);
            limit -= decoded[i];
            if (decoded[i])
                segments[i] = take(compression::decompress(compression::CompressionType::LZ4,
                    s.compressed_blob.subspan(offsets[i], sizes[i]), decoded[i]));
        }
        programs(s, p, segments, parameters, j);
    }
    return j;
}
} // namespace
Result<size_t> ShaderInspector::decoded_size(const unity::CoreObject &o) {
    return checked([&] {
        size_t bytes = 0;
        for (const auto &row : std::get<unity::Shader>(o.value).decompressed_lengths)
            for (auto n : row) {
                range(bytes, n, compression::default_limit);
                bytes += n;
            }
        return bytes;
    });
}
Result<Json> ShaderInspector::inspect(const unity::Shader &s) {
    return checked([&] { return inspect_shader(s, 64u << 20); });
}
Result<Json> ShaderInspector::inspect(const unity::CoreObject &o, size_t limit) {
    return checked([&] {
        const auto &s = std::get<unity::Shader>(o.value);
        auto j = inspect_shader(s, limit);
        auto tree = o.reader.file().tree(o.reader.info());
        if ((!tree || tree->nodes.empty()) && s.script.empty() && s.offsets.empty())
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
