#include "VulkanContext.hpp"
#include <algorithm>
#include <cstdio>
#include <string_view>

namespace assetstudio::renderer {
namespace {
VKAPI_ATTR VkBool32 VKAPI_CALL log_message(VkDebugUtilsMessageSeverityFlagBitsEXT,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*) noexcept {
    if (data && data->pMessage) std::fprintf(stderr, "Vulkan: %s\n", data->pMessage);
    return VK_FALSE;
}
bool supports(const auto& extensions, std::string_view name) {
    return std::ranges::any_of(extensions, [&](const auto& ext) { return name == ext.extensionName.data(); });
}
}
VulkanContext::VulkanContext() {
    constexpr const char* layer = "VK_LAYER_KHRONOS_validation";
    for (const auto& info : api_.enumerateInstanceLayerProperties())
        if (std::string_view(info.layerName.data()) == layer) validation = true;
    auto extensions = api_.enumerateInstanceExtensionProperties();
    std::vector<const char*> enabled;
    vk::InstanceCreateInfo create;
    vk::ApplicationInfo app("AssetStudio", 1, nullptr, 0, VK_API_VERSION_1_0);
    create.setPApplicationInfo(&app);
    if (validation) create.setPEnabledLayerNames(layer);
    if (supports(extensions, "VK_KHR_portability_enumeration") &&
        supports(extensions, "VK_KHR_get_physical_device_properties2")) {
        enabled.push_back("VK_KHR_portability_enumeration");
        enabled.push_back("VK_KHR_get_physical_device_properties2");
        create.flags = vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
    }
    vk::DebugUtilsMessengerCreateInfoEXT debug;
    debug.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                            vk::DebugUtilsMessageSeverityFlagBitsEXT::eError;
    debug.messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
                        vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
                        vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance;
    static_cast<VkDebugUtilsMessengerCreateInfoEXT&>(debug).pfnUserCallback = log_message;
    if (supports(extensions, "VK_EXT_debug_utils")) {
        enabled.push_back("VK_EXT_debug_utils");
        create.pNext = &debug;
    }
    instance_ = api_.createInstance(create.setPEnabledExtensionNames(enabled));
    if (create.pNext) debug_ = instance_.createDebugUtilsMessengerEXT(debug);

    int best = -1;
    uint32_t family = 0;
    for (auto& candidate : instance_.enumeratePhysicalDevices()) {
        auto props = candidate.getProperties();
        int score = props.deviceType == vk::PhysicalDeviceType::eDiscreteGpu ? 3 :
                    props.deviceType == vk::PhysicalDeviceType::eIntegratedGpu ? 2 : 1;
        if (score <= best) continue;
        auto depth = candidate.getFormatProperties(vk::Format::eD32Sfloat);
        if (!(depth.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment)) continue;
        auto families = candidate.getQueueFamilyProperties();
        for (uint32_t i = 0; i < families.size(); ++i) {
            if (!(families[i].queueFlags & vk::QueueFlagBits::eGraphics)) continue;
            family = i;
            properties = props;
            physical = std::move(candidate);
            best = score;
            break;
        }
    }
    if (best < 0) throw std::runtime_error("No graphics device with D32 depth support");
    memory_ = physical.getMemoryProperties();
    vk::PhysicalDeviceFeatures features;
    non_solid = physical.getFeatures().fillModeNonSolid;
    features.fillModeNonSolid = non_solid;
    float priority = 1;
    vk::DeviceQueueCreateInfo queue_info({}, family, 1, &priority);
    enabled.clear();
    if (supports(physical.enumerateDeviceExtensionProperties(), "VK_KHR_portability_subset"))
        enabled.push_back("VK_KHR_portability_subset");
    vk::DeviceCreateInfo info;
    info.setQueueCreateInfos(queue_info).setPEnabledFeatures(&features).setPEnabledExtensionNames(enabled);
    device = physical.createDevice(info);
    queue = device.getQueue(family, 0);
    pool = device.createCommandPool({vk::CommandPoolCreateFlagBits::eTransient, family});
}

vk::SampleCountFlagBits VulkanContext::samples(uint32_t requested) const {
    auto counts = properties.limits.framebufferColorSampleCounts & properties.limits.framebufferDepthSampleCounts;
    for (auto format : {vk::Format::eR8G8B8A8Unorm, vk::Format::eD32Sfloat}) {
        auto usage = format == vk::Format::eD32Sfloat ? vk::ImageUsageFlagBits::eDepthStencilAttachment
                                                     : vk::ImageUsageFlagBits::eColorAttachment;
        counts &= physical.getImageFormatProperties(format, vk::ImageType::e2D,
                    vk::ImageTiling::eOptimal, usage, {}).sampleCounts;
    }
    for (uint32_t n = 64; n > 1; n /= 2)
        if (n <= requested && (counts & static_cast<vk::SampleCountFlagBits>(n)))
            return static_cast<vk::SampleCountFlagBits>(n);
    return vk::SampleCountFlagBits::e1;
}
vk::raii::DeviceMemory VulkanContext::allocate(vk::MemoryRequirements req, vk::MemoryPropertyFlags flags) const {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & flags) == flags)
            return device.allocateMemory({req.size, i});
    throw std::runtime_error("No suitable Vulkan memory type");
}
}
