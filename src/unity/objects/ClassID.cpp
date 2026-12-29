#include "ClassID.hpp"
namespace assetstudio::unity {
std::string_view class_name(int32_t id) noexcept {
    switch (id) {
#define UNITY_CLASS(name, value)                                                                         \
    case value:                                                                                          \
        return #name;
#include "ClassIDs.inc"
#undef UNITY_CLASS
    default:
        return "UnknownType";
    }
}
} // namespace assetstudio::unity
