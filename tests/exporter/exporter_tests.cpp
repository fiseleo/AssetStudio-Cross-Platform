#include <gtest/gtest.h>

#include "compression/Compression.hpp"
#include "core/Error.hpp"
#include "core/MemoryBudget.hpp"
#include "exporter/ExportOptions.hpp"
#include "exporter/PathSanitizer.hpp"
#include "exporter/PipelineExporter.hpp"
#include "io/Endian.hpp"
#include "unity/assets/AssetDatabase.hpp"
#include "unity/serialized/SerializedFile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace core = assetstudio::core;
namespace compression = assetstudio::compression;
namespace io = assetstudio::io;
namespace unity = assetstudio::unity;
namespace exp = assetstudio::exporter;
using core::ErrorCode;
using Bytes = std::vector<uint8_t>;
namespace fs = std::filesystem;

std::span<const std::byte> byte_view(const Bytes& bytes) {
    return std::as_bytes(std::span<const uint8_t>(bytes.data(), bytes.size()));
}

template <class T>
void put_le(Bytes& out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    io::write_le(buffer.data(), value);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

template <class T>
void put_be(Bytes& out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    io::write_be(buffer.data(), value);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

void append_zeros(Bytes& out, size_t count) {
    out.resize(out.size() + count, 0);
}

void pad_to(Bytes& out, size_t alignment) {
    while (out.size() % alignment) out.push_back(0);
}

void append_cstr(Bytes& out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
    out.push_back(0);
}

void append_aligned_string(Bytes& out, std::string_view text) {
    put_le<uint32_t>(out, static_cast<uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    pad_to(out, 4);
}

// ---------------------------------------------------------------------------
// Temporary directory and file helpers
// ---------------------------------------------------------------------------

class TempDir {
  public:
    TempDir() {
        static std::atomic<uint64_t> counter{0};
        std::random_device random;
        const uint64_t id = (static_cast<uint64_t>(random()) << 32) ^
                            static_cast<uint64_t>(random()) ^
                            (static_cast<uint64_t>(
                                 std::chrono::steady_clock::now().time_since_epoch().count()) +
                             counter.fetch_add(1));
        path = fs::temp_directory_path() / ("assetstudio-phase3-exporter-" + std::to_string(id));
        std::error_code ec;
        fs::create_directories(path, ec);
        if (ec) path.clear();
    }
    ~TempDir() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    fs::path path;
};

void write_file(const fs::path& path, const Bytes& data) {
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open()) << path;
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    out.close();
    ASSERT_TRUE(out.good()) << path;
}

Bytes read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// ---------------------------------------------------------------------------
// Synthetic SerializedFile and object builders
// ---------------------------------------------------------------------------

struct SynthObject {
    int64_t path_id = 1;
    int32_t class_id = 0;
    Bytes data;
};

Bytes build_serialized(const std::string& unity_version, int32_t target_platform,
                       const std::vector<SynthObject>& objects) {
    std::vector<int32_t> types;
    std::vector<int32_t> type_ids;
    for (const auto& object : objects) {
        auto it = std::find(types.begin(), types.end(), object.class_id);
        if (it == types.end()) {
            types.push_back(object.class_id);
            type_ids.push_back(static_cast<int32_t>(types.size() - 1));
        } else {
            type_ids.push_back(static_cast<int32_t>(it - types.begin()));
        }
    }

    Bytes metadata;
    append_cstr(metadata, unity_version);
    put_le<int32_t>(metadata, target_platform);
    metadata.push_back(0); // enable_type_tree = false
    put_le<uint32_t>(metadata, static_cast<uint32_t>(types.size()));
    for (int32_t class_id : types) {
        put_le<int32_t>(metadata, class_id);
        metadata.push_back(0); // stripped
        put_le<int16_t>(metadata, -1);
        if (class_id == 114) append_zeros(metadata, 16);
        append_zeros(metadata, 16); // old type hash
    }
    put_le<uint32_t>(metadata, static_cast<uint32_t>(objects.size()));
    uint64_t cursor = 0;
    for (size_t i = 0; i < objects.size(); ++i) {
        pad_to(metadata, 4);
        put_le<int64_t>(metadata, objects[i].path_id);
        put_le<uint32_t>(metadata, static_cast<uint32_t>(cursor));
        put_le<uint32_t>(metadata, static_cast<uint32_t>(objects[i].data.size()));
        put_le<int32_t>(metadata, type_ids[i]);
        cursor += objects[i].data.size();
    }
    put_le<uint32_t>(metadata, 0); // scripts
    put_le<uint32_t>(metadata, 0); // externals
    append_cstr(metadata, "");     // user information

    const size_t data_offset = (20 + metadata.size() + 15) & ~size_t{15};
    const size_t file_size = data_offset + static_cast<size_t>(cursor);
    Bytes bytes;
    put_be<uint32_t>(bytes, static_cast<uint32_t>(metadata.size()));
    put_be<uint32_t>(bytes, static_cast<uint32_t>(file_size));
    put_be<uint32_t>(bytes, 17);
    put_be<uint32_t>(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(0);
    append_zeros(bytes, 3);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(data_offset, 0);
    for (const auto& object : objects) bytes.insert(bytes.end(), object.data.begin(), object.data.end());
    return bytes;
}

Bytes make_texture_object(const std::string& name, uint32_t width, uint32_t height,
                          const Bytes& pixels) {
    Bytes out;
    append_aligned_string(out, name);
    append_zeros(out, 5);
    append_zeros(out, 1);
    pad_to(out, 4);
    put_le<int32_t>(out, static_cast<int32_t>(width));
    put_le<int32_t>(out, static_cast<int32_t>(height));
    put_le<uint32_t>(out, 0); // skip 4 bytes
    put_le<int32_t>(out, 4);  // TextureFormat::RGBA32
    put_le<int32_t>(out, 1);  // mip count
    append_zeros(out, 1);     // >= 2.6 byte
    append_zeros(out, 1);     // >= 2019.3 byte
    append_zeros(out, 1);     // >= 2018.2 byte
    pad_to(out, 4);
    put_le<uint32_t>(out, 0); // >= 2018.2 skip
    append_zeros(out, 8);
    append_zeros(out, 24);
    put_le<uint32_t>(out, 0);
    put_le<uint32_t>(out, 0);
    put_le<uint32_t>(out, static_cast<uint32_t>(pixels.size()));
    out.insert(out.end(), pixels.begin(), pixels.end());
    pad_to(out, 4);
    return out;
}

Bytes make_text_asset_object(const std::string& name, const Bytes& script) {
    Bytes out;
    append_aligned_string(out, name);
    put_le<uint32_t>(out, static_cast<uint32_t>(script.size()));
    out.insert(out.end(), script.begin(), script.end());
    pad_to(out, 4);
    return out;
}

Bytes pattern_pixels(uint32_t width, uint32_t height) {
    Bytes pixels(static_cast<size_t>(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            pixels[i] = static_cast<uint8_t>((x * 17 + y * 5) & 0xFF);
            pixels[i + 1] = static_cast<uint8_t>((x * 3 + y * 29) & 0xFF);
            pixels[i + 2] = static_cast<uint8_t>((x * 11 + y * 7) & 0xFF);
            pixels[i + 3] = static_cast<uint8_t>(180 + ((x + y) & 63));
        }
    return pixels;
}

fs::path write_serialized_file(const TempDir& dir, const std::string& name,
                               const std::vector<SynthObject>& objects) {
    auto bytes = build_serialized("2019.4.0f1", 5, objects);
    auto path = dir.path / name;
    write_file(path, bytes);
    return path;
}

void write_chunked_text_assets(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(fs::is_directory(dir)) << dir;
    for (std::size_t i = 0; i < 4; ++i) {
        const std::string payload = "payload-" + std::to_string(i);
        const Bytes script(payload.begin(), payload.end());
        const Bytes bytes = build_serialized(
            "2019.4.0f1", 5,
            {{1, 49, make_text_asset_object("shared_name", script)}});
        write_file(dir / ("bundle_" + std::to_string(i) + ".assets"), bytes);
    }
}

void expect_deduplicated_text_assets(const fs::path& output_dir) {
    const fs::path text_dir = output_dir / "TextAsset";
    const std::array<std::string, 4> names = {
        "shared_name.txt", "shared_name_1.txt", "shared_name_2.txt", "shared_name_3.txt"};
    for (std::size_t i = 0; i < names.size(); ++i) {
        const fs::path path = text_dir / names[i];
        ASSERT_TRUE(fs::is_regular_file(path)) << path;
        const Bytes content = read_file(path);
        const std::string actual(content.begin(), content.end());
        EXPECT_EQ(actual, "payload-" + std::to_string(i)) << path;
    }
}

// ---------------------------------------------------------------------------
// PNG validation
// ---------------------------------------------------------------------------

uint32_t crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (unsigned k = 0; k < 8; ++k)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

bool validate_png(const fs::path& path, uint32_t expected_width, uint32_t expected_height) {
    const Bytes out = read_file(path);
    const std::array<uint8_t, 8> signature{137, 80, 78, 71, 13, 10, 26, 10};
    if (out.size() < 8 || !std::equal(signature.begin(), signature.end(), out.begin())) {
        ADD_FAILURE() << "invalid PNG signature: " << path;
        return false;
    }
    uint32_t width = 0, height = 0;
    Bytes idat;
    size_t pos = 8;
    bool saw_ihdr = false, saw_iend = false;
    while (pos + 12 <= out.size()) {
        const uint32_t len = io::read_be<uint32_t>(out.data() + pos);
        if (static_cast<size_t>(len) + 12 > out.size() - pos) {
            ADD_FAILURE() << "truncated PNG chunk in " << path;
            return false;
        }
        const std::string type(reinterpret_cast<const char*>(out.data() + pos + 4), 4);
        const uint32_t stored = io::read_be<uint32_t>(out.data() + pos + 8 + len);
        const uint32_t actual = crc32(out.data() + pos + 4, static_cast<size_t>(len) + 4);
        if (stored != actual) {
            ADD_FAILURE() << "CRC mismatch in " << type << " of " << path;
            return false;
        }
        const uint8_t* data = out.data() + pos + 8;
        if (type == "IHDR") {
            if (len != 13) {
                ADD_FAILURE() << "bad IHDR length";
                return false;
            }
            width = io::read_be<uint32_t>(data);
            height = io::read_be<uint32_t>(data + 4);
            if (data[8] != 8 || data[9] != 6) {
                ADD_FAILURE() << "expected 8-bit RGBA PNG";
                return false;
            }
            saw_ihdr = true;
        } else if (type == "IDAT") {
            idat.insert(idat.end(), data, data + len);
        } else if (type == "IEND") {
            saw_iend = true;
            if (len != 0) {
                ADD_FAILURE() << "non-empty IEND";
                return false;
            }
        }
        pos += static_cast<size_t>(len) + 12;
        if (saw_iend) break;
    }
    if (!saw_ihdr || !saw_iend || pos != out.size()) {
        ADD_FAILURE() << "incomplete PNG chunk stream in " << path;
        return false;
    }
    if (width != expected_width || height != expected_height) {
        ADD_FAILURE() << "unexpected PNG dimensions " << width << "x" << height;
        return false;
    }
    if (idat.empty()) {
        ADD_FAILURE() << "missing IDAT";
        return false;
    }
    const size_t scan_size = (static_cast<size_t>(width) * 4 + 1) * height;
    auto decompressed =
        compression::decompress(compression::CompressionType::Zlib, byte_view(idat), scan_size);
    if (!decompressed) {
        ADD_FAILURE() << "invalid zlib stream: " << decompressed.error().message;
        return false;
    }
    if (decompressed->size() != scan_size) {
        ADD_FAILURE() << "unexpected decompressed PNG size";
        return false;
    }
    return true;
}

} // namespace

// ===========================================================================
// PathSanitizer
// ===========================================================================

TEST(PathSanitizerTest, ComponentReplacesUnsafeCharactersAndReservedNames) {
    EXPECT_EQ(exp::PathSanitizer::component("valid name.png"), "valid name.png");
    EXPECT_EQ(exp::PathSanitizer::component("a/b:c*d?e\"f<g>h|i"), "a_b_c_d_e_f_g_h_i");
    EXPECT_EQ(exp::PathSanitizer::component(std::string("a\0b", 3)), "a_b");
    EXPECT_EQ(exp::PathSanitizer::component("\x01\x1f\x7f"), "___");
    EXPECT_EQ(exp::PathSanitizer::component(".."), "._");
    EXPECT_EQ(exp::PathSanitizer::component("file."), "file");
    EXPECT_EQ(exp::PathSanitizer::component("file   "), "file");
    EXPECT_EQ(exp::PathSanitizer::component("   "), "_");
    EXPECT_EQ(exp::PathSanitizer::component(""), "_");
    EXPECT_EQ(exp::PathSanitizer::component("CON"), "_CON");
    EXPECT_EQ(exp::PathSanitizer::component("con.txt"), "_con.txt");
    EXPECT_EQ(exp::PathSanitizer::component("PRN"), "_PRN");
    EXPECT_EQ(exp::PathSanitizer::component("nul"), "_nul");
    EXPECT_EQ(exp::PathSanitizer::component("AUX"), "_AUX");
    EXPECT_EQ(exp::PathSanitizer::component("COM1"), "_COM1");
    EXPECT_EQ(exp::PathSanitizer::component("com9.log"), "_com9.log");
    EXPECT_EQ(exp::PathSanitizer::component("LPT1"), "_LPT1");
    EXPECT_EQ(exp::PathSanitizer::component("CONIN$"), "_CONIN$");
    EXPECT_EQ(exp::PathSanitizer::component("CONOUT$"), "_CONOUT$");
    EXPECT_EQ(exp::PathSanitizer::component("COM10"), "COM10");
    EXPECT_EQ(exp::PathSanitizer::component("CON1"), "CON1");
    EXPECT_EQ(exp::PathSanitizer::component("CON "), "_CON");
    const std::string long_name(300, 'x');
    const std::string truncated = exp::PathSanitizer::component(long_name);
    EXPECT_EQ(truncated.size(), 180u);
    EXPECT_EQ(truncated, std::string(180, 'x'));
}

TEST(PathSanitizerTest, SanitizeRejectsEscapesAndNormalizesSafePaths) {
    auto simple = exp::PathSanitizer::sanitize("dir/sub/file.txt");
    ASSERT_TRUE(simple) << simple.error().message;
    EXPECT_EQ(simple->generic_string(), "dir/sub/file.txt");
    auto backslashes = exp::PathSanitizer::sanitize("dir\\sub\\file.txt");
    ASSERT_TRUE(backslashes);
    EXPECT_EQ(backslashes->generic_string(), "dir/sub/file.txt");
    auto dot = exp::PathSanitizer::sanitize("dir/./sub//file.txt");
    ASSERT_TRUE(dot);
    EXPECT_EQ(dot->generic_string(), "dir/sub/file.txt");
    auto reserved = exp::PathSanitizer::sanitize("dir/CON.txt");
    ASSERT_TRUE(reserved);
    EXPECT_EQ(reserved->generic_string(), "dir/_CON.txt");
    auto control = exp::PathSanitizer::sanitize("dir/\x01\x7f/file");
    ASSERT_TRUE(control);
    EXPECT_EQ(control->generic_string(), "dir/__/file");
    EXPECT_FALSE(control->is_absolute());

    const std::array<std::string, 13> invalid{
        "",
        "..",
        "../secret.txt",
        "a/../b",
        "a/..\\b",
        "a/..",
        ".",
        "/absolute/path",
        "\\absolute\\path",
        "C:/windows/path",
        "a:b",
        std::string("a\0b", 3),
        std::string(4097, 'x'),
    };
    for (const auto& path : invalid) {
        auto result = exp::PathSanitizer::sanitize(path);
        EXPECT_FALSE(result) << "expected rejection for path length " << path.size();
    }
}

// ===========================================================================
// DirectoryCache
// ===========================================================================

TEST(PathSanitizerTest, PreservesMultibyteUtf8AndTruncatesOnCodepointBoundary) {
    const std::string korean = "배경_테스트_강적";
    const std::string japanese = "テスト_背景";
    const std::string chinese = "繁體中文";

    for (const auto &sample : {korean, japanese, chinese}) {
        EXPECT_EQ(exp::PathSanitizer::component(sample), sample);
        const auto p = exp::PathSanitizer::utf8_path(sample);
        EXPECT_EQ(exp::PathSanitizer::path_to_utf8(p), sample);
        auto sanitized = exp::PathSanitizer::sanitize("dir/" + sample + ".json");
        ASSERT_TRUE(sanitized) << sanitized.error().message;
        EXPECT_EQ(exp::PathSanitizer::path_to_utf8(*sanitized), "dir/" + sample + ".json");
    }

    exp::ConflictTracker tracker;
    const auto base = exp::PathSanitizer::utf8_path("GameObject/" + korean + ".json");
    const auto first = tracker.unique(base);
    const auto second = tracker.unique(base);
    EXPECT_EQ(exp::PathSanitizer::path_to_utf8(first), "GameObject/" + korean + ".json");
    EXPECT_EQ(exp::PathSanitizer::path_to_utf8(second), "GameObject/" + korean + "_1.json");

    std::string long_korean = "A";
    for (int i = 0; i < 70; ++i)
        long_korean += "가";
    const std::string truncated = exp::PathSanitizer::component(long_korean);
    EXPECT_EQ(truncated.size(), 178u);
    EXPECT_EQ(truncated.front(), 'A');
    EXPECT_EQ(exp::PathSanitizer::path_to_utf8(exp::PathSanitizer::utf8_path(truncated)), truncated);

    const std::string invalid_utf8("\xff\xfe" "abc", 5);
    EXPECT_EQ(exp::PathSanitizer::component(invalid_utf8), "__abc");
    EXPECT_EQ(exp::PathSanitizer::path_to_utf8(exp::PathSanitizer::utf8_path(invalid_utf8)), "__abc");
}

TEST(DirectoryCacheTest, CreatesNestedDirectoriesAndCachesSuccess) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    exp::DirectoryCache cache;
    const fs::path nested = temp.path / "a" / "b" / "c";
    ASSERT_TRUE(cache.ensure(nested));
    EXPECT_TRUE(fs::is_directory(nested));
    ASSERT_TRUE(cache.ensure(nested));
    EXPECT_TRUE(fs::is_directory(nested));

    // A cached success does not touch the filesystem a second time.
    std::error_code ec;
    fs::remove_all(nested, ec);
    ASSERT_FALSE(ec);
    EXPECT_FALSE(fs::exists(nested));
    EXPECT_TRUE(cache.ensure(nested));
    EXPECT_FALSE(fs::exists(nested));

    auto empty = cache.ensure(fs::path{});
    ASSERT_FALSE(empty);
    EXPECT_EQ(empty.error().code, ErrorCode::CorruptData);
    auto embedded_nul = cache.ensure(fs::path(std::string("bad\0dir", 7)));
    ASSERT_FALSE(embedded_nul);
}

TEST(DirectoryCacheTest, RejectsFilesAndSymlinksInPath) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const fs::path regular = temp.path / "regular-file";
    write_file(regular, Bytes{1, 2, 3});
    exp::DirectoryCache cache;
    auto file_result = cache.ensure(regular);
    ASSERT_FALSE(file_result);
    EXPECT_EQ(file_result.error().code, ErrorCode::CorruptData);
    auto child_result = cache.ensure(regular / "child");
    ASSERT_FALSE(child_result);

    const fs::path real = temp.path / "real";
    ASSERT_TRUE(fs::create_directory(real));
    const fs::path link = temp.path / "link";
    std::error_code ec;
    fs::create_directory_symlink(real, link, ec);
    if (!ec) {
        exp::DirectoryCache fresh;
        auto symlink_result = fresh.ensure(link / "nested");
        ASSERT_FALSE(symlink_result);
        EXPECT_EQ(symlink_result.error().code, ErrorCode::CorruptData);
    }
}

TEST(DirectoryCacheTest, HandlesConcurrentEnsureCalls) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    exp::DirectoryCache cache;
    const fs::path shared = temp.path / "shared" / "leaf";
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (unsigned i = 0; i < 16; ++i) {
                if (!cache.ensure(shared)) ++failures;
                const fs::path unique = temp.path / "workers" / ("t" + std::to_string(t)) /
                                        ("d" + std::to_string(i % 4));
                if (!cache.ensure(unique)) ++failures;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(failures.load(), 0);
    EXPECT_TRUE(fs::is_directory(shared));
    for (unsigned t = 0; t < 8; ++t)
        EXPECT_TRUE(fs::is_directory(temp.path / "workers" / ("t" + std::to_string(t)) / "d3"));
}

// ===========================================================================
// ConflictTracker
// ===========================================================================

TEST(ConflictTrackerTest, DeduplicatesDeterministicallyAndCaseInsensitively) {
    exp::ConflictTracker tracker;
    const fs::path original = fs::path("dir") / "texture.png";
    EXPECT_EQ(tracker.unique(original), original);
    EXPECT_EQ(tracker.unique(original), fs::path("dir") / "texture_1.png");
    EXPECT_EQ(tracker.unique(original), fs::path("dir") / "texture_2.png");

    exp::ConflictTracker case_tracker;
    EXPECT_EQ(case_tracker.unique(fs::path("Dir") / "Image.PNG"),
              fs::path("Dir") / "Image.PNG");
    EXPECT_EQ(case_tracker.unique(fs::path("dir") / "image.png"),
              fs::path("dir") / "image_1.png");
    EXPECT_EQ(case_tracker.unique(fs::path("DIR") / "IMAGE.PNG"),
              fs::path("DIR") / "IMAGE_2.PNG");

    exp::ConflictTracker multi_extension;
    EXPECT_EQ(multi_extension.unique(fs::path("mesh.tar.gz")), fs::path("mesh.tar.gz"));
    EXPECT_EQ(multi_extension.unique(fs::path("mesh.tar.gz")), fs::path("mesh.tar_1.gz"));

    exp::ConflictTracker preexisting;
    EXPECT_EQ(preexisting.unique(fs::path("a.png")), fs::path("a.png"));
    EXPECT_EQ(preexisting.unique(fs::path("a_1.png")), fs::path("a_1.png"));
    EXPECT_EQ(preexisting.unique(fs::path("a.png")), fs::path("a_2.png"));
}

TEST(ConflictTrackerTest, IsThreadSafeAndAssignsUniqueNames) {
    exp::ConflictTracker tracker;
    constexpr size_t thread_count = 16;
    std::vector<std::vector<std::string>> results(thread_count);
    std::vector<std::thread> threads;
    for (size_t t = 0; t < thread_count; ++t) {
        threads.emplace_back([&, t] {
            results[t].push_back(tracker.unique(fs::path("same.txt")).generic_string());
        });
    }
    for (auto& thread : threads) thread.join();
    std::set<std::string> names;
    for (const auto& thread_results : results)
        for (const auto& name : thread_results) names.insert(name);
    EXPECT_EQ(names.size(), thread_count);
    EXPECT_TRUE(names.contains("same.txt"));
    for (size_t i = 1; i < thread_count; ++i)
        EXPECT_TRUE(names.contains("same_" + std::to_string(i) + ".txt"));
}

// ===========================================================================
// PipelineExporter
// ===========================================================================

TEST(PipelineExporterTest, PassThroughPreservesRawAndTextAssetBytesExactly) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const Bytes pixels = pattern_pixels(2, 2);
    const Bytes texture_object = make_texture_object("RawTexture", 2, 2, pixels);
    const Bytes script{'H', 'i', 0, '!', '\n'};
    const Bytes text_object = make_text_asset_object("Notes", script);
    const auto file = write_serialized_file(
        temp, "assets.assets",
        {{1, 28, texture_object}, {2, 49, text_object}});

    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(file);
    ASSERT_TRUE(loaded) << loaded.error().message;

    exp::ExportOptions options;
    options.output_dir = temp.path / "out";
    options.format = "raw";
    options.threads = 1;
    options.io_threads = 1;
    options.memory_limit_bytes = 32u << 20;
    auto report = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(report) << report.error().message;
    EXPECT_EQ(report->exported, 2u);
    EXPECT_EQ(report->failed, 0u);
    EXPECT_EQ(report->skipped, 0u);
    EXPECT_EQ(report->pass_through_count, 2u);
    EXPECT_EQ(report->bytes_written, texture_object.size() + script.size());
    EXPECT_EQ(report->bytes_read, texture_object.size() + script.size());

    const fs::path raw_path = options.output_dir / "Texture2D" / "RawTexture.bin";
    const fs::path text_path = options.output_dir / "TextAsset" / "Notes.txt";
    ASSERT_TRUE(fs::is_regular_file(raw_path));
    ASSERT_TRUE(fs::is_regular_file(text_path));
    EXPECT_EQ(read_file(raw_path), texture_object);
    EXPECT_EQ(read_file(text_path), script);
}

TEST(PipelineExporterTest, SkipExistingSkipsRewriteOnSecondPass) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const Bytes script_a{'a', 'l', 'p', 'h', 'a'};
    const Bytes script_b{'b', 'e', 't', 'a'};
    const auto file = write_serialized_file(
        temp, "assets.assets",
        {{1, 49, make_text_asset_object("First", script_a)},
         {2, 49, make_text_asset_object("Second", script_b)}});

    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(file);
    ASSERT_TRUE(loaded) << loaded.error().message;

    exp::ExportOptions options;
    options.output_dir = temp.path / "out";
    options.threads = 1;
    options.io_threads = 1;
    options.memory_limit_bytes = 32u << 20;
    auto first = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(first) << first.error().message;
    EXPECT_EQ(first->exported, 2u);
    EXPECT_EQ(first->skipped, 0u);
    EXPECT_EQ(first->failed, 0u);
    EXPECT_EQ(first->bytes_written, script_a.size() + script_b.size());
    const fs::path first_path = options.output_dir / "TextAsset" / "First.txt";
    const fs::path second_path = options.output_dir / "TextAsset" / "Second.txt";
    ASSERT_TRUE(fs::is_regular_file(first_path));
    ASSERT_TRUE(fs::is_regular_file(second_path));
    const Bytes first_before = read_file(first_path);
    const Bytes second_before = read_file(second_path);

    options.skip_existing = true;
    auto second = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(second) << second.error().message;
    EXPECT_EQ(second->exported, 0u);
    EXPECT_EQ(second->skipped, 2u);
    EXPECT_EQ(second->failed, 0u);
    EXPECT_EQ(second->bytes_written, 0u);
    EXPECT_EQ(second->bytes_read, 0u);
    EXPECT_EQ(second->pass_through_count, 0u);
    EXPECT_EQ(read_file(first_path), first_before);
    EXPECT_EQ(read_file(second_path), second_before);

    // Missing outputs are still written while existing ones are skipped.
    std::error_code ec;
    fs::remove(first_path, ec);
    ASSERT_FALSE(ec);
    auto third = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(third) << third.error().message;
    EXPECT_EQ(third->exported, 1u);
    EXPECT_EQ(third->skipped, 1u);
    EXPECT_EQ(third->failed, 0u);
    EXPECT_EQ(third->bytes_written, script_a.size());
    EXPECT_TRUE(fs::is_regular_file(first_path));
    EXPECT_EQ(read_file(first_path), script_a);
}

TEST(PipelineExporterTest, TightMemoryBudgetAppliesBackpressureAndStaysWithinLimit) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    std::vector<SynthObject> objects;
    for (unsigned i = 0; i < 8; ++i) {
        objects.push_back({static_cast<int64_t>(i + 1), 28,
                           make_texture_object("Mem" + std::to_string(i), 4, 4, pattern_pixels(4, 4))});
    }
    const auto file = write_serialized_file(temp, "assets.assets", objects);
    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(file);
    ASSERT_TRUE(loaded) << loaded.error().message;

    exp::ExportOptions options;
    options.output_dir = temp.path / "out";
    options.format = "png";
    options.preset = exp::ExportPreset::Balanced;
    options.threads = 2;
    options.io_threads = 2;
    options.memory_limit_bytes = 4u << 20;
    auto report = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(report) << report.error().message;
    EXPECT_EQ(report->exported, 8u);
    EXPECT_EQ(report->failed, 0u);
    EXPECT_EQ(report->skipped, 0u);
    EXPECT_TRUE(report->errors.empty());
    EXPECT_LE(report->peak_budget_bytes, options.memory_limit_bytes);
    EXPECT_GE(report->peak_budget_bytes, size_t{3} << 20);
    for (unsigned i = 0; i < 8; ++i) {
        const fs::path path =
            options.output_dir / "Texture2D" / ("Mem" + std::to_string(i) + ".png");
        ASSERT_TRUE(fs::is_regular_file(path)) << path;
        EXPECT_TRUE(validate_png(path, 4, 4)) << path;
    }
}

TEST(PipelineExporterTest, CorruptAssetFailsGracefullyWithoutAbortingBatch) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const auto file = write_serialized_file(
        temp, "assets.assets",
        {{1, 28, make_texture_object("GoodA", 2, 2, pattern_pixels(2, 2))},
         {2, 28, make_texture_object("Broken", 2, 2, Bytes{0xAA})},
         {3, 28, make_texture_object("GoodB", 2, 2, pattern_pixels(2, 2))}});
    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(file);
    ASSERT_TRUE(loaded) << loaded.error().message;

    exp::ExportOptions options;
    options.output_dir = temp.path / "out";
    options.format = "png";
    options.threads = 2;
    options.io_threads = 2;
    options.memory_limit_bytes = 32u << 20;
    auto report = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(report) << report.error().message;
    EXPECT_EQ(report->exported, 2u);
    EXPECT_EQ(report->failed, 1u);
    ASSERT_EQ(report->errors.size(), 1u);
    EXPECT_NE(report->errors[0].find("Texture2D"), std::string::npos);
    const fs::path good_a = options.output_dir / "Texture2D" / "GoodA.png";
    const fs::path broken = options.output_dir / "Texture2D" / "Broken.png";
    const fs::path good_b = options.output_dir / "Texture2D" / "GoodB.png";
    EXPECT_TRUE(fs::is_regular_file(good_a));
    EXPECT_FALSE(fs::exists(broken));
    EXPECT_TRUE(fs::is_regular_file(good_b));
    EXPECT_TRUE(validate_png(good_a, 2, 2));
    EXPECT_TRUE(validate_png(good_b, 2, 2));
}

TEST(PipelineExporterTest, PresetsExportValidPngFiles) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const auto file = write_serialized_file(
        temp, "assets.assets",
        {{1, 28, make_texture_object("PresetTexture", 12, 9, pattern_pixels(12, 9))}});
    struct PresetCase {
        exp::ExportPreset preset;
        const char* name;
    };
    for (const auto& test_case : std::array<PresetCase, 3>{{
             {exp::ExportPreset::Fast, "fast"},
             {exp::ExportPreset::Balanced, "balanced"},
             {exp::ExportPreset::Small, "small"},
         }}) {
        unity::AssetDatabase db(core::MemoryBudget(64u << 20));
        auto loaded = db.load(file);
        ASSERT_TRUE(loaded) << loaded.error().message;

        exp::ExportOptions options;
        options.output_dir = temp.path / test_case.name;
        options.format = "png";
        options.preset = test_case.preset;
        options.threads = 1;
        options.io_threads = 1;
        options.memory_limit_bytes = 32u << 20;
        auto report = exp::PipelineExporter::run(db, options);
        ASSERT_TRUE(report) << report.error().message;
        EXPECT_EQ(report->exported, 1u) << test_case.name;
        EXPECT_EQ(report->failed, 0u) << test_case.name;
        const fs::path path = options.output_dir / "Texture2D" / "PresetTexture.png";
        ASSERT_TRUE(fs::is_regular_file(path)) << test_case.name;
        EXPECT_TRUE(validate_png(path, 12, 9)) << test_case.name;
        EXPECT_EQ(report->bytes_written, static_cast<uint64_t>(fs::file_size(path)));
    }
}

TEST(PipelineExporterTest, ExportDirectoryChunksAndDeduplicatesSameNameTextAssets) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const fs::path input_dir = temp.path / "input";
    write_chunked_text_assets(input_dir);

    struct ChunkCase {
        const char* name;
        size_t max_files_per_chunk;
        size_t max_index_bytes_per_chunk;
    };
    const std::array<ChunkCase, 2> cases = {{
        {"by_file_count", 1, 128u << 20},
        {"by_index_bytes", 100, 1},
    }};
    for (const auto& test_case : cases) {
        exp::ExportOptions options;
        options.output_dir = temp.path / test_case.name;
        options.format = "raw";
        options.threads = 1;
        options.io_threads = 1;
        options.memory_limit_bytes = 32u << 20;
        exp::ChunkedExportOptions chunk_opts;
        chunk_opts.max_files_per_chunk = test_case.max_files_per_chunk;
        chunk_opts.max_index_bytes_per_chunk = test_case.max_index_bytes_per_chunk;
        chunk_opts.index_limit_bytes = 16u << 20;
        auto report = exp::PipelineExporter::export_directory(input_dir, options, chunk_opts);
        ASSERT_TRUE(report) << test_case.name << ": " << report.error().message;
        EXPECT_EQ(report->exported, 4u) << test_case.name;
        EXPECT_EQ(report->failed, 0u) << test_case.name;
        EXPECT_EQ(report->skipped, 0u) << test_case.name;
        EXPECT_TRUE(report->errors.empty()) << test_case.name;
        expect_deduplicated_text_assets(options.output_dir);
    }
}

TEST(PipelineExporterTest, ExportDirectoryPropagatesTinyIndexLimit) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    const fs::path input_dir = temp.path / "input";
    write_chunked_text_assets(input_dir);

    exp::ExportOptions options;
    options.output_dir = temp.path / "out";
    options.format = "raw";
    options.threads = 1;
    options.io_threads = 1;
    options.memory_limit_bytes = 32u << 20;
    exp::ChunkedExportOptions chunk_opts;
    chunk_opts.max_files_per_chunk = 4;
    chunk_opts.max_index_bytes_per_chunk = 1;
    chunk_opts.index_limit_bytes = 1;
    auto report = exp::PipelineExporter::export_directory(input_dir, options, chunk_opts);
    ASSERT_FALSE(report.has_value());
    EXPECT_EQ(report.error().code, ErrorCode::LimitExceeded);
}

namespace {

void append_minimal_sprite_geometry_v6000(Bytes& out) {
    put_le<uint32_t>(out, 0); // m_SubMeshes count (48-byte entries)
    put_le<uint32_t>(out, 0); // vertex data size
    pad_to(out, 4);
    append_zeros(out, 4);     // vertex count and legacy channel mask (v>=2018)
    put_le<uint32_t>(out, 0); // m_Channels count
    put_le<uint32_t>(out, 0); // index buffer size
    pad_to(out, 4);
    put_le<uint32_t>(out, 0); // v>=2018 64-byte block count
    // v>=6000.5 skip_blend_shapes counts.
    put_le<uint32_t>(out, 0);
    put_le<uint32_t>(out, 0);
    put_le<uint32_t>(out, 0);
    put_le<uint32_t>(out, 0);
}

Bytes make_texture_object_v6000(const std::string& name, uint32_t width, uint32_t height,
                                const Bytes& pixels) {
    Bytes out;
    append_aligned_string(out, name);
    append_zeros(out, 1); // v2020.2 byte; no pre-2023.2 skip for 6000.6
    pad_to(out, 4);
    put_le<int32_t>(out, static_cast<int32_t>(width));
    put_le<int32_t>(out, static_cast<int32_t>(height));
    put_le<uint32_t>(out, 0); // m_CompleteImageSize
    put_le<uint32_t>(out, 0); // v2020 skip
    put_le<int32_t>(out, 4);  // TextureFormat::RGBA32
    put_le<int32_t>(out, 1);  // mip count
    append_zeros(out, 3);     // v2.6, v2020, v2019.3 flags
    pad_to(out, 4);           // v2022.2 align before m_MipmapLimitGroupName
    append_aligned_string(out, "");
    append_zeros(out, 1); // v2018.2 flag
    pad_to(out, 4);
    append_zeros(out, 4); // v2018.2 skip
    append_zeros(out, 8);
    append_zeros(out, 24);
    append_zeros(out, 4); // v>=3 skip
    append_zeros(out, 4); // v>=3.5 skip
    put_le<uint32_t>(out, 0); // empty m_PlatformBlob
    put_le<uint32_t>(out, static_cast<uint32_t>(pixels.size()));
    out.insert(out.end(), pixels.begin(), pixels.end());
    pad_to(out, 4);
    return out;
}

Bytes make_sprite_object_v6000(const std::string& name,
                               const std::array<uint8_t, 24>& render_data_key,
                               int64_t atlas_path_id, int64_t texture_path_id,
                               const std::array<float, 4>& texture_rect) {
    Bytes out;
    append_aligned_string(out, name);
    for (const float value : std::array<float, 4>{1.0f, 1.0f, 7.0f, 7.0f})
        put_le<float>(out, value);
    for (const float value : std::array<float, 2>{0.0f, 0.0f}) put_le<float>(out, value);
    for (int i = 0; i < 4; ++i) put_le<float>(out, 0.0f);
    put_le<float>(out, 100.0f);
    for (const float value : std::array<float, 2>{0.5f, 0.5f}) put_le<float>(out, value);
    put_le<uint32_t>(out, 0); // skip(4)
    pad_to(out, 4);
    out.insert(out.end(), render_data_key.begin(), render_data_key.end());
    put_le<uint32_t>(out, 0); // m_SpriteBone/string list
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, atlas_path_id);
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, texture_path_id);
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, 0); // alpha texture pointer
    put_le<uint32_t>(out, 0); // secondary texture count
    append_minimal_sprite_geometry_v6000(out);
    for (const float value : texture_rect) put_le<float>(out, value);
    append_zeros(out, 16); // textureRectOffset, atlasRectOffset
    put_le<uint32_t>(out, 0); // settingsRaw
    append_zeros(out, 16);    // uvTransform
    put_le<float>(out, 1.0f); // downscaleMultiplier
    return out;
}

Bytes make_sprite_atlas_object_v6000(const std::string& name,
                                     const std::array<uint8_t, 24>& sprite_key,
                                     const std::array<uint8_t, 24>& decoy_key,
                                     int64_t decoy_texture_id, int64_t target_texture_id,
                                     const std::array<float, 4>& target_rect) {
    Bytes out;
    append_aligned_string(out, name);
    put_le<uint32_t>(out, 2); // m_RenderDataMap count
    // First entry is skipped; its SecondarySpriteTexture uses an aligned name and
    // its 6000.6 spriteInstanceData block must also be skipped wholesale.
    out.insert(out.end(), decoy_key.begin(), decoy_key.end());
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, decoy_texture_id);
    append_zeros(out, 12);
    append_zeros(out, 56);
    put_le<uint32_t>(out, 1); // m_SecondarySpriteTextures count
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, 0);
    append_aligned_string(out, "SecondaryName");
    append_aligned_string(out, "SpriteInstance");
    append_zeros(out, 48);
    append_minimal_sprite_geometry_v6000(out);
    put_le<uint32_t>(out, 0); // bones count
    put_le<uint32_t>(out, 0); // shapes count
    // Second entry matches the sprite key and supplies its texture and crop rect.
    out.insert(out.end(), sprite_key.begin(), sprite_key.end());
    put_le<int32_t>(out, 0);
    put_le<int64_t>(out, target_texture_id);
    append_zeros(out, 12);
    for (const float value : target_rect) put_le<float>(out, value);
    return out;
}

} // namespace

TEST(PipelineExporterTest, SpriteAtlasCropsSecondEntryAfterSecondaryAndInstanceData) {
    TempDir temp;
    ASSERT_FALSE(temp.path.empty());
    constexpr uint32_t width = 8, height = 8;
    Bytes texture_a(4 * 4 * 4);
    for (size_t i = 0; i < texture_a.size(); i += 4) {
        texture_a[i] = 200;
        texture_a[i + 1] = 10;
        texture_a[i + 2] = 20;
        texture_a[i + 3] = 255;
    }
    Bytes texture_b(static_cast<size_t>(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            texture_b[i] = static_cast<uint8_t>(x * 10);
            texture_b[i + 1] = static_cast<uint8_t>(y * 10);
            texture_b[i + 2] = static_cast<uint8_t>((x + y) * 5);
            texture_b[i + 3] = 255;
        }
    }
    std::array<uint8_t, 24> target_key{};
    std::array<uint8_t, 24> decoy_key{};
    for (size_t i = 0; i < target_key.size(); ++i) {
        target_key[i] = static_cast<uint8_t>(0x80 + i);
        decoy_key[i] = static_cast<uint8_t>(0x10 + i);
    }
    const std::array<float, 4> sprite_texture_rect{0.0f, 0.0f, 1.0f, 1.0f};
    const std::array<float, 4> target_rect{2.0f, 3.0f, 4.0f, 2.0f};
    const Bytes texture_a_object = make_texture_object_v6000("DecoyTexture", 4, 4, texture_a);
    const Bytes texture_b_object =
        make_texture_object_v6000("TargetTexture", width, height, texture_b);
    const Bytes atlas_object = make_sprite_atlas_object_v6000(
        "MyAtlas", target_key, decoy_key, 1, 2, target_rect);
    const Bytes sprite_object = make_sprite_object_v6000(
        "MySprite", target_key, 20, 1, sprite_texture_rect);
    const Bytes bytes = build_serialized(
        "6000.6.0a3", 5,
        {{1, 28, texture_a_object},
         {2, 28, texture_b_object},
         {20, 687078895, atlas_object},
         {30, 213, sprite_object}});
    const fs::path path = temp.path / "sprite_atlas.assets";
    write_file(path, bytes);

    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(path);
    ASSERT_TRUE(loaded) << loaded.error().message;
    const unity::AssetRecord* sprite_record = nullptr;
    for (const auto& record : db.records())
        if (record.class_id == 213) sprite_record = &record;
    ASSERT_NE(sprite_record, nullptr);
    auto sprite_object_result = db.object(sprite_record->asset_id);
    ASSERT_TRUE(sprite_object_result) << sprite_object_result.error().message;
    ASSERT_TRUE(std::holds_alternative<unity::Sprite>((*sprite_object_result)->value));
    const auto& sprite = std::get<unity::Sprite>((*sprite_object_result)->value);
    EXPECT_TRUE(sprite.has_texture_rect);
    EXPECT_EQ(sprite.texture_rect, sprite_texture_rect);
    EXPECT_EQ(sprite.render_data_key,
              std::vector<uint8_t>(target_key.begin(), target_key.end()));

    auto preview = exp::PipelineExporter::preview(db, *sprite_record);
    ASSERT_TRUE(preview) << preview.error().message;
    EXPECT_EQ(preview->width, 4u);
    EXPECT_EQ(preview->height, 2u);
    auto pixel_at_xy = [&](uint32_t x, uint32_t y) {
        const size_t i = (static_cast<size_t>(y) * preview->width + x) * 4;
        return std::array<uint8_t, 4>{preview->rgba[i], preview->rgba[i + 1],
                                      preview->rgba[i + 2], preview->rgba[i + 3]};
    };
    for (uint32_t oy = 0; oy < 2; ++oy) {
        const uint32_t raw_y = 3 + 2 - 1 - oy;
        for (uint32_t ox = 0; ox < 4; ++ox) {
            const uint32_t x = 2 + ox;
            const std::array<uint8_t, 4> expected{
                static_cast<uint8_t>(x * 10), static_cast<uint8_t>(raw_y * 10),
                static_cast<uint8_t>((x + raw_y) * 5), 255};
            EXPECT_EQ(pixel_at_xy(ox, oy), expected) << "pixel (" << ox << ", " << oy << ")";
        }
    }

    exp::ExportOptions options;
    options.output_dir = temp.path / "out";
    options.format = "png";
    options.type_filter = "Sprite";
    options.threads = 1;
    options.io_threads = 1;
    options.memory_limit_bytes = 32u << 20;
    auto report = exp::PipelineExporter::run(db, options);
    ASSERT_TRUE(report) << report.error().message;
    EXPECT_EQ(report->exported, 1u);
    EXPECT_EQ(report->failed, 0u);
    const fs::path output_path = options.output_dir / "Sprite" / "MySprite.png";
    ASSERT_TRUE(fs::is_regular_file(output_path));
    EXPECT_TRUE(validate_png(output_path, 4, 2));
}
