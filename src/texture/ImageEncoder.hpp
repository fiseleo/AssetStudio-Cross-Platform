#pragma once
#include "TextureTypes.hpp"
#include "core/Error.hpp"
#include "exporter/ExportOptions.hpp"
#include <span>
namespace assetstudio::texture {
using exporter::ExportPreset;
using EncodedImage = std::vector<uint8_t>;
class ImageEncoder {
  public:
    static core::Result<EncodedImage> png(const DecodedImage &, ExportPreset = ExportPreset::Balanced);
    static core::Result<EncodedImage> bmp(const DecodedImage &);
    static core::Result<EncodedImage> tga(const DecodedImage &);
    static core::Result<EncodedImage> dds_header(TextureFormat, uint32_t, uint32_t,
                                                 uint32_t mip_count = 1);
    static core::Result<EncodedImage> dds(TextureFormat, uint32_t, uint32_t, std::span<const std::byte>,
                                          uint32_t mip_count = 1);
};
} // namespace assetstudio::texture
