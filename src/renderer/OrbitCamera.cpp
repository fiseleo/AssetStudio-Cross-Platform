#include "OrbitCamera.hpp"
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace assetstudio::renderer {
namespace {
constexpr float limit = 1.5706f;
}
void OrbitCamera::orbit(float dx, float dy) {
    yaw = std::remainder(yaw + dx, 6.2831853f);
    pitch = std::clamp(pitch + dy, -limit, limit);
}
void OrbitCamera::pan(float dx, float dy) {
    target += glm::transpose(glm::mat3(view_matrix())) * glm::vec3(dx, dy, 0);
}
void OrbitCamera::zoom(float steps) {
    distance = std::clamp(distance * std::exp(-.15f * steps), near_plane * 1.1f, far_plane);
}
void OrbitCamera::fit_bounds(glm::vec3 min, glm::vec3 max) {
    target = min * .5f + max * .5f;
    float radius = std::max(glm::length(max - target), .001f);
    float half_angle = std::atan(std::tan(fov_y * .5f) * std::min(1.f, aspect));
    distance = 1.05f * radius / std::sin(half_angle);
    near_plane = distance * .001f;
    far_plane = distance * 100;
}
glm::vec3 OrbitCamera::position() const {
    float p = std::clamp(pitch, -limit, limit);
    return target + distance * glm::vec3(std::sin(yaw) * std::cos(p), std::sin(p),
                                         std::cos(yaw) * std::cos(p));
}
glm::mat4 OrbitCamera::view_matrix() const {
    return glm::lookAtRH(position(), target, {0, 1, 0});
}
glm::mat4 OrbitCamera::proj_matrix() const { return proj_matrix(aspect); }
glm::mat4 OrbitCamera::proj_matrix(float viewport_aspect) const {
    if (!(viewport_aspect > 0 && near_plane > 0 && far_plane > near_plane && fov_y > 0 && fov_y < 3.141593f))
        throw std::invalid_argument("Invalid perspective frustum");
    auto projection = glm::perspectiveRH_ZO(fov_y, viewport_aspect, near_plane, far_plane);
    projection[1][1] *= -1;
    return projection;
}
}
