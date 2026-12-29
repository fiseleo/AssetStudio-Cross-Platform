add_executable(exporter_tests exporter_tests.cpp)
target_link_libraries(exporter_tests PRIVATE
    assetstudio::exporter
    assetstudio::core
    assetstudio::io
    assetstudio::compression
    assetstudio::unity
    GTest::gtest_main
)
assetstudio_warnings(exporter_tests)
assetstudio_sanitizers(exporter_tests)
gtest_discover_tests(exporter_tests)
