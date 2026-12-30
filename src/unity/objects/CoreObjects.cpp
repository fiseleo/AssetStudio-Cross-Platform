#include "CoreObjects.hpp"
#include "SpriteLayout.hpp"
#include "ShaderLayout.hpp"
#include "core/Logging.hpp"
#include "unity/Parse.hpp"
#include <sstream>
namespace assetstudio::unity {
using namespace detail;
namespace {
struct Layout : Cursor {
    const SerializedFile &file;
    const UnityVersion &v;
    Layout(Bytes data, const SerializedFile &f) : Cursor(data, f.header.endian), file(f), v(f.version) {}
    template <class T = void> PPtr<T> pointer() {
        return {i32(), file.header.version >= 14 ? get<int64_t>() : i32()};
    }
    void editor() {
        if (file.target_platform == -2) {
            skip(4);
            pointer();
            pointer();
        }
    }
    StreamingInfo stream() { return {v.at_least(2020) ? get<uint64_t>() : u32(), u32(), aligned()}; }
    void array(size_t stride) { skip(count(stride) * stride); }
    void strings(std::vector<std::string> *values = nullptr) {
        for (auto n = count(4, 65536); n; --n) {
            auto value = aligned();
            if (values)
                values->push_back(std::move(value));
        }
    }
    MonoBehaviour mono() {
        MonoBehaviour m;
        m.game_object = pointer();
        m.enabled = boolean();
        align();
        m.script = pointer();
        m.name = aligned();
        m.script_data = bytes(r.remaining());
        return m;
    }
    AssetBundle bundle() {
        AssetBundle b;
        b.name = aligned();
        for (auto n = count(8); n; --n)
            b.preload.push_back(pointer());
        for (auto n = count(20, 262144); n; --n) {
            auto path = aligned(4096);
            AssetInfo info{i32(), i32(), pointer()};
            require(info.preload_size >= 0 && (!info.preload_size || info.preload_index >= 0),
                    "Invalid preload range");
            if (info.preload_size)
                range(static_cast<size_t>(info.preload_index), static_cast<size_t>(info.preload_size),
                      b.preload.size());
            b.container.emplace(std::move(path), info);
        }
        return b;
    }
    Texture2D texture_base() {
        Texture2D t;
        t.name = aligned();
        if (v.at_least(2017, 3)) {
            if (!v.at_least(2023, 2))
                skip(5);
            if (v.at_least(2020, 2))
                skip(1);
            align();
        }
        return t;
    }
    Texture2D slices(bool volume, const TypeTree *tree) {
        auto t = texture_base();
        auto has = [&](std::string_view name, bool fallback) {
            if (!tree || tree->nodes.empty())
                return fallback;
            return std::ranges::any_of(tree->nodes, [&](auto &node) {
                return node.level == 1 && node.name == name;
            });
        };
        t.graphics_format = v.at_least(2019);
        if (t.graphics_format) {
            skip(4);
            t.format = i32();
        }
        t.width = i32();
        t.height = i32();
        t.depth = i32();
        if (!t.graphics_format)
            t.format = i32();
        if (v.at_least(5, 2))
            t.mip_count = i32();
        else {
            t.mip_count = boolean() ? std::bit_width(unsigned(std::max({t.width, t.height, t.depth}))) : 1;
            align();
        }
        if (!volume && has("m_MipsStripped", v.at_least(2023, 2)))
            skip(4);
        skip(4); // m_DataSize
        skip(v.at_least(2017) ? 24 : 16);
        if ((!volume && !t.graphics_format) || has("m_UsageMode", v.at_least(2020, 2)))
            skip(4);
        if (!volume || v.at_least(5, 4)) {
            skip(1);
            if (!volume && has("m_IgnoreMipmapLimit", v.at_least(2023, 2))) {
                skip(1);
                align();
                aligned();
            }
            align();
        }
        t.image_data = bytes(u32());
        align();
        if (v.at_least(5, 6) && (t.image_data.empty() || r.remaining())) {
            t.stream = stream();
            if (!t.stream.path.empty())
                t.image_data = {};
        }
        return t;
    }
    std::vector<uint8_t> octets(size_t size) {
        auto data = bytes(size);
        auto first = reinterpret_cast<const uint8_t *>(data.data());
        return {first, first + size};
    }
    Texture2D texture(uint64_t object_size = 0, const TypeTree *tree = nullptr) {
        auto t = texture_base();
        t.target_platform = file.target_platform;
        t.width = i32();
        t.height = i32();
        skip(4);
        if (v.at_least(2020))
            skip(4);
        t.format = i32();
        t.mip_count = v.at_least(5, 2) ? i32() : int(boolean());
        if (v.at_least(2, 6))
            skip(1);
        if (v.at_least(2020))
            skip(1);
        if (v.at_least(2019, 3))
            skip(1);
        auto has_field = [&](std::string_view name) {
            return !tree || tree->nodes.empty() || std::ranges::any_of(tree->nodes, [&](const auto &node) {
                return node.level == 1 && node.name == name;
            });
        };
        if (v.at_least(2022, 2) && has_field("m_MipmapLimitGroupName")) {
            align();
            aligned();
        }
        if (v.at_least(3) && !v.at_least(5, 5))
            skip(1);
        if (v.at_least(2018, 2))
            skip(1);
        align();
        if (v.at_least(2018, 2))
            skip(4);
        skip(8);
        skip(v.at_least(2017) ? 24 : 16);
        if (v.at_least(3))
            skip(4);
        if (v.at_least(3, 5))
            skip(4);
        if (v.at_least(2020, 2) && has_field("m_PlatformBlob")) {
            auto start = r.pos();
            auto size = i32();
            auto remaining = (object_size ? object_size : r.size()) - r.pos();
            // Leave room for the aligned image length. A header prefix may need a retry.
            if (size < 0 || ((uint64_t(size) + 3) & ~uint64_t(3)) + 4 > remaining) {
                logging::warn("Texture {} has invalid platform blob length {}, rewinding", t.name, size);
                take(r.seek(start));
                // A missing blob field leaves the image length here. If even that
                // cannot fit, discard just the corrupt marker and try the next word.
                if (size < 0 || uint64_t(size) > remaining)
                    skip(4);
            } else {
                t.platform_blob = octets(size_t(size));
                align();
            }
        }
        auto length = u32();
        if (object_size && length) {
            t.stream = {r.pos(), length, {}};
            return t;
        }
        t.image_data = bytes(length);
        align();
        if (v.at_least(5, 3) && (t.image_data.empty() || r.remaining()))
            t.stream = stream();
        return t;
    }
    Sprite sprite() {
        Sprite s;
        s.name = aligned();
        for (auto &f : s.rect)
            f = get<float>();
        for (auto &f : s.offset)
            f = get<float>();
        if (v.at_least(4, 5))
            for (auto &f : s.border)
                f = get<float>();
        s.pixels_to_units = get<float>();
        if (v.at_least(5, 4, 1, 'p', 3))
            for (auto &f : s.pivot)
                f = get<float>();
        skip(4);
        if (v.at_least(5, 3) && !v.at_least(6000, 5))
            skip(1);
        align();
        if (v.at_least(2017)) {
            s.render_data_key = octets(24);
            strings();
            s.atlas = pointer();
        }
        s.texture = pointer<Texture2D>();
        if (!r.remaining() || (v.at_least(5, 2) && r.remaining() < (file.header.version >= 14 ? 12u : 8u)))
            return s;
        if (v.at_least(5, 2))
            s.alpha_texture = pointer();
        if (v.at_least(2019))
            for (auto n = count(16); n; --n) {
                pointer();
                aligned();
            }
        if (v.at_least(5, 6))
            skip_sprite_geometry(*this, v);
        else {
            array(v.at_least(4, 4) ? 12 : 20);
            array(2);
            align();
        }
        for (auto &f : s.texture_rect)
            f = get<float>();
        s.has_texture_rect = true;
        skip(v.at_least(5, 6) ? 16 : 8); // textureRectOffset, atlasRectOffset
        s.settings_raw = u32();
        if (v.at_least(4, 5))
            skip(16); // uvTransform
        if (v.at_least(2017))
            s.downscale_multiplier = get<float>();
        return s;
    }
    CompressedMesh compressed_mesh() {
        CompressedMesh m;
        auto read = [&](auto &packed) {
            packed.num_items = u32();
            if constexpr (requires { packed.range; }) {
                packed.range = get<float>();
                packed.start = get<float>();
            }
            packed.data = bytes(u32());
            align();
            packed.bit_size = byte();
            align();
        };
        read(m.vertices);
        read(m.uv);
        if (!v.at_least(5))
            read(m.bind_poses);
        read(m.normals);
        read(m.tangents);
        read(m.weights);
        read(m.normal_signs);
        read(m.tangent_signs);
        if (v.at_least(5))
            read(m.float_colors);
        read(m.bone_indices);
        read(m.triangles);
        if (v.at_least(5))
            m.uv_info = u32();
        else if (v.at_least(3, 5))
            read(m.colors);
        return m;
    }
    Mesh mesh() {
        Mesh m;
        m.name = aligned();
        require(v.at_least(4, 3), "Legacy mesh requires a TypeTree", ErrorCode::NotSupported);
        auto capture = [&](auto read) {
            auto start = r.pos();
            read();
            return take(r.view(start, r.pos() - start));
        };
        m.sub_meshes = capture([&] {
            size_t stride = v.at_least(2017, 3) ? 48 : 44;
            m.sub_mesh_count = count(stride);
            skip(stride * m.sub_mesh_count);
        });
        m.blend_shapes = capture([&] { skip_blend_shapes(*this); });
        m.bind_poses = capture([&] { array(64); });
        array(4);
        skip(4);
        if (v.at_least(2019)) {
            array(24);
            array(4);
        }
        auto compression = byte();
        skip(v.at_least(5) ? 3 : 4);
        align();
        if (v.at_least(2017, 3, 1, 'p', 1) || (v.at_least(2017, 3) && !compression))
            m.index_format = u32();
        m.index_buffer = bytes(u32());
        align();
        if (!v.at_least(2018, 2))
            m.skin = capture([&] { array(32); });
        if (!v.at_least(2018))
            skip(4);
        m.vertex_count = u32();
        m.channels = capture([&] { array(4); });
        if (!v.at_least(5))
            array(12); // legacy stream descriptors
        m.vertex_buffer = bytes(u32());
        if (r.remaining())
            align();
        if (r.remaining())
            m.compressed_mesh = compressed_mesh();
        if (m.vertex_buffer.empty() && m.vertex_count && !m.compressed_mesh.vertices.num_items &&
            v.at_least(2018, 3) && r.remaining()) {
            skip(24 + 4); // bounds and usage flags
            if (v.at_least(2022, 1))
                skip(4); // cooking options (or pre-bake flags after usage flags were removed)
            for (int i = 0; i < 2; ++i) {
                skip(u32());
                align();
            }
            skip(8);
            m.stream = stream();
        }
        return m;
    }
    Material material() {
        Material m;
        m.name = aligned();
        m.shader = pointer<Shader>();
        if (v.at_least(2021, 3)) {
            strings(&m.keywords);
            strings();
        } else if (v.at_least(5)) {
            std::istringstream words(aligned());
            for (std::string word; words >> word;)
                m.keywords.push_back(word);
        } else if (v.at_least(4, 1))
            strings(&m.keywords);
        if (v.at_least(5))
            m.lightmap_flags = u32();
        return m;
    }
    Shader shader() {
        Shader s;
        s.name = aligned();
        if (!v.at_least(5, 5)) {
            s.script = bytes(u32());
            return s;
        }
        for (auto n = count(40, 65536); n; --n) {
            s.properties.push_back(aligned());
            aligned();
            strings();
            skip(24);
            aligned();
            skip(4);
        }
        s.sub_shader_count = count(4);
        return s;
    }
    AudioClip audio(uint64_t object_size = 0) {
        AudioClip a;
        a.name = aligned();
        if (v.at_least(5)) {
            skip(4);
            a.channels = i32();
            a.frequency = i32();
            a.bits_per_sample = i32();
            a.length = get<float>();
            skip(12);
            a.stream.path = aligned();
            a.stream.offset = get<uint64_t>();
            a.stream.size = get<uint64_t>();
            a.format = i32();
        } else {
            a.format = i32();
            a.sound_type = i32();
            skip(4); // m_3D, m_UseHardware and alignment
            if (v.at_least(3, 2))
                skip(4);
            a.stream.size = u32();
            auto remaining = object_size ? object_size - r.pos() : r.remaining();
            if (v.at_least(3, 2) && remaining != ((a.stream.size + 3) & ~uint64_t(3))) {
                a.stream.offset = u32();
                a.stream.path = ".resS";
            }
        }
        if (a.stream.path.empty()) {
            if (object_size)
                a.stream.offset = r.pos();
            else
                a.audio_data = bytes(a.stream.size);
        }
        return a;
    }
};
bool named(int32_t id) {
    switch (static_cast<ClassIDType>(id)) {
    case ClassIDType::Material:
    case ClassIDType::Texture2D:
    case ClassIDType::Mesh:
    case ClassIDType::Shader:
    case ClassIDType::TextAsset:
    case ClassIDType::ComputeShader:
    case ClassIDType::AnimationClip:
    case ClassIDType::AudioClip:
    case ClassIDType::Cubemap:
    case ClassIDType::Avatar:
    case ClassIDType::AnimatorController:
    case ClassIDType::RuntimeAnimatorController:
    case ClassIDType::MonoScript:
    case ClassIDType::Texture3D:
    case ClassIDType::Font:
    case ClassIDType::AssetBundle:
    case ClassIDType::NamedObject:
    case ClassIDType::MovieTexture:
    case ClassIDType::TerrainData:
    case ClassIDType::SparseTexture:
    case ClassIDType::Texture2DArray:
    case ClassIDType::CubemapArray:
    case ClassIDType::Sprite:
    case ClassIDType::AnimatorOverrideController:
    case ClassIDType::VideoClip:
    case ClassIDType::SpriteAtlas:
        return true;
    default:
        return false;
    }
}
void tree_passes(Shader &s, const TypeTree &tree, FieldView field, std::endian endian) {
    auto start = std::ranges::find(tree.nodes, "m_SubShaders", &TypeTreeNode::name);
    require(start != tree.nodes.end(), "Missing shader layout");
    TypeTree layout;
    for (auto it = start; it != tree.nodes.end() && (it == start || it->level > start->level); ++it) {
        layout.nodes.push_back(*it);
        layout.nodes.back().level -= start->level;
    }
    auto shaders = take(TypeTreeSerializer::dump(layout, io::BinaryReader(field.data, endian)));
    auto sub = [](const nlohmann::json &item, int tier) {
        return ShaderSubProgram{item.value("m_BlobIndex", 0u), item.value("m_GpuProgramType", 0),
                                item.value("m_ShaderHardwareTier", tier)};
    };
    for (auto &shader : shaders)
        for (auto &pass : shader["m_Passes"]) {
            auto &out = s.passes.emplace_back();
            out.name = pass.value("m_Name", "");
            out.type = pass.value("m_Type", 0);
            for (auto &[stage, program] : pass.items()) {
                if (!program.contains("m_SubPrograms") && !program.contains("m_PlayerSubPrograms") &&
                    !program.contains("m_ParameterBlobIndices"))
                    continue;
                auto &p = out.programs.emplace_back();
                p.stage = stage;
                for (auto &item : program["m_SubPrograms"])
                    p.sub_programs.push_back(sub(item, 0));
                for (auto &row : program["m_PlayerSubPrograms"]) {
                    auto tier = int(p.player_sub_programs.size());
                    auto &items = p.player_sub_programs.emplace_back();
                    for (auto &item : row)
                        items.push_back(sub(item, tier));
                }
                if (program.contains("m_ParameterBlobIndices"))
                    program.at("m_ParameterBlobIndices").get_to(p.parameter_blob_indices);
            }
        }
}
Mesh tree_mesh(Layout &in, const TypeTree &tree) {
    Mesh m;
    for (auto field : take(TypeTreeSerializer::fields(tree, in.r))) {
        Layout r(field.data, in.file);
        if (field.name == "m_Name" && field.level == 1)
            m.name = r.aligned();
        else if (field.name == "m_SubMeshes" && field.level == 1) {
            m.sub_mesh_count = r.u32();
            m.sub_meshes = field.data;
        } else if (field.name == "m_Channels" && field.level == 2)
            m.channels = field.data;
        else if (field.name == "m_Shapes" && field.level == 1)
            m.blend_shapes = field.data;
        else if (field.name == "m_BindPose" && field.level == 1)
            m.bind_poses = field.data;
        else if (field.name == "m_BoneNameHashes" && field.level == 1) {
            const uint32_t n = r.count(4, 16384);
            m.bone_name_hashes.reserve(n);
            for (uint32_t i = 0; i < n; ++i)
                m.bone_name_hashes.push_back(r.u32());
        }
        else if (field.name == "m_Skin" && field.level == 1)
            m.skin = field.data;
        else if (field.name == "m_IndexFormat" && field.level == 1)
            m.index_format = r.u32();
        else if (field.name == "m_IndexBuffer" && field.level == 1)
            m.index_buffer = r.bytes(r.u32());
        else if (field.name == "m_VertexCount" && field.level == 2)
            m.vertex_count = r.u32();
        else if (field.name == "m_DataSize" && field.level == 2)
            m.vertex_buffer = r.bytes(r.u32());
        else if (field.name == "m_CompressedMesh" && field.level == 1)
            m.compressed_mesh = r.compressed_mesh();
        else if (field.name == "m_StreamData" && field.level == 1)
            m.stream = r.stream();
    }
    return m;
}
} // namespace
Result<MediaHeader> media_header(const SerializedFile &file, const ResourceFile &raw, int32_t id) {
    return checked([&]() -> MediaHeader {
        // Most headers fit in the first page. Retry only for longer names or platform blobs.
        auto parse = [&](size_t limit) {
            return checked([&]() -> MediaHeader {
                auto prefix = take(raw.read_range(0, std::min<uint64_t>(raw.size(), limit)));
                Layout reader(prefix, file);
                reader.editor();
                if (id == int32_t(ClassIDType::Texture2D))
                    return reader.texture(raw.size());
                require(id == int32_t(ClassIDType::AudioClip), "Invalid media class");
                return reader.audio(raw.size());
            });
        };
        auto header = parse(4096);
        if (!header && header.error().code == ErrorCode::EndOfFile && raw.size() > 4096)
            return take(parse(256 << 10));
        return take(std::move(header));
    });
}
Result<std::string> object_name(const SerializedFile &file, const ObjectInfo &obj) {
    auto prefix = [&](uint32_t length) {
        return checked([&]() -> std::string {
            auto tree = file.tree(obj);
            bool has_name = tree && tree->nodes.size() > 1 && tree->nodes[1].name == "m_Name";
            if (!named(obj.class_id) && obj.class_id != 1 && obj.class_id != 114 && !has_name)
                return {};
            auto data =
                take(file.source.read_range(obj.byte_start, std::min<uint32_t>(obj.byte_size, length)));
            Layout in(data, file);
            in.editor();
            if (obj.class_id == 114)
                return in.mono().name;
            if (obj.class_id == 1) {
                in.array((file.header.version >= 14 ? 12u : 8u) +
                         (file.version.at_least(5, 5) ? 0u : 4u));
                in.skip(4);
            }
            return in.aligned();
        });
    };
    auto name = prefix(256);
    if (!name && obj.byte_size > 256 && name.error().code == ErrorCode::EndOfFile)
        return prefix(65536);
    return name;
}
Result<CoreObject> parse_object(ObjectReader reader) {
    return checked([&] {
        auto &f = reader.file();
        auto tree = f.tree(reader.info());
        Layout in(reader.raw(), f);
        auto id = static_cast<ClassIDType>(reader.info().class_id);
        ObjectValue value = UnknownObject{reader.raw()};
        if (id == ClassIDType::Mesh && tree && !tree->nodes.empty())
            value = tree_mesh(in, *tree);
        else if (named(reader.info().class_id) || id == ClassIDType::MonoBehaviour) {
            in.editor();
            switch (id) {
            case ClassIDType::AssetBundle:
                value = in.bundle();
                break;
            case ClassIDType::Texture3D:
            case ClassIDType::Texture2DArray:
                value = in.slices(id == ClassIDType::Texture3D, tree);
                break;
            case ClassIDType::Cubemap:
            case ClassIDType::Texture2D:
                value = in.texture(0, tree);
                if (id == ClassIDType::Cubemap) {
                    auto &cube = std::get<Texture2D>(value);
                    cube.depth = 6;
                    if (!f.version.at_least(5, 2))
                        cube.mip_count = cube.mip_count ? std::bit_width(unsigned(cube.width)) : 1;
                }
                break;
            case ClassIDType::Sprite:
                value = in.sprite();
                break;
            case ClassIDType::Mesh:
                value = in.mesh();
                break;
            case ClassIDType::AudioClip:
                value = in.audio();
                break;
            case ClassIDType::Material:
                value = in.material();
                break;
            case ClassIDType::MonoBehaviour:
                value = in.mono();
                break;
            case ClassIDType::Shader: {
                auto shader = in.shader();
                shader.segmented = f.version.at_least(2019, 3);
                if (tree && !tree->nodes.empty()) {
                    auto fields = TypeTreeSerializer::fields(*tree, reader.reader());
                    if (fields)
                        for (auto &field : *fields) {
                            ShaderLayout data(Cursor(field.data, f.header.endian), f.version);
                            if (field.name == "m_SubShaders")
                                tree_passes(shader, *tree, field, f.header.endian);
                            if (field.name == "platforms")
                                shader.platforms = data.words(4096);
                            if (field.name == "offsets")
                                shader.offsets = data.table(shader.segmented);
                            if (field.name == "compressedLengths")
                                shader.compressed_lengths = data.table(shader.segmented);
                            if (field.name == "decompressedLengths")
                                shader.decompressed_lengths = data.table(shader.segmented);
                            if (field.name == "m_Name" && field.level == 2)
                                shader.name = data.aligned();
                            if (field.name == "compressedBlob")
                                shader.compressed_blob = data.bytes(data.u32());
                        }
                } else if (shader.segmented && in.r.remaining() > uint64_t(shader.sub_shader_count) * 4) {
                    // A metadata-only object can end after the empty pass counts.
                    ShaderLayout(in, f.version).read(shader);
                }
                value = std::move(shader);
                break;
            }
            default:
                value = NamedObject{in.aligned()};
            }
        }
        return CoreObject{std::move(reader), std::move(value)};
    });
}
} // namespace assetstudio::unity
