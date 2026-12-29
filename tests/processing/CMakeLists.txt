add_executable(processing_tests processing_tests.cpp)
target_link_libraries(processing_tests PRIVATE
    assetstudio::core
    assetstudio::io
    assetstudio::compression
    assetstudio::unity
    assetstudio::texture
    assetstudio::mesh
    assetstudio::audio
    assetstudio::shader
    GTest::gtest_main
)
assetstudio_warnings(processing_tests)
assetstudio_sanitizers(processing_tests)
gtest_discover_tests(processing_tests)
