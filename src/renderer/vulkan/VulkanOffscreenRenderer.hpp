#pragma once
#include "renderer/IRenderer.hpp"
#include <memory>
#include <string>

namespace assetstudio::renderer {
// One synchronous graphics queue per renderer. Serialize calls on each instance.
class VulkanOffscreenRenderer final : public IRenderer {
public:
    using IRenderer::render_mesh;
    VulkanOffscreenRenderer();
    ~VulkanOffscreenRenderer() override;
    OffscreenRenderTarget render_mesh(const RenderItem&, const OrbitCamera&, const RenderOptions& = {}) override;
    OffscreenRenderTarget render_texture(const RenderTexture&, const RenderOptions& = {}) override;
    OffscreenRenderTarget render_scene(std::span<const RenderItem>, const OrbitCamera&, const RenderOptions& = {}) override;
    std::string_view backend_name() const noexcept override { return "Vulkan"; }
    bool is_available() const noexcept override { return bool(impl_); }
    std::string_view unavailable_reason() const noexcept { return error_; }
    std::string_view device_name() const noexcept;
    bool validation_enabled() const noexcept;
    uint32_t sample_count(uint32_t requested) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string error_;
    Impl& backend() const;
};
}
