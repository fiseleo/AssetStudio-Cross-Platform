#pragma once
#include "TextureTypes.hpp"
#include "unity/assets/AssetDatabase.hpp"
namespace assetstudio::texture {
class TextureDecoder {
  public:
    static core::Result<size_t> storage_size(const unity::Texture2D &);
    static core::Result<size_t> level_size(TextureFormat, uint32_t width, uint32_t height);
    static core::Result<DecodedFloatImage> decode_hdr(TextureFormat, uint32_t width, uint32_t height,
                                                       unity::ByteView, bool flip = true);
    static core::Result<DecodedImage> decode(TextureFormat, uint32_t width, uint32_t height,
                                             unity::ByteView, bool flip = true);
    static core::Result<DecodedImage> decode(const unity::Texture2D &, const unity::AssetDatabase &,
                                             uint64_t asset_id, bool flip = true);
};
} // namespace assetstudio::texture
