add_executable(io_tests io_tests.cpp)
target_link_libraries(io_tests PRIVATE
    assetstudio::io
    assetstudio::core
    GTest::gtest_main
)
assetstudio_warnings(io_tests)
assetstudio_sanitizers(io_tests)
gtest_discover_tests(io_tests)
