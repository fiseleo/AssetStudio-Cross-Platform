#include <gtest/gtest.h>

#include "renderer/vulkan/VulkanOffscreenRenderer.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace renderer = assetstudio::renderer;

struct Rgba {
    uint8_t r{}, g{}, b{}, a{};
};

struct Centroid {
    double x{};
    double y{};
    size_t count{};
};

int channel_distance(uint8_t lhs, uint8_t rhs) {
    return std::abs(static_cast<int>(lhs) - static_cast<int>(rhs));
}

size_t texel_center(uint32_t size, uint32_t index) {
    return static_cast<size_t>(
        (static_cast<double>(2 * index + 1) * static_cast<double>(size)) / 8.0);
}

Rgba pixel_at(const renderer::OffscreenRenderTarget& target, uint32_t x, uint32_t y) {
    const size_t offset =
        (static_cast<size_t>(y) * static_cast<size_t>(target.width) + static_cast<size_t>(x)) * 4u;
    return {target.rgba[offset], target.rgba[offset + 1u], target.rgba[offset + 2u],
            target.rgba[offset + 3u]};
}

bool is_non_background(const Rgba& pixel, int threshold = 8) {
    return static_cast<int>(pixel.r) > threshold ||
           static_cast<int>(pixel.g) > threshold ||
           static_cast<int>(pixel.b) > threshold;
}

size_t non_background_count(const renderer::OffscreenRenderTarget& target, int threshold = 8) {
    size_t count = 0;
    for (uint32_t y = 0; y < target.height; ++y) {
        for (uint32_t x = 0; x < target.width; ++x) {
            if (is_non_background(pixel_at(target, x, y), threshold)) ++count;
        }
    }
    return count;
}

Centroid foreground_centroid(const renderer::OffscreenRenderTarget& target, int threshold = 8) {
    double sum_x = 0.0;
    double sum_y = 0.0;
    size_t count = 0;
    for (uint32_t y = 0; y < target.height; ++y) {
        for (uint32_t x = 0; x < target.width; ++x) {
            if (is_non_background(pixel_at(target, x, y), threshold)) {
                sum_x += static_cast<double>(x);
                sum_y += static_cast<double>(y);
                ++count;
            }
        }
    }
    if (count == 0) return {};
    return {sum_x / static_cast<double>(count), sum_y / static_cast<double>(count), count};
}

size_t differing_pixels(const renderer::OffscreenRenderTarget& lhs,
                        const renderer::OffscreenRenderTarget& rhs, int tolerance = 4) {
    if (lhs.width != rhs.width || lhs.height != rhs.height) {
        return std::max(lhs.rgba.size(), rhs.rgba.size());
    }
    size_t count = 0;
    for (uint32_t y = 0; y < lhs.height; ++y) {
        for (uint32_t x = 0; x < lhs.width; ++x) {
            const Rgba a = pixel_at(lhs, x, y);
            const Rgba b = pixel_at(rhs, x, y);
            if (channel_distance(a.r, b.r) > tolerance ||
                channel_distance(a.g, b.g) > tolerance ||
                channel_distance(a.b, b.b) > tolerance ||
                channel_distance(a.a, b.a) > tolerance) {
                ++count;
            }
        }
    }
    return count;
}

void expect_pixel_color(const Rgba& pixel, int red, int green, int blue, int alpha,
                        int tolerance = 4) {
    EXPECT_LE(channel_distance(pixel.r, static_cast<uint8_t>(red)), tolerance) << "red channel";
    EXPECT_LE(channel_distance(pixel.g, static_cast<uint8_t>(green)), tolerance)
        << "green channel";
    EXPECT_LE(channel_distance(pixel.b, static_cast<uint8_t>(blue)), tolerance) << "blue channel";
    EXPECT_LE(channel_distance(pixel.a, static_cast<uint8_t>(alpha)), tolerance)
        << "alpha channel";
}

renderer::RenderVertex make_vertex(const glm::vec3& position, const glm::vec3& normal,
                                   const glm::vec2& uv) {
    renderer::RenderVertex vertex;
    vertex.pos = position;
    vertex.normal = normal;
    vertex.uv = uv;
    vertex.bone_indices = glm::uvec4{0u, 0u, 0u, 0u};
    vertex.bone_weights = glm::vec4{0.f, 0.f, 0.f, 0.f};
    return vertex;
}

renderer::RenderMesh make_cube() {
    renderer::RenderMesh mesh;
    struct Face {
        glm::vec3 normal;
        glm::vec3 tangent;
        glm::vec3 bitangent;
    };
    const std::array<Face, 6> faces{{
        Face{glm::vec3{0.f, 0.f, 1.f}, glm::vec3{1.f, 0.f, 0.f}, glm::vec3{0.f, 1.f, 0.f}},
        Face{glm::vec3{0.f, 0.f, -1.f}, glm::vec3{-1.f, 0.f, 0.f}, glm::vec3{0.f, 1.f, 0.f}},
        Face{glm::vec3{1.f, 0.f, 0.f}, glm::vec3{0.f, 0.f, -1.f}, glm::vec3{0.f, 1.f, 0.f}},
        Face{glm::vec3{-1.f, 0.f, 0.f}, glm::vec3{0.f, 0.f, 1.f}, glm::vec3{0.f, 1.f, 0.f}},
        Face{glm::vec3{0.f, 1.f, 0.f}, glm::vec3{1.f, 0.f, 0.f}, glm::vec3{0.f, 0.f, -1.f}},
        Face{glm::vec3{0.f, -1.f, 0.f}, glm::vec3{1.f, 0.f, 0.f}, glm::vec3{0.f, 0.f, 1.f}},
    }};
    for (const Face& face : faces) {
        const uint32_t base = static_cast<uint32_t>(mesh.vertices.size());
        const glm::vec3 corners[4] = {
            face.normal - face.tangent - face.bitangent,
            face.normal + face.tangent - face.bitangent,
            face.normal + face.tangent + face.bitangent,
            face.normal - face.tangent + face.bitangent,
        };
        const glm::vec2 uvs[4] = {
            glm::vec2{0.f, 0.f},
            glm::vec2{1.f, 0.f},
            glm::vec2{1.f, 1.f},
            glm::vec2{0.f, 1.f},
        };
        for (int index = 0; index < 4; ++index) {
            mesh.vertices.push_back(
                make_vertex(corners[index], face.normal, uvs[index]));
        }
        mesh.indices.insert(mesh.indices.end(),
                            {base, base + 1u, base + 2u, base, base + 2u, base + 3u});
    }
    return mesh;
}

renderer::RenderMesh make_skinned_bar() {
    renderer::RenderMesh mesh;
    const auto add_vertex = [&mesh](const glm::vec3& position, const glm::vec2& uv) {
        renderer::RenderVertex vertex =
            make_vertex(position, glm::vec3{0.f, 0.f, 1.f}, uv);
        vertex.bone_indices = glm::uvec4{0u, 0u, 0u, 0u};
        vertex.bone_weights = glm::vec4{1.f, 0.f, 0.f, 0.f};
        mesh.vertices.push_back(vertex);
    };
    add_vertex(glm::vec3{-0.3f, -0.7f, 0.f}, glm::vec2{0.f, 0.f});
    add_vertex(glm::vec3{0.3f, -0.7f, 0.f}, glm::vec2{1.f, 0.f});
    add_vertex(glm::vec3{0.3f, 0.7f, 0.f}, glm::vec2{1.f, 1.f});
    add_vertex(glm::vec3{-0.3f, 0.7f, 0.f}, glm::vec2{0.f, 1.f});
    mesh.indices = {0u, 1u, 2u, 0u, 2u, 3u};
    return mesh;
}

renderer::RenderTexture make_checkerboard_texture() {
    renderer::RenderTexture texture;
    texture.width = 4;
    texture.height = 4;
    texture.rgba.reserve(static_cast<size_t>(texture.width) * texture.height * 4u);
    const std::array<uint8_t, 4> red{255u, 0u, 0u, 255u};
    const std::array<uint8_t, 4> blue{0u, 0u, 255u, 255u};
    for (uint32_t y = 0; y < texture.height; ++y) {
        for (uint32_t x = 0; x < texture.width; ++x) {
            const auto& color = ((x + y) % 2u == 0u) ? red : blue;
            texture.rgba.insert(texture.rgba.end(), color.begin(), color.end());
        }
    }
    return texture;
}

renderer::OrbitCamera cube_camera() {
    renderer::OrbitCamera camera;
    camera.aspect = 1.f;
    camera.fit_bounds(glm::vec3{-1.f, -1.f, -1.f}, glm::vec3{1.f, 1.f, 1.f});
    return camera;
}

renderer::RenderOptions make_options(uint32_t width, uint32_t height,
                                     renderer::RenderMode mode = renderer::RenderMode::Lit,
                                     uint32_t samples = 1) {
    renderer::RenderOptions options;
    options.width = width;
    options.height = height;
    options.samples = samples;
    options.background = glm::vec4{0.f, 0.f, 0.f, 1.f};
    options.mode = mode;
    options.wireframe = false;
    return options;
}

void configure_material(renderer::RenderItem& item) {
    item.material.base_color = glm::vec4{0.8f, 0.6f, 0.4f, 1.f};
    item.material.metallic = 0.f;
    item.material.roughness = 0.5f;
    item.material.mode = renderer::RenderMode::Lit;
    item.material.double_sided = true;
    item.material.has_texture = false;
}

class VulkanOffscreenTest : public ::testing::Test {
  protected:
    static renderer::VulkanOffscreenRenderer& renderer() {
        static renderer::VulkanOffscreenRenderer instance;
        return instance;
    }

    void SetUp() override {
        auto& backend = renderer();
        if (!backend.is_available()) {
            GTEST_SKIP() << "Vulkan offscreen renderer unavailable: "
                         << backend.unavailable_reason();
        }
    }
};

TEST_F(VulkanOffscreenTest, ReportsBackendMetadata) {
    const auto& backend = renderer();
    EXPECT_EQ(backend.backend_name(), "Vulkan");
    EXPECT_FALSE(backend.device_name().empty());
    EXPECT_NO_THROW(static_cast<void>(backend.validation_enabled()));
}

TEST_F(VulkanOffscreenTest, RendersTexture2dCheckerboardRgba8) {
    auto& backend = renderer();
    const renderer::RenderTexture texture = make_checkerboard_texture();
    const renderer::RenderOptions options = make_options(64, 64);
    const renderer::OffscreenRenderTarget result = backend.render_texture(texture, options);

    ASSERT_EQ(result.width, 64u);
    ASSERT_EQ(result.height, 64u);
    ASSERT_EQ(result.rgba.size(),
              static_cast<size_t>(result.width) * result.height * 4u);
    EXPECT_EQ(non_background_count(result), static_cast<size_t>(result.width) * result.height);

    for (uint32_t ty = 0; ty < 4; ++ty) {
        for (uint32_t tx = 0; tx < 4; ++tx) {
            const uint32_t x = static_cast<uint32_t>(texel_center(result.width, tx));
            const uint32_t y = static_cast<uint32_t>(texel_center(result.height, ty));
            const Rgba pixel = pixel_at(result, x, y);
            if ((tx + ty) % 2u == 0u) {
                expect_pixel_color(pixel, 255, 0, 0, 255);
            } else {
                expect_pixel_color(pixel, 0, 0, 255, 255);
            }
        }
    }
}

TEST_F(VulkanOffscreenTest, RendersLitMeshWithNonBackgroundPixels) {
    auto& backend = renderer();
    const renderer::RenderMesh mesh = make_cube();
    renderer::RenderItem item{mesh};
    configure_material(item);
    const renderer::OrbitCamera camera = cube_camera();
    const renderer::RenderOptions options = make_options(96, 96);
    const renderer::OffscreenRenderTarget result = backend.render_mesh(item, camera, options);

    ASSERT_EQ(result.width, 96u);
    ASSERT_EQ(result.height, 96u);
    ASSERT_EQ(result.rgba.size(),
              static_cast<size_t>(result.width) * result.height * 4u);
    const size_t total = static_cast<size_t>(result.width) * result.height;
    const size_t lit_pixels = non_background_count(result);
    EXPECT_GT(lit_pixels, total / 20u);

    const Rgba center = pixel_at(result, result.width / 2u, result.height / 2u);
    EXPECT_TRUE(is_non_background(center));
    EXPECT_EQ(center.a, 255u);

    bool has_bright_pixel = false;
    for (const uint8_t value : result.rgba) {
        if (value > 100u) {
            has_bright_pixel = true;
            break;
        }
    }
    EXPECT_TRUE(has_bright_pixel);
}

TEST_F(VulkanOffscreenTest, NormalsModeDiffersFromLit) {
    auto& backend = renderer();
    const renderer::RenderMesh mesh = make_cube();
    renderer::RenderItem item{mesh};
    configure_material(item);
    const renderer::OrbitCamera camera = cube_camera();
    const renderer::OffscreenRenderTarget lit =
        backend.render_mesh(item, camera, make_options(96, 96, renderer::RenderMode::Lit));
    const renderer::OffscreenRenderTarget normals =
        backend.render_mesh(item, camera, make_options(96, 96, renderer::RenderMode::Normals));

    ASSERT_EQ(lit.width, normals.width);
    ASSERT_EQ(lit.height, normals.height);
    const size_t total = static_cast<size_t>(normals.width) * normals.height;
    EXPECT_GT(non_background_count(lit), total / 20u);
    EXPECT_GT(non_background_count(normals), total / 20u);
    EXPECT_GT(differing_pixels(lit, normals, 2), total / 20u);
}

TEST_F(VulkanOffscreenTest, UvModeDiffersFromLitAndNormals) {
    auto& backend = renderer();
    const renderer::RenderMesh mesh = make_cube();
    renderer::RenderItem item{mesh};
    configure_material(item);
    const renderer::OrbitCamera camera = cube_camera();
    const renderer::OffscreenRenderTarget lit =
        backend.render_mesh(item, camera, make_options(96, 96, renderer::RenderMode::Lit));
    const renderer::OffscreenRenderTarget normals =
        backend.render_mesh(item, camera, make_options(96, 96, renderer::RenderMode::Normals));
    const renderer::OffscreenRenderTarget uv =
        backend.render_mesh(item, camera, make_options(96, 96, renderer::RenderMode::UV));

    ASSERT_EQ(lit.width, uv.width);
    ASSERT_EQ(lit.height, uv.height);
    const size_t total = static_cast<size_t>(uv.width) * uv.height;
    EXPECT_GT(non_background_count(uv), total / 20u);
    EXPECT_GT(differing_pixels(lit, uv, 2), total / 20u);
    EXPECT_GT(differing_pixels(normals, uv, 2), total / 20u);
}

TEST_F(VulkanOffscreenTest, WireframeModeRendersPixelsAndDiffersFromLit) {
    auto& backend = renderer();
    const renderer::RenderMesh mesh = make_cube();
    renderer::RenderItem item{mesh};
    configure_material(item);
    const renderer::OrbitCamera camera = cube_camera();
    const renderer::OffscreenRenderTarget lit =
        backend.render_mesh(item, camera, make_options(96, 96, renderer::RenderMode::Lit));
    const renderer::OffscreenRenderTarget wireframe =
        backend.render_mesh(item, camera,
                            make_options(96, 96, renderer::RenderMode::Wireframe));

    ASSERT_EQ(lit.width, wireframe.width);
    ASSERT_EQ(lit.height, wireframe.height);
    const size_t total = static_cast<size_t>(wireframe.width) * wireframe.height;
    const size_t wire_pixels = non_background_count(wireframe);
    EXPECT_GT(wire_pixels, 0u);
    EXPECT_GT(differing_pixels(lit, wireframe, 2), total / 20u);

    renderer::RenderOptions wireframe_flag = make_options(96, 96, renderer::RenderMode::Lit);
    wireframe_flag.wireframe = true;
    const renderer::OffscreenRenderTarget flagged =
        backend.render_mesh(item, camera, wireframe_flag);
    ASSERT_EQ(flagged.width, lit.width);
    ASSERT_EQ(flagged.height, lit.height);
    EXPECT_GT(non_background_count(flagged), 0u);
    EXPECT_GT(differing_pixels(lit, flagged, 2), total / 20u);
}

TEST_F(VulkanOffscreenTest, SkinnedMeshMovesBetweenAnimationTimes) {
    auto& backend = renderer();
    const renderer::RenderMesh mesh = make_skinned_bar();

    renderer::Joint joint;
    joint.parent = -1;
    joint.inverse_bind = glm::mat4(1.f);

    renderer::AnimationClip clip;
    clip.duration = 1.f;
    renderer::AnimationTrack track;
    track.joint = 0;
    track.translations = {
        {0.f, glm::vec3{0.f, 0.f, 0.f}},
        {1.f, glm::vec3{1.f, 0.f, 0.f}},
    };
    clip.tracks.push_back(track);
    const renderer::AnimationPlayer player(std::vector<renderer::Joint>{joint}, clip);

    const renderer::BonePalette start_pose = player.sample(0.f);
    const renderer::BonePalette mid_pose = player.sample(0.5f);
    ASSERT_EQ(start_pose.count, 1u);
    ASSERT_EQ(mid_pose.count, 1u);
    EXPECT_NEAR(start_pose.matrices[0][3][0], 0.f, 1e-5f);
    EXPECT_NEAR(mid_pose.matrices[0][3][0], 0.5f, 1e-5f);

    renderer::OrbitCamera camera;
    camera.aspect = 1.f;
    camera.fit_bounds(glm::vec3{-1.f, -1.f, -0.1f}, glm::vec3{1.5f, 1.f, 0.1f});

    renderer::RenderItem start_item{mesh};
    configure_material(start_item);
    start_item.material.base_color = glm::vec4{1.f, 1.f, 1.f, 1.f};
    start_item.bones = &start_pose;

    renderer::RenderItem mid_item{mesh};
    configure_material(mid_item);
    mid_item.material.base_color = glm::vec4{1.f, 1.f, 1.f, 1.f};
    mid_item.bones = &mid_pose;

    const renderer::OffscreenRenderTarget start =
        backend.render_mesh(start_item, camera, make_options(128, 128));
    const renderer::OffscreenRenderTarget mid =
        backend.render_mesh(mid_item, camera, make_options(128, 128));

    ASSERT_EQ(start.width, 128u);
    ASSERT_EQ(start.height, 128u);
    ASSERT_EQ(mid.width, 128u);
    ASSERT_EQ(mid.height, 128u);

    const Centroid start_centroid = foreground_centroid(start);
    const Centroid mid_centroid = foreground_centroid(mid);
    EXPECT_GT(start_centroid.count, 200u);
    EXPECT_GT(mid_centroid.count, 200u);
    EXPECT_GT(mid_centroid.x - start_centroid.x, 6.0);
    EXPECT_LT(std::fabs(mid_centroid.y - start_centroid.y), 2.5);
    EXPECT_GT(differing_pixels(start, mid, 2), 100u);
}

TEST_F(VulkanOffscreenTest, MsaaFallbackAndSampleCounts) {
    auto& backend = renderer();
    EXPECT_EQ(backend.sample_count(0u), 1u);
    EXPECT_EQ(backend.sample_count(1u), 1u);

    const uint32_t count2 = backend.sample_count(2u);
    EXPECT_GE(count2, 1u);
    EXPECT_LE(count2, 2u);
    EXPECT_EQ(count2 & (count2 - 1u), 0u);

    const uint32_t count3 = backend.sample_count(3u);
    EXPECT_EQ(count3, count2);
    const uint32_t count4 = backend.sample_count(4u);
    EXPECT_GE(count4, 1u);
    EXPECT_LE(count4, 4u);
    EXPECT_EQ(count4 & (count4 - 1u), 0u);
    EXPECT_EQ(backend.sample_count(5u), count4);

    const uint32_t count64 = backend.sample_count(64u);
    EXPECT_GE(count64, 1u);
    EXPECT_LE(count64, 64u);
    EXPECT_EQ(count64 & (count64 - 1u), 0u);

    const renderer::RenderMesh mesh = make_cube();
    renderer::RenderItem item{mesh};
    configure_material(item);
    const renderer::OrbitCamera camera = cube_camera();
    for (uint32_t requested : {1u, 3u, 4u, 64u}) {
        const renderer::OffscreenRenderTarget result =
            backend.render_mesh(item, camera, make_options(64, 64, renderer::RenderMode::Lit,
                                                           requested));
        ASSERT_EQ(result.width, 64u);
        ASSERT_EQ(result.height, 64u);
        ASSERT_EQ(result.rgba.size(),
                  static_cast<size_t>(result.width) * result.height * 4u);
        EXPECT_GT(non_background_count(result),
                  static_cast<size_t>(result.width) * result.height / 20u)
            << "requested samples=" << requested;
    }
}

TEST_F(VulkanOffscreenTest, ResizeRecreatesOffscreenTargets) {
    auto& backend = renderer();
    const renderer::RenderTexture texture = make_checkerboard_texture();
    struct Size {
        uint32_t width;
        uint32_t height;
    };
    const std::array<Size, 5> sizes{{
        Size{64u, 64u},
        Size{96u, 48u},
        Size{37u, 71u},
        Size{40u, 72u},
        Size{64u, 64u},
    }};

    for (const Size size : sizes) {
        const renderer::OffscreenRenderTarget result =
            backend.render_texture(texture, make_options(size.width, size.height));
        ASSERT_EQ(result.width, size.width);
        ASSERT_EQ(result.height, size.height);
        ASSERT_EQ(result.rgba.size(),
                  static_cast<size_t>(size.width) * static_cast<size_t>(size.height) * 4u);
        const size_t total = static_cast<size_t>(size.width) * static_cast<size_t>(size.height);
        EXPECT_EQ(non_background_count(result), total);

        for (uint32_t ty = 0; ty < 4; ++ty) {
            for (uint32_t tx = 0; tx < 4; ++tx) {
                const uint32_t x = static_cast<uint32_t>(texel_center(size.width, tx));
                const uint32_t y = static_cast<uint32_t>(texel_center(size.height, ty));
                const Rgba pixel = pixel_at(result, x, y);
                if ((tx + ty) % 2u == 0u) {
                    expect_pixel_color(pixel, 255, 0, 0, 255);
                } else {
                    expect_pixel_color(pixel, 0, 0, 255, 255);
                }
            }
        }
    }

    EXPECT_THROW(backend.render_texture(texture, make_options(0u, 16u)), std::invalid_argument);
    EXPECT_THROW(backend.render_texture(texture, make_options(16u, 0u)), std::invalid_argument);
}

}  // namespace
