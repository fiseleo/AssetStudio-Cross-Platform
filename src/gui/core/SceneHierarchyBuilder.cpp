#include "SceneHierarchyBuilder.hpp"
#include "core/Logging.hpp"
#include "unity/Parse.hpp"

namespace assetstudio::gui {
namespace {
using namespace unity;
using namespace unity::detail;
struct Links {
    int64_t owner = 0, father = 0;
};
Links read_links(const ObjectReader &reader) {
    auto &file = reader.file();
    bool wide = file.header.version >= 14;
    auto pointer = [wide](Cursor &r) {
        auto external = r.i32();
        int64_t path = wide ? r.get<int64_t>() : r.i32();
        return external ? int64_t{0} : path;
    };
    Links links;
    if (auto tree = file.tree(reader.info()); tree && !tree->nodes.empty()) {
        for (auto field : take(TypeTreeSerializer::fields(*tree, reader.reader()))) {
            Cursor r(field.data, file.header.endian);
            if (field.name == "m_GameObject")
                links.owner = pointer(r);
            if (field.name == "m_Father")
                links.father = pointer(r);
        }
    } else {
        Cursor r(reader.raw(), file.header.endian);
        const size_t stride = wide ? 12 : 8;
        if (file.target_platform == -2)
            r.skip(4 + 2 * stride);
        links.owner = pointer(r);
        r.skip(10 * sizeof(float)); // local rotation, position and scale
        r.skip(stride * r.count(stride));
        links.father = pointer(r);
    }
    return links;
}
}

SceneHierarchy SceneHierarchyBuilder::build(unity::AssetDatabase &db, const core::CancellationToken *cancel) {
    using Key = std::tuple<std::string_view, std::string_view, int64_t>;
    auto key = [](const unity::AssetRecord &r, int64_t path) {
        return Key{r.source_file, r.internal_file, path};
    };
    SceneHierarchy scene;
    auto add = [&](const unity::AssetRecord &r) {
        auto label = r.name.empty() ? r.class_name + " " + std::to_string(r.path_id) : r.name;
        scene.nodes.push_back({r.asset_id, std::move(label), SIZE_MAX, 0, {}});
        return scene.nodes.size() - 1;
    };
    std::map<Key, size_t> objects, transforms;
    std::vector<std::pair<size_t, Key>> parents;
    for (auto &r : db.records())
        if (r.class_id == 1)
            objects.emplace(key(r, r.path_id), add(r));

    constexpr std::size_t max_hierarchy_transforms = 25000;
    std::size_t transform_count = 0;
    for (const auto &r : db.records())
        if (r.class_id == 4 || r.class_id == 224)
            ++transform_count;

    if (transform_count > max_hierarchy_transforms) {
        core::logging::info(
            "SceneHierarchyBuilder: skipping Transform link resolution for {} transforms (> {}) to keep large-directory load fast",
            transform_count, max_hierarchy_transforms);
    } else {
        for (const auto &r : db.records()) {
            if (cancel && cancel->is_cancelled())
                return {};
            if (r.class_id != 4 && r.class_id != 224)
                continue;
            Links links;
            if (auto obj = db.object(r.asset_id))
                links = unity::detail::checked([&] { return read_links((*obj)->reader); }).value_or(Links{});
            auto owner = objects.find(key(r, links.owner));
            size_t index = owner != objects.end() && links.owner ? owner->second : add(r);
            transforms.emplace(key(r, r.path_id), index);
            if (links.father)
                parents.emplace_back(index, key(r, links.father));
        }
    }
    for (auto &[index, father] : parents)
        if (auto it = transforms.find(father); it != transforms.end())
            scene.nodes[index].parent = it->second;

    // A parent chain can only enter a completed chain or revisit itself.
    std::vector<unsigned char> state(scene.nodes.size());
    for (size_t i = 0; i < state.size(); ++i) {
        size_t j = i;
        while (j != SIZE_MAX && !state[j]) {
            state[j] = 1;
            j = scene.nodes[j].parent;
        }
        const size_t cycle = j != SIZE_MAX && state[j] == 1 ? j : SIZE_MAX;
        for (j = i; j != SIZE_MAX && state[j] == 1; j = scene.nodes[j].parent)
            state[j] = 2;
        // Mark the entire cycle before removing an edge.
        if (cycle != SIZE_MAX)
            scene.nodes[cycle].parent = SIZE_MAX;
    }
    for (size_t i = 0; i < scene.nodes.size(); ++i) {
        auto &node = scene.nodes[i];
        auto &siblings = node.parent == SIZE_MAX ? scene.roots : scene.nodes[node.parent].children;
        node.row = siblings.size();
        siblings.push_back(i);
    }
    return scene;
}
}
