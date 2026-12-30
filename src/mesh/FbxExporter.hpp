#pragma once
#include "MeshDecoder.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace assetstudio::mesh {

struct FbxNode {
    std::string name;
    int parent = -1; // -1 = child of FBX root node (id 0)
    bool is_bone = false;
    std::array<double, 3> translation{0.0, 0.0, 0.0};
    std::array<double, 3> rotation_deg{0.0, 0.0, 0.0}; // FBX XYZ Euler degrees
    std::array<double, 3> scale{1.0, 1.0, 1.0};
    std::array<double, 16> world_matrix{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

struct FbxMeshBinding {
    int node_index = -1; // index into FbxScene::nodes, or -1 to synthesize a mesh node under root
    DecodedMesh mesh;
    std::vector<int> bone_nodes;        // maps mesh bone index -> FbxScene::nodes index (-1 = fallback)
    std::vector<std::string> materials; // per-primitive material names
};

struct FbxScene {
    std::string name;
    std::vector<FbxNode> nodes;
    std::vector<FbxMeshBinding> meshes;
};

class FbxExporter {
  public:
    static std::array<double, 3> quat_to_euler_xyz_deg(std::array<double, 4> xyzw);
    static std::array<double, 16> trs_to_matrix(std::array<double, 3> t,
                                                std::array<double, 3> r_deg,
                                                std::array<double, 3> s);
    static std::array<double, 16> multiply_matrix(const std::array<double, 16> &a,
                                                  const std::array<double, 16> &b);
    static core::Result<std::array<double, 16>> invert_matrix(const std::array<double, 16> &m);
    static void decompose_trs(const std::array<double, 16> &m, std::array<double, 3> &t,
                              std::array<double, 3> &r_deg, std::array<double, 3> &s);

    static core::Result<std::vector<uint8_t>> export_scene(const FbxScene &scene);
    static core::Result<std::vector<uint8_t>> export_mesh(const DecodedMesh &mesh);
};

} // namespace assetstudio::mesh
