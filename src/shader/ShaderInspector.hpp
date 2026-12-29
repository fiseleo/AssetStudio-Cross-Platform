#pragma once
#include "unity/objects/CoreObjects.hpp"
namespace assetstudio::shader {
class ShaderInspector {
  public:
    static core::Result<size_t> decoded_size(const unity::CoreObject &);
    static core::Result<nlohmann::json> inspect(const unity::CoreObject &, size_t limit = 64u << 20);
    static core::Result<nlohmann::json> inspect(const unity::Shader &);
    static core::Result<std::string> dump(const unity::CoreObject &, bool json = false,
                                          size_t limit = 64u << 20);
};
} // namespace assetstudio::shader
