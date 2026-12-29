add_executable(parity_tests parity_tests.cpp)
target_link_libraries(parity_tests PRIVATE
    assetstudio::core
    assetstudio::io
    assetstudio::compression
    assetstudio::unity
    assetstudio::texture
    assetstudio::exporter
    GTest::gtest_main
)
assetstudio_warnings(parity_tests)
assetstudio_sanitizers(parity_tests)
gtest_discover_tests(parity_tests)
