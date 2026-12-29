#pragma once
#include "VulkanLoader.hpp"

namespace assetstudio::renderer {
class VulkanContext {
    VulkanLoader loader_;
    vk::raii::Context api_{loader_.entry()};
    vk::raii::Instance instance_{nullptr};
    vk::raii::DebugUtilsMessengerEXT debug_{nullptr};
    vk::PhysicalDeviceMemoryProperties memory_{};
public:
    VulkanContext();
    vk::raii::PhysicalDevice physical{nullptr};
    vk::raii::Device device{nullptr};
    vk::raii::Queue queue{nullptr};
    vk::raii::CommandPool pool{nullptr};
    vk::PhysicalDeviceProperties properties{};
    bool validation{}, non_solid{};
    vk::SampleCountFlagBits samples(uint32_t requested) const;
    vk::raii::DeviceMemory allocate(vk::MemoryRequirements, vk::MemoryPropertyFlags) const;
};
}
