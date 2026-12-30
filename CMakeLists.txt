cmake_minimum_required(VERSION 3.24)
project(AssetStudioNative VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

foreach(feature GUI VULKAN IO_URING)
    set(ASSETSTUDIO_ENABLE_${feature} AUTO CACHE STRING "Enable ${feature}")
    set_property(CACHE ASSETSTUDIO_ENABLE_${feature} PROPERTY STRINGS AUTO ON OFF)
    if(NOT ASSETSTUDIO_ENABLE_${feature} MATCHES "^(AUTO|ON|OFF)$")
        message(FATAL_ERROR "Expected AUTO, ON or OFF for ${feature}")
    endif()
endforeach()
option(ASSETSTUDIO_ENABLE_SANITIZERS "Address and undefined behavior sanitizers" OFF)
option(ASSETSTUDIO_ENABLE_TSAN "Thread sanitizer" OFF)
option(ASSETSTUDIO_BUILD_TESTS "Build test suites" ON)
option(ASSETSTUDIO_BUILD_BENCHMARKS "Build benchmarks" OFF)
option(ASSETSTUDIO_NATIVE "Optimize release builds for this CPU" OFF)

find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    if(NOT "$ENV{CCACHE_DIR}" STREQUAL "")
        set(cache_dir "$ENV{CCACHE_DIR}")
    else()
        set(cache_dir "$ENV{HOME}/assetstudio-dev/shared-cache/ccache")
    endif()
    set(cache_env "CCACHE_DIR=${cache_dir}")
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.29 AND IS_DIRECTORY "${cache_dir}")
        if(NOT IS_WRITABLE "${cache_dir}")
            message(STATUS "Using shared ccache in read-only mode")
            list(APPEND cache_env CCACHE_READONLY=1 "CCACHE_TEMPDIR=${CMAKE_BINARY_DIR}/ccache-tmp")
            file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/ccache-tmp")
        endif()
    endif()
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CMAKE_COMMAND}" -E env ${cache_env} "${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER ${CMAKE_CXX_COMPILER_LAUNCHER})
endif()
include(cmake/CompilerWarnings.cmake)
include(cmake/Dependencies.cmake)

assetstudio_require_glm()
add_library(assetstudio_renderer_core STATIC src/renderer/OrbitCamera.cpp src/renderer/RenderTypes.cpp)
add_library(assetstudio::renderer_core ALIAS assetstudio_renderer_core)
target_include_directories(assetstudio_renderer_core PUBLIC src)
target_link_libraries(assetstudio_renderer_core PUBLIC glm::glm)
assetstudio_warnings(assetstudio_renderer_core)
assetstudio_sanitizers(assetstudio_renderer_core)

if(NOT ASSETSTUDIO_ENABLE_VULKAN STREQUAL "OFF" AND TARGET Vulkan::Headers)
    set(renderer_dir src/renderer/vulkan)
    add_library(assetstudio_renderer_vulkan STATIC
        ${renderer_dir}/VulkanLoader.cpp ${renderer_dir}/VulkanContext.cpp
        ${renderer_dir}/VulkanOffscreenRenderer.cpp)
    add_library(assetstudio::renderer_vulkan ALIAS assetstudio_renderer_vulkan)
    target_link_libraries(assetstudio_renderer_vulkan PUBLIC assetstudio::renderer_core
        PRIVATE Vulkan::Headers ${CMAKE_DL_LIBS})
    assetstudio_warnings(assetstudio_renderer_vulkan)
    assetstudio_sanitizers(assetstudio_renderer_vulkan)

    find_program(ASSETSTUDIO_GLSLC glslc)
    if(ASSETSTUDIO_GLSLC)
        find_package(Python3 QUIET COMPONENTS Interpreter)
    endif()
    if(ASSETSTUDIO_GLSLC AND Python3_Interpreter_FOUND)
        set(shader_header "${CMAKE_CURRENT_BINARY_DIR}/EmbeddedShaders.hpp")
        add_custom_command(OUTPUT "${shader_header}"
            COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_shaders.py"
                "${ASSETSTUDIO_GLSLC}" "${shader_header}"
            DEPENDS scripts/embed_shaders.py shaders/mesh.vert shaders/mesh.frag
                shaders/tex_quad.vert shaders/tex_quad.frag VERBATIM)
        target_sources(assetstudio_renderer_vulkan PRIVATE "${shader_header}")
        target_include_directories(assetstudio_renderer_vulkan PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    else()
        target_include_directories(assetstudio_renderer_vulkan PRIVATE ${renderer_dir})
    endif()
endif()

add_library(assetstudio_core STATIC src/core/Logging.cpp src/core/MemoryBudget.cpp
    src/core/BufferPool.cpp src/core/ThreadPool.cpp src/core/OsPriority.cpp src/core/SimdDetect.cpp)
add_library(assetstudio::core ALIAS assetstudio_core)
target_include_directories(assetstudio_core PUBLIC src)
target_compile_features(assetstudio_core PUBLIC cxx_std_23)
target_link_libraries(assetstudio_core PUBLIC Threads::Threads spdlog::spdlog)

add_library(assetstudio_io STATIC src/io/BinaryReader.cpp src/io/MemoryMappedFile.cpp
    src/io/BoundedFdCache.cpp src/io/TieredFileReader.cpp src/io/DirectoryScanner.cpp src/io/IoBackend.cpp)
add_library(assetstudio::io ALIAS assetstudio_io)
target_link_libraries(assetstudio_io PUBLIC assetstudio::core)
if(ASSETSTUDIO_HAS_IO_URING)
    target_compile_definitions(assetstudio_io PUBLIC ASSETSTUDIO_HAS_IO_URING=1)
    target_link_libraries(assetstudio_io PRIVATE "${URING_LIBRARY}")
endif()
if(WIN32)
    target_compile_definitions(assetstudio_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(assetstudio_core PUBLIC _FILE_OFFSET_BITS=64)
endif()
assetstudio_require_lz4()
assetstudio_require_zstd()
assetstudio_require_json()
add_library(assetstudio_compression STATIC src/compression/Compression.cpp)
add_library(assetstudio::compression ALIAS assetstudio_compression)
target_link_libraries(assetstudio_compression PUBLIC assetstudio::core
    PRIVATE lz4::lz4 assetstudio::zstd ZLIB::ZLIB LibLZMA::LibLZMA)

add_library(assetstudio_unity STATIC
    src/unity/versions/UnityVersion.cpp src/unity/bundles/BundleReader.cpp
    src/unity/serialized/SerializedFile.cpp src/unity/typetree/TypeTree.cpp
    src/unity/objects/ClassID.cpp src/unity/objects/ObjectBase.cpp
    src/unity/addressables/AddressablesCatalog.cpp src/unity/objects/CoreObjects.cpp src/unity/assets/AssetDatabase.cpp)
add_library(assetstudio::unity ALIAS assetstudio_unity)
target_link_libraries(assetstudio_unity PUBLIC assetstudio::io assetstudio::compression
    nlohmann_json::nlohmann_json)

assetstudio_require_libdeflate()
add_library(assetstudio_texture_blocks OBJECT src/texture/blocks/astc.cpp
    src/texture/blocks/bc6h.cpp src/texture/blocks/bcn.cpp src/texture/blocks/etc.cpp)
target_include_directories(assetstudio_texture_blocks PRIVATE src)
assetstudio_sanitizers(assetstudio_texture_blocks)
add_library(assetstudio_texture STATIC src/texture/SimdTextureOps.cpp
    src/texture/MultiSliceTexture.cpp src/texture/TextureDecoder.cpp src/texture/SpriteExtractor.cpp src/texture/ImageEncoder.cpp)
target_link_libraries(assetstudio_texture PRIVATE assetstudio_texture_blocks assetstudio::libdeflate)
add_library(assetstudio_mesh STATIC src/mesh/MeshDecoder.cpp src/mesh/MeshExporter.cpp)
add_library(assetstudio_audio STATIC src/audio/AudioDecoder.cpp)
add_library(assetstudio_shader STATIC src/shader/ShaderInspector.cpp)
add_library(assetstudio_exporter STATIC src/exporter/PathSanitizer.cpp
    src/exporter/Output.cpp src/exporter/PipelineExporter.cpp)
foreach(module texture mesh audio shader exporter)
    add_library(assetstudio::${module} ALIAS assetstudio_${module})
    target_link_libraries(assetstudio_${module} PUBLIC assetstudio::unity)
    assetstudio_warnings(assetstudio_${module})
    assetstudio_sanitizers(assetstudio_${module})
endforeach()
target_link_libraries(assetstudio_exporter PUBLIC assetstudio::texture assetstudio::mesh
    assetstudio::audio assetstudio::shader)

add_executable(assetstudio src/cli/main.cpp)
target_link_libraries(assetstudio PRIVATE assetstudio::exporter)
target_compile_definitions(assetstudio PRIVATE ASSETSTUDIO_VERSION="${PROJECT_VERSION}")
install(TARGETS assetstudio RUNTIME DESTINATION bin)

add_library(assetstudio_gui_core STATIC
    src/gui/core/Localization.cpp src/gui/core/AssetListController.cpp
    src/gui/core/SceneHierarchyBuilder.cpp src/gui/core/InspectorModel.cpp
    src/gui/core/GuiTaskManager.cpp src/gui/core/AppSettings.cpp)
add_library(assetstudio::gui_core ALIAS assetstudio_gui_core)
target_link_libraries(assetstudio_gui_core PUBLIC assetstudio::exporter)
assetstudio_warnings(assetstudio_gui_core)
assetstudio_sanitizers(assetstudio_gui_core)

set(ASSETSTUDIO_HAS_GUI OFF CACHE INTERNAL "Qt Widgets frontend available")
if(NOT ASSETSTUDIO_ENABLE_GUI STREQUAL "OFF")
    find_package(Qt6 COMPONENTS Core Widgets Gui Test QUIET)
    if(Qt6_FOUND)
        set(ASSETSTUDIO_HAS_GUI ON CACHE INTERNAL "Qt Widgets frontend available")
        add_executable(assetstudio-gui
            src/gui/qt/main.cpp src/gui/qt/MainWindow.cpp src/gui/qt/ThemeManager.cpp
            src/gui/qt/AssetTableModel.cpp src/gui/qt/SceneTreeModel.cpp
            src/gui/qt/PreviewWidget.cpp src/gui/qt/InspectorWidget.cpp
            src/gui/qt/TypeTreeWidget.cpp src/gui/qt/DumpViewerWidget.cpp
            src/gui/qt/ExportDialog.cpp src/gui/qt/TaskManagerWidget.cpp
            src/gui/qt/LogViewerWidget.cpp src/gui/qt/SettingsDialog.cpp)
        set_target_properties(assetstudio-gui PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON)
        target_compile_definitions(assetstudio-gui PRIVATE ASSETSTUDIO_HAS_GUI=1
            ASSETSTUDIO_CATALOG_DIR="${PROJECT_SOURCE_DIR}/resources/i18n")
        target_link_libraries(assetstudio-gui PRIVATE assetstudio::gui_core assetstudio::renderer_core
            Qt6::Widgets Qt6::Gui Qt6::Core)
        if(TARGET assetstudio::renderer_vulkan)
            target_link_libraries(assetstudio-gui PRIVATE assetstudio::renderer_vulkan)
            target_compile_definitions(assetstudio-gui PRIVATE ASSETSTUDIO_HAS_VULKAN_RENDERER=1)
        endif()
        assetstudio_warnings(assetstudio-gui)
        assetstudio_sanitizers(assetstudio-gui)
        install(TARGETS assetstudio-gui RUNTIME DESTINATION bin)
        message(STATUS "Building assetstudio-gui with Qt ${Qt6_VERSION}")
    elseif(ASSETSTUDIO_ENABLE_GUI STREQUAL "ON")
        message(FATAL_ERROR "GUI requires Qt6 Core, Widgets, Gui and Test")
    else()
        message(STATUS "Qt6 Core, Widgets, Gui or Test unavailable; skipping assetstudio-gui")
    endif()
endif()
install(DIRECTORY resources/i18n/ DESTINATION share/assetstudio/i18n)
install(FILES LICENSE DESTINATION share/doc/assetstudio)

foreach(target assetstudio_core assetstudio_io assetstudio_compression assetstudio_unity assetstudio)
    assetstudio_warnings(${target})
    assetstudio_sanitizers(${target})
endforeach()

if(ASSETSTUDIO_BUILD_TESTS)
    enable_testing()
    if(EXISTS "${PROJECT_SOURCE_DIR}/tests/CMakeLists.txt")
        assetstudio_require_gtest()
        add_subdirectory(tests)
    endif()
endif()
if(ASSETSTUDIO_BUILD_BENCHMARKS AND EXISTS "${PROJECT_SOURCE_DIR}/benchmarks/CMakeLists.txt")
    add_subdirectory(benchmarks)
endif()

set(CPACK_PACKAGE_NAME "assetstudio-native")
set(CPACK_PACKAGE_VENDOR "AssetStudio Native Contributors")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Cross-platform C++23 Unity asset browser, inspector, and exporter")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "AssetStudio Native Contributors")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_SECTION "graphics")
if(WIN32)
    set(CPACK_GENERATOR "ZIP")
elseif(APPLE)
    set(CPACK_GENERATOR "DragNDrop;TGZ")
else()
    set(CPACK_GENERATOR "DEB;TGZ")
endif()
include(CPack)
