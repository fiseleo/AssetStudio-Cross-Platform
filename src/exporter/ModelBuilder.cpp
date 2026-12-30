#include "ModelBuilder.hpp"
#include "PathSanitizer.hpp"
#include "mesh/MeshDecoder.hpp"
#include "unity/Parse.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace assetstudio::exporter {
using namespace unity;
using namespace unity::detail;

namespace {

uint32_t unity_crc32(std::string_view s) {
    uint32_t crc = 0xFFFFFFFFu;
    for (char c : s) {
        crc ^= static_cast<unsigned char>(c);
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

PPtr<> read_pptr(Cursor &r, const SerializedFile &file) {
    return {r.i32(), file.header.version >= 14 ? r.get<int64_t>() : r.i32()};
}

Bytes find_field(const ObjectReader &reader, std::string_view name, int target_level = 1) {
    const auto &file = reader.file();
    if (auto tree = file.tree(reader.info()); tree && !tree->nodes.empty()) {
        for (auto field : take(TypeTreeSerializer::fields(*tree, reader.reader())))
            if (field.name == name && (target_level < 0 || static_cast<int>(field.level) == target_level))
                return field.data;
    }
    return {};
}

std::vector<PPtr<>> read_pptr_array(Bytes data, const SerializedFile &file) {
    std::vector<PPtr<>> out;
    if (data.empty())
        return out;
    Cursor r(data, file.header.endian);
    const size_t stride = file.header.version >= 14 ? 12u : 8u;
    if (r.r.remaining() < 4)
        return out;
    const uint32_t count = r.u32();
    if (count > 65536 || uint64_t(count) * stride > r.r.remaining())
        return out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
        out.push_back(read_pptr(r, file));
    return out;
}

struct TransformData {
    PPtr<> game_object;
    PPtr<> father;
    std::vector<PPtr<>> children;
    std::array<double, 3> pos{0.0, 0.0, 0.0};
    std::array<double, 4> rot{0.0, 0.0, 0.0, 1.0}; // xyzw
    std::array<double, 3> scale{1.0, 1.0, 1.0};
};

TransformData read_transform(const ObjectReader &reader) {
    TransformData td;
    const auto &file = reader.file();
    const auto endian = file.header.endian;
    if (auto tree = file.tree(reader.info()); tree && !tree->nodes.empty()) {
        for (auto field : take(TypeTreeSerializer::fields(*tree, reader.reader()))) {
            if (field.level != 1)
                continue;
            Cursor r(field.data, endian);
            if (field.name == "m_GameObject" && r.r.remaining() >= (file.header.version >= 14 ? 12u : 8u)) {
                td.game_object = read_pptr(r, file);
            } else if (field.name == "m_Father" &&
                       r.r.remaining() >= (file.header.version >= 14 ? 12u : 8u)) {
                td.father = read_pptr(r, file);
            } else if (field.name == "m_Children") {
                td.children = read_pptr_array(field.data, file);
            } else if (field.name == "m_LocalRotation" && r.r.remaining() >= 16) {
                td.rot = {r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>()};
            } else if (field.name == "m_LocalPosition" && r.r.remaining() >= 12) {
                td.pos = {r.get<float>(), r.get<float>(), r.get<float>()};
            } else if (field.name == "m_LocalScale" && r.r.remaining() >= 12) {
                td.scale = {r.get<float>(), r.get<float>(), r.get<float>()};
            }
        }
        return td;
    }

    // Binary fallback for stripped Transform (4) / RectTransform (224)
    Cursor r(reader.raw(), endian);
    if (file.target_platform == -2)
        r.skip(file.header.version >= 14 ? 28u : 20u);
    td.game_object = read_pptr(r, file);
    if (r.r.remaining() >= 40) {
        td.rot = {r.get<float>(), r.get<float>(), r.get<float>(), r.get<float>()};
        td.pos = {r.get<float>(), r.get<float>(), r.get<float>()};
        td.scale = {r.get<float>(), r.get<float>(), r.get<float>()};
    }
    if (r.r.remaining() >= 4) {
        const uint32_t count = r.u32();
        const size_t stride = file.header.version >= 14 ? 12u : 8u;
        if (count <= 65536 && uint64_t(count) * stride <= r.r.remaining()) {
            td.children.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
                td.children.push_back(read_pptr(r, file));
        }
    }
    if (r.r.remaining() >= (file.header.version >= 14 ? 12u : 8u))
        td.father = read_pptr(r, file);
    return td;
}

struct GameObjectData {
    std::string name;
    std::vector<PPtr<>> components;
};

GameObjectData read_game_object(const ObjectReader &reader, const AssetRecord &fallback) {
    GameObjectData go;
    go.name = fallback.name;
    const auto &file = reader.file();
    const auto endian = file.header.endian;
    const bool legacy = !file.version.at_least(5, 5);
    const size_t ptr_size = file.header.version >= 14 ? 12u : 8u;

    if (auto tree = file.tree(reader.info()); tree && !tree->nodes.empty()) {
        Bytes comp_data;
        for (auto field : take(TypeTreeSerializer::fields(*tree, reader.reader()))) {
            if (field.level != 1)
                continue;
            if (field.name == "m_Component")
                comp_data = field.data;
            else if (field.name == "m_Name") {
                Cursor sr(field.data, endian);
                go.name = sr.aligned();
            }
        }
        if (!comp_data.empty()) {
            Cursor r(comp_data, endian);
            const uint32_t count = r.u32();
            const size_t entry = legacy ? (4u + ptr_size) : ptr_size;
            if (count <= 65536 && uint64_t(count) * entry <= r.r.remaining()) {
                go.components.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    if (legacy)
                        r.skip(4);
                    go.components.push_back(read_pptr(r, file));
                }
            }
        }
        return go;
    }

    Cursor r(reader.raw(), endian);
    if (file.target_platform == -2)
        r.skip(file.header.version >= 14 ? 28u : 20u);
    if (r.r.remaining() >= 4) {
        const uint32_t count = r.u32();
        const size_t entry = legacy ? (4u + ptr_size) : ptr_size;
        if (count <= 65536 && uint64_t(count) * entry <= r.r.remaining()) {
            go.components.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                if (legacy)
                    r.skip(4);
                go.components.push_back(read_pptr(r, file));
            }
        }
    }
    return go;
}

std::string material_name(ModelIndex &index, const AssetRecord &source,
                          const SerializedFile &file, PPtr<> ref, size_t slot) {
    const auto *rec = index.resolve(source, file, ref);
    if (!rec)
        return "Material_" + std::to_string(slot);
    if (!rec->name.empty())
        return rec->name;
    auto obj = index.db().object(rec->asset_id);
    if (obj) {
        if (const auto *mat = std::get_if<Material>(&(*obj)->value); mat && !mat->name.empty())
            return mat->name;
    }
    return "Material_" + std::to_string(slot);
}

PPtr<> get_pptr_field(const ObjectReader &reader, std::string_view field_name) {
    auto data = find_field(reader, field_name, 1);
    const auto &file = reader.file();
    if (data.empty())
        return {};
    Cursor r(data, file.header.endian);
    if (r.r.remaining() < (file.header.version >= 14 ? 12u : 8u))
        return {};
    return read_pptr(r, file);
}

void build_mesh_binding(ModelIndex &index, const AssetRecord &renderer_rec,
                        const ObjectReader &renderer_reader, int node_idx, bool is_skinned,
                        const std::unordered_map<uint64_t, int> &transform_to_node,
                        const std::unordered_map<uint32_t, int> &hash_to_node,
                        std::vector<mesh::FbxMeshBinding> &out_meshes, size_t decode_limit) {
    const auto &rfile = renderer_reader.file();
    PPtr<> mesh_ref = get_pptr_field(renderer_reader, "m_Mesh");
    const auto *mesh_rec = index.resolve(renderer_rec, rfile, mesh_ref);
    if (!mesh_rec || mesh_rec->class_id != 43)
        return;

    auto mesh_obj = index.db().object(mesh_rec->asset_id);
    if (!mesh_obj)
        return;
    const auto *umesh = std::get_if<Mesh>(&(*mesh_obj)->value);
    if (!umesh)
        return;

    io::ByteBuffer streamed;
    if (umesh->vertex_buffer.empty() && umesh->stream.size) {
        auto stream = index.db().stream(mesh_rec->asset_id, umesh->stream);
        if (!stream)
            return;
        auto buf = stream->read_range(0, size_t(umesh->stream.size));
        if (!buf)
            return;
        streamed = std::move(*buf);
    }

    auto decoded = mesh::MeshDecoder::decode(**mesh_obj, streamed, decode_limit);
    if (!decoded)
        return;
    if (decoded->name.empty())
        decoded->name = mesh_rec->name.empty() ? ("Mesh_" + std::to_string(mesh_rec->path_id))
                                               : mesh_rec->name;

    mesh::FbxMeshBinding binding;
    binding.node_index = node_idx;

    // Resolve material names
    auto mat_refs = read_pptr_array(find_field(renderer_reader, "m_Materials", 1), rfile);
    binding.materials.reserve(decoded->primitives.size());
    for (size_t i = 0; i < decoded->primitives.size(); ++i) {
        if (i < mat_refs.size())
            binding.materials.push_back(material_name(index, renderer_rec, rfile, mat_refs[i], i));
        else
            binding.materials.push_back("Material_" + std::to_string(i));
    }

    // Resolve bone nodes for SkinnedMeshRenderer
    if (is_skinned && !decoded->bind_poses.empty()) {
        const size_t bone_count = decoded->bind_poses.size();
        binding.bone_nodes.assign(bone_count, -1);

        auto bone_refs = read_pptr_array(find_field(renderer_reader, "m_Bones", 1), rfile);
        for (size_t bi = 0; bi < bone_count && bi < bone_refs.size(); ++bi) {
            const auto *brec = index.resolve(renderer_rec, rfile, bone_refs[bi]);
            if (!brec)
                continue;
            if (auto it = transform_to_node.find(brec->asset_id); it != transform_to_node.end())
                binding.bone_nodes[bi] = it->second;
        }

        // Fill any unresolved bone slots from m_BoneNameHashes
        if (umesh->bone_name_hashes.size() == bone_count) {
            for (size_t bi = 0; bi < bone_count; ++bi) {
                if (binding.bone_nodes[bi] >= 0)
                    continue;
                if (auto it = hash_to_node.find(umesh->bone_name_hashes[bi]);
                    it != hash_to_node.end())
                    binding.bone_nodes[bi] = it->second;
            }
        }
    }

    binding.mesh = std::move(*decoded);
    out_meshes.push_back(std::move(binding));
}

} // namespace

ModelIndex::ModelIndex(AssetDatabase &db) : db_(db) {
    const auto &records = db_.records();
    by_path_id_.reserve(records.size());
    for (const auto &r : records) {
        by_path_id_[r.path_id].push_back(&r);
        if (r.class_id == 137)
            skinned_by_source_[r.source_file].push_back(&r);
    }
}

const AssetRecord *ModelIndex::resolve(const AssetRecord &source, const SerializedFile &file,
                                       PPtr<> ref) const {
    if (ref.is_null())
        return nullptr;
    auto it = by_path_id_.find(ref.path_id);
    if (it == by_path_id_.end())
        return nullptr;

    if (ref.file_id == 0) {
        for (const auto *rec : it->second) {
            if (rec->internal_file == source.internal_file &&
                rec->source_file == source.source_file)
                return rec;
        }
        return nullptr;
    }

    if (ref.file_id < 0 || static_cast<size_t>(ref.file_id) > file.externals.size())
        return nullptr;
    const std::string external = PathSanitizer::path_to_utf8(
        PathSanitizer::utf8_path(file.externals[size_t(ref.file_id - 1)].path).filename());
    for (const auto *rec : it->second) {
        const std::string src_leaf =
            PathSanitizer::path_to_utf8(PathSanitizer::utf8_path(rec->source_file).filename());
        const std::string int_leaf =
            PathSanitizer::path_to_utf8(PathSanitizer::utf8_path(rec->internal_file).filename());
        if (int_leaf == external || src_leaf == external)
            return rec;
    }
    return nullptr;
}

void ModelIndex::index_skinned_renderers_for_source(const std::string &source_file) {
    if (!indexed_sources_.insert(source_file).second)
        return;
    auto it = skinned_by_source_.find(source_file);
    if (it == skinned_by_source_.end())
        return;
    for (const auto *smr : it->second) {
        auto obj = db_.object(smr->asset_id);
        if (!obj)
            continue;
        const auto &file = (*obj)->reader.file();
        PPtr<> mref = get_pptr_field((*obj)->reader, "m_Mesh");
        const auto *mrec = resolve(*smr, file, mref);
        if (mrec && mrec->class_id == 43)
            mesh_to_smr_.try_emplace(mrec->asset_id, smr);
    }
}

const AssetRecord *ModelIndex::find_skinned_renderer_for_mesh(const AssetRecord &mesh) {
    std::lock_guard lock(mutex_);
    index_skinned_renderers_for_source(mesh.source_file);
    if (auto it = mesh_to_smr_.find(mesh.asset_id); it != mesh_to_smr_.end())
        return it->second;
    return nullptr;
}

std::string ModelIndex::display_name(const AssetRecord &record) const {
    if (!record.name.empty())
        return record.name;
    if (record.class_id == 95 || record.class_id == 137) {
        auto obj = db_.object(record.asset_id);
        if (obj) {
            const auto &file = (*obj)->reader.file();
            PPtr<> go_ref = get_pptr_field((*obj)->reader, "m_GameObject");
            const auto *go = resolve(record, file, go_ref);
            if (go && !go->name.empty())
                return go->name;
        }
    }
    return std::to_string(record.path_id);
}

core::Result<mesh::FbxScene> ModelBuilder::build(ModelIndex &index, const AssetRecord &record,
                                                 size_t decode_limit) {
    return checked([&]() -> mesh::FbxScene {
        auto &db = index.db();

        // If exporting a Mesh directly, try upgrading to its SkinnedMeshRenderer in the same source.
        const AssetRecord *target = &record;
        const AssetRecord *single_smr = nullptr;
        if (record.class_id == 43) {
            if (const auto *smr = index.find_skinned_renderer_for_mesh(record)) {
                single_smr = smr;
                target = smr;
            } else {
                auto obj = take(db.object(record.asset_id));
                const auto *umesh = std::get_if<Mesh>(&obj->value);
                require(umesh != nullptr, "Object is not a Mesh");
                io::ByteBuffer streamed;
                if (umesh->vertex_buffer.empty() && umesh->stream.size)
                    streamed =
                        take(take(db.stream(record.asset_id, umesh->stream))
                                 .read_range(0, size_t(umesh->stream.size)));
                auto decoded = take(mesh::MeshDecoder::decode(*obj, streamed, decode_limit));
                if (decoded.name.empty())
                    decoded.name = record.name.empty() ? ("Mesh_" + std::to_string(record.path_id))
                                                       : record.name;
                mesh::FbxScene scene;
                scene.name = decoded.name;
                mesh::FbxNode mesh_node;
                mesh_node.name = decoded.name;
                scene.nodes.push_back(std::move(mesh_node));
                mesh::FbxMeshBinding binding;
                binding.node_index = 0;
                binding.mesh = std::move(decoded);
                scene.meshes.push_back(std::move(binding));
                return scene;
            }
        }

        // Resolve root GameObject from Animator (95), SkinnedMeshRenderer (137), or GameObject (1).
        const AssetRecord *start_go = nullptr;
        if (target->class_id == 1) {
            start_go = target;
        } else if (target->class_id == 95 || target->class_id == 137) {
            auto obj = take(db.object(target->asset_id));
            PPtr<> go_ref = get_pptr_field(obj->reader, "m_GameObject");
            start_go = index.resolve(*target, obj->reader.file(), go_ref);
            require(start_go != nullptr, "Component has no resolvable GameObject",
                    ErrorCode::NotFound);
        } else {
            throw Error{ErrorCode::NotSupported, "Unsupported asset type for rigged FBX export"};
        }

        // Find start Transform (4 = Transform, 224 = RectTransform).
        auto find_transform = [&](const AssetRecord &go_rec) -> const AssetRecord * {
            auto obj = db.object(go_rec.asset_id);
            if (!obj)
                return nullptr;
            const auto &file = (*obj)->reader.file();
            auto go = read_game_object((*obj)->reader, go_rec);
            for (const auto &comp : go.components) {
                const auto *crec = index.resolve(go_rec, file, comp);
                if (crec && (crec->class_id == 4 || crec->class_id == 224))
                    return crec;
            }
            return nullptr;
        };

        const AssetRecord *root_tr = find_transform(*start_go);
        require(root_tr != nullptr, "GameObject has no Transform component", ErrorCode::NotFound);

        // Walk up m_Father to the hierarchy root (cycle-guarded).
        std::unordered_set<uint64_t> up_visited;
        up_visited.insert(root_tr->asset_id);
        for (;;) {
            auto trobj = db.object(root_tr->asset_id);
            if (!trobj)
                break;
            auto td = read_transform((*trobj)->reader);
            const auto *parent = index.resolve(*root_tr, (*trobj)->reader.file(), td.father);
            if (!parent || (parent->class_id != 4 && parent->class_id != 224) ||
                !up_visited.insert(parent->asset_id).second)
                break;
            root_tr = parent;
        }

        mesh::FbxScene scene;
        std::unordered_map<uint64_t, int> transform_to_node;
        std::unordered_map<uint32_t, int> hash_to_node;
        std::unordered_set<uint64_t> visited_tr;

        struct NodeInfo {
            int node_index;
            const AssetRecord *go_rec;
            std::string path;
        };
        std::vector<NodeInfo> traversed;

        auto walk = [&](auto &&self, const AssetRecord &tr_rec, int parent_idx,
                        const std::string &parent_path) -> void {
            if (!visited_tr.insert(tr_rec.asset_id).second || scene.nodes.size() >= 16384)
                return;
            auto trobj = db.object(tr_rec.asset_id);
            if (!trobj)
                return;
            const auto &tfile = (*trobj)->reader.file();
            TransformData td = read_transform((*trobj)->reader);
            const auto *go_rec = index.resolve(tr_rec, tfile, td.game_object);
            std::string node_name = go_rec ? go_rec->name : std::string{};
            if (go_rec && node_name.empty()) {
                auto go_obj = db.object(go_rec->asset_id);
                if (go_obj)
                    node_name = read_game_object((*go_obj)->reader, *go_rec).name;
            }
            if (node_name.empty())
                node_name = "Node_" + std::to_string(tr_rec.path_id);

            mesh::FbxNode node;
            node.name = node_name;
            node.parent = parent_idx;
            // Unity LH -> FBX RH conversion (matches ModelConverter.SetFrame)
            node.translation = {-td.pos[0], td.pos[1], td.pos[2]};
            node.rotation_deg =
                mesh::FbxExporter::quat_to_euler_xyz_deg({td.rot[0], -td.rot[1], -td.rot[2], td.rot[3]});
            node.scale = {td.scale[0], td.scale[1], td.scale[2]};

            const int idx = static_cast<int>(scene.nodes.size());
            scene.nodes.push_back(std::move(node));
            transform_to_node[tr_rec.asset_id] = idx;

            const std::string path =
                parent_path.empty() ? (parent_idx < 0 ? "" : node_name) : (parent_path + "/" + node_name);
            if (!path.empty())
                hash_to_node.try_emplace(unity_crc32(path), idx);
            hash_to_node.try_emplace(unity_crc32(node_name), idx);

            if (go_rec)
                traversed.push_back({idx, go_rec, path});

            for (const auto &child_ref : td.children) {
                const auto *child = index.resolve(tr_rec, tfile, child_ref);
                if (child && (child->class_id == 4 || child->class_id == 224))
                    self(self, *child, idx, path);
            }
        };

        walk(walk, *root_tr, -1, "");
        require(!scene.nodes.empty(), "Hierarchy produced no nodes");
        scene.name = scene.nodes[0].name;

        // Collect renderable meshes from traversed GameObjects.
        for (const auto &info : traversed) {
            if (!info.go_rec)
                continue;
            auto go_obj = db.object(info.go_rec->asset_id);
            if (!go_obj)
                continue;
            const auto &gfile = (*go_obj)->reader.file();
            auto go = read_game_object((*go_obj)->reader, *info.go_rec);

            const AssetRecord *mesh_filter = nullptr;
            const AssetRecord *mesh_renderer = nullptr;
            for (const auto &comp_ref : go.components) {
                const auto *crec = index.resolve(*info.go_rec, gfile, comp_ref);
                if (!crec)
                    continue;
                if (crec->class_id == 137) {
                    if (single_smr && crec->asset_id != single_smr->asset_id)
                        continue;
                    auto smr_obj = db.object(crec->asset_id);
                    if (smr_obj) {
                        build_mesh_binding(index, *crec, (*smr_obj)->reader, info.node_index, true,
                                           transform_to_node, hash_to_node, scene.meshes,
                                           decode_limit);
                    }
                } else if (crec->class_id == 33) {
                    mesh_filter = crec;
                } else if (crec->class_id == 23) {
                    mesh_renderer = crec;
                }
            }
            if (!single_smr && mesh_filter) {
                auto mf_obj = db.object(mesh_filter->asset_id);
                if (mf_obj) {
                    PPtr<> mref = get_pptr_field((*mf_obj)->reader, "m_Mesh");
                    const auto *mrec = index.resolve(*mesh_filter, (*mf_obj)->reader.file(), mref);
                    if (mrec && mrec->class_id == 43) {
                        if (mesh_renderer) {
                            auto mr_obj = db.object(mesh_renderer->asset_id);
                            if (mr_obj) {
                                // Use MeshFilter's m_Mesh with MeshRenderer's m_Materials.
                                auto mesh_obj = db.object(mrec->asset_id);
                                if (mesh_obj) {
                                    const auto *umesh = std::get_if<Mesh>(&(*mesh_obj)->value);
                                    io::ByteBuffer streamed;
                                    if (umesh && umesh->vertex_buffer.empty() && umesh->stream.size) {
                                        if (auto st = db.stream(mrec->asset_id, umesh->stream)) {
                                            if (auto buf =
                                                    st->read_range(0, size_t(umesh->stream.size)))
                                                streamed = std::move(*buf);
                                        }
                                    }
                                    if (umesh) {
                                        if (auto decoded = mesh::MeshDecoder::decode(
                                                **mesh_obj, streamed, decode_limit)) {
                                            if (decoded->name.empty())
                                                decoded->name = mrec->name.empty()
                                                                    ? info.go_rec->name
                                                                    : mrec->name;
                                            mesh::FbxMeshBinding binding;
                                            binding.node_index = info.node_index;
                                            auto mat_refs = read_pptr_array(
                                                find_field((*mr_obj)->reader, "m_Materials", 1),
                                                (*mr_obj)->reader.file());
                                            binding.materials.reserve(decoded->primitives.size());
                                            for (size_t i = 0; i < decoded->primitives.size(); ++i) {
                                                if (i < mat_refs.size())
                                                    binding.materials.push_back(material_name(
                                                        index, *mesh_renderer,
                                                        (*mr_obj)->reader.file(), mat_refs[i], i));
                                                else
                                                    binding.materials.push_back("Material_" +
                                                                                std::to_string(i));
                                            }
                                            binding.mesh = std::move(*decoded);
                                            scene.meshes.push_back(std::move(binding));
                                        }
                                    }
                                }
                            }
                        } else {
                            build_mesh_binding(index, *mesh_filter, (*mf_obj)->reader,
                                               info.node_index, false, transform_to_node,
                                               hash_to_node, scene.meshes, decode_limit);
                        }
                    }
                }
            }
        }

        require(!scene.meshes.empty(), "GameObject has no mesh to export", ErrorCode::NotFound);
        return scene;
    });
}

} // namespace assetstudio::exporter
