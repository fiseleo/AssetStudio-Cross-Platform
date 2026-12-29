#include <gtest/gtest.h>

#include "core/Error.hpp"
#include "core/ThreadPool.hpp"
#include "io/BinaryReader.hpp"
#include "io/BoundedFdCache.hpp"
#include "io/DirectoryScanner.hpp"
#include "io/Endian.hpp"
#include "io/IoBackend.hpp"
#include "io/MemoryMappedFile.hpp"
#include "io/TieredFileReader.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
namespace core = assetstudio::core;
namespace io = assetstudio::io;
using core::ErrorCode;

constexpr std::size_t kKiB = std::size_t{1024};
constexpr std::size_t kMiB = std::size_t{1024} * kKiB;
constexpr std::size_t kDefaultThreshold = std::size_t{64} * kKiB;

std::string unique_id() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto thread_hash = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    return std::to_string(now) + "_" + std::to_string(counter.fetch_add(1)) + "_" +
           std::to_string(thread_hash);
}

std::span<const std::byte> as_byte_span(std::string_view text) {
    return std::as_bytes(std::span<const char>(text.data(), text.size()));
}

std::vector<std::byte> to_bytes(std::string_view text) {
    const auto bytes = as_byte_span(text);
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

std::vector<std::byte> make_pattern(std::size_t size, std::uint8_t seed = 0) {
    std::vector<std::byte> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        const auto mixed = (i * std::size_t{131} + static_cast<std::size_t>(seed)) &
                           std::size_t{0xFF};
        data[i] = static_cast<std::byte>(mixed);
    }
    return data;
}

void expect_bytes_equal(std::span<const std::byte> actual,
                        std::span<const std::byte> expected) {
    ASSERT_EQ(actual.size(), expected.size());
    EXPECT_TRUE(std::equal(actual.begin(), actual.end(), expected.begin()));
}

template<class T>
void append_scalar_le(std::vector<std::byte>& out, T value) {
    std::array<std::byte, sizeof(T)> bytes{};
    io::write_le(bytes.data(), value);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

template<class T>
void append_scalar_be(std::vector<std::byte>& out, T value) {
    std::array<std::byte, sizeof(T)> bytes{};
    io::write_be(bytes.data(), value);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

class TempDirTest : public ::testing::Test {
protected:
    void SetUp() override {
        temp_dir_ = fs::temp_directory_path() / ("assetstudio_io_tests_" + unique_id());
        std::error_code ec;
        fs::create_directories(temp_dir_, ec);
        ASSERT_FALSE(ec) << "create_directories failed: " << ec.message();
        ASSERT_TRUE(fs::is_directory(temp_dir_));
    }

    void TearDown() override {
        if (temp_dir_.empty()) return;
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
        if (fs::exists(temp_dir_)) {
            ec.clear();
            fs::remove_all(temp_dir_, ec);
        }
    }

    fs::path write_file(const fs::path& path, std::span<const std::byte> data) {
        std::error_code ec;
        if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            EXPECT_TRUE(out.good()) << "failed to open " << path;
            return path;
        }
        if (!data.empty())
            out.write(reinterpret_cast<const char*>(data.data()),
                      static_cast<std::streamsize>(data.size()));
        out.close();
        EXPECT_TRUE(out.good()) << "failed to write " << path;
        return path;
    }

    fs::path write_text(const fs::path& path, std::string_view text) {
        return write_file(path, as_byte_span(text));
    }

    fs::path temp_dir_;
};

class WritableFile {
public:
    explicit WritableFile(const fs::path& path) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
#else
        handle_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
                         static_cast<::mode_t>(0600));
#endif
    }

    ~WritableFile() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        if (handle_ >= 0) ::close(handle_);
#endif
    }

    WritableFile(const WritableFile&) = delete;
    WritableFile& operator=(const WritableFile&) = delete;

    bool valid() const noexcept {
#ifdef _WIN32
        return handle_ != INVALID_HANDLE_VALUE;
#else
        return handle_ >= 0;
#endif
    }

    io::NativeHandle handle() const noexcept { return handle_; }

private:
#ifdef _WIN32
    io::NativeHandle handle_ = INVALID_HANDLE_VALUE;
#else
    io::NativeHandle handle_ = -1;
#endif
};

io::NativeHandle invalid_native_handle() noexcept {
#ifdef _WIN32
    return INVALID_HANDLE_VALUE;
#else
    return -1;
#endif
}

} // namespace

// ---------------------------------------------------------------------------
// Endian
// ---------------------------------------------------------------------------

TEST(EndianTest, LittleAndBigEndianByteLayouts) {
    std::array<std::byte, 4> le{};
    std::array<std::byte, 4> be{};
    io::write_le(le.data(), std::uint32_t{0x11223344u});
    io::write_be(be.data(), std::uint32_t{0x11223344u});

    EXPECT_EQ(std::to_integer<unsigned>(le[0]), 0x44u);
    EXPECT_EQ(std::to_integer<unsigned>(le[1]), 0x33u);
    EXPECT_EQ(std::to_integer<unsigned>(le[2]), 0x22u);
    EXPECT_EQ(std::to_integer<unsigned>(le[3]), 0x11u);
    EXPECT_EQ(std::to_integer<unsigned>(be[0]), 0x11u);
    EXPECT_EQ(std::to_integer<unsigned>(be[1]), 0x22u);
    EXPECT_EQ(std::to_integer<unsigned>(be[2]), 0x33u);
    EXPECT_EQ(std::to_integer<unsigned>(be[3]), 0x44u);

    EXPECT_EQ(io::read_le<std::uint32_t>(le.data()), std::uint32_t{0x11223344u});
    EXPECT_EQ(io::read_be<std::uint32_t>(be.data()), std::uint32_t{0x11223344u});
}

TEST(EndianTest, RoundTripsAllScalarWidthsAndUnalignedAccess) {
    std::array<std::byte, 32> buffer{};

    for (const std::size_t offset :
         {std::size_t{0}, std::size_t{1}, std::size_t{3}, std::size_t{7}}) {
        io::write_le(buffer.data() + offset, std::uint16_t{0xA1B2u});
        EXPECT_EQ(io::read_le<std::uint16_t>(buffer.data() + offset),
                  std::uint16_t{0xA1B2u});
        io::write_be(buffer.data() + offset, std::uint16_t{0xA1B2u});
        EXPECT_EQ(io::read_be<std::uint16_t>(buffer.data() + offset),
                  std::uint16_t{0xA1B2u});
    }

    const std::uint64_t value64 = 0x0123456789ABCDEFull;
    io::write_le(buffer.data() + 1, value64);
    EXPECT_EQ(io::read_le<std::uint64_t>(buffer.data() + 1), value64);
    io::write_be(buffer.data() + 1, value64);
    EXPECT_EQ(io::read_be<std::uint64_t>(buffer.data() + 1), value64);

    const std::int32_t signed32 = -0x1234567;
    io::write_le(buffer.data(), signed32);
    EXPECT_EQ(io::read_le<std::int32_t>(buffer.data()), signed32);
    io::write_be(buffer.data(), signed32);
    EXPECT_EQ(io::read_be<std::int32_t>(buffer.data()), signed32);

    const float float_value = -123.5f;
    io::write_le(buffer.data() + 2, float_value);
    EXPECT_EQ(std::bit_cast<std::uint32_t>(
                  io::read_le<float>(buffer.data() + 2)),
              std::bit_cast<std::uint32_t>(float_value));

    const double double_value = 3.141592653589793;
    io::write_be(buffer.data() + 4, double_value);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(
                  io::read_be<double>(buffer.data() + 4)),
              std::bit_cast<std::uint64_t>(double_value));
}

TEST(EndianTest, SwapBytesInvolutionAndNativeOrder) {
    EXPECT_EQ(io::swap_bytes(io::swap_bytes(std::uint32_t{0x12345678u})),
              std::uint32_t{0x12345678u});
    EXPECT_EQ(io::swap_bytes(std::uint16_t{0x1234u}), std::uint16_t{0x3412u});
    EXPECT_EQ(io::swap_bytes(std::uint64_t{0x0102030405060708ull}),
              std::uint64_t{0x0807060504030201ull});

    const std::uint32_t value = 0xDEADBEEFu;
    std::array<std::byte, 4> native{};
    io::write_endian(native.data(), value, std::endian::native);
    EXPECT_EQ(io::read_endian<std::uint32_t>(native.data(), std::endian::native),
              value);

    static_assert(io::BinaryScalar<std::uint32_t>);
    static_assert(io::BinaryScalar<float>);
    static_assert(!io::BinaryScalar<bool>);
    static_assert(!io::BinaryScalar<const std::uint32_t>);
}

// ---------------------------------------------------------------------------
// BinaryReader
// ---------------------------------------------------------------------------

TEST(BinaryReaderTest, ReadsPrimitivesAccordingToOrder) {
    std::vector<std::byte> data;
    append_scalar_le(data, std::uint8_t{0xABu});
    append_scalar_le(data, std::int16_t{-1234});
    append_scalar_le(data, std::uint32_t{0xDEADBEEFu});
    append_scalar_le(data, std::uint64_t{0x0123456789ABCDEFull});
    append_scalar_le(data, 1.5f);
    append_scalar_le(data, -2.25);

    io::BinaryReader reader(data);
    EXPECT_EQ(reader.size(), data.size());
    EXPECT_EQ(reader.pos(), std::size_t{0});
    EXPECT_EQ(reader.remaining(), data.size());

    auto u8 = reader.read<std::uint8_t>();
    ASSERT_TRUE(u8.has_value());
    EXPECT_EQ(*u8, 0xABu);

    auto i16 = reader.read<std::int16_t>();
    ASSERT_TRUE(i16.has_value());
    EXPECT_EQ(*i16, -1234);

    auto u32 = reader.read<std::uint32_t>();
    ASSERT_TRUE(u32.has_value());
    EXPECT_EQ(*u32, 0xDEADBEEFu);

    auto u64 = reader.read<std::uint64_t>();
    ASSERT_TRUE(u64.has_value());
    EXPECT_EQ(*u64, 0x0123456789ABCDEFull);

    auto f = reader.read<float>();
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(std::bit_cast<std::uint32_t>(*f), std::bit_cast<std::uint32_t>(1.5f));

    auto d = reader.read<double>();
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(std::bit_cast<std::uint64_t>(*d),
              std::bit_cast<std::uint64_t>(-2.25));

    EXPECT_EQ(reader.pos(), data.size());
    EXPECT_EQ(reader.remaining(), std::size_t{0});

    auto eof = reader.read<std::uint32_t>();
    ASSERT_FALSE(eof.has_value());
    EXPECT_EQ(eof.error().code, ErrorCode::EndOfFile);
    EXPECT_EQ(reader.pos(), data.size());
}

TEST(BinaryReaderTest, SupportsExplicitAndReaderEndianOrders) {
    std::vector<std::byte> data;
    append_scalar_be(data, std::uint32_t{0x11223344u});
    append_scalar_le(data, std::uint16_t{0xBEEFu});

    io::BinaryReader big(data, std::endian::big);
    auto be = big.read<std::uint32_t>();
    ASSERT_TRUE(be.has_value());
    EXPECT_EQ(*be, 0x11223344u);
    auto little_from_big = big.read_le<std::uint16_t>();
    ASSERT_TRUE(little_from_big.has_value());
    EXPECT_EQ(*little_from_big, 0xBEEFu);

    io::BinaryReader reader(data);
    auto explicit_be = reader.read_be<std::uint32_t>();
    ASSERT_TRUE(explicit_be.has_value());
    EXPECT_EQ(*explicit_be, 0x11223344u);
    auto explicit_le = reader.read_le<std::uint16_t>();
    ASSERT_TRUE(explicit_le.has_value());
    EXPECT_EQ(*explicit_le, 0xBEEFu);
}

TEST(BinaryReaderTest, SeekSkipAndAlignEnforceBoundsAndKeepPositionOnFailure) {
    std::vector<std::byte> data(16, static_cast<std::byte>(0));
    io::BinaryReader reader(data);

    ASSERT_TRUE(reader.skip(1).has_value());
    EXPECT_EQ(reader.pos(), std::size_t{1});
    ASSERT_TRUE(reader.align(4).has_value());
    EXPECT_EQ(reader.pos(), std::size_t{4});
    ASSERT_TRUE(reader.align(4).has_value());
    EXPECT_EQ(reader.pos(), std::size_t{4});

    auto zero_align = reader.align(0);
    ASSERT_FALSE(zero_align.has_value());
    EXPECT_EQ(zero_align.error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(reader.pos(), std::size_t{4});

    auto too_far = reader.align(32);
    ASSERT_FALSE(too_far.has_value());
    EXPECT_EQ(too_far.error().code, ErrorCode::BoundsError);
    EXPECT_EQ(reader.pos(), std::size_t{4});

    auto skip_far = reader.skip(13);
    ASSERT_FALSE(skip_far.has_value());
    EXPECT_EQ(skip_far.error().code, ErrorCode::BoundsError);
    EXPECT_EQ(reader.pos(), std::size_t{4});

    auto seek_far = reader.seek(17);
    ASSERT_FALSE(seek_far.has_value());
    EXPECT_EQ(seek_far.error().code, ErrorCode::BoundsError);
    EXPECT_EQ(reader.pos(), std::size_t{4});

    ASSERT_TRUE(reader.seek(16).has_value());
    EXPECT_EQ(reader.pos(), std::size_t{16});
    EXPECT_EQ(reader.remaining(), std::size_t{0});
    EXPECT_TRUE(reader.skip(0).has_value());
}

TEST(BinaryReaderTest, ViewAndReadBytesRespectBounds) {
    const std::string text = "abcdef";
    io::BinaryReader reader(as_byte_span(text));

    auto slice = reader.view(1, 3);
    ASSERT_TRUE(slice.has_value());
    ASSERT_EQ(slice->size(), std::size_t{3});
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(slice->data()),
                               slice->size()),
              "bcd");

    auto bad_view = reader.view(5, 2);
    ASSERT_FALSE(bad_view.has_value());
    EXPECT_EQ(bad_view.error().code, ErrorCode::BoundsError);

    auto bad_offset = reader.view(7, 0);
    ASSERT_FALSE(bad_offset.has_value());
    EXPECT_EQ(bad_offset.error().code, ErrorCode::BoundsError);

    auto empty_view = reader.view(6, 0);
    ASSERT_TRUE(empty_view.has_value());
    EXPECT_TRUE(empty_view->empty());
    EXPECT_EQ(reader.pos(), std::size_t{0});

    auto bytes = reader.read_bytes(2);
    ASSERT_TRUE(bytes.has_value());
    ASSERT_EQ(bytes->size(), std::size_t{2});
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes->data()),
                               bytes->size()),
              "ab");
    EXPECT_EQ(reader.pos(), std::size_t{2});

    auto too_many = reader.read_bytes(5);
    ASSERT_FALSE(too_many.has_value());
    EXPECT_EQ(too_many.error().code, ErrorCode::EndOfFile);
    EXPECT_EQ(reader.pos(), std::size_t{2});

    auto empty = reader.read_bytes(0);
    ASSERT_TRUE(empty.has_value());
    EXPECT_TRUE(empty->empty());
    EXPECT_EQ(reader.pos(), std::size_t{2});
}

TEST(BinaryReaderTest, ReadCStringEnforcesMaximumLength) {
    std::vector<std::byte> data;
    const auto append = [&](std::string_view text) {
        const auto bytes = as_byte_span(text);
        data.insert(data.end(), bytes.begin(), bytes.end());
    };
    append("abc");
    data.push_back(static_cast<std::byte>(0));
    append("def");
    data.push_back(static_cast<std::byte>(0));
    append("ghij");

    io::BinaryReader reader(data);
    auto first = reader.read_cstring();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, "abc");
    EXPECT_EQ(reader.pos(), std::size_t{4});

    auto too_short = reader.read_cstring(2);
    ASSERT_FALSE(too_short.has_value());
    EXPECT_EQ(too_short.error().code, ErrorCode::LimitExceeded);
    EXPECT_EQ(reader.pos(), std::size_t{4});

    auto exact = reader.read_cstring(3);
    ASSERT_TRUE(exact.has_value());
    EXPECT_EQ(*exact, "def");
    EXPECT_EQ(reader.pos(), std::size_t{8});

    auto unterminated = reader.read_cstring();
    ASSERT_FALSE(unterminated.has_value());
    EXPECT_EQ(unterminated.error().code, ErrorCode::EndOfFile);
    EXPECT_EQ(reader.pos(), std::size_t{8});

    auto limited = reader.read_cstring(3);
    ASSERT_FALSE(limited.has_value());
    EXPECT_EQ(limited.error().code, ErrorCode::LimitExceeded);
    EXPECT_EQ(reader.pos(), std::size_t{8});
}

TEST(BinaryReaderTest, ReadStringRespectsLimits) {
    const std::string text = "hello world";
    io::BinaryReader reader(as_byte_span(text));

    auto zero = reader.read_string(0);
    ASSERT_TRUE(zero.has_value());
    EXPECT_TRUE(zero->empty());
    EXPECT_EQ(reader.pos(), std::size_t{0});

    auto limited = reader.read_string(5, 4);
    ASSERT_FALSE(limited.has_value());
    EXPECT_EQ(limited.error().code, ErrorCode::LimitExceeded);
    EXPECT_EQ(reader.pos(), std::size_t{0});

    auto truncated = reader.read_string(12, 64);
    ASSERT_FALSE(truncated.has_value());
    EXPECT_EQ(truncated.error().code, ErrorCode::EndOfFile);
    EXPECT_EQ(reader.pos(), std::size_t{0});

    auto hello = reader.read_string(5, 5);
    ASSERT_TRUE(hello.has_value());
    EXPECT_EQ(*hello, "hello");
    EXPECT_EQ(reader.pos(), std::size_t{5});

    auto rest = reader.read_bytes(6);
    ASSERT_TRUE(rest.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(rest->data()),
                               rest->size()),
              " world");
}

TEST(BinaryReaderTest, ReadArrayHandlesEndianAndLimits) {
    std::vector<std::byte> data;
    for (std::uint16_t i = 0; i < 4; ++i) {
        const auto value = static_cast<std::uint16_t>(i * 10u + 1u);
        append_scalar_le(data, value);
    }

    io::BinaryReader reader(data);
    auto values = reader.read_array<std::uint16_t>(4);
    ASSERT_TRUE(values.has_value());
    ASSERT_EQ(values->size(), std::size_t{4});
    for (std::size_t i = 0; i < 4; ++i) {
        const auto expected = static_cast<std::uint16_t>(i * std::size_t{10} + 1);
        EXPECT_EQ((*values)[i], expected);
    }
    EXPECT_EQ(reader.pos(), std::size_t{8});

    std::vector<std::byte> be_data;
    append_scalar_be(be_data, std::uint16_t{7});
    append_scalar_be(be_data, std::uint16_t{8});
    append_scalar_be(be_data, std::uint16_t{9});
    io::BinaryReader big(be_data, std::endian::big);
    auto be_values = big.read_array<std::uint16_t>(3);
    ASSERT_TRUE(be_values.has_value());
    EXPECT_EQ(*be_values, (std::vector<std::uint16_t>{7, 8, 9}));

    io::BinaryReader empty(as_byte_span(""));
    auto overflow = empty.read_array<std::uint64_t>(
        std::numeric_limits<std::size_t>::max());
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error().code, ErrorCode::Overflow);

    auto exceeded = empty.read_array<std::uint32_t>(5, 4);
    ASSERT_FALSE(exceeded.has_value());
    EXPECT_EQ(exceeded.error().code, ErrorCode::LimitExceeded);

    auto truncated = empty.read_array<std::uint32_t>(1);
    ASSERT_FALSE(truncated.has_value());
    EXPECT_EQ(truncated.error().code, ErrorCode::EndOfFile);

    auto empty_array = empty.read_array<std::uint32_t>(0);
    ASSERT_TRUE(empty_array.has_value());
    EXPECT_TRUE(empty_array->empty());
}

TEST(BinaryReaderTest, SubReaderBorrowsSliceAndPreservesOrder) {
    std::vector<std::byte> data;
    append_scalar_be(data, std::uint32_t{0x11223344u});
    append_scalar_be(data, std::uint32_t{0x55667788u});

    io::BinaryReader parent(data, std::endian::big);
    auto child = parent.sub_reader(4, 4);
    ASSERT_TRUE(child.has_value());
    EXPECT_EQ(child->size(), std::size_t{4});
    EXPECT_EQ(child->pos(), std::size_t{0});
    EXPECT_EQ(parent.pos(), std::size_t{0});

    auto value = child->read<std::uint32_t>();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, 0x55667788u);
    EXPECT_EQ(child->remaining(), std::size_t{0});

    auto bad = parent.sub_reader(5, 4);
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, ErrorCode::BoundsError);

    auto zero = parent.sub_reader(8, 0);
    ASSERT_TRUE(zero.has_value());
    EXPECT_EQ(zero->size(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// MemoryMappedFile
// ---------------------------------------------------------------------------

class MemoryMappedFileTest : public TempDirTest {};

TEST_F(MemoryMappedFileTest, EmptyFileMapsToEmptySpan) {
    const auto path = write_file(temp_dir_ / "empty.bin", std::span<const std::byte>{});
    auto mapped = io::MemoryMappedFile::open(path);
    ASSERT_TRUE(mapped.has_value()) << mapped.error().message;
    EXPECT_EQ(mapped->size(), std::size_t{0});
    EXPECT_TRUE(mapped->data().empty());
    EXPECT_NO_THROW(mapped->drop_pages());
}

TEST_F(MemoryMappedFileTest, MapsReadsAndDropsPages) {
    const auto content = make_pattern(std::size_t{8192} + std::size_t{37}, 5);
    const auto path = write_file(temp_dir_ / "mapped.bin", content);

    auto mapped = io::MemoryMappedFile::open(path);
    ASSERT_TRUE(mapped.has_value()) << mapped.error().message;
    EXPECT_EQ(mapped->size(), content.size());
    expect_bytes_equal(mapped->data(), std::span<const std::byte>(content));

    mapped->drop_pages();
    expect_bytes_equal(mapped->data(), std::span<const std::byte>(content));

    auto moved = std::move(*mapped);
    EXPECT_EQ(mapped->size(), std::size_t{0});
    EXPECT_TRUE(mapped->data().empty());
    EXPECT_EQ(moved.size(), content.size());
    expect_bytes_equal(moved.data(), std::span<const std::byte>(content));
}

TEST_F(MemoryMappedFileTest, MapsFromHandleLease) {
    const auto content = make_pattern(std::size_t{4096}, 9);
    const auto path = write_file(temp_dir_ / "lease.bin", content);
    io::BoundedFdCache cache(1);
    auto lease = cache.acquire(path);
    ASSERT_TRUE(lease.has_value()) << lease.error().message;

    auto size = lease->size();
    ASSERT_TRUE(size.has_value());
    EXPECT_EQ(*size, std::uint64_t{content.size()});

    auto mapped = io::MemoryMappedFile::map(*lease);
    ASSERT_TRUE(mapped.has_value()) << mapped.error().message;
    expect_bytes_equal(mapped->data(), std::span<const std::byte>(content));
}

TEST_F(MemoryMappedFileTest, MissingFileReturnsError) {
    auto mapped = io::MemoryMappedFile::open(temp_dir_ / "does_not_exist.bin");
    ASSERT_FALSE(mapped.has_value());
    EXPECT_EQ(mapped.error().code, ErrorCode::NotFound);
    EXPECT_FALSE(mapped.error().message.empty());
}

// ---------------------------------------------------------------------------
// BoundedFdCache
// ---------------------------------------------------------------------------

class BoundedFdCacheTest : public TempDirTest {};

TEST_F(BoundedFdCacheTest, EvictsLeastRecentlyUsedEntry) {
    const auto f1 = write_text(temp_dir_ / "one.bin", "one");
    const auto f2 = write_text(temp_dir_ / "two.bin", "two!");
    const auto f3 = write_text(temp_dir_ / "three.bin", "three!!");

    io::BoundedFdCache cache(2);
    auto lease1 = cache.acquire(f1);
    ASSERT_TRUE(lease1.has_value()) << lease1.error().message;
    const auto handle1 = lease1->native_handle();
    EXPECT_EQ(cache.size(), std::size_t{1});

    auto lease2 = cache.acquire(f2);
    ASSERT_TRUE(lease2.has_value());
    const auto handle2 = lease2->native_handle();
    EXPECT_EQ(cache.size(), std::size_t{2});

    auto lease1_again = cache.acquire(f1);
    ASSERT_TRUE(lease1_again.has_value());
    EXPECT_EQ(lease1_again->native_handle(), handle1);
    EXPECT_EQ(cache.size(), std::size_t{2});

    auto lease3 = cache.acquire(f3);
    ASSERT_TRUE(lease3.has_value());
    EXPECT_EQ(cache.size(), std::size_t{2});

    // f2 was least recently used. Its old lease still pins the old handle, so a
    // re-open must yield a distinct handle.
    auto lease2_again = cache.acquire(f2);
    ASSERT_TRUE(lease2_again.has_value());
    EXPECT_NE(lease2_again->native_handle(), handle2);
    EXPECT_EQ(cache.size(), std::size_t{2});
}

TEST_F(BoundedFdCacheTest, ActiveLeaseSurvivesEvictionAndClear) {
    const std::string content = "evicted but readable payload";
    const auto f1 = write_text(temp_dir_ / "active.bin", content);
    const auto f2 = write_text(temp_dir_ / "other.bin", "other");

    io::BoundedFdCache cache(1);
    auto old_lease = cache.acquire(f1);
    ASSERT_TRUE(old_lease.has_value());
    const auto old_handle = old_lease->native_handle();
    auto old_size = old_lease->size();
    ASSERT_TRUE(old_size.has_value());
    EXPECT_EQ(*old_size, std::uint64_t{content.size()});

    auto new_lease = cache.acquire(f2);
    ASSERT_TRUE(new_lease.has_value());
    EXPECT_EQ(cache.size(), std::size_t{1});

    auto reacquired = cache.acquire(f1);
    ASSERT_TRUE(reacquired.has_value());
    EXPECT_NE(reacquired->native_handle(), old_handle);

    std::array<std::byte, 64> buffer{};
    auto read = old_lease->pread(0, buffer);
    ASSERT_TRUE(read.has_value()) << read.error().message;
    ASSERT_EQ(*read, content.size());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buffer.data()), *read),
              content);

    cache.clear();
    EXPECT_EQ(cache.size(), std::size_t{0});

    auto still_valid = old_lease->size();
    ASSERT_TRUE(still_valid.has_value());
    EXPECT_EQ(*still_valid, std::uint64_t{content.size()});

    std::array<std::byte, 64> second{};
    auto read_after_clear = old_lease->pread(0, second);
    ASSERT_TRUE(read_after_clear.has_value());
    ASSERT_EQ(*read_after_clear, content.size());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(second.data()),
                               *read_after_clear),
              content);
}

TEST_F(BoundedFdCacheTest, PreadHandlesShortAndOutOfRangeReads) {
    const std::string content = "short-read";
    const auto path = write_text(temp_dir_ / "pread.bin", content);

    io::BoundedFdCache cache(1);
    auto lease = cache.acquire(path);
    ASSERT_TRUE(lease.has_value());

    std::array<std::byte, 8> buffer{};
    auto partial = lease->pread(6, buffer);
    ASSERT_TRUE(partial.has_value());
    ASSERT_EQ(*partial, std::size_t{4});
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buffer.data()), *partial),
              "read");

    std::array<std::byte, 4> past_end{};
    auto at_end = lease->pread(
        static_cast<std::uint64_t>(content.size()) + std::uint64_t{10}, past_end);
    ASSERT_TRUE(at_end.has_value());
    EXPECT_EQ(*at_end, std::size_t{0});
    lease->drop_pages(0, content.size());
}

TEST_F(BoundedFdCacheTest, SupportsConcurrentReads) {
    constexpr std::size_t file_count = 4;
    std::vector<fs::path> paths;
    std::vector<std::vector<std::byte>> contents;
    paths.reserve(file_count);
    contents.reserve(file_count);
    for (std::size_t i = 0; i < file_count; ++i) {
        contents.push_back(
            make_pattern(std::size_t{2048} + i * std::size_t{17},
                         static_cast<std::uint8_t>(i + 1)));
        paths.push_back(write_file(
            temp_dir_ / ("concurrent_" + std::to_string(i) + ".bin"),
            std::span<const std::byte>(contents.back())));
    }

    io::BoundedFdCache cache(2);
    std::atomic<int> failures{0};
    constexpr int thread_count = 8;
    constexpr int iterations = 40;
    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (int t = 0; t < thread_count; ++t) {
        workers.emplace_back([&, t] {
            std::vector<std::byte> buffer;
            for (int i = 0; i < iterations; ++i) {
                const auto index =
                    static_cast<std::size_t>(t + i) % file_count;
                auto lease = cache.acquire(paths[index]);
                if (!lease) {
                    failures.fetch_add(1);
                    continue;
                }
                buffer.resize(contents[index].size());
                auto read = lease->pread(0, buffer);
                if (!read || *read != contents[index].size() ||
                    !std::equal(buffer.begin(), buffer.end(),
                                contents[index].begin()))
                    failures.fetch_add(1);
            }
        });
    }
    for (auto& worker : workers) worker.join();

    EXPECT_EQ(failures.load(), 0);
    EXPECT_LE(cache.size(), std::size_t{2});
    cache.clear();
    EXPECT_EQ(cache.size(), std::size_t{0});
}

TEST_F(BoundedFdCacheTest, InvalidPathReturnsError) {
    io::BoundedFdCache cache(4);
    auto missing = cache.acquire(temp_dir_ / "missing.bin");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code, ErrorCode::NotFound);
    EXPECT_FALSE(missing.error().message.empty());
    EXPECT_EQ(cache.size(), std::size_t{0});
}

TEST_F(BoundedFdCacheTest, ZeroCapacityCacheStillReturnsUsableLease) {
    const std::string content = "zero-capacity";
    const auto path = write_text(temp_dir_ / "zero.bin", content);

    io::BoundedFdCache cache(0);
    auto lease = cache.acquire(path);
    ASSERT_TRUE(lease.has_value());
    EXPECT_EQ(cache.size(), std::size_t{0});

    auto size = lease->size();
    ASSERT_TRUE(size.has_value());
    EXPECT_EQ(*size, std::uint64_t{content.size()});

    std::array<std::byte, 32> buffer{};
    auto read = lease->pread(0, buffer);
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(*read, content.size());
}

// ---------------------------------------------------------------------------
// TieredFileReader / FileView
// ---------------------------------------------------------------------------

class TieredFileReaderTest : public TempDirTest {};

TEST_F(TieredFileReaderTest, TinyFileReadsRangesAndViews) {
    const auto content = make_pattern(std::size_t{1024}, 3);
    const auto path = write_file(temp_dir_ / "tiny.bin", content);
    io::TieredFileReader reader;

    auto all = reader.read_all(path);
    ASSERT_TRUE(all.has_value()) << all.error().message;
    expect_bytes_equal(std::span<const std::byte>(*all),
                       std::span<const std::byte>(content));

    auto slice = reader.read_range(path, std::uint64_t{100}, std::size_t{200});
    ASSERT_TRUE(slice.has_value());
    ASSERT_EQ(slice->size(), std::size_t{200});
    EXPECT_TRUE(std::equal(slice->begin(), slice->end(),
                           content.begin() + static_cast<std::ptrdiff_t>(100)));

    auto empty_range = reader.read_range(path, std::uint64_t{content.size()},
                                         std::size_t{0});
    ASSERT_TRUE(empty_range.has_value());
    EXPECT_TRUE(empty_range->empty());

    auto view = reader.open_view(path);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(view->size(), content.size());
    expect_bytes_equal(view->data(), std::span<const std::byte>(content));
    view->drop_pages();
    expect_bytes_equal(view->data(), std::span<const std::byte>(content));
}

TEST_F(TieredFileReaderTest, MediumFileReadsAndMapsView) {
    const auto content =
        make_pattern(std::size_t{512} * kKiB + std::size_t{123}, 7);
    const auto path = write_file(temp_dir_ / "medium.bin", content);
    io::TieredFileReader reader;

    auto all = reader.read_all(path);
    ASSERT_TRUE(all.has_value()) << all.error().message;
    expect_bytes_equal(std::span<const std::byte>(*all),
                       std::span<const std::byte>(content));

    const std::size_t offset = std::size_t{200000};
    const std::size_t length = std::size_t{250000};
    auto range = reader.read_range(path, static_cast<std::uint64_t>(offset), length);
    ASSERT_TRUE(range.has_value());
    ASSERT_EQ(range->size(), length);
    EXPECT_TRUE(std::equal(range->begin(), range->end(),
                           content.begin() + static_cast<std::ptrdiff_t>(offset)));

    auto view = reader.open_view(path);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(view->size(), content.size());
    expect_bytes_equal(view->data(), std::span<const std::byte>(content));
    view->drop_pages();
    expect_bytes_equal(view->data(), std::span<const std::byte>(content));

    reader.clear_cache();
    auto again = reader.read_all(path);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again->size(), content.size());
}

TEST_F(TieredFileReaderTest, MultiMegabyteFileCrossesChunkBoundaries) {
    const std::size_t size = std::size_t{5} * kMiB + std::size_t{777};
    const auto content = make_pattern(size, 11);
    const auto path = write_file(temp_dir_ / "large.bin", content);
    io::TieredFileReader reader;

    auto all = reader.read_all(path);
    ASSERT_TRUE(all.has_value()) << all.error().message;
    ASSERT_EQ(all->size(), content.size());
    EXPECT_TRUE(std::equal(all->begin(), all->end(), content.begin()));

    const std::size_t range_offset = kMiB + std::size_t{12345};
    const std::size_t range_length = std::size_t{3} * kMiB;
    auto range = reader.read_range(
        path, static_cast<std::uint64_t>(range_offset), range_length);
    ASSERT_TRUE(range.has_value());
    ASSERT_EQ(range->size(), range_length);
    EXPECT_TRUE(std::equal(range->begin(), range->end(),
                           content.begin() +
                               static_cast<std::ptrdiff_t>(range_offset)));

    auto view = reader.open_view(path);
    ASSERT_TRUE(view.has_value());
    ASSERT_EQ(view->size(), content.size());
    view->drop_pages();
    EXPECT_EQ(std::to_integer<unsigned>(view->data().front()),
              std::to_integer<unsigned>(content.front()));
    EXPECT_EQ(std::to_integer<unsigned>(view->data().back()),
              std::to_integer<unsigned>(content.back()));
    expect_bytes_equal(view->data(), std::span<const std::byte>(content));
}

TEST_F(TieredFileReaderTest, EnforcesMaxBytesAndRangeBounds) {
    const auto content = make_pattern(std::size_t{4096}, 13);
    const auto path = write_file(temp_dir_ / "limits.bin", content);
    io::TieredFileReader reader;

    auto too_small = reader.read_all(path, std::uint64_t{content.size() - 1});
    ASSERT_FALSE(too_small.has_value());
    EXPECT_EQ(too_small.error().code, ErrorCode::LimitExceeded);

    auto exact = reader.read_all(path, std::uint64_t{content.size()});
    ASSERT_TRUE(exact.has_value());
    EXPECT_EQ(exact->size(), content.size());

    auto beyond = reader.read_range(path, std::uint64_t{content.size()},
                                    std::size_t{1});
    ASSERT_FALSE(beyond.has_value());
    EXPECT_EQ(beyond.error().code, ErrorCode::BoundsError);

    auto overflow_offset = reader.read_range(
        path, std::numeric_limits<std::uint64_t>::max(), std::size_t{1});
    ASSERT_FALSE(overflow_offset.has_value());
    EXPECT_EQ(overflow_offset.error().code, ErrorCode::BoundsError);

    auto length_past_end = reader.read_range(
        path, std::uint64_t{content.size() - 1}, std::size_t{2});
    ASSERT_FALSE(length_past_end.has_value());
    EXPECT_EQ(length_past_end.error().code, ErrorCode::BoundsError);

    auto missing = reader.read_all(temp_dir_ / "no-such.bin");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code, ErrorCode::NotFound);

    auto missing_view = reader.open_view(temp_dir_ / "no-such.bin");
    ASSERT_FALSE(missing_view.has_value());
    EXPECT_EQ(missing_view.error().code, ErrorCode::NotFound);
}

TEST_F(TieredFileReaderTest, EmptyFileAndThresholdBoundary) {
    const auto empty_path =
        write_file(temp_dir_ / "empty.bin", std::span<const std::byte>{});
    io::TieredFileReader reader;

    auto empty_all = reader.read_all(empty_path);
    ASSERT_TRUE(empty_all.has_value());
    EXPECT_TRUE(empty_all->empty());

    auto empty_view = reader.open_view(empty_path);
    ASSERT_TRUE(empty_view.has_value());
    EXPECT_EQ(empty_view->size(), std::size_t{0});

    auto empty_range = reader.read_range(empty_path, std::uint64_t{0},
                                         std::size_t{0});
    ASSERT_TRUE(empty_range.has_value());
    EXPECT_TRUE(empty_range->empty());

    auto bad_range = reader.read_range(empty_path, std::uint64_t{0},
                                       std::size_t{1});
    ASSERT_FALSE(bad_range.has_value());
    EXPECT_EQ(bad_range.error().code, ErrorCode::BoundsError);

    const auto boundary_content = make_pattern(kDefaultThreshold, 17);
    const auto boundary_path =
        write_file(temp_dir_ / "boundary.bin", boundary_content);
    io::TieredFileReader boundary_reader(kDefaultThreshold);
    auto boundary_view = boundary_reader.open_view(boundary_path);
    ASSERT_TRUE(boundary_view.has_value());
    EXPECT_EQ(boundary_view->size(), boundary_content.size());
    expect_bytes_equal(boundary_view->data(),
                       std::span<const std::byte>(boundary_content));
}

// ---------------------------------------------------------------------------
// DirectoryScanner
// ---------------------------------------------------------------------------

class DirectoryScannerTest : public TempDirTest {};

TEST_F(DirectoryScannerTest, ScansNestedDirectoriesAndStreamsEntries) {
    const auto nested = temp_dir_ / "a" / "b";
    const auto file1 = write_text(nested / "deep.txt", "deep");
    const auto file2 = write_text(temp_dir_ / "a" / "mid.txt", "mid");
    const auto top = write_text(temp_dir_ / "top.txt", "top");

    io::DirectoryScanner scanner;
    std::vector<io::DirEntry> entries;
    bool scan_returned = false;
    auto result = scanner.scan(temp_dir_, [&](const io::DirEntry& entry) {
        EXPECT_FALSE(scan_returned);
        entries.push_back(entry);
    });
    scan_returned = true;
    ASSERT_TRUE(result.has_value()) << result.error().message;

    const auto has_entry = [&](const fs::path& path, bool is_dir) {
        return std::any_of(entries.begin(), entries.end(),
                           [&](const io::DirEntry& entry) {
                               return entry.path == path && entry.is_dir == is_dir;
                           });
    };
    EXPECT_TRUE(has_entry(temp_dir_ / "a", true));
    EXPECT_TRUE(has_entry(nested, true));
    EXPECT_TRUE(has_entry(file1, false));
    EXPECT_TRUE(has_entry(file2, false));
    EXPECT_TRUE(has_entry(top, false));
    EXPECT_FALSE(has_entry(temp_dir_, true));

    for (const auto& entry : entries) {
        if (entry.is_dir) {
            EXPECT_FALSE(entry.file_size_hint.has_value());
        } else if (entry.file_size_hint.has_value()) {
            EXPECT_EQ(*entry.file_size_hint, fs::file_size(entry.path));
        }
    }
}

TEST_F(DirectoryScannerTest, HandlesEmptyDirectoryMissingCallbackAndMissingRoot) {
    const auto empty = temp_dir_ / "empty";
    std::error_code ec;
    fs::create_directory(empty, ec);
    ASSERT_FALSE(ec) << ec.message();

    io::DirectoryScanner scanner;
    int calls = 0;
    auto empty_result =
        scanner.scan(empty, [&](const io::DirEntry&) { ++calls; });
    ASSERT_TRUE(empty_result.has_value());
    EXPECT_EQ(calls, 0);

    const io::DirectoryScanner::Callback no_callback{};
    auto missing_callback = scanner.scan(empty, no_callback);
    ASSERT_FALSE(missing_callback.has_value());
    EXPECT_EQ(missing_callback.error().code, ErrorCode::InvalidArgument);

    auto missing_root =
        scanner.scan(temp_dir_ / "missing", [](const io::DirEntry&) {});
    ASSERT_FALSE(missing_root.has_value());
    EXPECT_EQ(missing_root.error().code, ErrorCode::NotFound);
}

TEST_F(DirectoryScannerTest, ReportsSymlinksWithoutFollowingByDefault) {
    const auto target_dir = temp_dir_ / "target_dir";
    const auto inside = write_text(target_dir / "inside.txt", "inside");
    const auto link_dir = temp_dir_ / "link_dir";
    const auto link_file = temp_dir_ / "link_file.txt";

    std::error_code ec;
    fs::create_directory_symlink(target_dir, link_dir, ec);
    if (ec) GTEST_SKIP() << "directory symlinks unavailable: " << ec.message();
    fs::create_symlink(inside, link_file, ec);
    if (ec) GTEST_SKIP() << "file symlinks unavailable: " << ec.message();

    io::DirectoryScanner scanner(false);
    std::vector<io::DirEntry> entries;
    auto result = scanner.scan(temp_dir_, [&](const io::DirEntry& entry) {
        entries.push_back(entry);
    });
    ASSERT_TRUE(result.has_value()) << result.error().message;

    const auto find = [&](const fs::path& path) -> const io::DirEntry* {
        for (const auto& entry : entries)
            if (entry.path == path) return &entry;
        return nullptr;
    };
    const auto* dir_link_entry = find(link_dir);
    ASSERT_NE(dir_link_entry, nullptr);
    EXPECT_TRUE(dir_link_entry->is_symlink);

    const auto* file_link_entry = find(link_file);
    ASSERT_NE(file_link_entry, nullptr);
    EXPECT_TRUE(file_link_entry->is_symlink);
    EXPECT_FALSE(file_link_entry->is_dir);

    EXPECT_NE(find(inside), nullptr);
    EXPECT_EQ(find(link_dir / "inside.txt"), nullptr);
}

TEST_F(DirectoryScannerTest, FollowsSymlinksAndAvoidsCycles) {
    const auto target_dir = temp_dir_ / "target_dir";
    const auto inside = write_text(target_dir / "inside.txt", "inside");
    const auto link_dir = temp_dir_ / "link_dir";

    std::error_code ec;
    fs::create_directory_symlink(target_dir, link_dir, ec);
    if (ec) GTEST_SKIP() << "directory symlinks unavailable: " << ec.message();
    fs::create_directory_symlink("..", target_dir / "loop", ec);
    if (ec) GTEST_SKIP() << "symlink creation unavailable: " << ec.message();

    io::DirectoryScanner scanner(true);
    std::vector<fs::path> paths;
    auto result = scanner.scan(temp_dir_, [&](const io::DirEntry& entry) {
        paths.push_back(entry.path);
    });
    ASSERT_TRUE(result.has_value()) << result.error().message;

    const auto contains = [&](const fs::path& path) {
        return std::find(paths.begin(), paths.end(), path) != paths.end();
    };
    EXPECT_TRUE(contains(link_dir / "inside.txt"));
    EXPECT_TRUE(contains(inside));
    EXPECT_TRUE(contains(target_dir / "loop"));
}

TEST_F(DirectoryScannerTest, StopsOnCancellation) {
    for (int i = 0; i < 10; ++i)
        write_text(temp_dir_ / ("file_" + std::to_string(i) + ".txt"), "data");

    io::DirectoryScanner scanner;
    core::CancellationToken pre_cancelled;
    pre_cancelled.cancel();
    int pre_calls = 0;
    auto pre_result = scanner.scan(
        temp_dir_, [&](const io::DirEntry&) { ++pre_calls; }, &pre_cancelled);
    ASSERT_FALSE(pre_result.has_value());
    EXPECT_EQ(pre_result.error().code, ErrorCode::Cancelled);
    EXPECT_EQ(pre_calls, 0);

    core::CancellationToken token;
    int during_calls = 0;
    auto during_result = scanner.scan(
        temp_dir_,
        [&](const io::DirEntry&) {
            ++during_calls;
            if (during_calls == 2) token.cancel();
        },
        &token);
    ASSERT_FALSE(during_result.has_value());
    EXPECT_EQ(during_result.error().code, ErrorCode::Cancelled);
    EXPECT_EQ(during_calls, 2);
}

// ---------------------------------------------------------------------------
// IoBackend
// ---------------------------------------------------------------------------

class IoBackendTest : public TempDirTest {};

TEST_F(IoBackendTest, PosixPreadBackendWritesAndReadsBatchRoundTrip) {
    const auto path = temp_dir_ / "backend.bin";
    WritableFile file(path);
    ASSERT_TRUE(file.valid());

    const auto first_bytes = to_bytes("hello world");
    const auto second_bytes = to_bytes("0123456789AB");
    const auto second_offset = std::uint64_t{32};
    std::array<io::WriteRequest, 2> writes{
        io::WriteRequest{file.handle(), std::uint64_t{0},
                         std::span<const std::byte>(first_bytes)},
        io::WriteRequest{file.handle(), second_offset,
                         std::span<const std::byte>(second_bytes)},
    };

    io::PosixPreadBackend backend;
    const auto write_results = backend.write_batch(writes);
    ASSERT_EQ(write_results.size(), std::size_t{2});
    ASSERT_TRUE(write_results[0].has_value())
        << write_results[0].error().message;
    EXPECT_EQ(*write_results[0], first_bytes.size());
    ASSERT_TRUE(write_results[1].has_value())
        << write_results[1].error().message;
    EXPECT_EQ(*write_results[1], second_bytes.size());

    const std::size_t total_size =
        static_cast<std::size_t>(second_offset) + second_bytes.size();
    std::array<std::byte, 44> whole{};
    std::array<std::byte, 8> piece{};
    std::array<std::byte, 16> tail{};
    std::array<std::byte, 8> past_end{};
    ASSERT_EQ(total_size, whole.size());

    std::array<io::ReadRequest, 4> reads{
        io::ReadRequest{file.handle(), std::uint64_t{0}, whole},
        io::ReadRequest{file.handle(), second_offset, piece},
        io::ReadRequest{file.handle(), std::uint64_t{40}, tail},
        io::ReadRequest{file.handle(), std::uint64_t{100}, past_end},
    };
    const auto read_results = backend.read_batch(reads);
    ASSERT_EQ(read_results.size(), std::size_t{4});

    ASSERT_TRUE(read_results[0].has_value());
    EXPECT_EQ(*read_results[0], whole.size());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(whole.data()),
                               first_bytes.size()),
              "hello world");
    for (std::size_t i = first_bytes.size(); i < 32; ++i)
        EXPECT_EQ(std::to_integer<unsigned>(whole[i]), 0u);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(whole.data() + 32),
                               second_bytes.size()),
              "0123456789AB");

    ASSERT_TRUE(read_results[1].has_value());
    EXPECT_EQ(*read_results[1], piece.size());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(piece.data()),
                               *read_results[1]),
              "01234567");

    ASSERT_TRUE(read_results[2].has_value());
    EXPECT_EQ(*read_results[2], std::size_t{4});
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(tail.data()),
                               *read_results[2]),
              "89AB");

    ASSERT_TRUE(read_results[3].has_value());
    EXPECT_EQ(*read_results[3], std::size_t{0});
}

TEST_F(IoBackendTest, ReportsErrorsAndOverflowPerRequest) {
    const auto content = make_pattern(std::size_t{128}, 21);
    const auto path = write_file(temp_dir_ / "backend_errors.bin", content);
    io::BoundedFdCache cache(1);
    auto lease = cache.acquire(path);
    ASSERT_TRUE(lease.has_value());

    const auto too_big_offset =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    std::array<std::byte, 2> two{};
    std::array<std::byte, 4> four{};
    io::PosixPreadBackend backend;
    std::array<io::ReadRequest, 4> reads{
        io::ReadRequest{lease->native_handle(), too_big_offset, two},
        io::ReadRequest{lease->native_handle(),
                        std::numeric_limits<std::uint64_t>::max(), two},
        io::ReadRequest{lease->native_handle(), std::uint64_t{0}, four},
        io::ReadRequest{invalid_native_handle(), std::uint64_t{0}, four},
    };
    const auto read_results = backend.read_batch(reads);
    ASSERT_EQ(read_results.size(), std::size_t{4});

    ASSERT_FALSE(read_results[0].has_value());
    EXPECT_EQ(read_results[0].error().code, ErrorCode::Overflow);
    ASSERT_FALSE(read_results[1].has_value());
    EXPECT_EQ(read_results[1].error().code, ErrorCode::Overflow);
    ASSERT_TRUE(read_results[2].has_value());
    EXPECT_EQ(*read_results[2], std::size_t{4});
    ASSERT_FALSE(read_results[3].has_value());
    EXPECT_EQ(read_results[3].error().code, ErrorCode::IoError);

    std::array<io::WriteRequest, 1> write_requests{
        io::WriteRequest{lease->native_handle(), std::uint64_t{0},
                         std::span<const std::byte>(four)},
    };
    const auto write_results = backend.write_batch(write_requests);
    ASSERT_EQ(write_results.size(), std::size_t{1});
    ASSERT_FALSE(write_results[0].has_value());
    EXPECT_EQ(write_results[0].error().code, ErrorCode::IoError);
}

TEST_F(IoBackendTest, WriteBatchRejectsOffsetOverflow) {
    WritableFile file(temp_dir_ / "write_overflow.bin");
    ASSERT_TRUE(file.valid());
    std::array<std::byte, 2> data{};
    io::PosixPreadBackend backend;
    std::array<io::WriteRequest, 1> writes{
        io::WriteRequest{file.handle(), std::numeric_limits<std::uint64_t>::max(),
                         std::span<const std::byte>(data)},
    };
    const auto results = backend.write_batch(writes);
    ASSERT_EQ(results.size(), std::size_t{1});
    ASSERT_FALSE(results[0].has_value());
    EXPECT_EQ(results[0].error().code, ErrorCode::Overflow);
}

TEST_F(IoBackendTest, EmptyBatchesReturnEmptyResults) {
    io::PosixPreadBackend backend;
    EXPECT_TRUE(backend.read_batch(std::span<const io::ReadRequest>{}).empty());
    EXPECT_TRUE(backend.write_batch(std::span<const io::WriteRequest>{}).empty());
}
