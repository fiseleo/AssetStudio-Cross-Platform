#include <gtest/gtest.h>

#include "renderer/OrbitCamera.hpp"
#include "renderer/RenderTypes.hpp"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {

namespace renderer = assetstudio::renderer;

bool matrix_is_finite(const glm::mat4& matrix) {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(matrix[column][row])) return false;
        }
    }
    return true;
}

void expect_matrix_near(const glm::mat4& actual, const glm::mat4& expected, float tolerance) {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            EXPECT_NEAR(actual[column][row], expected[column][row], tolerance)
                << "matrix element [" << column << "][" << row << "]";
        }
    }
}

glm::mat4 local_matrix(const renderer::Joint& joint) {
    glm::mat4 local = glm::translate(glm::mat4(1.f), joint.translation) *
                      glm::mat4_cast(glm::normalize(joint.rotation));
    return glm::scale(local, joint.scale);
}

glm::vec3 translation_of(const glm::mat4& matrix) {
    return {matrix[3][0], matrix[3][1], matrix[3][2]};
}

// ---------------------------------------------------------------------------
// OrbitCamera
// ---------------------------------------------------------------------------

TEST(OrbitCameraTest, DefaultStateAndMatrices) {
    renderer::OrbitCamera camera;
    EXPECT_FLOAT_EQ(camera.yaw, 0.f);
    EXPECT_FLOAT_EQ(camera.pitch, 0.f);
    EXPECT_FLOAT_EQ(camera.distance, 3.f);
    EXPECT_FLOAT_EQ(camera.target.x, 0.f);
    EXPECT_FLOAT_EQ(camera.target.y, 0.f);
    EXPECT_FLOAT_EQ(camera.target.z, 0.f);
    EXPECT_FLOAT_EQ(camera.fov_y, glm::radians(45.f));
    EXPECT_FLOAT_EQ(camera.aspect, 1.f);
    EXPECT_FLOAT_EQ(camera.near_plane, 0.01f);
    EXPECT_FLOAT_EQ(camera.far_plane, 1000.f);

    const glm::vec3 position = camera.position();
    EXPECT_NEAR(position.x, 0.f, 1e-6f);
    EXPECT_NEAR(position.y, 0.f, 1e-6f);
    EXPECT_NEAR(position.z, 3.f, 1e-6f);

    const glm::mat4 view = camera.view_matrix();
    const glm::mat4 projection = camera.proj_matrix();
    EXPECT_TRUE(matrix_is_finite(view));
    EXPECT_TRUE(matrix_is_finite(projection));
    expect_matrix_near(camera.proj_matrix(camera.aspect), projection, 0.f);
}

TEST(OrbitCameraTest, OrbitClampsPitchAndWrapsYaw) {
    renderer::OrbitCamera camera;
    camera.orbit(0.25f, 0.1f);
    EXPECT_NEAR(camera.yaw, 0.25f, 1e-6f);
    EXPECT_NEAR(camera.pitch, 0.1f, 1e-6f);
    EXPECT_TRUE(matrix_is_finite(camera.view_matrix()));

    camera.orbit(0.f, 100.f);
    EXPECT_FLOAT_EQ(camera.pitch, 1.5706f);
    camera.orbit(0.f, -200.f);
    EXPECT_FLOAT_EQ(camera.pitch, -1.5706f);
    const glm::vec3 clamped_position = camera.position();
    EXPECT_TRUE(std::isfinite(clamped_position.x));
    EXPECT_TRUE(std::isfinite(clamped_position.y));
    EXPECT_TRUE(std::isfinite(clamped_position.z));

    renderer::OrbitCamera wrapped;
    wrapped.orbit(2.f * glm::pi<float>() + 0.5f, 0.f);
    EXPECT_NEAR(wrapped.yaw, 0.5f, 1e-4f);
    EXPECT_LE(std::fabs(wrapped.yaw), glm::pi<float>() + 1e-4f);

    renderer::OrbitCamera negative;
    negative.orbit(-2.f * glm::pi<float>() - 0.5f, 0.f);
    EXPECT_NEAR(negative.yaw, -0.5f, 1e-4f);
}

TEST(OrbitCameraTest, PanMovesTargetInCameraPlane) {
    renderer::OrbitCamera camera;
    const float yaw = camera.yaw;
    const float pitch = camera.pitch;
    const float distance = camera.distance;

    camera.pan(0.5f, -0.25f);
    EXPECT_NEAR(camera.target.x, 0.5f, 1e-5f);
    EXPECT_NEAR(camera.target.y, -0.25f, 1e-5f);
    EXPECT_NEAR(camera.target.z, 0.f, 1e-5f);
    EXPECT_FLOAT_EQ(camera.yaw, yaw);
    EXPECT_FLOAT_EQ(camera.pitch, pitch);
    EXPECT_FLOAT_EQ(camera.distance, distance);

    renderer::OrbitCamera rotated;
    rotated.yaw = glm::radians(90.f);
    rotated.pan(1.f, 0.f);
    EXPECT_NEAR(rotated.target.x, 0.f, 1e-5f);
    EXPECT_NEAR(rotated.target.y, 0.f, 1e-5f);
    EXPECT_NEAR(rotated.target.z, -1.f, 1e-5f);

    renderer::OrbitCamera vertical;
    vertical.yaw = glm::radians(90.f);
    vertical.pan(0.f, 2.f);
    EXPECT_NEAR(vertical.target.x, 0.f, 1e-5f);
    EXPECT_NEAR(vertical.target.y, 2.f, 1e-5f);
    EXPECT_NEAR(vertical.target.z, 0.f, 1e-5f);
}

TEST(OrbitCameraTest, ZoomScalesAndClampsDistance) {
    renderer::OrbitCamera camera;
    camera.zoom(1.f);
    EXPECT_NEAR(camera.distance, 3.f * std::exp(-0.15f), 1e-5f);

    camera.zoom(-1.f);
    EXPECT_NEAR(camera.distance, 3.f, 1e-4f);

    camera.zoom(10000.f);
    EXPECT_NEAR(camera.distance, camera.near_plane * 1.1f, 1e-6f);

    camera.zoom(-10000.f);
    EXPECT_NEAR(camera.distance, camera.far_plane, 1e-4f);

    renderer::OrbitCamera custom;
    custom.near_plane = 0.5f;
    custom.far_plane = 20.f;
    custom.zoom(10000.f);
    EXPECT_NEAR(custom.distance, 0.55f, 1e-5f);
    custom.zoom(-10000.f);
    EXPECT_NEAR(custom.distance, 20.f, 1e-4f);
}

TEST(OrbitCameraTest, FitBoundsFramesCornersAndUpdatesPlanes) {
    renderer::OrbitCamera camera;
    camera.aspect = 1.f;
    camera.fov_y = glm::radians(60.f);
    const glm::vec3 minimum{-1.f, -1.f, -1.f};
    const glm::vec3 maximum{1.f, 1.f, 1.f};
    camera.fit_bounds(minimum, maximum);

    EXPECT_NEAR(camera.target.x, 0.f, 1e-6f);
    EXPECT_NEAR(camera.target.y, 0.f, 1e-6f);
    EXPECT_NEAR(camera.target.z, 0.f, 1e-6f);

    const float radius = glm::length(maximum - camera.target);
    const float half_angle = std::atan(std::tan(camera.fov_y * 0.5f) * std::min(1.f, camera.aspect));
    const float expected_distance = 1.05f * radius / std::sin(half_angle);
    EXPECT_NEAR(camera.distance, expected_distance, 1e-4f);
    EXPECT_NEAR(camera.near_plane, camera.distance * 0.001f, 1e-6f);
    EXPECT_NEAR(camera.far_plane, camera.distance * 100.f, 1e-3f);
    EXPECT_LT(camera.near_plane, camera.far_plane);

    const glm::mat4 view = camera.view_matrix();
    const glm::mat4 projection = camera.proj_matrix(camera.aspect);
    EXPECT_TRUE(matrix_is_finite(view));
    EXPECT_TRUE(matrix_is_finite(projection));
    for (float x : {-1.f, 1.f}) {
        for (float y : {-1.f, 1.f}) {
            for (float z : {-1.f, 1.f}) {
                const glm::vec4 clip = projection * view * glm::vec4{x, y, z, 1.f};
                ASSERT_GT(clip.w, 0.f);
                const glm::vec4 ndc = clip / clip.w;
                EXPECT_LE(std::fabs(ndc.x), 1.0001f);
                EXPECT_LE(std::fabs(ndc.y), 1.0001f);
                EXPECT_GE(ndc.z, 0.f);
                EXPECT_LE(ndc.z, 1.f);
            }
        }
    }

    renderer::OrbitCamera wide;
    wide.aspect = 0.5f;
    wide.fit_bounds(minimum, maximum);
    EXPECT_GT(wide.distance, camera.distance);
    const glm::mat4 wide_view = wide.view_matrix();
    const glm::mat4 wide_projection = wide.proj_matrix(wide.aspect);
    for (float x : {-1.f, 1.f}) {
        for (float y : {-1.f, 1.f}) {
            for (float z : {-1.f, 1.f}) {
                const glm::vec4 clip = wide_projection * wide_view * glm::vec4{x, y, z, 1.f};
                ASSERT_GT(clip.w, 0.f);
                const glm::vec4 ndc = clip / clip.w;
                EXPECT_LE(std::fabs(ndc.x), 1.0001f);
                EXPECT_LE(std::fabs(ndc.y), 1.0001f);
                EXPECT_GE(ndc.z, 0.f);
                EXPECT_LE(ndc.z, 1.f);
            }
        }
    }

    renderer::OrbitCamera degenerate;
    degenerate.aspect = 1.f;
    degenerate.fit_bounds(glm::vec3{4.f, 4.f, 4.f}, glm::vec3{4.f, 4.f, 4.f});
    EXPECT_NEAR(degenerate.target.x, 4.f, 1e-6f);
    EXPECT_NEAR(degenerate.target.y, 4.f, 1e-6f);
    EXPECT_NEAR(degenerate.target.z, 4.f, 1e-6f);
    EXPECT_GT(degenerate.distance, 0.f);
    EXPECT_TRUE(std::isfinite(degenerate.distance));
    EXPECT_LT(degenerate.near_plane, degenerate.far_plane);
}

TEST(OrbitCameraTest, ProjectionUsesVulkanClipSpace) {
    renderer::OrbitCamera camera;
    const glm::mat4 view = camera.view_matrix();
    const glm::mat4 projection = camera.proj_matrix();
    EXPECT_TRUE(matrix_is_finite(projection));
    EXPECT_LT(projection[1][1], 0.f);
    EXPECT_LT(projection[2][2], 0.f);

    const glm::vec4 origin_clip = projection * view * glm::vec4{0.f, 0.f, 0.f, 1.f};
    ASSERT_GT(origin_clip.w, 0.f);
    const float origin_depth = origin_clip.z / origin_clip.w;
    EXPECT_GT(origin_depth, 0.f);
    EXPECT_LT(origin_depth, 1.f);

    const glm::vec4 above_clip = projection * view * glm::vec4{0.f, 1.f, 0.f, 1.f};
    ASSERT_GT(above_clip.w, 0.f);
    EXPECT_LT(above_clip.y / above_clip.w, 0.f);

    const glm::vec4 right_clip = projection * view * glm::vec4{1.f, 0.f, 0.f, 1.f};
    ASSERT_GT(right_clip.w, 0.f);
    EXPECT_GT(right_clip.x / right_clip.w, 0.f);

    const float near_world_z = camera.position().z - camera.near_plane;
    const glm::vec4 near_clip = projection * view * glm::vec4{0.f, 0.f, near_world_z, 1.f};
    ASSERT_GT(near_clip.w, 0.f);
    EXPECT_NEAR(near_clip.z / near_clip.w, 0.f, 1e-4f);

    const float far_world_z = camera.position().z - camera.far_plane;
    const glm::vec4 far_clip = projection * view * glm::vec4{0.f, 0.f, far_world_z, 1.f};
    ASSERT_GT(far_clip.w, 0.f);
    EXPECT_NEAR(far_clip.z / far_clip.w, 1.f, 1e-3f);

    const glm::mat4 wide = camera.proj_matrix(2.f);
    const glm::mat4 narrow = camera.proj_matrix(1.f);
    EXPECT_NEAR(narrow[0][0], wide[0][0] * 2.f, 1e-5f);
    EXPECT_NEAR(narrow[1][1], wide[1][1], 1e-6f);
}

TEST(OrbitCameraTest, ProjectionRejectsInvalidFrustum) {
    renderer::OrbitCamera camera;
    EXPECT_THROW(camera.proj_matrix(0.f), std::invalid_argument);
    EXPECT_THROW(camera.proj_matrix(-1.f), std::invalid_argument);

    renderer::OrbitCamera bad_near;
    bad_near.near_plane = 0.f;
    EXPECT_THROW(bad_near.proj_matrix(1.f), std::invalid_argument);

    renderer::OrbitCamera equal_planes;
    equal_planes.far_plane = equal_planes.near_plane;
    EXPECT_THROW(equal_planes.proj_matrix(1.f), std::invalid_argument);

    renderer::OrbitCamera inverted_planes;
    inverted_planes.far_plane = inverted_planes.near_plane - 1.f;
    EXPECT_THROW(inverted_planes.proj_matrix(1.f), std::invalid_argument);

    renderer::OrbitCamera zero_fov;
    zero_fov.fov_y = 0.f;
    EXPECT_THROW(zero_fov.proj_matrix(1.f), std::invalid_argument);

    renderer::OrbitCamera too_wide_fov;
    too_wide_fov.fov_y = 3.2f;
    EXPECT_THROW(too_wide_fov.proj_matrix(1.f), std::invalid_argument);

    renderer::OrbitCamera bad_aspect;
    bad_aspect.aspect = 0.f;
    EXPECT_THROW(bad_aspect.proj_matrix(), std::invalid_argument);
}

// ---------------------------------------------------------------------------
// RenderTypes and AnimationPlayer
// ---------------------------------------------------------------------------

TEST(BonePaletteTest, SizeLimitAndSkeletonValidation) {
    renderer::BonePalette palette;
    EXPECT_EQ(renderer::BonePalette::max_bones, 128u);
    EXPECT_EQ(palette.matrices.size(), static_cast<size_t>(renderer::BonePalette::max_bones));
    EXPECT_EQ(palette.count, 0u);

    std::vector<renderer::Joint> maximum(renderer::BonePalette::max_bones);
    renderer::AnimationPlayer player(maximum, renderer::AnimationClip{});
    const renderer::BonePalette sampled = player.sample(0.f);
    EXPECT_EQ(sampled.count, renderer::BonePalette::max_bones);
    for (size_t index = 0; index < sampled.matrices.size(); ++index) {
        expect_matrix_near(sampled.matrices[index], glm::mat4(1.f), 1e-5f);
    }

    std::vector<renderer::Joint> too_many(renderer::BonePalette::max_bones + 1);
    EXPECT_THROW(renderer::AnimationPlayer(too_many, renderer::AnimationClip{}),
                 std::invalid_argument);

    std::vector<renderer::Joint> cycle(2);
    cycle[0].parent = 1;
    cycle[1].parent = 0;
    EXPECT_THROW(renderer::AnimationPlayer(cycle, renderer::AnimationClip{}),
                 std::invalid_argument);

    std::vector<renderer::Joint> bad_parent(1);
    bad_parent[0].parent = 5;
    EXPECT_THROW(renderer::AnimationPlayer(bad_parent, renderer::AnimationClip{}),
                 std::invalid_argument);

    std::vector<renderer::Joint> one_joint(1);
    renderer::AnimationClip invalid_track_joint;
    invalid_track_joint.duration = 1.f;
    renderer::AnimationTrack track;
    track.joint = 1;
    track.translations.push_back({0.f, glm::vec3{0.f}});
    invalid_track_joint.tracks.push_back(track);
    EXPECT_THROW(renderer::AnimationPlayer(one_joint, invalid_track_joint),
                 std::invalid_argument);

    renderer::AnimationClip bad_keys;
    bad_keys.duration = 2.f;
    renderer::AnimationTrack bad_key_track;
    bad_key_track.joint = 0;
    bad_key_track.translations.push_back({1.f, glm::vec3{0.f}});
    bad_key_track.translations.push_back({1.f, glm::vec3{1.f}});
    bad_keys.tracks.push_back(bad_key_track);
    EXPECT_THROW(renderer::AnimationPlayer(one_joint, bad_keys), std::invalid_argument);

    renderer::AnimationClip negative_key;
    negative_key.duration = 2.f;
    renderer::AnimationTrack negative_track;
    negative_track.joint = 0;
    negative_track.scales.push_back({-0.1f, glm::vec3{1.f}});
    negative_key.tracks.push_back(negative_track);
    EXPECT_THROW(renderer::AnimationPlayer(one_joint, negative_key), std::invalid_argument);

    renderer::AnimationClip nan_key;
    nan_key.duration = 2.f;
    renderer::AnimationTrack nan_track;
    nan_track.joint = 0;
    nan_track.rotations.push_back({std::numeric_limits<float>::quiet_NaN(),
                                   glm::quat{1.f, 0.f, 0.f, 0.f}});
    nan_key.tracks.push_back(nan_track);
    EXPECT_THROW(renderer::AnimationPlayer(one_joint, nan_key), std::invalid_argument);

    renderer::AnimationClip negative_duration;
    negative_duration.duration = -1.f;
    EXPECT_THROW(renderer::AnimationPlayer(one_joint, negative_duration),
                 std::invalid_argument);

    renderer::AnimationClip nan_duration;
    nan_duration.duration = std::numeric_limits<float>::quiet_NaN();
    EXPECT_THROW(renderer::AnimationPlayer(one_joint, nan_duration), std::invalid_argument);
}

TEST(AnimationPlayerTest, EmptyClipSafetyAndInvalidSampleTimes) {
    renderer::AnimationPlayer empty_skeleton({}, renderer::AnimationClip{});
    for (float time : {0.f, 0.5f, 1.f}) {
        const renderer::BonePalette clamped = empty_skeleton.sample(time);
        EXPECT_EQ(clamped.count, 0u);
        const renderer::BonePalette looped = empty_skeleton.sample(time, true);
        EXPECT_EQ(looped.count, 0u);
    }

    renderer::Joint rest;
    rest.translation = {2.f, 3.f, 4.f};
    rest.inverse_bind = glm::translate(glm::mat4(1.f), glm::vec3{-1.f, 0.f, 0.f});
    renderer::AnimationPlayer static_player(std::vector<renderer::Joint>{rest},
                                            renderer::AnimationClip{});
    const glm::mat4 expected =
        local_matrix(rest) * rest.inverse_bind;
    expect_matrix_near(expected, glm::translate(glm::mat4(1.f), glm::vec3{1.f, 3.f, 4.f}),
                       1e-5f);
    for (float time : {-5.f, 0.f, 1.f, 100.f}) {
        const renderer::BonePalette palette = static_player.sample(time, true);
        ASSERT_EQ(palette.count, 1u);
        expect_matrix_near(palette.matrices[0], expected, 1e-5f);
        const renderer::BonePalette clamped = static_player.sample(time, false);
        ASSERT_EQ(clamped.count, 1u);
        expect_matrix_near(clamped.matrices[0], expected, 1e-5f);
    }

    EXPECT_THROW(static_cast<void>(static_player.sample(std::numeric_limits<float>::quiet_NaN())),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(static_player.sample(std::numeric_limits<float>::infinity())),
                 std::invalid_argument);
}

TEST(AnimationPlayerTest, RestPoseAndInverseBindAtMultipleTimes) {
    renderer::Joint root;
    root.translation = {1.f, 0.f, 0.f};
    root.rotation = glm::angleAxis(glm::radians(90.f), glm::vec3{0.f, 0.f, 1.f});
    root.scale = {1.5f, 1.5f, 1.5f};
    root.inverse_bind = glm::translate(glm::mat4(1.f), glm::vec3{-0.5f, 0.25f, 0.f});

    renderer::Joint child;
    child.parent = 0;
    child.translation = {0.f, 2.f, 0.f};
    child.rotation = glm::angleAxis(glm::radians(-45.f), glm::vec3{0.f, 0.f, 1.f});
    child.scale = {1.f, 1.f, 1.f};
    child.inverse_bind = glm::translate(glm::mat4(1.f), glm::vec3{0.f, -2.f, 0.5f});

    const std::vector<renderer::Joint> rest{root, child};

    // Empty clip: every sample time evaluates the rest pose composed with inverse binds.
    renderer::AnimationPlayer rest_player(rest, renderer::AnimationClip{});
    const glm::mat4 expected_root_world = local_matrix(root);
    const glm::mat4 expected_child_world = expected_root_world * local_matrix(child);
    for (float time : {0.f, 0.5f, 1.f}) {
        const renderer::BonePalette palette = rest_player.sample(time);
        ASSERT_EQ(palette.count, 2u);
        expect_matrix_near(palette.matrices[0],
                           expected_root_world * root.inverse_bind, 1e-4f);
        expect_matrix_near(palette.matrices[1],
                           expected_child_world * child.inverse_bind, 1e-4f);
    }

    // An animated clip updates only the root translation; all missing channels keep rest values.
    renderer::AnimationClip clip;
    clip.duration = 1.f;
    renderer::AnimationTrack track;
    track.joint = 0;
    track.translations = {
        {0.f, glm::vec3{1.f, 0.f, 0.f}},
        {1.f, glm::vec3{3.f, 0.f, 0.f}},
    };
    clip.tracks.push_back(track);
    renderer::AnimationPlayer animated(std::vector<renderer::Joint>{root, child}, clip);

    const std::array<float, 3> times{0.f, 0.5f, 1.f};
    const std::array<float, 3> expected_x{1.f, 2.f, 3.f};
    for (size_t index = 0; index < times.size(); ++index) {
        renderer::Joint animated_root = root;
        animated_root.translation.x = expected_x[index];
        const glm::mat4 world_root = local_matrix(animated_root);
        const glm::mat4 world_child = world_root * local_matrix(child);
        const renderer::BonePalette palette = animated.sample(times[index]);
        ASSERT_EQ(palette.count, 2u);
        expect_matrix_near(palette.matrices[0], world_root * root.inverse_bind, 1e-4f);
        expect_matrix_near(palette.matrices[1], world_child * child.inverse_bind, 1e-4f);
    }
}

TEST(AnimationPlayerTest, InterpolatesTranslationAndScaleLinearlyAndRotationBySlerp) {
    renderer::Joint rest;
    rest.translation = {10.f, 10.f, 10.f};
    rest.rotation = glm::quat{1.f, 0.f, 0.f, 0.f};
    rest.scale = {2.f, 2.f, 2.f};
    rest.inverse_bind = glm::mat4(1.f);

    renderer::AnimationClip clip;
    clip.duration = 2.f;
    renderer::AnimationTrack track;
    track.joint = 0;
    track.translations = {
        {0.f, glm::vec3{0.f, 0.f, 0.f}},
        {1.f, glm::vec3{0.f, 2.f, 0.f}},
        {2.f, glm::vec3{4.f, 0.f, 0.f}},
    };
    track.scales = {
        {0.f, glm::vec3{1.f, 1.f, 1.f}},
        {2.f, glm::vec3{3.f, 3.f, 3.f}},
    };
    track.rotations = {
        {0.f, glm::quat{1.f, 0.f, 0.f, 0.f}},
        {2.f, glm::angleAxis(glm::radians(90.f), glm::vec3{0.f, 0.f, 1.f})},
    };
    clip.tracks.push_back(track);
    renderer::AnimationPlayer player(std::vector<renderer::Joint>{rest}, clip);

    const renderer::BonePalette start = player.sample(0.f);
    ASSERT_EQ(start.count, 1u);
    EXPECT_NEAR(translation_of(start.matrices[0]).x, 0.f, 1e-5f);
    EXPECT_NEAR(translation_of(start.matrices[0]).y, 0.f, 1e-5f);
    EXPECT_NEAR(translation_of(start.matrices[0]).z, 0.f, 1e-5f);
    EXPECT_NEAR(glm::length(glm::vec3(start.matrices[0] * glm::vec4{1.f, 0.f, 0.f, 0.f})),
                1.f, 1e-5f);

    // Quarter way through: piecewise-linear keys put translation at y=1, while
    // slerp produces an exact 22.5 degree rotation.
    const renderer::BonePalette quarter = player.sample(0.5f);
    ASSERT_EQ(quarter.count, 1u);
    const glm::mat4& quarter_matrix = quarter.matrices[0];
    EXPECT_NEAR(translation_of(quarter_matrix).x, 0.f, 1e-5f);
    EXPECT_NEAR(translation_of(quarter_matrix).y, 1.f, 1e-5f);
    EXPECT_NEAR(translation_of(quarter_matrix).z, 0.f, 1e-5f);
    const glm::vec3 quarter_x_axis =
        glm::vec3(quarter_matrix * glm::vec4{1.f, 0.f, 0.f, 0.f});
    EXPECT_NEAR(glm::length(quarter_x_axis), 1.5f, 1e-4f);
    EXPECT_NEAR(std::atan2(quarter_x_axis.y, quarter_x_axis.x),
                glm::radians(22.5f), 1e-3f);

    // Three quarters: second translation segment interpolates toward x=4.
    const renderer::BonePalette three_quarter = player.sample(1.5f);
    ASSERT_EQ(three_quarter.count, 1u);
    const glm::mat4& late_matrix = three_quarter.matrices[0];
    EXPECT_NEAR(translation_of(late_matrix).x, 2.f, 1e-5f);
    EXPECT_NEAR(translation_of(late_matrix).y, 1.f, 1e-5f);
    EXPECT_NEAR(translation_of(late_matrix).z, 0.f, 1e-5f);
    const glm::vec3 late_x_axis =
        glm::vec3(late_matrix * glm::vec4{1.f, 0.f, 0.f, 0.f});
    EXPECT_NEAR(glm::length(late_x_axis), 2.5f, 1e-4f);
    EXPECT_NEAR(std::atan2(late_x_axis.y, late_x_axis.x),
                glm::radians(67.5f), 1e-3f);

    const renderer::BonePalette end = player.sample(2.f);
    ASSERT_EQ(end.count, 1u);
    EXPECT_NEAR(translation_of(end.matrices[0]).x, 4.f, 1e-5f);
    EXPECT_NEAR(translation_of(end.matrices[0]).y, 0.f, 1e-5f);
    EXPECT_NEAR(translation_of(end.matrices[0]).z, 0.f, 1e-5f);
    const glm::vec3 end_x_axis = glm::vec3(end.matrices[0] * glm::vec4{1.f, 0.f, 0.f, 0.f});
    EXPECT_NEAR(glm::length(end_x_axis), 3.f, 1e-4f);
    EXPECT_NEAR(std::atan2(end_x_axis.y, end_x_axis.x), glm::radians(90.f), 1e-3f);
}

TEST(AnimationPlayerTest, LoopingAndClampingAtClipBoundaries) {
    renderer::Joint rest;
    rest.inverse_bind = glm::mat4(1.f);
    renderer::AnimationClip clip;
    clip.duration = 2.f;
    renderer::AnimationTrack track;
    track.joint = 0;
    track.translations = {
        {0.f, glm::vec3{0.f, 0.f, 0.f}},
        {2.f, glm::vec3{10.f, 0.f, 0.f}},
    };
    clip.tracks.push_back(track);
    renderer::AnimationPlayer player(std::vector<renderer::Joint>{rest}, clip);

    const auto translation_x = [&player](float seconds, bool loop) {
        const renderer::BonePalette palette = player.sample(seconds, loop);
        return palette.matrices[0][3][0];
    };

    EXPECT_NEAR(translation_x(0.5f, false), 2.5f, 1e-4f);
    EXPECT_NEAR(translation_x(2.5f, false), 10.f, 1e-4f);
    EXPECT_NEAR(translation_x(2.5f, true), 2.5f, 1e-4f);
    EXPECT_NEAR(translation_x(4.f, true), 0.f, 1e-4f);
    EXPECT_NEAR(translation_x(5.f, true), 5.f, 1e-4f);
    EXPECT_NEAR(translation_x(2.f, false), 10.f, 1e-4f);
    EXPECT_NEAR(translation_x(2.f, true), 0.f, 1e-4f);
    EXPECT_NEAR(translation_x(-1.f, false), 0.f, 1e-4f);
    EXPECT_NEAR(translation_x(-1.f, true), 5.f, 1e-4f);
    EXPECT_NEAR(translation_x(-3.f, true), 5.f, 1e-4f);
}

}  // namespace
