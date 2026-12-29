#pragma once
#include "core/Error.hpp"
#include <span>
#include <vector>
#include <cstdint>
namespace assetstudio::audio {
using Bytes = std::span<const std::byte>;
using AudioBytes = std::vector<uint8_t>;
enum class Codec : uint32_t {
    PCM8 = 1,
    PCM16,
    PCM24,
    PCM32,
    Float,
    MPEG = 11,
    Vorbis = 15,
    FADPCM = 16
};
struct Metadata {
    uint8_t type;
    Bytes data;
};
// Sample and metadata views borrow the input FSB bank.
struct Sample {
    Codec codec{};
    uint32_t channels = 0, frequency = 0, frames = 0;
    std::string name;
    std::vector<Metadata> metadata;
    Bytes data;
};
class AudioDecoder {
  public:
    static core::Result<AudioBytes> wav(Bytes pcm, uint32_t channels, uint32_t frequency, uint32_t bits,
                                        bool floating = false);
    static core::Result<std::vector<Sample>> parse_fsb5(Bytes);
    static core::Result<AudioBytes> extract(const Sample &);
    static core::Result<AudioBytes> pass_through(Bytes);
};
} // namespace assetstudio::audio
