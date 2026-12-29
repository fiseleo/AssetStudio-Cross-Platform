#pragma once
#include "OrbitCamera.hpp"
#include "RenderTypes.hpp"
#include <span>
#include <string_view>

namespace assetstudio::renderer {
struct OffscreenRenderTarget {
    uint32_t width{}, height{};
    std::vector<uint8_t> rgba;
};
struct RenderOptions {
    uint32_t width = 512, height = 512, samples = 1;
    glm::vec4 background{0, 0, 0, 1};
    RenderMode mode = RenderMode::Lit; // Lit respects each material's mode.
    bool wireframe = false;
};
struct RenderItem {
    const RenderMesh& mesh;
    MaterialParams material{};
    glm::mat4 model{1};
    const RenderTexture* texture = nullptr;
    const BonePalette* bones = nullptr;
};
// Calls are synchronous. Input references need only live until the call returns.
class IRenderer {
public:
    virtual ~IRenderer() = default;
    OffscreenRenderTarget render_mesh(const RenderMesh& mesh, const OrbitCamera& camera,
                                      const RenderOptions& options = {}) {
        return render_mesh(RenderItem{mesh}, camera, options);
    }
    virtual OffscreenRenderTarget render_mesh(const RenderItem&, const OrbitCamera&, const RenderOptions& = {}) = 0;
    virtual OffscreenRenderTarget render_texture(const RenderTexture&, const RenderOptions& = {}) = 0;
    virtual OffscreenRenderTarget render_scene(std::span<const RenderItem>, const OrbitCamera&, const RenderOptions& = {}) = 0;
    virtual std::string_view backend_name() const noexcept = 0;
    virtual bool is_available() const noexcept = 0;
};
}
