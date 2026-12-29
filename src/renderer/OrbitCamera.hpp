#pragma once
#include <glm/glm.hpp>

namespace assetstudio::renderer {
struct OrbitCamera {
    // Angles are radians. Pan distances are in camera-plane world units.
    float yaw = 0, pitch = 0, distance = 3;
    glm::vec3 target{};
    float fov_y = glm::radians(45.f), aspect = 1, near_plane = .01f, far_plane = 1000;
    void orbit(float dx, float dy);
    void pan(float dx, float dy);
    void zoom(float steps);
    void fit_bounds(glm::vec3 min, glm::vec3 max);
    glm::vec3 position() const;
    glm::mat4 view_matrix() const;
    glm::mat4 proj_matrix() const;
    glm::mat4 proj_matrix(float viewport_aspect) const;
};
}
