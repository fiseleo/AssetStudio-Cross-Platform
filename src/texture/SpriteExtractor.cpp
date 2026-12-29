#include "SpriteExtractor.hpp"
#include "unity/Parse.hpp"
namespace assetstudio::texture {
using namespace unity::detail;
Result<DecodedImage> SpriteExtractor::crop(const DecodedImage &d, const std::array<float, 4> &r) {
    return checked([&] {
        require(take(TextureDecoder::level_size(TextureFormat::RGBA32, d.width, d.height)) ==
                    d.rgba.size(),
                "Invalid texture");
        for (float x : r)
            require(x >= 0 && x <= 67108864, "Invalid sprite coordinate");
        auto x = uint32_t(r[0]), y = uint32_t(r[1]), w = uint32_t(std::round(r[2])),
             h = uint32_t(std::round(r[3]));
        range(x, w, d.width);
        range(y, h, d.height);
        require(w && h, "Empty sprite");
        DecodedImage out{w, h, std::vector<uint8_t>(w * h * 4)};
        for (unsigned i = 0; i < h; i++)
            std::memcpy(out.rgba.data() + i * w * 4,
                        d.rgba.data() + ((d.height - y - h + i) * d.width + x) * 4, w * 4);
        return out;
    });
}
Result<DecodedImage>
SpriteExtractor::extract(const unity::Sprite &s, int64_t id,
                         const std::function<Result<DecodedImage>(int64_t)> &resolve,
                         const SpriteAtlas &atlas) {
    return checked([&] {
        auto it = atlas.find(id);
        auto entry = it == atlas.end() ? AtlasEntry{s.texture.path_id, s.rect} : it->second;
        return take(crop(take(resolve(entry.texture_id)), entry.rect));
    });
}
} // namespace assetstudio::texture
