#pragma once
#include "MeshDecoder.hpp"
namespace assetstudio::mesh {
class MeshExporter {
  public:
    static core::Result<std::string> obj(const DecodedMesh &);
    static core::Result<std::string> gltf(const DecodedMesh &);
    static core::Result<std::vector<uint8_t>> glb(const DecodedMesh &);
    static core::Result<std::vector<uint8_t>> fbx(const DecodedMesh &);
};
} // namespace assetstudio::mesh
