#include "Compression.hpp"
#include <lz4.h>
#include <lz4hc.h>
#include <lzma.h>
#include <zstd.h>
#include <zlib.h>
#include <algorithm>
#include <climits>

namespace assetstudio::compression {
using namespace core;
using C = CompressionType;
std::string_view name(C type) noexcept {
    switch (type) {
    case C::None:
        return "None";
    case C::LZMA:
        return "LZMA";
    case C::LZ4:
        return "LZ4";
    case C::LZ4HC:
        return "LZ4HC";
    case C::LZHAM:
        return "LZHAM";
    case C::Zstd:
        return "Zstd";
    case C::Zlib:
        return "Zlib";
    case C::Deflate:
        return "Deflate";
    case C::GZip:
        return "GZip";
    }
    return "Unknown";
}
Result<C> unity_codec(uint32_t flags) {
    auto id = flags & 63u;
    if (id > 5 || id == 4)
        return std::unexpected(
            Error{ErrorCode::NotSupported, "Unsupported Unity compression " + std::to_string(id)});
    return static_cast<C>(id);
}

namespace {
int window(C type) {
    return type == C::GZip ? 31 : type == C::Deflate ? -15 : 15;
}
struct Decoder {
    lzma_stream stream = LZMA_STREAM_INIT;
    ~Decoder() { lzma_end(&stream); }
};
bool decode_lzma(Bytes input, Buffer &out, size_t expected, bool alone) {
    if (input.size() < (alone ? 13u : 5u))
        return false;
    Decoder decoder;
    auto &s = decoder.stream;
    constexpr uint64_t memory_limit = 128ull << 20;
    s.next_in = reinterpret_cast<const uint8_t *>(input.data());
    s.avail_in = input.size();
    if (alone) {
        if (lzma_alone_decoder(&s, memory_limit) != LZMA_OK)
            return false;
    } else {
        lzma_filter filters[] = {{LZMA_FILTER_LZMA1, nullptr}, {LZMA_VLI_UNKNOWN, nullptr}};
        if (lzma_properties_decode(filters, nullptr, s.next_in, 5) != LZMA_OK)
            return false;
// Unity streams may omit the end marker. Let liblzma verify the exact boundary.
#ifdef LZMA_FILTER_LZMA1EXT
        auto *opts = static_cast<lzma_options_lzma *>(filters[0].options);
        filters[0].id = LZMA_FILTER_LZMA1EXT;
        opts->ext_flags = LZMA_LZMA1EXT_ALLOW_EOPM;
        lzma_set_ext_size((*opts), static_cast<uint64_t>(expected));
#endif
        bool ready = lzma_raw_decoder_memusage(filters) <= memory_limit &&
                     lzma_raw_decoder(&s, filters) == LZMA_OK;
        lzma_filters_free(filters, nullptr);
        if (!ready)
            return false;
        s.next_in += 5;
        s.avail_in -= 5;
    }
    s.next_out = reinterpret_cast<uint8_t *>(out.data());
    s.avail_out = out.size();
    auto result = lzma_code(&s, LZMA_FINISH);
    return result == LZMA_STREAM_END && s.total_out == expected && !s.avail_in;
}
auto failure(ErrorCode code, const char *msg) {
    return std::unexpected(Error{code, msg});
}
} // namespace
Result<Buffer> decompress(C type, Bytes input, size_t expected, size_t limit) try {
    if (expected > limit || expected >= INT_MAX || input.size() > INT_MAX)
        return failure(ErrorCode::LimitExceeded, "Decompression size limit exceeded");
    Buffer out(std::max<size_t>(1, expected));
    bool ok = false;
    switch (type) {
    case C::None:
        ok = input.size() == expected;
        if (ok)
            std::ranges::copy(input, out.begin());
        break;
    case C::LZ4:
    case C::LZ4HC:
        ok = !input.empty() &&
             LZ4_decompress_safe(reinterpret_cast<const char *>(input.data()),
                                 reinterpret_cast<char *>(out.data()), static_cast<int>(input.size()),
                                 static_cast<int>(expected)) == static_cast<int>(expected);
        break;
    case C::Zstd:
        ok = ZSTD_decompress(out.data(), expected, input.data(), input.size()) == expected;
        break;
    case C::LZMA:
        ok = decode_lzma(input, out, expected, false) || decode_lzma(input, out, expected, true);
        break;
    case C::Zlib:
    case C::Deflate:
    case C::GZip: {
        z_stream z{};
        if (inflateInit2(&z, window(type)) != Z_OK)
            break;
        z.next_in = reinterpret_cast<Bytef *>(const_cast<std::byte *>(input.data()));
        z.avail_in = static_cast<uInt>(input.size());
        z.next_out = reinterpret_cast<Bytef *>(out.data());
        z.avail_out = static_cast<uInt>(out.size());
        ok = inflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out == expected && !z.avail_in;
        inflateEnd(&z);
        break;
    }
    default:
        return failure(ErrorCode::NotSupported, "Unsupported codec");
    }
    if (!ok)
        return failure(ErrorCode::DecompressionError, "Invalid compressed data or size mismatch");
    out.resize(expected);
    return out;
} catch (const std::bad_alloc &) {
    return failure(ErrorCode::LimitExceeded, "Decoder allocation failed");
}

Result<Buffer> compress(C type, Bytes input, int level) try {
    if (input.size() > default_limit)
        return failure(ErrorCode::LimitExceeded, "Compression input too large");
    Buffer out;
    auto n = static_cast<int>(input.size());
    switch (type) {
    case C::None:
        return Buffer(input.begin(), input.end());
    case C::LZ4:
    case C::LZ4HC: {
        int cap = LZ4_compressBound(n);
        out.resize(static_cast<size_t>(cap));
        auto src = n ? reinterpret_cast<const char *>(input.data()) : "";
        auto dst = reinterpret_cast<char *>(out.data());
        int size = type == C::LZ4 ? LZ4_compress_default(src, dst, n, cap)
                                  : LZ4_compress_HC(src, dst, n, cap, level);
        if (size > 0) {
            out.resize(static_cast<size_t>(size));
            return out;
        }
        break;
    }
    case C::Zstd: {
        out.resize(ZSTD_compressBound(input.size()));
        auto size =
            ZSTD_compress(out.data(), out.size(), input.data(), input.size(), level == -1 ? 3 : level);
        if (!ZSTD_isError(size)) {
            out.resize(size);
            return out;
        }
        break;
    }
    case C::Zlib:
    case C::Deflate:
    case C::GZip: {
        out.resize(compressBound(input.size()) + 32);
        z_stream z{};
        if (deflateInit2(&z, level, Z_DEFLATED, window(type), 8, Z_DEFAULT_STRATEGY) != Z_OK)
            break;
        z.next_in = reinterpret_cast<Bytef *>(const_cast<std::byte *>(input.data()));
        z.avail_in = static_cast<uInt>(n);
        z.next_out = reinterpret_cast<Bytef *>(out.data());
        z.avail_out = static_cast<uInt>(out.size());
        bool ok = deflate(&z, Z_FINISH) == Z_STREAM_END;
        deflateEnd(&z);
        if (ok) {
            out.resize(z.total_out);
            return out;
        }
        break;
    }
    default:
        return failure(ErrorCode::NotSupported, "Unsupported encoder");
    }
    return failure(ErrorCode::CompressionError, "Compression failed");
} catch (const std::bad_alloc &) {
    return failure(ErrorCode::LimitExceeded, "Encoder allocation failed");
}
} // namespace assetstudio::compression
