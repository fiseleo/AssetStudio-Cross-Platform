#include "RenderTypes.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace assetstudio::renderer {
namespace {
void check_keys(const auto& keys) {
    float prev = -1;
    for (const auto& key : keys) {
        if (!std::isfinite(key.time) || key.time < 0 || key.time <= prev)
            throw std::invalid_argument("Expected strictly increasing key times");
        prev = key.time;
    }
}
template<class T>
T interpolate(const std::vector<Keyframe<T>>& keys, float t, T rest) {
    if (keys.empty()) return rest;
    auto b = std::ranges::upper_bound(keys, t, {}, &Keyframe<T>::time);
    if (b == keys.begin()) return keys.front().value;
    if (b == keys.end()) return keys.back().value;
    const auto& a = b[-1];
    float f = (t - a.time) / (b->time - a.time);
    if constexpr (std::is_same_v<T, glm::quat>) return glm::slerp(a.value, b->value, f);
    else return glm::mix(a.value, b->value, f);
}
}
AnimationPlayer::AnimationPlayer(std::vector<Joint> rest_pose, AnimationClip clip)
    : rest_(std::move(rest_pose)), clip_(std::move(clip)) {
    if (rest_.size() > BonePalette::max_bones || !std::isfinite(clip_.duration) || clip_.duration < 0)
        throw std::invalid_argument("Invalid skeleton size or clip duration");
    std::array<int, BonePalette::max_bones> state{};
    auto visit = [&](auto&& self, uint32_t i) -> void {
        if (i >= rest_.size() || state[i] == 1) throw std::invalid_argument("Invalid joint hierarchy");
        if (state[i] == 2) return;
        state[i] = 1;
        if (rest_[i].parent != -1) self(self, static_cast<uint32_t>(rest_[i].parent));
        state[i] = 2;
        order_.push_back(i);
    };
    for (uint32_t i = 0; i < rest_.size(); ++i) visit(visit, i);
    for (auto& track : clip_.tracks) {
        if (track.joint >= rest_.size()) throw std::invalid_argument("Invalid animation joint");
        check_keys(track.translations);
        check_keys(track.scales);
        check_keys(track.rotations);
        for (auto& key : track.rotations) key.value = glm::normalize(key.value);
    }
}
BonePalette AnimationPlayer::sample(float seconds, bool loop) const {
    if (!std::isfinite(seconds)) throw std::invalid_argument("Invalid sample time");
    float t = std::max(0.f, seconds);
    if (clip_.duration > 0) {
        t = loop ? std::fmod(seconds, clip_.duration) : std::min(t, clip_.duration);
        if (t < 0) t += clip_.duration;
    }
    std::array<Joint, BonePalette::max_bones> pose;
    std::ranges::copy(rest_, pose.begin());
    for (const auto& track : clip_.tracks) {
        auto& j = pose[track.joint];
        j.translation = interpolate(track.translations, t, j.translation);
        j.rotation = interpolate(track.rotations, t, j.rotation);
        j.scale = interpolate(track.scales, t, j.scale);
    }
    BonePalette result;
    result.count = static_cast<uint32_t>(rest_.size());
    for (auto i : order_) {
        const auto& j = pose[i];
        auto local = glm::translate(glm::mat4(1), j.translation) * glm::mat4_cast(glm::normalize(j.rotation));
        local = glm::scale(local, j.scale);
        result.matrices[i] = j.parent < 0 ? local : result.matrices[static_cast<size_t>(j.parent)] * local;
    }
    for (auto i : order_) result.matrices[i] *= pose[i].inverse_bind;
    return result;
}
}
