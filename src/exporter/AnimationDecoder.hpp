#pragma once
#include "mesh/FbxExporter.hpp"
#include "unity/objects/ObjectBase.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace assetstudio::exporter {

struct DecodedAnimationClip {
    std::string name;
    double sample_rate = 30.0;
    double stop_time = 0.0;

    struct BoneCurves {
        uint32_t path_hash = 0;
        std::string path;
        std::vector<mesh::FbxKeyframeVec3> translations;
        std::vector<std::pair<double, std::array<double, 4>>> rotations_quat;
        std::vector<mesh::FbxKeyframeVec3> rotations_euler;
        std::vector<mesh::FbxKeyframeVec3> scales;
    };

    struct BlendShapeCurves {
        uint32_t path_hash = 0;
        uint32_t attr_hash = 0;
        std::string path;
        std::string attr_name;
        std::vector<mesh::FbxKeyframeScalar> weights;
    };

    std::vector<BoneCurves> bones;
    std::vector<BlendShapeCurves> blend_shapes;

    bool empty() const { return bones.empty() && blend_shapes.empty(); }
};

class AnimationDecoder {
  public:
    static core::Result<DecodedAnimationClip> decode(const unity::ObjectReader &reader);

    static std::vector<uint32_t> extract_bone_hashes(const unity::ObjectReader &reader);

    static mesh::FbxAnimationClip bind_to_scene(
        const DecodedAnimationClip &clip,
        const std::unordered_map<uint32_t, int> &hash_to_node,
        const std::unordered_map<std::string, int> &path_to_node,
        const std::unordered_map<uint32_t, std::pair<int, std::string>> &blendshape_hash_map);
};

} // namespace assetstudio::exporter
