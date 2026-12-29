#pragma once
#include <cstdint>
#include <string_view>
namespace assetstudio::unity {
enum class ClassIDType : int32_t {
#define UNITY_CLASS(name, id) name = id,
#include "ClassIDs.inc"
#undef UNITY_CLASS
};
std::string_view class_name(int32_t id) noexcept;
inline std::string_view class_name(ClassIDType id) noexcept {
    return class_name(static_cast<int32_t>(id));
}
} // namespace assetstudio::unity
