#include "AudioDecoder.hpp"
#include "unity/Parse.hpp"
namespace assetstudio::audio {
using namespace unity::detail;
namespace {
constexpr size_t limit = 256u << 20;
void audio_format(uint32_t channels, uint32_t frequency) {
    require(channels && channels <= 64 && frequency && frequency <= 768000, "Invalid audio format");
}
} // namespace
Result<AudioBytes> AudioDecoder::wav(Bytes pcm, uint32_t channels, uint32_t hz, uint32_t bits,
                                     bool floating) {
    return checked([&] {
        audio_format(channels, hz);
        require(bits == 32 || (!floating && (bits == 8 || bits == 16 || bits == 24)),
                "Invalid sample depth");
        auto stride = channels * (bits / 8);
        require(pcm.size() <= limit && pcm.size() % stride == 0, "Invalid PCM length");
        auto len = uint32_t(pcm.size());
        uint32_t header = floating ? 56 : 44;
        AudioBytes out(header + len + (len % 2));
        auto p = out.data();
        std::memcpy(p, "RIFF", 4);
        io::write_le(p + 4, uint32_t(out.size() - 8));
        std::memcpy(p + 8, "WAVEfmt ", 8);
        io::write_le(p + 16, 16u);
        p[20] = floating ? 3 : 1;
        p[22] = uint8_t(channels);
        io::write_le(p + 24, hz);
        io::write_le(p + 28, hz * stride);
        io::write_le(p + 32, uint16_t(stride));
        p[34] = uint8_t(bits);
        if (floating) {
            std::memcpy(p + 36, "fact", 4);
            io::write_le(p + 40, 4u);
            io::write_le(p + 44, len / stride);
        }
        std::memcpy(p + header - 8, "data", 4);
        io::write_le(p + header - 4, len);
        if (len)
            std::memcpy(p + header, pcm.data(), len);
        return out;
    });
}
Result<std::vector<Sample>> AudioDecoder::parse_fsb5(Bytes bytes) {
    return checked([&] {
        Cursor r(bytes);
        require(bytes.size() <= limit && bytes.size() >= 60 && std::memcmp(bytes.data(), "FSB5", 4) == 0,
                "Invalid FSB5 header");
        r.skip(4);
        auto version = r.u32(), count = r.u32(), headers = r.u32(), names = r.u32(), size = r.u32();
        auto codec = Codec(r.u32());
        require(version <= 1 && count && count <= 65536 && count <= headers / 8, "Invalid FSB5 table");
        r.skip(version ? 32 : 36);
        Cursor h(r.bytes(headers));
        auto table = r.bytes(names), data = r.bytes(size);
        if (names)
            range(0, count * 4, names);
        std::vector<Sample> out(count);
        size_t previous = 0, strings = 0, chunks = 0;
        constexpr uint32_t rates[]{4000,  8000,  11000, 11025, 16000, 22050,
                                   24000, 32000, 44100, 48000, 96000, 192000};
        constexpr uint32_t channels[]{1, 2, 6, 8};
        for (size_t i = 0; i < count; i++) {
            auto &s = out[i];
            s.codec = codec;
            auto word = h.get<uint64_t>();
            auto rate = (word >> 1) & 15;
            s.frequency = rate < std::size(rates) ? rates[rate] : 0;
            s.channels = channels[(word >> 5) & 3];
            s.frames = uint32_t(word >> 34);
            auto offset = ((word >> 7) & 0x7ffffff) * 32;
            require(offset >= previous && offset <= size, "Invalid sample offset");
            if (i)
                out[i - 1].data = data.subspan(previous, offset - previous);
            previous = offset;
            for (bool more = word & 1; more;) {
                auto x = h.u32();
                more = x & 1;
                auto type = uint8_t(x >> 25);
                require(++chunks <= 262144, "Excess FSB5 metadata");
                auto raw = h.bytes((x >> 1) & 0xffffff);
                s.metadata.push_back({type, raw});
                Cursor m(raw);
                if (type == 1)
                    s.channels = m.byte();
                else if (type == 2)
                    s.frequency = m.u32();
            }
            audio_format(s.channels, s.frequency);
            if (names) {
                auto at = io::read_le<uint32_t>(table.data() + i * 4);
                require(at >= count * 4 && at < names, "Invalid sample name offset");
                Cursor name(table.subspan(at));
                s.name = name.str(4096);
                strings += s.name.size();
                require(strings <= 4u << 20, "FSB5 names too large");
            }
        }
        out.back().data = data.subspan(previous);
        return out;
    });
}
Result<AudioBytes> AudioDecoder::pass_through(Bytes data) {
    return checked([&] {
        require(data.size() <= limit, "Audio too large");
        AudioBytes out(data.size());
        if (!data.empty())
            std::memcpy(out.data(), data.data(), data.size());
        return out;
    });
}
Result<AudioBytes> AudioDecoder::extract(const Sample &s) {
    return checked([&] {
        unsigned id = unsigned(s.codec);
        if (id >= 1 && id <= 5) {
            audio_format(s.channels, s.frequency);
            unsigned bits = std::min(id, 4u) * 8;
            uint64_t bytes = uint64_t(s.frames) * s.channels * (bits / 8);
            range(0, bytes, s.data.size());
            auto pcm = s.data.first(size_t(bytes));
            if (s.codec == Codec::PCM8) {
                require(bytes <= limit, "Invalid PCM length");
                std::vector<std::byte> converted(pcm.begin(), pcm.end());
                for (auto &sample : converted)
                    sample ^= std::byte{0x80};
                return take(wav(converted, s.channels, s.frequency, bits));
            }
            return take(wav(pcm, s.channels, s.frequency, bits, id == 5));
        }
        require(s.codec == Codec::Vorbis || s.codec == Codec::MPEG || s.codec == Codec::FADPCM,
                "Unsupported sample codec", ErrorCode::NotSupported);
        return take(pass_through(s.data));
    });
}
} // namespace assetstudio::audio
