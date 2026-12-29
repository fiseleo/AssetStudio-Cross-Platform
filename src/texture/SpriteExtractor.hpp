#pragma once
#include "TextureDecoder.hpp"
namespace assetstudio::texture {
struct AtlasEntry {
    int64_t texture_id;
    std::array<float, 4> rect;
};
using SpriteAtlas = std::unordered_map<int64_t, AtlasEntry>;
class SpriteExtractor {
  public:
    // Input and output images are top-down. Unity rectangle coordinates start
    // at bottom left.
    static core::Result<DecodedImage> crop(const DecodedImage &, const std::array<float, 4> &);
    static core::Result<DecodedImage> extract(const unity::Sprite &, int64_t path_id,
                                              const std::function<core::Result<DecodedImage>(int64_t)> &,
                                              const SpriteAtlas &atlas = {});
};
} // namespace assetstudio::texture
