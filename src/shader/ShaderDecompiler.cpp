#include "ShaderDecompiler.hpp"
#include <bit>
#include <cstring>
#include <string_view>

#ifdef ASSETSTUDIO_HAS_VKD3D_SHADER
#include <vkd3d_shader.h>
#endif
#ifdef ASSETSTUDIO_HAS_SPIRV_CROSS
#include <spirv_cross_c.h>
#endif

namespace assetstudio::shader {
using core::Error;
using core::ErrorCode;
using core::Result;
using unity::ByteView;

namespace {
constexpr size_t max_bytes = 64u << 20;

#if defined(ASSETSTUDIO_HAS_VKD3D_SHADER) || defined(ASSETSTUDIO_HAS_SPIRV_CROSS)
ByteView payload(ByteView bytes, std::string_view magic) {
    if (bytes.size() < magic.size())
        return {};
    std::string_view data(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const auto offset = data.find(magic);
    return offset == data.npos ? ByteView{} : bytes.subspan(offset);
}

uint32_t little_endian(uint32_t word) {
    if constexpr (std::endian::native == std::endian::big)
        return std::byteswap(word);
    return word;
}
#endif

#ifdef ASSETSTUDIO_HAS_VKD3D_SHADER
struct CompileOutput {
    vkd3d_shader_code code{};
    char *messages = nullptr;
    ~CompileOutput() {
        vkd3d_shader_free_messages(messages);
        vkd3d_shader_free_shader_code(&code);
    }
};
#endif

#ifdef ASSETSTUDIO_HAS_SPIRV_CROSS
struct CrossContext {
    spvc_context handle = nullptr;
    ~CrossContext() {
        if (handle)
            spvc_context_destroy(handle);
    }
};
#endif
} // namespace

bool has_dxbc_to_spirv() noexcept {
#ifdef ASSETSTUDIO_HAS_VKD3D_SHADER
    return true;
#else
    return false;
#endif
}

bool has_spirv_to_glsl() noexcept {
#ifdef ASSETSTUDIO_HAS_SPIRV_CROSS
    return true;
#else
    return false;
#endif
}

Result<std::vector<uint32_t>> dxbc_to_spirv(ByteView dxbc) {
    if (dxbc.size() > max_bytes)
        return std::unexpected(Error{ErrorCode::LimitExceeded, "DXBC exceeds 64 MiB"});
#ifdef ASSETSTUDIO_HAS_VKD3D_SHADER
    dxbc = payload(dxbc, "DXBC");
    if (dxbc.size() < 32)
        return std::unexpected(Error{ErrorCode::CorruptData, "Missing or truncated DXBC header"});
    auto read = [&](size_t offset) {
        uint32_t word;
        std::memcpy(&word, dxbc.data() + offset, sizeof(word));
        return little_endian(word);
    };
    // Unity may prefix the container with metadata and append padding.
    const auto size = read(24);
    const auto chunks = read(28);
    if (size < 32 || size > dxbc.size() || !chunks || chunks > (size - 32) / 4)
        return std::unexpected(Error{ErrorCode::CorruptData, "Invalid DXBC container size or chunk table"});
    for (uint32_t i = 0; i < chunks; ++i) {
        const auto offset = read(32 + 4 * i);
        if (offset < 32 + 4 * chunks || offset > size - 8 || read(offset + 4) > size - offset - 8)
            return std::unexpected(Error{ErrorCode::CorruptData, "Invalid DXBC chunk bounds"});
    }

    vkd3d_shader_compile_info info{};
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.source = {dxbc.data(), size};
    info.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
    info.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    info.log_level = VKD3D_SHADER_LOG_ERROR;
    CompileOutput output;
    if (vkd3d_shader_compile(&info, &output.code, &output.messages) != VKD3D_OK)
        return std::unexpected(Error{ErrorCode::ParseError, output.messages && *output.messages
                                                               ? output.messages
                                                               : "DXBC compilation failed"});
    const auto &code = output.code;
    if (!code.code || !code.size || code.size % sizeof(uint32_t))
        return std::unexpected(Error{ErrorCode::CorruptData, "Invalid SPIR-V from vkd3d-shader"});
    if (code.size > max_bytes)
        return std::unexpected(Error{ErrorCode::LimitExceeded, "SPIR-V exceeds 64 MiB"});
    std::vector<uint32_t> words(code.size / sizeof(uint32_t));
    std::memcpy(words.data(), code.code, code.size);
    return words;
#else
    return std::unexpected(Error{ErrorCode::NotSupported, "vkd3d-shader unavailable"});
#endif
}

Result<std::string> spirv_to_glsl(std::span<const uint32_t> spirv) {
    if (spirv.size() > max_bytes / sizeof(uint32_t))
        return std::unexpected(Error{ErrorCode::LimitExceeded, "SPIR-V exceeds 64 MiB"});
#ifdef ASSETSTUDIO_HAS_SPIRV_CROSS
    if (spirv.size() < 5 || spirv.front() != 0x07230203)
        return std::unexpected(Error{ErrorCode::CorruptData, "Invalid SPIR-V header"});
    // SPIRV-Cross allocates its ID table from the module's declared bound.
    if (!spirv[3] || spirv[3] > 0x3fffff)
        return std::unexpected(Error{ErrorCode::CorruptData, "Invalid SPIR-V ID bound"});
    CrossContext context;
    if (spvc_context_create(&context.handle) != SPVC_SUCCESS)
        return std::unexpected(Error{ErrorCode::InternalError, "Cannot create SPIRV-Cross context"});
    spvc_parsed_ir ir = nullptr;
    spvc_compiler compiler = nullptr;
    spvc_variable_id sampler = 0;
    const char *source = nullptr;
    const auto ctx = context.handle;
    if (spvc_context_parse_spirv(ctx, spirv.data(), spirv.size(), &ir) != SPVC_SUCCESS ||
        spvc_context_create_compiler(ctx, SPVC_BACKEND_GLSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP,
                                     &compiler) != SPVC_SUCCESS ||
        spvc_compiler_build_dummy_sampler_for_combined_images(compiler, &sampler) != SPVC_SUCCESS ||
        spvc_compiler_build_combined_image_samplers(compiler) != SPVC_SUCCESS ||
        spvc_compiler_compile(compiler, &source) != SPVC_SUCCESS || !source) {
        auto message = spvc_context_get_last_error_string(ctx);
        return std::unexpected(Error{ErrorCode::ParseError, message && *message ? message
                                                                               : "SPIRV-Cross failed"});
    }
    return std::string(source);
#else
    return std::unexpected(Error{ErrorCode::NotSupported, "SPIRV-Cross unavailable"});
#endif
}

Result<std::string> spirv_to_glsl(ByteView spirv) {
    if (spirv.size() > max_bytes)
        return std::unexpected(Error{ErrorCode::LimitExceeded, "SPIR-V exceeds 64 MiB"});
#ifdef ASSETSTUDIO_HAS_SPIRV_CROSS
    spirv = payload(spirv, "\x03\x02\x23\x07");
    if (spirv.empty() || spirv.size() % sizeof(uint32_t))
        return std::unexpected(Error{ErrorCode::CorruptData, "Missing or truncated SPIR-V"});
    std::vector<uint32_t> words(spirv.size() / sizeof(uint32_t));
    std::memcpy(words.data(), spirv.data(), spirv.size());
    if constexpr (std::endian::native == std::endian::big)
        for (auto &word : words)
            word = little_endian(word);
    return spirv_to_glsl(words);
#else
    return std::unexpected(Error{ErrorCode::NotSupported, "SPIRV-Cross unavailable"});
#endif
}

Result<std::string> decompile_dxbc_to_glsl(ByteView dxbc) {
    if (!has_spirv_to_glsl())
        return std::unexpected(Error{ErrorCode::NotSupported, "SPIRV-Cross unavailable"});
    auto words = dxbc_to_spirv(dxbc);
    if (!words)
        return std::unexpected(words.error());
    return spirv_to_glsl(*words);
}
} // namespace assetstudio::shader
