#pragma once
#include "unity/assets/AssetDatabase.hpp"

namespace assetstudio::gui {
struct SceneNode {
    uint64_t asset_id;
    std::string name;
    size_t parent = SIZE_MAX, row = 0;
    std::vector<size_t> children;
};
struct SceneHierarchy {
    std::vector<SceneNode> nodes;
    std::vector<size_t> roots;
};
class SceneHierarchyBuilder {
  public:
    static SceneHierarchy build(unity::AssetDatabase &, const core::CancellationToken *cancel = nullptr);
};
}
