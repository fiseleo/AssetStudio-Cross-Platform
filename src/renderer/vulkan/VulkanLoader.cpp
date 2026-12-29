#include "VulkanLoader.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace assetstudio::renderer {
VulkanLoader::VulkanLoader() {
#ifdef _WIN32
    auto module = LoadLibraryW(L"vulkan-1.dll");
    library_ = module;
    if (module) proc_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
#else
#ifdef __APPLE__
    library_ = dlopen("libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!library_) library_ = dlopen("libMoltenVK.dylib", RTLD_NOW | RTLD_LOCAL);
#else
    library_ = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
    if (library_) proc_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library_, "vkGetInstanceProcAddr"));
#endif
    if (!proc_) {
        close();
        throw std::runtime_error("Vulkan loader or vkGetInstanceProcAddr unavailable");
    }
}
void VulkanLoader::close() noexcept {
    if (!library_) return;
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(library_));
#else
    dlclose(library_);
#endif
}
VulkanLoader::~VulkanLoader() { close(); }
}
