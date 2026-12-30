#pragma once
#include "core/Error.hpp"
#include "unity/objects/CoreObjects.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace assetstudio::shader {
bool has_dxbc_to_spirv() noexcept;
bool has_spirv_to_glsl() noexcept;
core::Result<std::vector<uint32_t>> dxbc_to_spirv(unity::ByteView dxbc);
core::Result<std::string> spirv_to_glsl(std::span<const uint32_t> spirv);
core::Result<std::string> spirv_to_glsl(unity::ByteView spirv);
core::Result<std::string> decompile_dxbc_to_glsl(unity::ByteView dxbc);
} // namespace assetstudio::shader
