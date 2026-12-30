#pragma once
#include "mesh/FbxExporter.hpp"
#include "unity/assets/AssetDatabase.hpp"
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace assetstudio::exporter {

class ModelIndex {
  public:
    explicit ModelIndex(unity::AssetDatabase &db);

    const unity::AssetRecord *resolve(const unity::AssetRecord &source,
                                      const unity::SerializedFile &file,
                                      unity::PPtr<> ref) const;

    // Lazy lookup from Mesh asset_id -> referencing SkinnedMeshRenderer asset_id (same source preferred).
    const unity::AssetRecord *find_skinned_renderer_for_mesh(const unity::AssetRecord &mesh);

    // Friendly output filename stem for GameObject / Animator / SkinnedMeshRenderer / AnimationClip / Mesh.
    std::string display_name(const unity::AssetRecord &record) const;

    const std::vector<const unity::AssetRecord *> &animators() const { return animators_; }
    const std::vector<const unity::AssetRecord *> &animation_clips() const {
        return animation_clips_;
    }

    unity::AssetDatabase &db() const { return db_; }

  private:
    void index_skinned_renderers_for_source(const std::string &source_file);

    unity::AssetDatabase &db_;
    std::unordered_map<int64_t, std::vector<const unity::AssetRecord *>> by_path_id_;
    std::unordered_map<std::string, std::vector<const unity::AssetRecord *>> skinned_by_source_;
    std::vector<const unity::AssetRecord *> animators_;
    std::vector<const unity::AssetRecord *> animation_clips_;
    std::mutex mutex_;
    std::unordered_set<std::string> indexed_sources_;
    std::unordered_map<uint64_t, const unity::AssetRecord *> mesh_to_smr_;
};

class ModelBuilder {
  public:
    static core::Result<mesh::FbxScene> build(ModelIndex &index,
                                              const unity::AssetRecord &record,
                                              size_t decode_limit = 256u << 20);
};

} // namespace assetstudio::exporter
