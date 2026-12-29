add_executable(core_tests core_tests.cpp)
target_link_libraries(core_tests PRIVATE
    assetstudio::core
    GTest::gtest_main
)
assetstudio_warnings(core_tests)
assetstudio_sanitizers(core_tests)
gtest_discover_tests(core_tests)
