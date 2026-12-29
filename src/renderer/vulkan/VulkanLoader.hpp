#pragma once
#define VK_NO_PROTOTYPES
#define VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL 0
#include <vulkan/vulkan_raii.hpp>

namespace assetstudio::renderer {
// Keep the library alive until the last RAII dispatcher has been destroyed.
class VulkanLoader {
public:
    VulkanLoader();
    ~VulkanLoader();
    VulkanLoader(const VulkanLoader&) = delete;
    VulkanLoader& operator=(const VulkanLoader&) = delete;
    PFN_vkGetInstanceProcAddr entry() const noexcept { return proc_; }
private:
    void close() noexcept;
    void* library_{};
    PFN_vkGetInstanceProcAddr proc_{};
};
}
