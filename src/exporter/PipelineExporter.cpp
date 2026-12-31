#include "PipelineExporter.hpp"
#include "PathSanitizer.hpp"
#include "Output.hpp"
#include "audio/AudioDecoder.hpp"
#include "ModelBuilder.hpp"
#include "mesh/FbxExporter.hpp"
#include "mesh/MeshExporter.hpp"
#include "texture/SpriteExtractor.hpp"
#include "texture/ImageEncoder.hpp"
#include "texture/MultiSliceTexture.hpp"
#include "shader/ShaderInspector.hpp"
#include "unity/Parse.hpp"
#include "unity/objects/SpriteLayout.hpp"
#include "core/OsPriority.hpp"
#include <chrono>
namespace assetstudio::exporter {
using namespace unity;
using namespace unity::detail;
using namespace texture;
using detail::Output;
namespace fs = std::filesystem;
namespace {
using Clock = std::chrono::steady_clock;
using Object = std::shared_ptr<const CoreObject>;
using Buffer = std::vector<uint8_t>;
constexpr size_t chunk = 256u << 10;
std::string format(const AssetRecord &a, const ExportOptions &o) {
    auto f = o.format;
    if (f.empty() || f == "auto") {
        switch (a.class_id) {
        case 28:
        case 89:
        case 117:
        case 187:
        case 213:
            return "png";
        case 43:
            return "glb";
        case 48:
            return "json";
        case 49:
            return "txt";
        case 83:
            return "fsb";
        case 329:
            return "video";
        default:
            return "bin";
        }
    }
    if (f == "raw")
        return a.class_id == 83 ? "fsb" : a.class_id == 329 ? "video" : a.class_id == 49 ? "txt" : "bin";
    require(f == "bin" || f == "json" || (a.class_id == 49 && (f == "txt" || f == "text")) ||
                (a.class_id == 48 && (f == "shader" || f == "txt")) ||
                ((a.class_id == 28 || a.class_id == 213 || a.class_id == 89 ||
                  a.class_id == 117 || a.class_id == 187) &&
                 (f == "png" || f == "bmp" || f == "tga")) ||
                (a.class_id == 28 && f == "dds") ||
                (a.class_id == 43 && (f == "glb" || f == "gltf" || f == "obj" || f == "fbx")) ||
                ((a.class_id == 1 || a.class_id == 74 || a.class_id == 95 || a.class_id == 137) && f == "fbx") ||
                (a.class_id == 83 &&
                 (f == "fsb" || f == "wav" || f == "ogg" || f == "mp3" || f == "fadpcm")) ||
                (a.class_id == 329 && (f == "mp4" || f == "video")),
            "Format incompatible with asset", ErrorCode::NotSupported);
    return f == "text" ? "txt" : f;
}
void named(Cursor &r, const SerializedFile &file) {
    if (file.target_platform == -2)
        r.skip(file.header.version >= 14 ? 28 : 20);
    r.aligned();
}
ResourceFile text_asset(const SerializedFile &file, const ResourceFile &raw) {
    // Only the two length fields are needed, even for a very large script.
    uint64_t offset = file.target_platform == -2 ? (file.header.version >= 14 ? 28u : 20u) : 0u;
    auto length = [&] {
        auto bytes = take(raw.read_range(offset, 4));
        return io::read_endian<uint32_t>(bytes.data(), file.header.endian);
    };
    offset += 4 + ((uint64_t(length()) + 3) & ~uint64_t(3));
    auto n = length();
    return take(raw.slice(offset + 4, n));
}
ResourceFile video(const AssetDatabase &db, uint64_t id, const SerializedFile &file,
                   const ResourceFile &raw) {
    auto prefix = take(raw.read_range(0, std::min<uint64_t>(raw.size(), 1u << 20)));
    Cursor r(prefix, file.header.endian);
    named(r, file);
    r.aligned();
    auto &v = file.version;
    r.skip(v.at_least(2017, 2) ? 44 : 36);
    r.skip(2 * r.count(2));
    r.align();
    r.skip(4 * r.count(4));
    for (auto n = r.count(4); n; n--)
        r.aligned();
    if (v.at_least(2020))
        r.skip(12 * r.count(12));
    StreamingInfo stream;
    stream.path = r.aligned();
    stream.offset = r.get<uint64_t>();
    stream.size = r.get<uint64_t>();
    r.skip(v.at_least(2020) ? 2 : 1);
    return stream.path.empty() ? take(raw.slice(r.r.pos(), stream.size)) : take(db.stream(id, stream));
}
Output media(const AssetDatabase &db, const AssetRecord &a, const SerializedFile &file,
             const ResourceFile &raw) {
    auto header = take(media_header(file, raw, a.class_id));
    auto payload = [&](const StreamingInfo &info) {
        return info.path.empty() ? take(raw.slice(info.offset, info.size))
                                 : take(db.stream(a.asset_id, info));
    };
    if (auto *clip = std::get_if<AudioClip>(&header))
        return {{}, payload(clip->stream)};
    auto &t = std::get<Texture2D>(header);
    require(t.width > 0 && t.height > 0 && t.mip_count >= 0, "Invalid texture dimensions");
    auto w = uint32_t(t.width), h = uint32_t(t.height), m = uint32_t(std::max(t.mip_count, 1));
    auto f = TextureFormat(t.format);
    auto dds = take(ImageEncoder::dds_header(f, w, h, m));
    size_t bytes = 0;
    for (unsigned i = 0; i < m; i++)
        bytes += take(TextureDecoder::level_size(f, std::max(w >> i, 1u), std::max(h >> i, 1u)));
    return {std::move(dds), take(payload(t.stream).slice(0, bytes))};
}
bool cube_texture(int32_t class_id) { return class_id == 89; }
bool slice_texture(int32_t class_id) { return class_id == 117 || class_id == 187; }
bool multi_texture(int32_t class_id) {
    return cube_texture(class_id) || slice_texture(class_id);
}
TextureFormat texture_format(const Texture2D &t) {
    if (t.graphics_format) {
        auto mapped = graphics_format_to_texture_format(t.format);
        if (mapped != TextureFormat::Unknown)
            return mapped;
    }
    return TextureFormat(t.format);
}
uint32_t texture_depth(int32_t class_id, const Texture2D &t) {
    if (cube_texture(class_id))
        return 6;
    require(t.depth > 0, "Invalid texture depth");
    return uint32_t(t.depth);
}
struct RawTexture {
    io::ByteBuffer owned;
    ByteView data;
};
RawTexture texture_raw(const AssetDatabase &db, const Texture2D &t, uint64_t id, size_t total) {
    RawTexture result;
    if (t.image_data.empty()) {
        result.owned = take(take(db.stream(id, t.stream)).read_range(0, total));
        result.data = result.owned;
    } else {
        range(0, total, t.image_data.size());
        result.data = t.image_data.subspan(0, total);
    }
    return result;
}
Result<std::vector<DecodedImage>> decode_texture_slices(const AssetDatabase &db,
                                                        const Texture2D &t, int32_t class_id,
                                                        uint64_t id, bool flip) {
    return checked([&] {
        require(t.width > 0 && t.height > 0, "Invalid texture dimensions");
        const auto w = uint32_t(t.width), h = uint32_t(t.height);
        const auto f = texture_format(t);
        const auto m = uint32_t(std::max(t.mip_count, 1));
        const auto depth = texture_depth(class_id, t);
        const auto layout = class_id == 117 ? SliceLayout::Volume : SliceLayout::Array;
        auto pitch = take(slice_pitch(f, w, h, depth, m, layout));
        auto raw = texture_raw(db, t, id, pitch.total_bytes);
        return take(decode_texture_array_slices(raw.data, f, w, h, depth, m, flip, layout));
    });
}
Buffer encode_image(const DecodedImage &d, const std::string &fmt, ExportPreset preset) {
    if (fmt == "bmp")
        return take(ImageEncoder::bmp(d));
    if (fmt == "tga")
        return take(ImageEncoder::tga(d));
    return take(ImageEncoder::png(d, preset));
}
struct Job {
    const AssetRecord *asset;
    fs::path path;
    std::string fmt;
    Object object;
    std::optional<std::array<float, 4>> crop;
    uint64_t id, read;
    size_t workspace = 0;
    MemoryReservation charge, input;
    bool slices = false;
    std::shared_ptr<mesh::FbxScene> fbx_scene;
};
void sprite(AssetDatabase &db, Job &j) {
    auto &s = std::get<Sprite>(j.object->value);
    auto resolve = [&](int64_t path, int32_t file_id) {
        auto &file = j.object->reader.file();
        std::string external;
        if (file_id) {
            require(file_id > 0 && size_t(file_id) <= file.externals.size(), "Invalid external file");
            external = PathSanitizer::path_to_utf8(
                PathSanitizer::utf8_path(file.externals[size_t(file_id - 1)].path).filename());
        }
        for (auto &a : db.records())
            if (a.path_id == path &&
                (file_id ? (a.internal_file == external ||
                            PathSanitizer::path_to_utf8(
                                PathSanitizer::utf8_path(a.source_file).filename()) == external)
                                              : (a.internal_file == j.asset->internal_file &&
                                                 a.source_file == j.asset->source_file)))
                return a.asset_id;
        throw Error{ErrorCode::NotFound, "Sprite reference missing"};
    };
    j.crop = s.has_texture_rect ? s.texture_rect : s.rect;
    auto ref = s.texture;
    auto &reader = j.object->reader;
    auto tree = reader.file().tree(reader.info());
    Bytes key = std::as_bytes(std::span(s.render_data_key));
    if (tree && !tree->nodes.empty())
        for (auto field : take(TypeTreeSerializer::fields(*tree, reader.reader()))) {
            if (field.name == "m_RenderDataKey")
                key = field.data;
            if (field.name == "textureRect") {
                Cursor r(field.data, reader.file().header.endian);
                for (auto &x : *j.crop)
                    x = r.get<float>();
            }
        }
    if (!s.atlas.is_null() && key.size() >= 24) {
        auto atlas = take(db.object(resolve(s.atlas.path_id, s.atlas.file_id)));
        auto &file = atlas->reader.file();
        auto &v = file.version;
        Cursor r(atlas->reader.raw(), file.header.endian);
        named(r, file);
        if (!v.at_least(6000, 6, 0, 'a', 3)) {
            r.skip(12 * r.count(12));
            for (auto n = r.count(4); n; n--)
                r.aligned();
        }
        for (auto n = r.count(84); n; n--) {
            auto match = std::ranges::equal(key.first(24), r.bytes(24));
            auto fid = r.i32();
            auto pid = r.get<int64_t>();
            r.skip(12);
            if (match) {
                ref = {fid, pid};
                for (auto &x : *j.crop)
                    x = r.get<float>();
                break;
            }
            r.skip(v.at_least(2017, 2) ? 56 : 48);
            if (v.at_least(2020, 2)) {
                for (auto k = r.count(16); k; k--) {
                    r.skip(12);
                    r.aligned();
                }
                r.align();
            }
            if (v.at_least(6000, 6, 0, 'a', 3)) {
                r.aligned();
                r.skip(48); // rect, border, pivot, pixelsToUnits, index format
                skip_sprite_geometry(r, v);
                for (auto bones = r.count(48); bones; --bones) {
                    r.aligned();
                    r.aligned();
                    r.skip(40); // position, rotation, length, parent and color
                }
                for (auto shapes = r.count(4); shapes; --shapes)
                    r.skip(8 * r.count(8));
            }
        }
    }
    j.id = resolve(ref.path_id, ref.file_id);
    j.object = take(db.object(j.id));
    j.read += j.object->reader.raw().size();
}
size_t estimate(Job &j, const ExportOptions &o) {
    if (j.fmt == "fbx" && j.fbx_scene) {
        uint64_t n = 2u << 20;
        for (const auto &b : j.fbx_scene->meshes) {
            const auto &m = b.mesh;
            uint64_t tris = 0;
            for (const auto &p : m.primitives)
                tris += p.indices.size();
            uint64_t morph_bytes = 0;
            for (const auto &mt : m.morph_targets)
                morph_bytes += uint64_t(mt.positions.size()) * 64 + 4096;
            n += uint64_t(m.positions.size()) * 768 + tris * 32 +
                 uint64_t(m.bind_poses.size()) * 2048 + morph_bytes + (1u << 16);
        }
        n += uint64_t(j.fbx_scene->nodes.size()) * 2048;
        for (const auto &anim : j.fbx_scene->animations) {
            uint64_t channels = 0;
            uint64_t keys = 0;
            for (const auto &tr : anim.tracks) {
                if (!tr.translations.empty()) {
                    ++channels;
                    keys += tr.translations.size();
                }
                if (!tr.rotations_deg.empty()) {
                    ++channels;
                    keys += tr.rotations_deg.size();
                }
                if (!tr.scales.empty()) {
                    ++channels;
                    keys += tr.scales.size();
                }
            }
            uint64_t bs_channels = 0;
            uint64_t bs_keys = 0;
            for (const auto &bs : anim.blend_shapes) {
                if (!bs.weights.empty()) {
                    ++bs_channels;
                    bs_keys += bs.weights.size();
                }
            }
            n += channels * 2048 + keys * 96 + bs_channels * 1024 + bs_keys * 32 + (1u << 14);
        }
        require(j.read <= o.memory_limit_bytes && n <= o.memory_limit_bytes - j.read,
                "Asset exceeds memory limit", ErrorCode::LimitExceeded);
        j.workspace = size_t(n);
        return size_t(n + j.read);
    }
    auto &value = j.object->value;
    uint64_t n = 0;
    if (j.fmt == "json" && !std::holds_alternative<Shader>(value)) {
        const uint64_t min_n = j.read * 16 + (1u << 20);
        require(j.read <= o.memory_limit_bytes && min_n <= o.memory_limit_bytes - j.read,
                "Asset exceeds memory limit", ErrorCode::LimitExceeded);
        n = std::min<uint64_t>(o.memory_limit_bytes - j.read, j.read * 64 + (4u << 20));
    }
    else if (auto *t = std::get_if<Texture2D>(&value)) {
        require(t->width > 0 && t->height > 0, "Invalid texture size");
        auto w = uint32_t(t->width), h = uint32_t(t->height);
        const auto class_id = j.object->reader.info().class_id;
        const auto f = texture_format(*t);
        const auto extra = uint64_t(o.preset == ExportPreset::Small ? 8 : 3) * 1024 * 1024;
        if (multi_texture(class_id)) {
            const auto depth = texture_depth(class_id, *t);
            const auto mips = uint32_t(std::max(t->mip_count, 1));
            const auto layout = class_id == 117 ? SliceLayout::Volume : SliceLayout::Array;
            auto pitch = take(slice_pitch(f, w, h, depth, mips, layout));
            if (t->image_data.empty())
                j.read += pitch.total_bytes;
            const uint64_t image_bytes = uint64_t(w) * h * 4;
            const uint64_t decoded =
                cube_texture(class_id) ? image_bytes * 18 : image_bytes * depth;
            const uint64_t factor = j.fmt == "png" ? 3 : 2;
            n = std::max(decoded + pitch.total_bytes,
                         decoded * (factor + 1) + image_bytes * 3 + extra);
        } else {
            auto size = take(TextureDecoder::storage_size(*t));
            if (t->image_data.empty())
                j.read += size;
            auto pixels = uint64_t(w) * h * 4;
            auto scratch = t->target_platform == 38 && !t->platform_blob.empty() ? size : 0;
            n = std::max(pixels + size + scratch, pixels * (j.fmt == "png" ? 3 : 2) + 3 * h + extra);
        }
    } else if (auto *m = std::get_if<Mesh>(&value)) {
        if (m->vertex_buffer.empty()) {
            require(m->stream.size <= compression::default_limit, "Vertex buffer too large");
            j.read += m->stream.size;
        }
        const auto &packed = m->compressed_mesh;
        auto vertices = std::max(m->vertex_count, packed.vertices.num_items / 3);
        auto indices = std::max<uint64_t>(m->index_buffer.size(), 4ull * packed.triangles.num_items);
        n = uint64_t(vertices) * (j.fmt == "obj" ? 1024 : 640) +
            indices * (j.fmt == "obj" ? 64 : 24) + j.read * 3 + (1u << 20);
    } else if (auto *a = std::get_if<AudioClip>(&value)) {
        if (a->audio_data.empty()) {
            require(a->stream.size <= compression::default_limit, "Audio too large");
            j.read += a->stream.size;
        }
        n = j.read * 3 + 65536;
    } else
        n = j.read * 16 + (2u << 20) + 8ull * take(shader::ShaderInspector::decoded_size(*j.object));
    require(j.read <= o.memory_limit_bytes && n <= o.memory_limit_bytes - j.read,
            "Asset exceeds memory limit", ErrorCode::LimitExceeded);
    j.workspace = size_t(n);
    return size_t(n + j.read);
}
Buffer bytes(const std::string &s) {
    return {s.begin(), s.end()};
}
std::vector<Output> encode(const AssetDatabase &db, const Job &j, ExportPreset preset) {
    auto &f = j.fmt;
    if (f == "fbx" && j.fbx_scene)
        return {{take(mesh::FbxExporter::export_scene(*j.fbx_scene)), {}}};
    auto &o = *j.object;
    if (std::holds_alternative<Shader>(o.value))
        return {{bytes(take(shader::ShaderInspector::dump(o, f == "json", j.workspace / 8))), {}}};
    if (f == "json") {
        const auto &file = o.reader.file();
        auto tree = file.tree(o.reader.info());
        auto value = tree && !tree->nodes.empty()
                         ? take(TypeTreeSerializer::dump(*tree, o.reader.reader(), 64, file.ref_types,
                                                         j.workspace))
                         : take(o.dump());
        return {{bytes(value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)), {}}};
    }
    if (auto *t = std::get_if<Texture2D>(&o.value)) {
        const auto class_id = o.reader.info().class_id;
        if (cube_texture(class_id)) {
            auto faces = take(decode_texture_slices(db, *t, class_id, j.id, true));
            auto cross = take(compose_cubemap_cross(faces));
            return {{encode_image(cross, f, preset), {}}};
        }
        if (slice_texture(class_id)) {
            auto slices = take(decode_texture_slices(db, *t, class_id, j.id, true));
            std::vector<Output> out;
            out.reserve(slices.size());
            for (auto &slice : slices) {
                out.push_back({encode_image(slice, f, preset), {}});
                slice.rgba.clear();
                slice.rgba.shrink_to_fit();
            }
            return out;
        }
        auto d = take(TextureDecoder::decode(*t, db, j.id));
        if (j.crop)
            d = take(SpriteExtractor::crop(d, *j.crop));
        return {{encode_image(d, f, preset), {}}};
    }
    if (auto *m = std::get_if<Mesh>(&o.value)) {
        io::ByteBuffer data;
        if (m->vertex_buffer.empty() && m->stream.size)
            data = take(take(db.stream(j.id, m->stream)).read_range(0, size_t(m->stream.size)));
        auto d = take(mesh::MeshDecoder::decode(o, data, j.workspace / 3));
        if (f == "glb")
            return {{take(mesh::MeshExporter::glb(d)), {}}};
        if (f == "fbx")
            return {{take(mesh::MeshExporter::fbx(d)), {}}};
        return {{bytes(take(f == "obj" ? mesh::MeshExporter::obj(d) : mesh::MeshExporter::gltf(d))),
                 {}}};
    }
    auto &a = std::get<AudioClip>(o.value);
    io::ByteBuffer data;
    Bytes b = a.audio_data;
    if (b.empty()) {
        data = take(take(db.stream(j.id, a.stream)).read_range(0, size_t(a.stream.size)));
        b = data;
    }
    if (b.size() >= 4 && !std::memcmp(b.data(), "FSB5", 4)) {
        auto bank = take(audio::AudioDecoder::parse_fsb5(b));
        auto &s = bank.front();
        using enum audio::Codec;
        require((f == "wav" && unsigned(s.codec) >= 1 && unsigned(s.codec) <= 5) ||
                    (f == "mp3" && s.codec == MPEG) || (f == "ogg" && s.codec == Vorbis) ||
                    (f == "fadpcm" && s.codec == FADPCM),
                "Sample codec does not match format");
        return {{take(audio::AudioDecoder::extract(s)), {}}};
    }
    if (f == "wav") {
        require(a.format == 0, "Not PCM audio");
        return {{take(audio::AudioDecoder::wav(b, uint32_t(a.channels), uint32_t(a.frequency),
                                              uint32_t(a.bits_per_sample))),
                 {}}};
    }
    return {{take(audio::AudioDecoder::pass_through(b)), {}}};
}
struct Stats {
    std::mutex mutex;
    ExportReport report;
    void failed(const AssetRecord &a, const Error &e) {
        std::lock_guard lock(mutex);
        ++report.failed;
        if (report.errors.size() < 1024)
            report.errors.push_back(a.class_name + " " + std::to_string(a.path_id) + " " +
                                    e.message.substr(0, 512));
    }
    void skip() {
        std::lock_guard lock(mutex);
        ++report.skipped;
    }
    void success(const Job &job, uint64_t written, bool pass_through) {
        std::lock_guard lock(mutex);
        ++report.exported;
        report.bytes_read += job.read;
        report.bytes_written += written;
        report.pass_through_count += pass_through;
    }
};
} // namespace
Result<DecodedImage> PipelineExporter::preview(AssetDatabase &db, const AssetRecord &a) {
    return checked([&] {
        Job job{&a, {}, {}, take(db.object(a.asset_id)), {}, a.asset_id, a.serialized_size, 0, {}, {}, {}, {}};
        if (a.class_id == 213)
            sprite(db, job);
        auto t = std::get_if<Texture2D>(&job.object->value);
        require(t, "No image preview", ErrorCode::NotSupported);
        const auto class_id = job.object->reader.info().class_id;
        if (cube_texture(class_id)) {
            auto faces = take(decode_texture_slices(db, *t, class_id, job.id, true));
            return take(compose_cubemap_cross(faces));
        }
        if (slice_texture(class_id)) {
            auto slices = take(decode_texture_slices(db, *t, class_id, job.id, true));
            require(!slices.empty(), "Texture has no slices");
            return std::move(slices.front());
        }
        auto image = take(TextureDecoder::decode(*t, db, job.id));
        if (job.crop)
            return take(SpriteExtractor::crop(image, *job.crop));
        return image;
    });
}

namespace {
void validate_options(const ExportOptions &o) {
    require(!o.output_dir.empty() && o.threads <= 256 && o.io_threads && o.io_threads <= 256 &&
                o.memory_limit_bytes,
            "Invalid exporter options", ErrorCode::InvalidArgument);
}
template <bool shared_budget = false>
Result<ExportReport> run_with_state(AssetDatabase &db, const ExportOptions &o,
                                    const ExportControl &control, DirectoryCache &dirs,
                                    ConflictTracker &conflicts, MemoryBudget &budget) {
    return checked([&] {
        auto start = Clock::now();
        AssetQuery query;
        query.type = o.type_filter;
        query.container = o.container_filter;
        query.name_regex = o.name_filter;
        query.path_id = o.path_id_filter;
        auto tasks = take(db.query(query, control.cancel));
        if (control.selection)
            std::erase_if(tasks, [&](auto a) { return !control.selection->contains(a->asset_id); });
        std::ranges::sort(tasks, {}, [](auto *a) {
            return std::tie(a->source_file, a->internal_file, a->file_offset, a->asset_id);
        });
        Stats stats;
        take(dirs.ensure(o.output_dir));
        const auto cache_hits_before = db.cache_stats().hits.load();
        const auto cache_misses_before = db.cache_stats().misses.load();
        size_t workers =
            o.threads ? o.threads : std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
        ThreadPool io_pool(o.io_threads, 2 * o.io_threads);
        // Only the ordered producer acquires budget. Neither worker stage can
        // block on memory owned by an earlier job. The reservation travels with
        // the output.
        auto write = [&](Job job, std::vector<Output> outs) {
            job.object.reset();
            job.fbx_scene.reset();
            job.input.release();
            uint64_t retained = 0;
            for (auto &out : outs) {
                const uint64_t size =
                    out.raw ? std::min<uint64_t>(chunk, out.raw->size()) + out.bytes.capacity()
                            : out.bytes.capacity();
                retained = std::min<uint64_t>(UINT64_MAX - retained, size) + retained;
            }
            if (retained < job.charge.size())
                take(job.charge.shrink(size_t(retained)));
            io_pool.submit([&, job = std::move(job), outs = std::move(outs)] {
                if (o.low_priority)
                    set_current_thread_low_priority();
                uint64_t written = 0;
                bool failed = false, skipped = false, pass_through = false;
                for (size_t i = 0; i < outs.size(); ++i) {
                    auto path = job.slices
                                    ? job.path /
                                          ("slice_" + std::to_string(i) + "." + job.fmt)
                                    : job.path;
                    auto result =
                        detail::write_output(path, outs[i], o.skip_existing, o.safe_sync);
                    if (!result) {
                        if (!failed)
                            stats.failed(*job.asset, result.error());
                        failed = true;
                    } else if (!*result) {
                        skipped = true;
                    } else {
                        written += outs[i].size();
                        pass_through = pass_through || outs[i].raw.has_value();
                    }
                }
                if (!failed && written)
                    stats.success(job, written, pass_through);
                else if (!failed && skipped)
                    stats.skip();
            });
        };
        ThreadPool cpu(workers, workers * 2);
        // A shared database cache can hold reservations until the chunk is destroyed.
        // Once both pools are idle, waiting for those bytes would deadlock.
        auto reserve = [&](size_t bytes) {
            if constexpr (!shared_budget)
                return budget.acquire(bytes);
            auto reservation = budget.try_acquire(bytes);
            if (!reservation && bytes <= budget.max_bytes()) {
                cpu.drain();
                io_pool.drain();
                reservation = budget.try_acquire(bytes);
            }
            return reservation;
        };
        std::shared_ptr<ModelIndex> model_index;
        if (o.format == "fbx")
            model_index = std::make_shared<ModelIndex>(db);
        std::shared_ptr<const SerializedFile> pin;
        size_t scheduled = 0;
        for (auto *a : tasks) {
            if (control.cancel && control.cancel->is_cancelled())
                break;
            if (control.progress)
                control.progress({scheduled++, tasks.size(), a->name});
            auto result = checked([&] {
                auto fmt = format(*a, o);
                auto dir = o.output_dir / PathSanitizer::utf8_path(PathSanitizer::component(a->class_name));
                take(dirs.ensure(dir));
                const std::string raw_name =
                    (fmt == "fbx" && model_index)
                        ? model_index->display_name(*a)
                        : (a->name.empty() ? std::to_string(a->path_id) : a->name);
                auto name = PathSanitizer::component(raw_name);
                const bool slices = slice_texture(a->class_id) &&
                                    (fmt == "png" || fmt == "bmp" || fmt == "tga");
                auto path = slices ? conflicts.unique(dir / PathSanitizer::utf8_path(name))
                                   : conflicts.unique(dir / PathSanitizer::utf8_path(name + "." + fmt));
                if (o.skip_existing) {
                    if (slices) {
                        std::error_code ec;
                        if (fs::is_directory(path, ec) && !ec) {
                            const bool empty = fs::is_empty(path, ec);
                            if (!ec && !empty) {
                                stats.skip();
                                return;
                            }
                        }
                    } else if (fs::exists(fs::symlink_status(path))) {
                        stats.skip();
                        return;
                    }
                }
                if (slices)
                    take(dirs.ensure(path));
                Job job{a, path, fmt, {}, {}, a->asset_id, a->serialized_size, 0, {}, {}, {}, {}};
                job.slices = slices;
                pin = take(db.source_file(a->asset_id));
                auto raw = take(pin->source.slice(a->file_offset, a->serialized_size));
                Output pass;
                if (fmt == "bin")
                    pass.raw = raw;
                else if (a->class_id == 49 && fmt == "txt")
                    pass.raw = text_asset(*pin, raw);
                else if (a->class_id == 329 && fmt != "json") {
                    auto scratch = take(reserve(std::min<size_t>(1u << 20, a->serialized_size)));
                    pass.raw = video(db, job.id, *pin, raw);
                } else if (fmt == "dds" || fmt == "fsb") {
                    auto scratch = take(reserve(std::min<size_t>(chunk, a->serialized_size)));
                    pass = media(db, *a, *pin, raw);
                } else if (fmt == "fbx" && model_index &&
                           (a->class_id == 1 || a->class_id == 43 || a->class_id == 74 || a->class_id == 95 ||
                            a->class_id == 137)) {
                    job.input = take(reserve(a->serialized_size));
                    auto scene = take(ModelBuilder::build(*model_index, *a));
                    job.fbx_scene = std::make_shared<mesh::FbxScene>(std::move(scene));
                } else {
                    job.input = take(reserve(a->serialized_size));
                    job.object = take(db.object(job.id));
                    if (a->class_id == 213 && fmt != "json")
                        sprite(db, job);
                }
                if (pass.raw) {
                    job.read = pass.raw->size();
                    job.charge = take(reserve(size_t(std::min<uint64_t>(chunk, job.read)) +
                                              pass.bytes.size() + 256));
                    write(std::move(job), std::vector<Output>{std::move(pass)});
                    return;
                }
                job.charge = take(reserve(estimate(job, o) - job.input.size()));
                cpu.submit([&, job = std::move(job)]() mutable {
                    auto asset = job.asset;
                    auto encoded = checked([&] {
                        if (o.low_priority)
                            set_current_thread_low_priority();
                        auto data = encode(db, job, o.preset);
                        size_t capacity = 0;
                        for (const auto &out : data) {
                            require(capacity <= job.charge.size() &&
                                        out.bytes.capacity() <= job.charge.size() - capacity,
                                    "Output exceeded reservation");
                            capacity += out.bytes.capacity();
                        }
                        write(std::move(job), std::move(data));
                    });
                    if (!encoded)
                        stats.failed(*asset, encoded.error());
                });
            });
            if (!result)
                stats.failed(*a, result.error());
        }
        cpu.drain();
        io_pool.drain();
        require(!control.cancel || !control.cancel->is_cancelled(), "Cancelled", ErrorCode::Cancelled);
        if (control.progress)
            control.progress({tasks.size(), tasks.size(), {}});
        stats.report.peak_budget_bytes = budget.peak_bytes();
        stats.report.elapsed_ms =
            std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        stats.report.block_cache_hits =
            db.cache_stats().hits.load() - cache_hits_before;
        stats.report.block_cache_misses =
            db.cache_stats().misses.load() - cache_misses_before;
        return std::move(stats.report);
    });
}
void merge_report(ExportReport &total, ExportReport report) {
    total.exported += report.exported;
    total.skipped += report.skipped;
    total.failed += report.failed;
    total.bytes_read += report.bytes_read;
    total.bytes_written += report.bytes_written;
    total.pass_through_count += report.pass_through_count;
    total.block_cache_hits += report.block_cache_hits;
    total.block_cache_misses += report.block_cache_misses;
    total.peak_budget_bytes = std::max(total.peak_budget_bytes, report.peak_budget_bytes);
    for (auto &message : report.errors) {
        if (total.errors.size() >= 1024)
            break;
        total.errors.push_back(std::move(message));
    }
}
} // namespace

Result<ExportReport> PipelineExporter::run(AssetDatabase &db, const ExportOptions &o,
                                           const ExportControl &control) {
    return checked([&] {
        validate_options(o);
        DirectoryCache dirs;
        ConflictTracker conflicts;
        MemoryBudget budget(o.memory_limit_bytes);
        return take(run_with_state(db, o, control, dirs, conflicts, budget));
    });
}

Result<ExportReport> PipelineExporter::export_directory(const fs::path &dir, const ExportOptions &opts,
                                                        const ChunkedExportOptions &chunk_opts,
                                                        const ExportControl &control) {
    return checked([&] {
        const auto start = Clock::now();
        validate_options(opts);
        require(fs::is_directory(dir), "Expected an input directory", ErrorCode::InvalidArgument);
        DirectoryCache dirs;
        ConflictTracker conflicts;
        MemoryBudget budget(opts.memory_limit_bytes);
        take(dirs.ensure(opts.output_dir));
        std::shared_ptr<const AddressablesCatalog> catalog;
        if (!chunk_opts.catalog_path.empty())
            catalog = std::make_shared<AddressablesCatalog>(
                take(AddressablesCatalog::load(chunk_opts.catalog_path)));
        auto files = take(AssetDatabase::collect_files(dir, control.cancel));
        const auto max_files = chunk_opts.max_files_per_chunk ? chunk_opts.max_files_per_chunk : 256;
        const auto limit = chunk_opts.index_limit_bytes;
        auto threshold = chunk_opts.max_index_bytes_per_chunk;
        if (limit && (!threshold || threshold > limit))
            threshold = std::max<size_t>(1, limit / 2);
        const auto requested = chunk_opts.max_index_bytes_per_chunk;
        const size_t step_limit = requested && requested <= (1u << 20) ? 1 : 16;

        ExportReport total;
        size_t pos = 0;
        while (pos < files.size()) {
            AssetDatabase db(budget, limit);
            if (catalog)
                db.attach_addressables_catalog(catalog);
            size_t loaded = 0;
            while (pos < files.size() && loaded < max_files &&
                   (!threshold || db.index_bytes() < threshold)) {
                const auto step = std::min({max_files - loaded, files.size() - pos, step_limit});
                size_t consumed = 0;
                auto result = db.load_files(std::span(files).subspan(pos, step), control.cancel,
                                            &consumed);
                pos += consumed;
                loaded += consumed;
                if (!result) {
                    // Retry the uncommitted file only if flushing can make progress.
                    if (result.error().code == ErrorCode::LimitExceeded && !db.records().empty())
                        break;
                    throw result.error();
                }
            }
            if (!db.records().empty())
                merge_report(total, take(run_with_state<true>(db, opts, control, dirs, conflicts, budget)));
        }
        total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        return total;
    });
}
} // namespace assetstudio::exporter
