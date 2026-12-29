add_executable(renderer_core_tests renderer_core_test.cpp)
target_link_libraries(renderer_core_tests PRIVATE
    assetstudio::renderer_core
    GTest::gtest_main
)
assetstudio_warnings(renderer_core_tests)
assetstudio_sanitizers(renderer_core_tests)
gtest_discover_tests(renderer_core_tests)

if(ASSETSTUDIO_HAS_VULKAN OR TARGET assetstudio::renderer_vulkan)
    add_executable(vulkan_offscreen_tests vulkan_offscreen_test.cpp)
    target_link_libraries(vulkan_offscreen_tests PRIVATE
        assetstudio::renderer_vulkan
        GTest::gtest_main
    )
    assetstudio_warnings(vulkan_offscreen_tests)
    assetstudio_sanitizers(vulkan_offscreen_tests)
    add_test(NAME vulkan_offscreen_tests COMMAND vulkan_offscreen_tests)
    set_tests_properties(vulkan_offscreen_tests PROPERTIES
        ENVIRONMENT "VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json;ASAN_OPTIONS=detect_leaks=0"
    )
endif()
