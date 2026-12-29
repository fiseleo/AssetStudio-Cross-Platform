#pragma once
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <array>
#include <cstdint>
#include <vector>

namespace assetstudio::renderer {
enum class RenderMode { Lit, Unlit, Wireframe, Normals, UV, Texture2D };
struct RenderVertex {
    glm::vec3 pos{}, normal{0, 0, 1};
    glm::vec2 uv{};
    glm::uvec4 bone_indices{};
    glm::vec4 bone_weights{};
};
struct RenderMesh {
    std::vector<RenderVertex> vertices;
    std::vector<uint32_t> indices; // Triangle list, sequential if empty.
};
struct RenderTexture {
    uint32_t width{}, height{};
    std::vector<uint8_t> rgba; // Tightly packed, top row first.
};
struct MaterialParams {
    glm::vec4 base_color{1};
    float metallic = 0, roughness = .5f;
    RenderMode mode = RenderMode::Lit;
    bool double_sided = false, has_texture = false;
};
struct BonePalette {
    static constexpr uint32_t max_bones = 128;
    std::array<glm::mat4, max_bones> matrices{};
    uint32_t count{};
};
struct Joint {
    int parent = -1;
    glm::vec3 translation{};
    glm::quat rotation{1, 0, 0, 0};
    glm::vec3 scale{1};
    glm::mat4 inverse_bind{1};
};
template<class T> struct Keyframe { float time; T value; };
struct AnimationTrack {
    uint32_t joint{};
    std::vector<Keyframe<glm::vec3>> translations;
    std::vector<Keyframe<glm::quat>> rotations;
    std::vector<Keyframe<glm::vec3>> scales;
};
struct AnimationClip {
    float duration{}; // Seconds. Missing channels retain their local rest transforms.
    std::vector<AnimationTrack> tracks;
};
class AnimationPlayer {
public:
    AnimationPlayer(std::vector<Joint> rest_pose, AnimationClip clip);
    BonePalette sample(float seconds, bool loop = false) const;
private:
    std::vector<Joint> rest_;
    AnimationClip clip_;
    std::vector<uint32_t> order_;
};
}
