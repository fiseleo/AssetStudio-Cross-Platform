#pragma once
#include "unity/assets/AssetDatabase.hpp"

namespace assetstudio::gui {
struct PropertyRow {
    std::string name, value;
};
struct InspectorNode {
    unity::TypeTreeNode field;
    size_t parent;
};
struct InspectorModel {
    std::vector<PropertyRow> properties;
    std::vector<InspectorNode> tree;
    std::string json, hex, diagnostic;
    static InspectorModel build(const unity::AssetRecord &, unity::AssetDatabase *db = nullptr);
    static core::Result<std::string> hex_page(unity::AssetDatabase &, const unity::AssetRecord &,
                                              size_t offset = 0, size_t count = 65536);
};
}
