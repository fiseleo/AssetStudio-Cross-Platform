#include "PipelineExporter.hpp"
#include "PathSanitizer.hpp"
#include "Output.hpp"
#include "audio/AudioDecoder.hpp"
#include "mesh/MeshExporter.hpp"
#include "texture/SpriteExtractor.hpp"
#include "texture/ImageEncoder.hpp"
#include "shader/ShaderInspector.hpp"
#include "unity/Parse.hpp"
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
                ((a.class_id == 28 || a.class_id == 213) && (f == "png" || f == "bmp" || f == "tga")) ||
                (a.class_id == 28 && f == "dds") ||
                (a.class_id == 43 && (f == "glb" || f == "gltf" || f == "obj")) ||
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
struct Job {
    const AssetRecord *asset;
    fs::path path;
    std::string fmt;
    Object object;
    std::optional<std::array<float, 4>> crop;
    uint64_t id, read;
    size_t workspace = 0;
    MemoryReservation charge, input;
};
void sprite(AssetDatabase &db, Job &j) {
    auto &s = std::get<Sprite>(j.object->value);
    auto resolve = [&](int64_t path, int32_t file_id) {
        auto &file = j.object->reader.file();
        std::string external;
        if (file_id) {
            require(file_id > 0 && size_t(file_id) <= file.externals.size(), "Invalid external file");
            external = fs::path(file.externals[size_t(file_id - 1)].path).filename().string();
        }
        for (auto &a : db.records())
            if (a.path_id == path && (file_id ? (a.internal_file == external ||
                                                 fs::path(a.source_file).filename() == external)
                                              : (a.internal_file == j.asset->internal_file &&
                                                 a.source_file == j.asset->source_file)))
                return a.asset_id;
        throw Error{ErrorCode::NotFound, "Sprite reference missing"};
    };
    j.crop = s.rect;
    auto ref = s.texture;
    auto &reader = j.object->reader;
    auto tree = reader.file().tree(reader.info());
    Bytes key;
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
                for (auto k = r.count(13); k; k--) {
                    r.skip(12);
                    r.str();
                }
                r.align();
            }
            require(!v.at_least(6000, 6, 0, 'a', 3), "Unsupported sprite instance data");
        }
    }
    j.id = resolve(ref.path_id, ref.file_id);
    j.object = take(db.object(j.id));
    j.read += j.object->reader.raw().size();
}
size_t estimate(Job &j, const ExportOptions &o) {
    auto &value = j.object->value;
    uint64_t n = 0;
    if (j.fmt == "json" && !std::holds_alternative<Shader>(value))
        n = j.read * 48 + (1u << 20);
    else if (auto *t = std::get_if<Texture2D>(&value)) {
        require(t->width > 0 && t->height > 0, "Invalid texture size");
        auto w = uint32_t(t->width), h = uint32_t(t->height);
        auto size = take(TextureDecoder::level_size(TextureFormat(t->format), w, h));
        if (t->image_data.empty())
            j.read += size;
        auto pixels = uint64_t(w) * h * 4;
        n = std::max(pixels + size, pixels * (j.fmt == "png" ? 3 : 2) + 3 * h +
                                        uint64_t(o.preset == ExportPreset::Small ? 8 : 3) * 1024 * 1024);
    } else if (auto *m = std::get_if<Mesh>(&value)) {
        if (m->vertex_buffer.empty()) {
            require(m->stream.size <= compression::default_limit, "Vertex buffer too large");
            j.read += m->stream.size;
        }
        n = uint64_t(m->vertex_count) * (j.fmt == "obj" ? 1024 : 640) +
            m->index_buffer.size() * (j.fmt == "obj" ? 64 : 24) + j.read * 3 + (1u << 20);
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
Buffer encode(const AssetDatabase &db, const Job &j, ExportPreset preset) {
    auto &o = *j.object;
    auto &f = j.fmt;
    if (std::holds_alternative<Shader>(o.value))
        return bytes(take(shader::ShaderInspector::dump(o, f == "json", j.workspace / 8)));
    if (f == "json") {
        const auto &file = o.reader.file();
        auto tree = file.tree(o.reader.info());
        auto value = tree && !tree->nodes.empty()
                         ? take(TypeTreeSerializer::dump(*tree, o.reader.reader(), 64, file.ref_types,
                                                         j.workspace / 3))
                         : take(o.dump());
        return bytes(value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    }
    if (auto *t = std::get_if<Texture2D>(&o.value)) {
        auto d = take(TextureDecoder::decode(*t, db, j.id));
        if (j.crop)
            d = take(SpriteExtractor::crop(d, *j.crop));
        if (f == "bmp")
            return take(ImageEncoder::bmp(d));
        if (f == "tga")
            return take(ImageEncoder::tga(d));
        return take(ImageEncoder::png(d, preset));
    }
    if (auto *m = std::get_if<Mesh>(&o.value)) {
        io::ByteBuffer data;
        if (m->vertex_buffer.empty())
            data = take(take(db.stream(j.id, m->stream)).read_range(0, size_t(m->stream.size)));
        auto d = take(mesh::MeshDecoder::decode(o, data, j.workspace / 3));
        if (f == "glb")
            return take(mesh::MeshExporter::glb(d));
        return bytes(take(f == "obj" ? mesh::MeshExporter::obj(d) : mesh::MeshExporter::gltf(d)));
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
        return take(audio::AudioDecoder::extract(s));
    }
    if (f == "wav") {
        require(a.format == 0, "Not PCM audio");
        return take(audio::AudioDecoder::wav(b, uint32_t(a.channels), uint32_t(a.frequency),
                                             uint32_t(a.bits_per_sample)));
    }
    return take(audio::AudioDecoder::pass_through(b));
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
    void success(const Job &job, const Output &out) {
        std::lock_guard lock(mutex);
        ++report.exported;
        report.bytes_read += job.read;
        report.bytes_written += out.size();
        report.pass_through_count += out.raw.has_value();
    }
};
} // namespace
Result<DecodedImage> PipelineExporter::preview(AssetDatabase &db, const AssetRecord &a) {
    return checked([&] {
        Job job{&a, {}, {}, take(db.object(a.asset_id)), {}, a.asset_id, a.serialized_size, 0, {}, {}};
        if (a.class_id == 213)
            sprite(db, job);
        auto t = std::get_if<Texture2D>(&job.object->value);
        require(t, "No image preview", ErrorCode::NotSupported);
        auto image = take(TextureDecoder::decode(*t, db, job.id));
        if (job.crop)
            return take(SpriteExtractor::crop(image, *job.crop));
        return image;
    });
}

Result<ExportReport> PipelineExporter::run(AssetDatabase &db, const ExportOptions &o,
                                           const ExportControl &control) {
    return checked([&] {
        auto start = Clock::now();
        require(!o.output_dir.empty() && o.threads <= 256 && o.io_threads && o.io_threads <= 256 &&
                    o.memory_limit_bytes,
                "Invalid exporter options", ErrorCode::InvalidArgument);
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
        DirectoryCache dirs;
        ConflictTracker conflicts;
        Stats stats;
        take(dirs.ensure(o.output_dir));
        MemoryBudget budget(o.memory_limit_bytes);
        size_t workers =
            o.threads ? o.threads : std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
        ThreadPool io_pool(o.io_threads, 2 * o.io_threads);
        // Only the ordered producer acquires budget. Neither worker stage can
        // block on memory owned by an earlier job. The reservation travels with
        // the output.
        auto write = [&](Job job, Output out) {
            job.object.reset();
            job.input.release();
            auto retained = out.raw ? std::min<uint64_t>(chunk, out.raw->size()) + out.bytes.capacity()
                                    : out.bytes.capacity();
            if (retained < job.charge.size())
                take(job.charge.shrink(size_t(retained)));
            io_pool.submit([&, job = std::move(job), out = std::move(out)] {
                if (o.low_priority)
                    set_current_thread_low_priority();
                auto result = detail::write_output(job.path, out, o.skip_existing, o.safe_sync);
                if (!result)
                    stats.failed(*job.asset, result.error());
                else if (!*result)
                    stats.skip();
                else
                    stats.success(job, out);
            });
        };
        ThreadPool cpu(workers, workers * 2);
        std::shared_ptr<const SerializedFile> pin;
        size_t scheduled = 0;
        for (auto *a : tasks) {
            if (control.cancel && control.cancel->is_cancelled())
                break;
            if (control.progress)
                control.progress({scheduled++, tasks.size(), a->name});
            auto result = checked([&] {
                auto fmt = format(*a, o);
                auto dir = o.output_dir / PathSanitizer::component(a->class_name);
                take(dirs.ensure(dir));
                auto name =
                    PathSanitizer::component(a->name.empty() ? std::to_string(a->path_id) : a->name);
                auto path = conflicts.unique(dir / (name + "." + fmt));
                if (o.skip_existing && fs::exists(fs::symlink_status(path))) {
                    stats.skip();
                    return;
                }
                Job job{a, path, fmt, {}, {}, a->asset_id, a->serialized_size, 0, {}, {}};
                pin = take(db.source_file(a->asset_id));
                auto raw = take(pin->source.slice(a->file_offset, a->serialized_size));
                Output pass;
                if (fmt == "bin")
                    pass.raw = raw;
                else if (a->class_id == 49 && fmt == "txt")
                    pass.raw = text_asset(*pin, raw);
                else if (a->class_id == 329 && fmt != "json") {
                    auto scratch = take(budget.acquire(std::min<size_t>(1u << 20, a->serialized_size)));
                    pass.raw = video(db, job.id, *pin, raw);
                } else if (fmt == "dds" || fmt == "fsb") {
                    auto scratch = take(budget.acquire(std::min<size_t>(chunk, a->serialized_size)));
                    pass = media(db, *a, *pin, raw);
                } else {
                    job.input = take(budget.acquire(a->serialized_size));
                    job.object = take(db.object(job.id));
                    if (a->class_id == 213 && fmt != "json")
                        sprite(db, job);
                }
                if (pass.raw) {
                    job.read = pass.raw->size();
                    job.charge = take(budget.acquire(size_t(std::min<uint64_t>(chunk, job.read)) +
                                                     pass.bytes.size() + 256));
                    write(std::move(job), std::move(pass));
                    return;
                }
                job.charge = take(budget.acquire(estimate(job, o) - job.input.size()));
                cpu.submit([&, job = std::move(job)]() mutable {
                    auto asset = job.asset;
                    auto encoded = checked([&] {
                        if (o.low_priority)
                            set_current_thread_low_priority();
                        auto data = encode(db, job, o.preset);
                        require(data.capacity() <= job.charge.size(), "Output exceeded reservation");
                        write(std::move(job), Output{std::move(data), {}});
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
        return std::move(stats.report);
    });
}
} // namespace assetstudio::exporter
