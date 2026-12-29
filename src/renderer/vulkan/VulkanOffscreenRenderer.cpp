#include "VulkanOffscreenRenderer.hpp"
#include "VulkanContext.hpp"
#include <EmbeddedShaders.hpp>
#include <cstring>
#include <map>
#include <optional>
#include <algorithm>

namespace assetstudio::renderer {
namespace {
namespace raii = vk::raii;
using Usage = vk::ImageUsageFlagBits;
using Layout = vk::ImageLayout;
using Stage = vk::PipelineStageFlagBits;
using Access = vk::AccessFlagBits;
using Samples = vk::SampleCountFlagBits;
using BufferUsage = vk::BufferUsageFlagBits;
using Shader = vk::ShaderStageFlagBits;
constexpr auto color_format = vk::Format::eR8G8B8A8Unorm;
constexpr auto depth_format = vk::Format::eD32Sfloat;
constexpr auto color = vk::ImageAspectFlagBits::eColor;
constexpr auto depth = vk::ImageAspectFlagBits::eDepth;
constexpr auto uniform = vk::DescriptorType::eUniformBuffer;
constexpr auto sampled = vk::DescriptorType::eCombinedImageSampler;
constexpr auto single = Samples::e1;

struct DrawUniform {
    glm::mat4 mvp, model;
    glm::vec4 base_color, eye;
    glm::vec2 material;
    int32_t mode{}, bone_count{};
    std::array<glm::mat4, BonePalette::max_bones> bones{};
};
static_assert(offsetof(DrawUniform, bones) == 176 && sizeof(DrawUniform) == 8368);

size_t image_bytes(const VulkanContext& ctx, uint32_t w, uint32_t h) {
    auto limit = ctx.properties.limits.maxImageDimension2D;
    if (!w || !h || w > limit || h > limit || w > SIZE_MAX / 4 / h)
        throw std::invalid_argument("Invalid RGBA image dimensions");
    return size_t(w) * h * 4;
}
vk::BufferImageCopy region(vk::Extent2D extent) {
    return {0, 0, 0, {color, 0, 0, 1}, {}, {extent.width, extent.height, 1}};
}

// Resources are declared in ownership order, so views and buffers die before their memory.
struct Buffer {
    raii::DeviceMemory memory{nullptr};
    raii::Buffer handle;
    size_t size;
    Buffer(const VulkanContext& ctx, size_t bytes, BufferUsage usage)
        : handle(ctx.device, {{}, bytes, usage}), size(bytes) {
        memory = ctx.allocate(handle.getMemoryRequirements(),
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        handle.bindMemory(*memory, 0);
    }
    void write(const void* data) {
        auto dst = memory.mapMemory(0, size);
        std::memcpy(dst, data, size);
        memory.unmapMemory();
    }
    void read(void* data) {
        auto src = memory.mapMemory(0, size);
        std::memcpy(data, src, size);
        memory.unmapMemory();
    }
};
struct Image {
    raii::DeviceMemory memory{nullptr};
    raii::Image handle;
    raii::ImageView view{nullptr};
    Image(const VulkanContext& ctx, vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage,
          Samples samples = single)
        : handle(ctx.device, {{}, vk::ImageType::e2D, format, {extent.width, extent.height, 1},
                               1, 1, samples, vk::ImageTiling::eOptimal, usage}) {
        memory = ctx.allocate(handle.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
        handle.bindMemory(*memory, 0);
        vk::ImageSubresourceRange range(format == depth_format ? depth : color, 0, 1, 0, 1);
        view = ctx.device.createImageView({{}, *handle, vk::ImageViewType::e2D, format, {}, range});
    }
};

void submit(const VulkanContext& ctx, auto record) {
    auto commands = ctx.device.allocateCommandBuffers({*ctx.pool, vk::CommandBufferLevel::ePrimary, 1});
    auto& cmd = commands.front();
    cmd.begin({vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    record(cmd);
    cmd.end();
    vk::SubmitInfo info;
    info.setCommandBuffers(*cmd);
    ctx.queue.submit(info);
    ctx.queue.waitIdle();
}

struct Texture {
    RenderTexture source;
    Image image;
    Texture(const VulkanContext& ctx, const RenderTexture& tex)
        : source(tex), image(ctx, {tex.width, tex.height}, color_format, Usage::eTransferDst | Usage::eSampled) {
        Buffer upload(ctx, tex.rgba.size(), BufferUsage::eTransferSrc);
        upload.write(tex.rgba.data());
        submit(ctx, [&](const raii::CommandBuffer& cmd) {
            vk::ImageMemoryBarrier barrier({}, Access::eTransferWrite, Layout::eUndefined, Layout::eTransferDstOptimal,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, *image.handle, {color, 0, 1, 0, 1});
            cmd.pipelineBarrier(Stage::eTopOfPipe, Stage::eTransfer, {}, {}, {}, barrier);
            cmd.copyBufferToImage(*upload.handle, *image.handle, Layout::eTransferDstOptimal, region({tex.width, tex.height}));
            barrier.setOldLayout(Layout::eTransferDstOptimal).setNewLayout(Layout::eShaderReadOnlyOptimal)
                   .setSrcAccessMask(Access::eTransferWrite).setDstAccessMask(Access::eShaderRead);
            cmd.pipelineBarrier(Stage::eTransfer, Stage::eFragmentShader, {}, {}, {}, barrier);
        });
    }
};

// Each scene slot retains the previous upload. Compare contents, never caller addresses.
struct MeshBuffer {
    std::vector<std::byte> previous;
    std::optional<Buffer> buffer;
    void update(const VulkanContext& ctx, const auto& elements, BufferUsage usage) {
        auto bytes = std::as_bytes(std::span(elements));
        if (bytes.empty()) return;
        if (previous.size() == bytes.size() && std::memcmp(previous.data(), bytes.data(), bytes.size()) == 0)
            return;
        previous.clear();
        if (!buffer || buffer->size != bytes.size()) buffer.emplace(ctx, bytes.size(), usage);
        buffer->write(bytes.data());
        previous.assign(bytes.begin(), bytes.end());
    }
};
struct Slot {
    MeshBuffer vertices, indices;
    std::unique_ptr<Texture> texture;
    Buffer ubo;
    raii::DescriptorPool pool{nullptr};
    raii::DescriptorSet set{nullptr};
    vk::Pipeline pipeline{};
    uint32_t count{};
    bool indexed{};
    Slot(const VulkanContext& ctx, vk::DescriptorSetLayout layout)
        : ubo(ctx, sizeof(DrawUniform), BufferUsage::eUniformBuffer) {
        std::array<vk::DescriptorPoolSize, 2> sizes{{{uniform, 1}, {sampled, 1}}};
        pool = ctx.device.createDescriptorPool({vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, 1, sizes});
        auto sets = ctx.device.allocateDescriptorSets({*pool, layout});
        set = std::move(sets.front());
    }
    void bind(const VulkanContext& ctx, const RenderTexture* source, const Texture& fallback,
              vk::Sampler sampler, const DrawUniform& data) {
        const auto& tex = source ? *source : fallback.source;
        if (image_bytes(ctx, tex.width, tex.height) != tex.rgba.size())
            throw std::invalid_argument("Expected tightly packed RGBA8");
        if (!source) {
            texture.reset();
        } else if (!texture || tex.width != texture->source.width || tex.height != texture->source.height ||
                   tex.rgba != texture->source.rgba) {
            texture = std::make_unique<Texture>(ctx, tex);
        }
        const auto& selected = texture ? *texture : fallback;
        {
            vk::DescriptorBufferInfo buffer(*ubo.handle, 0, sizeof(data));
            vk::DescriptorImageInfo image(sampler, *selected.image.view, Layout::eShaderReadOnlyOptimal);
            std::array<vk::WriteDescriptorSet, 2> writes{{
                {*set, 0, 0, 1, uniform, nullptr, &buffer}, {*set, 1, 0, 1, sampled, &image}
            }};
            ctx.device.updateDescriptorSets(writes, {});
        }
        ubo.write(&data);
    }
};

raii::RenderPass make_pass(const raii::Device& device, Samples samples) {
    using Load = vk::AttachmentLoadOp;
    using Store = vk::AttachmentStoreOp;
    bool msaa = samples != single;
    std::array<vk::AttachmentDescription, 3> attachments{{
        {{}, color_format, samples, Load::eClear, msaa ? Store::eDontCare : Store::eStore,
         Load::eDontCare, Store::eDontCare, Layout::eUndefined, msaa ? Layout::eColorAttachmentOptimal : Layout::eTransferSrcOptimal},
        {{}, depth_format, samples, Load::eClear, Store::eDontCare, Load::eDontCare, Store::eDontCare,
         Layout::eUndefined, Layout::eDepthStencilAttachmentOptimal},
        {{}, color_format, single, Load::eDontCare, Store::eStore, Load::eDontCare, Store::eDontCare,
         Layout::eUndefined, Layout::eTransferSrcOptimal}
    }};
    vk::AttachmentReference rgba(0, Layout::eColorAttachmentOptimal), z(1, Layout::eDepthStencilAttachmentOptimal),
                            resolve(2, Layout::eColorAttachmentOptimal);
    vk::SubpassDescription subpass;
    subpass.setColorAttachments(rgba).setPDepthStencilAttachment(&z);
    if (msaa) subpass.pResolveAttachments = &resolve;
    vk::SubpassDependency dependency(0, VK_SUBPASS_EXTERNAL, Stage::eColorAttachmentOutput, Stage::eTransfer,
                                     Access::eColorAttachmentWrite, Access::eTransferRead);
    vk::RenderPassCreateInfo info;
    info.setAttachments(attachments).setAttachmentCount(msaa ? 3u : 2u).setSubpasses(subpass).setDependencies(dependency);
    return device.createRenderPass(info);
}

struct Frame {
    vk::Extent2D extent;
    Samples samples;
    Image output, z;
    std::optional<Image> multisample;
    Buffer staging;
    raii::Framebuffer framebuffer{nullptr};
    Frame(const VulkanContext& ctx, vk::Extent2D size, Samples count, vk::RenderPass pass)
        : extent(size), samples(count),
          output(ctx, size, color_format, Usage::eColorAttachment | Usage::eTransferSrc),
          z(ctx, size, depth_format, Usage::eDepthStencilAttachment, count),
          staging(ctx, image_bytes(ctx, size.width, size.height), BufferUsage::eTransferDst) {
        std::array<vk::ImageView, 3> views{*output.view, *z.view, *output.view};
        if (count != single) {
            multisample.emplace(ctx, size, color_format, Usage::eColorAttachment, count);
            views[0] = *multisample->view;
        }
        framebuffer = ctx.device.createFramebuffer({{}, pass, multisample ? 3u : 2u, views.data(),
                                                    size.width, size.height, 1});
    }
};

enum class Geometry { Solid, Wire, Lines, Quad };
struct Pass {
    raii::RenderPass handle;
    std::map<std::pair<Geometry, bool>, raii::Pipeline> pipelines;
    Pass(const raii::Device& device, Samples samples) : handle(make_pass(device, samples)) {}
};

raii::Pipeline make_pipeline(const raii::Device& device, const raii::PipelineCache& cache,
                             vk::PipelineLayout layout, vk::RenderPass pass, Samples samples,
                             Geometry geometry, bool two_sided) {
    bool quad = geometry == Geometry::Quad;
    auto module = [&](const auto& words) {
        return device.createShaderModule({{}, sizeof(words), words});
    };
    auto vs = quad ? module(shaders::tex_quad_vert) : module(shaders::mesh_vert);
    auto fs = quad ? module(shaders::tex_quad_frag) : module(shaders::mesh_frag);
    std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {{}, Shader::eVertex, *vs, "main"}, {{}, Shader::eFragment, *fs, "main"}
    }};
    vk::VertexInputBindingDescription binding(0, sizeof(RenderVertex), vk::VertexInputRate::eVertex);
    std::array<vk::VertexInputAttributeDescription, 5> attributes{{
        {0, 0, vk::Format::eR32G32B32Sfloat, offsetof(RenderVertex, pos)},
        {1, 0, vk::Format::eR32G32B32Sfloat, offsetof(RenderVertex, normal)},
        {2, 0, vk::Format::eR32G32Sfloat, offsetof(RenderVertex, uv)},
        {3, 0, vk::Format::eR32G32B32A32Uint, offsetof(RenderVertex, bone_indices)},
        {4, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(RenderVertex, bone_weights)}
    }};
    vk::PipelineVertexInputStateCreateInfo input;
    if (!quad) input.setVertexBindingDescriptions(binding).setVertexAttributeDescriptions(attributes);
    vk::PipelineInputAssemblyStateCreateInfo assembly({}, geometry == Geometry::Lines ?
        vk::PrimitiveTopology::eLineList : vk::PrimitiveTopology::eTriangleList);
    vk::PipelineViewportStateCreateInfo viewport({}, 1, nullptr, 1, nullptr);
    vk::PipelineRasterizationStateCreateInfo raster;
    raster.lineWidth = 1;
    raster.polygonMode = geometry == Geometry::Wire ? vk::PolygonMode::eLine : vk::PolygonMode::eFill;
    raster.cullMode = two_sided ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack;
    raster.frontFace = vk::FrontFace::eCounterClockwise;
    vk::PipelineMultisampleStateCreateInfo multisampling({}, samples);
    vk::PipelineDepthStencilStateCreateInfo depth_test({}, !quad, !quad, vk::CompareOp::eLessOrEqual);
    vk::PipelineColorBlendAttachmentState attachment;
    using Mask = vk::ColorComponentFlagBits;
    attachment.colorWriteMask = Mask::eR | Mask::eG | Mask::eB | Mask::eA;
    vk::PipelineColorBlendStateCreateInfo blend;
    blend.setAttachments(attachment);
    std::array states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    vk::PipelineDynamicStateCreateInfo dynamic({}, states);
    vk::GraphicsPipelineCreateInfo info;
    info.setStages(stages).setPVertexInputState(&input).setPInputAssemblyState(&assembly)
        .setPViewportState(&viewport).setPRasterizationState(&raster).setPMultisampleState(&multisampling)
        .setPDepthStencilState(&depth_test).setPColorBlendState(&blend).setPDynamicState(&dynamic)
        .setLayout(layout).setRenderPass(pass);
    return device.createGraphicsPipeline(cache, info);
}

void upload_mesh(const VulkanContext& ctx, Slot& slot, const RenderMesh& mesh, bool lines) {
    const auto& indices = mesh.indices;
    size_t count = indices.empty() ? mesh.vertices.size() : indices.size();
    if (!count || count % 3 || count > UINT32_MAX / (lines ? 2u : 1u) ||
        std::ranges::any_of(indices, [&](uint32_t i) { return i >= mesh.vertices.size(); }))
        throw std::invalid_argument("Invalid triangle list");
    slot.vertices.update(ctx, mesh.vertices, BufferUsage::eVertexBuffer);
    slot.count = static_cast<uint32_t>(count);
    slot.indexed = lines || !indices.empty();
    if (lines) {
        std::vector<uint32_t> edges;
        edges.reserve(count * 2);
        auto index = [&](uint32_t i) { return indices.empty() ? i : indices[i]; };
        for (uint32_t i = 0; i < count; i += 3) {
            auto a = index(i), b = index(i+1), c = index(i+2);
            edges.insert(edges.end(), {a,b,b,c,c,a});
        }
        slot.count *= 2;
        slot.indices.update(ctx, edges, BufferUsage::eIndexBuffer);
    } else slot.indices.update(ctx, indices, BufferUsage::eIndexBuffer);
}
}

struct VulkanOffscreenRenderer::Impl {
    VulkanContext ctx;
    raii::DescriptorSetLayout descriptors{nullptr};
    raii::PipelineLayout layout{nullptr};
    raii::PipelineCache cache{nullptr};
    raii::Sampler sampler{nullptr};
    Texture white{ctx, RenderTexture{1, 1, {255, 255, 255, 255}}};
    std::map<Samples, Pass> passes;
    std::optional<Frame> frame;
    std::vector<std::unique_ptr<Slot>> slots;

    Impl() {
        std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {0, uniform, 1, Shader::eVertex | Shader::eFragment}, {1, sampled, 1, Shader::eFragment}
        }};
        descriptors = ctx.device.createDescriptorSetLayout({{}, bindings});
        layout = ctx.device.createPipelineLayout({{}, *descriptors});
        cache = ctx.device.createPipelineCache({});
        sampler = ctx.device.createSampler({});
    }

    void prepare(Slot& slot, Pass& pass, const RenderItem* item, const RenderTexture* preview,
                 const OrbitCamera& camera, const RenderOptions& options) {
        Geometry geometry = Geometry::Quad;
        DrawUniform data{};
        bool two_sided = true;
        if (item) {
            const auto& mat = item->material;
            auto mode = options.mode == RenderMode::Lit ? mat.mode : options.mode;
            bool wire = options.wireframe || mode == RenderMode::Wireframe;
            geometry = wire ? (ctx.non_solid ? Geometry::Wire : Geometry::Lines) : Geometry::Solid;
            two_sided = mat.double_sided || wire;
            upload_mesh(ctx, slot, item->mesh, geometry == Geometry::Lines);
            float aspect = float(options.width) / float(options.height);
            data.model = item->model;
            data.mvp = camera.proj_matrix(aspect) * camera.view_matrix() * item->model;
            data.eye = glm::vec4(camera.position(), 1);
            data.base_color = mat.base_color;
            data.material = {mat.metallic, mat.roughness};
            data.mode = static_cast<int32_t>(mode);
            if (item->bones) {
                if (item->bones->count > BonePalette::max_bones) throw std::invalid_argument("Too many bones");
                data.bone_count = static_cast<int32_t>(item->bones->count);
                std::copy_n(item->bones->matrices.begin(), data.bone_count, data.bones.begin());
            }
            preview = mat.has_texture ? item->texture : nullptr;
        }
        slot.bind(ctx, preview, white, *sampler, data);
        auto key = std::pair{geometry, two_sided};
        auto it = pass.pipelines.find(key);
        if (it == pass.pipelines.end()) {
            auto pipeline = make_pipeline(ctx.device, cache, *layout, *pass.handle, frame->samples, geometry, two_sided);
            it = pass.pipelines.emplace(key, std::move(pipeline)).first;
        }
        slot.pipeline = *it->second;
    }

    OffscreenRenderTarget render(std::span<const RenderItem> items, const OrbitCamera& camera,
                                  const RenderOptions& options, const RenderTexture* preview) {
        vk::Extent2D extent(options.width, options.height);
        size_t bytes = image_bytes(ctx, extent.width, extent.height);
        const auto& limits = ctx.properties.limits;
        if (extent.width > limits.maxFramebufferWidth || extent.height > limits.maxFramebufferHeight ||
            extent.width > limits.maxViewportDimensions[0] || extent.height > limits.maxViewportDimensions[1])
            throw std::invalid_argument("Render extent exceeds device limits");
        auto samples = ctx.samples(options.samples);
        auto& pass = passes.try_emplace(samples, ctx.device, samples).first->second;
        if (!frame || frame->extent != extent || frame->samples != samples)
            frame.emplace(ctx, extent, samples, *pass.handle);
        slots.resize(preview ? 1 : items.size());
        for (size_t i = 0; i < slots.size(); ++i) {
            if (!slots[i]) slots[i] = std::make_unique<Slot>(ctx, *descriptors);
            prepare(*slots[i], pass, preview ? nullptr : &items[i], preview, camera, options);
        }
        submit(ctx, [&](const raii::CommandBuffer& cmd) {
            const auto& bg = options.background;
            std::array<vk::ClearValue, 2> clear{vk::ClearColorValue(std::array{bg.r,bg.g,bg.b,bg.a}),
                                                vk::ClearDepthStencilValue(1, 0)};
            vk::Rect2D area({}, extent);
            cmd.beginRenderPass({*pass.handle, *frame->framebuffer, area, clear}, vk::SubpassContents::eInline);
            vk::Viewport viewport(0, 0, float(extent.width), float(extent.height), 0, 1);
            cmd.setViewport(0, viewport);
            cmd.setScissor(0, area);
            constexpr auto graphics = vk::PipelineBindPoint::eGraphics;
            for (const auto& slot : slots) {
                cmd.bindPipeline(graphics, slot->pipeline);
                cmd.bindDescriptorSets(graphics, *layout, 0, *slot->set, {});
                if (preview) {
                    cmd.draw(3, 1, 0, 0);
                    continue;
                }
                vk::DeviceSize offset = 0;
                cmd.bindVertexBuffers(0, *slot->vertices.buffer->handle, offset);
                if (slot->indexed) {
                    cmd.bindIndexBuffer(*slot->indices.buffer->handle, 0, vk::IndexType::eUint32);
                    cmd.drawIndexed(slot->count, 1, 0, 0, 0);
                } else cmd.draw(slot->count, 1, 0, 0);
            }
            cmd.endRenderPass();
            cmd.copyImageToBuffer(*frame->output.handle, Layout::eTransferSrcOptimal, *frame->staging.handle, region(extent));
            vk::MemoryBarrier host(Access::eTransferWrite, Access::eHostRead);
            cmd.pipelineBarrier(Stage::eTransfer, Stage::eHost, {}, host, {}, {});
        });
        OffscreenRenderTarget result{extent.width, extent.height, std::vector<uint8_t>(bytes)};
        frame->staging.read(result.rgba.data());
        return result;
    }
};

VulkanOffscreenRenderer::VulkanOffscreenRenderer() {
    try { impl_ = std::make_unique<Impl>(); }
    catch (const std::exception& e) { error_ = e.what(); }
}
VulkanOffscreenRenderer::~VulkanOffscreenRenderer() = default;
VulkanOffscreenRenderer::Impl& VulkanOffscreenRenderer::backend() const {
    if (!impl_) throw std::runtime_error(error_);
    return *impl_;
}
std::string_view VulkanOffscreenRenderer::device_name() const noexcept {
    return impl_ ? impl_->ctx.properties.deviceName.data() : "";
}
bool VulkanOffscreenRenderer::validation_enabled() const noexcept { return impl_ && impl_->ctx.validation; }
uint32_t VulkanOffscreenRenderer::sample_count(uint32_t requested) const {
    return static_cast<uint32_t>(backend().ctx.samples(requested));
}
OffscreenRenderTarget VulkanOffscreenRenderer::render_mesh(const RenderItem& item, const OrbitCamera& camera,
                                                           const RenderOptions& options) {
    return render_scene({&item, 1}, camera, options);
}
OffscreenRenderTarget VulkanOffscreenRenderer::render_scene(std::span<const RenderItem> items,
                                                            const OrbitCamera& camera, const RenderOptions& options) {
    return backend().render(items, camera, options, nullptr);
}
OffscreenRenderTarget VulkanOffscreenRenderer::render_texture(const RenderTexture& texture, const RenderOptions& options) {
    return backend().render({}, {}, options, &texture);
}
}
