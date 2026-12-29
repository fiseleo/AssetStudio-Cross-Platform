#pragma once
#include <cmath>
#include <cstdint>
#include <limits>
namespace assetstudio::core {
inline float half_to_float(uint16_t value) {
    int exponent = (value >> 10) & 31;
    float fraction = float(value & 1023);
    float f = exponent == 31 ? (fraction ? std::numeric_limits<float>::quiet_NaN()
                                         : std::numeric_limits<float>::infinity())
              : exponent     ? std::ldexp(1024 + fraction, exponent - 25)
                             : std::ldexp(fraction, -24);
    return value & 32768 ? -f : f;
}
} // namespace assetstudio::core
