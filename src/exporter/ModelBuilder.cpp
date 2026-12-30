#include "ModelBuilder.hpp"
#include "AnimationDecoder.hpp"
#include "PathSanitizer.hpp"
#include "mesh/MeshDecoder.hpp"
#include "unity/Parse.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
    std::array<double, 4> rot{0.0, 0.0, 0.0, 1.0};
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
            if (field.name == "m_GameObject" &&
                r.r.remaining() >= (file.header.version >= 14 ? 12u : 8u)) {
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

void register_path_hashes(const std::string &full_path, int idx,
                          std::unordered_map<uint32_t, int> &hash_to_node,
                          std::unordered_map<std::string, int> &path_to_node) {
    if (full_path.empty()) {
        hash_to_node.try_emplace(unity_crc32(""), idx);
        path_to_node.try_emplace("", idx);
        return;
    }
    std::string_view cur = full_path;
    for (;;) {
        hash_to_node.try_emplace(unity_crc32(cur), idx);
        path_to_node.try_emplace(std::string(cur), idx);
        const size_t slash = cur.find('/');
        if (slash == std::string_view::npos)
            break;
        cur.remove_prefix(slash + 1);
    }
}

void collect_controller_clips(ModelIndex &index, const AssetRecord &controller_rec,
                              std::unordered_set<uint64_t> &visited_ctrl,
                              std::unordered_set<uint64_t> &seen_clips,
                              std::vector<const AssetRecord *> &out_clips) {
    if (!visited_ctrl.insert(controller_rec.asset_id).second)
        return;
    auto obj = index.db().object(controller_rec.asset_id);
    if (!obj)
        return;
    const auto &reader = (*obj)->reader;
    const auto &file = reader.file();

    if (controller_rec.class_id == 221) {
        // AnimatorOverrideController
        Bytes clips_data = find_field(reader, "m_Clips", 1);
        if (!clips_data.empty()) {
            Cursor r(clips_data, file.header.endian);
            const size_t ptr_size = file.header.version >= 14 ? 12u : 8u;
            if (r.r.remaining() >= 4) {
                const uint32_t count = r.u32();
                if (count <= 4096 && uint64_t(count) * (ptr_size * 2u) <= r.r.remaining()) {
                    for (uint32_t i = 0; i < count; ++i) {
                        PPtr<> orig_ref = read_pptr(r, file);
                        PPtr<> over_ref = read_pptr(r, file);
                        const AssetRecord *clip = index.resolve(controller_rec, file, over_ref);
                        if (!clip)
                            clip = index.resolve(controller_rec, file, orig_ref);
                        if (clip && clip->class_id == 74 &&
                            seen_clips.insert(clip->asset_id).second)
                            out_clips.push_back(clip);
                    }
                }
            }
        }
        PPtr<> base_ref = get_pptr_field(reader, "m_Controller");
        if (const auto *base = index.resolve(controller_rec, file, base_ref))
            collect_controller_clips(index, *base, visited_ctrl, seen_clips, out_clips);
    } else if (controller_rec.class_id == 91) {
        // AnimatorController
        auto refs = read_pptr_array(find_field(reader, "m_AnimationClips", 1), file);
        for (const auto &ref : refs) {
            const auto *clip = index.resolve(controller_rec, file, ref);
            if (clip && clip->class_id == 74 && seen_clips.insert(clip->asset_id).second)
                out_clips.push_back(clip);
        }
    }
}

void build_mesh_binding(
    ModelIndex &index, const AssetRecord &renderer_rec, const ObjectReader &renderer_reader,
    int node_idx, bool is_skinned, const std::unordered_map<uint64_t, int> &transform_to_node,
    const std::unordered_map<uint32_t, int> &hash_to_node,
    std::vector<mesh::FbxMeshBinding> &out_meshes,
    std::unordered_map<uint32_t, std::pair<int, std::string>> &blendshape_hash_map,
    size_t decode_limit) {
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

    auto mat_refs = read_pptr_array(find_field(renderer_reader, "m_Materials", 1), rfile);
    binding.materials.reserve(decoded->primitives.size());
    for (size_t i = 0; i < decoded->primitives.size(); ++i) {
        if (i < mat_refs.size())
            binding.materials.push_back(material_name(index, renderer_rec, rfile, mat_refs[i], i));
        else
            binding.materials.push_back("Material_" + std::to_string(i));
    }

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

    const int mesh_idx = static_cast<int>(out_meshes.size());
    for (const auto &mt : decoded->morph_targets) {
        if (mt.name.empty())
            continue;
        blendshape_hash_map.try_emplace(unity_crc32("blendShape." + mt.name),
                                        std::make_pair(mesh_idx, mt.name));
        blendshape_hash_map.try_emplace(unity_crc32(mt.name), std::make_pair(mesh_idx, mt.name));
    }

    binding.mesh = std::move(*decoded);
    out_meshes.push_back(std::move(binding));
}

struct BuiltRig {
    mesh::FbxScene scene;
    std::unordered_map<uint64_t, int> transform_to_node;
    std::unordered_map<uint32_t, int> hash_to_node;
    std::unordered_map<std::string, int> path_to_node;
    std::unordered_map<uint32_t, std::pair<int, std::string>> blendshape_hash_map;
    std::vector<const AssetRecord *> discovered_clips;
};

core::Result<BuiltRig> build_rig_from_go(ModelIndex &index, const AssetRecord &start_go,
                                         const AssetRecord *single_smr, size_t decode_limit) {
    return checked([&]() -> BuiltRig {
        auto &db = index.db();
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

        const AssetRecord *root_tr = find_transform(start_go);
        require(root_tr != nullptr, "GameObject has no Transform component", ErrorCode::NotFound);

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

        BuiltRig rig;
        std::unordered_set<uint64_t> visited_tr;
        struct NodeInfo {
            int node_index;
            const AssetRecord *go_rec;
            std::string path;
        };
        std::vector<NodeInfo> traversed;

        auto walk = [&](auto &&self, const AssetRecord &tr_rec, int parent_idx,
                        const std::string &parent_path) -> void {
            if (!visited_tr.insert(tr_rec.asset_id).second || rig.scene.nodes.size() >= 16384)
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
            node.translation = {-td.pos[0], td.pos[1], td.pos[2]};
            node.rotation_deg = mesh::FbxExporter::quat_to_euler_xyz_deg(
                {td.rot[0], -td.rot[1], -td.rot[2], td.rot[3]});
            node.scale = {td.scale[0], td.scale[1], td.scale[2]};

            const int idx = static_cast<int>(rig.scene.nodes.size());
            rig.scene.nodes.push_back(std::move(node));
            rig.transform_to_node[tr_rec.asset_id] = idx;

            const std::string path = parent_path.empty()
                                         ? (parent_idx < 0 ? "" : node_name)
                                         : (parent_path + "/" + node_name);
            register_path_hashes(path, idx, rig.hash_to_node, rig.path_to_node);
            rig.hash_to_node.try_emplace(unity_crc32(node_name), idx);

            if (go_rec)
                traversed.push_back({idx, go_rec, path});

            for (const auto &child_ref : td.children) {
                const auto *child = index.resolve(tr_rec, tfile, child_ref);
                if (child && (child->class_id == 4 || child->class_id == 224))
                    self(self, *child, idx, path);
            }
        };

        walk(walk, *root_tr, -1, "");
        require(!rig.scene.nodes.empty(), "Hierarchy produced no nodes");
        rig.scene.name = rig.scene.nodes[0].name;

        std::unordered_set<uint64_t> visited_ctrl, seen_clips;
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
                                           rig.transform_to_node, rig.hash_to_node,
                                           rig.scene.meshes, rig.blendshape_hash_map, decode_limit);
                    }
                } else if (crec->class_id == 33) {
                    mesh_filter = crec;
                } else if (crec->class_id == 23) {
                    mesh_renderer = crec;
                } else if (crec->class_id == 95) {
                    auto anim_obj = db.object(crec->asset_id);
                    if (anim_obj) {
                        PPtr<> ctrl_ref = get_pptr_field((*anim_obj)->reader, "m_Controller");
                        if (const auto *ctrl =
                                index.resolve(*crec, (*anim_obj)->reader.file(), ctrl_ref))
                            collect_controller_clips(index, *ctrl, visited_ctrl, seen_clips,
                                                     rig.discovered_clips);
                    }
                } else if (crec->class_id == 111) {
                    auto anim_obj = db.object(crec->asset_id);
                    if (anim_obj) {
                        auto refs = read_pptr_array(
                            find_field((*anim_obj)->reader, "m_Animations", 1),
                            (*anim_obj)->reader.file());
                        for (const auto &ref : refs) {
                            const auto *clip = index.resolve(*crec, (*anim_obj)->reader.file(), ref);
                            if (clip && clip->class_id == 74 &&
                                seen_clips.insert(clip->asset_id).second)
                                rig.discovered_clips.push_back(clip);
                        }
                    }
                }
            }
            if (!single_smr && mesh_filter) {
                auto mf_obj = db.object(mesh_filter->asset_id);
                if (mf_obj) {
                    PPtr<> mref = get_pptr_field((*mf_obj)->reader, "m_Mesh");
                    const auto *mrec = index.resolve(*mesh_filter, (*mf_obj)->reader.file(), mref);
                    if (mrec && mrec->class_id == 43) {
                        auto mesh_obj = db.object(mrec->asset_id);
                        if (mesh_obj) {
                            const auto *umesh = std::get_if<Mesh>(&(*mesh_obj)->value);
                            io::ByteBuffer streamed;
                            if (umesh && umesh->vertex_buffer.empty() && umesh->stream.size) {
                                if (auto st = db.stream(mrec->asset_id, umesh->stream)) {
                                    if (auto buf = st->read_range(0, size_t(umesh->stream.size)))
                                        streamed = std::move(*buf);
                                }
                            }
                            if (umesh) {
                                if (auto decoded =
                                        mesh::MeshDecoder::decode(**mesh_obj, streamed, decode_limit)) {
                                    if (decoded->name.empty())
                                        decoded->name =
                                            mrec->name.empty() ? info.go_rec->name : mrec->name;
                                    mesh::FbxMeshBinding binding;
                                    binding.node_index = info.node_index;
                                    if (mesh_renderer) {
                                        if (auto mr_obj = db.object(mesh_renderer->asset_id)) {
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
                                        }
                                    }
                                    binding.mesh = std::move(*decoded);
                                    rig.scene.meshes.push_back(std::move(binding));
                                }
                            }
                        }
                    }
                }
            }
        }

        return rig;
    });
}

} // namespace

ModelIndex::ModelIndex(AssetDatabase &db) : db_(db) {
    const auto &records = db_.records();
    by_path_id_.reserve(records.size());
    for (const auto &r : records) {
        by_path_id_[r.path_id].push_back(&r);
        if (r.class_id == 137)
            skinned_by_source_[r.source_file].push_back(&r);
        else if (r.class_id == 95)
            animators_.push_back(&r);
        else if (r.class_id == 74)
            animation_clips_.push_back(&r);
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

        // Standalone AnimationClip (74) -> FBX (with best matching loaded rig if available)
        if (record.class_id == 74) {
            auto clip_obj = take(db.object(record.asset_id));
            auto decoded = take(AnimationDecoder::decode(clip_obj->reader));
            if (decoded.name.empty())
                decoded.name = record.name.empty() ? ("Clip_" + std::to_string(record.path_id))
                                                   : record.name;

            // Find best matching Animator rig among loaded records (bounded scan).
            const size_t max_scan = std::min<size_t>(index.animators().size(), 64);
            std::unordered_set<uint32_t> clip_hashes;
            for (const auto &bc : decoded.bones)
                clip_hashes.insert(bc.path_hash);

            const AssetRecord *best_go = nullptr;
            size_t best_score = 0;
            for (size_t i = 0; i < max_scan; ++i) {
                const auto *anim_rec = index.animators()[i];
                auto aobj = db.object(anim_rec->asset_id);
                if (!aobj)
                    continue;
                PPtr<> go_ref = get_pptr_field((*aobj)->reader, "m_GameObject");
                const auto *go = index.resolve(*anim_rec, (*aobj)->reader.file(), go_ref);
                if (!go)
                    continue;
                auto rig = build_rig_from_go(index, *go, nullptr, decode_limit);
                if (!rig || rig->scene.meshes.empty())
                    continue;
                size_t score = 0;
                for (uint32_t h : clip_hashes)
                    if (rig->hash_to_node.contains(h))
                        ++score;
                if (score > best_score) {
                    best_score = score;
                    best_go = go;
                }
            }

            if (best_go && best_score >= 2) {
                auto rig = take(build_rig_from_go(index, *best_go, nullptr, decode_limit));
                auto anim = AnimationDecoder::bind_to_scene(decoded, rig.hash_to_node,
                                                            rig.path_to_node,
                                                            rig.blendshape_hash_map);
                if (!anim.tracks.empty() || !anim.blend_shapes.empty())
                    rig.scene.animations.push_back(std::move(anim));
                rig.scene.name = decoded.name;
                return std::move(rig.scene);
            }

            // Fallback: synthesize skeleton nodes directly from the AnimationClip tracks.
            mesh::FbxScene scene;
            scene.name = decoded.name;
            mesh::FbxNode root;
            root.name = "Root";
            root.parent = -1;
            scene.nodes.push_back(std::move(root));
            std::unordered_map<uint32_t, int> hmap;
            std::unordered_map<std::string, int> pmap;
            for (const auto &bc : decoded.bones) {
                mesh::FbxNode bone;
                bone.name = bc.path.empty() ? ("Bone_" + std::to_string(bc.path_hash)) : bc.path;
                bone.parent = 0;
                bone.is_bone = true;
                const int idx = static_cast<int>(scene.nodes.size());
                scene.nodes.push_back(std::move(bone));
                hmap[bc.path_hash] = idx;
                if (!bc.path.empty())
                    pmap[bc.path] = idx;
            }
            auto anim = AnimationDecoder::bind_to_scene(decoded, hmap, pmap, {});
            if (!anim.tracks.empty())
                scene.animations.push_back(std::move(anim));
            return scene;
        }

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

        auto rig = take(build_rig_from_go(index, *start_go, single_smr, decode_limit));
        require(!rig.scene.meshes.empty(), "GameObject has no mesh to export", ErrorCode::NotFound);

        // Attach discovered AnimationClips (from AnimatorController / AnimatorOverrideController / Animation)
        if (!single_smr) {
            auto clips = rig.discovered_clips;
            // Fallback: if no controller clips resolved and clip count is small, match by bone path hash.
            if (clips.empty() && !index.animation_clips().empty() &&
                index.animation_clips().size() <= 256) {
                for (const auto *crec : index.animation_clips()) {
                    auto cobj = db.object(crec->asset_id);
                    if (!cobj)
                        continue;
                    auto hashes = AnimationDecoder::extract_bone_hashes((*cobj)->reader);
                    size_t hits = 0;
                    for (uint32_t h : hashes) {
                        if (rig.hash_to_node.contains(h) && ++hits >= 2) {
                            clips.push_back(crec);
                            break;
                        }
                    }
                }
            }
            for (const auto *crec : clips) {
                auto cobj = db.object(crec->asset_id);
                if (!cobj)
                    continue;
                auto decoded = AnimationDecoder::decode((*cobj)->reader);
                if (!decoded || decoded->empty())
                    continue;
                if (decoded->name.empty())
                    decoded->name = crec->name;
                auto anim = AnimationDecoder::bind_to_scene(*decoded, rig.hash_to_node,
                                                            rig.path_to_node,
                                                            rig.blendshape_hash_map);
                if (!anim.tracks.empty() || !anim.blend_shapes.empty())
                    rig.scene.animations.push_back(std::move(anim));
            }
        }

        return std::move(rig.scene);
    });
}

} // namespace assetstudio::exporter
