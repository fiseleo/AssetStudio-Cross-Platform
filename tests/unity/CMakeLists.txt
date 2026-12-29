set(ASSETSTUDIO_TESTDATA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../testdata"
    CACHE PATH "Path to the AssetStudio testdata directory")
get_filename_component(_assetstudio_testdata_abs "${ASSETSTUDIO_TESTDATA_DIR}" ABSOLUTE)

add_executable(unity_tests unity_tests.cpp)
target_link_libraries(unity_tests PRIVATE
    assetstudio::core
    assetstudio::io
    assetstudio::compression
    assetstudio::unity
    GTest::gtest_main
)
target_compile_definitions(unity_tests PRIVATE
    ASSETSTUDIO_TESTDATA_DIR="${_assetstudio_testdata_abs}"
)
assetstudio_warnings(unity_tests)
assetstudio_sanitizers(unity_tests)
gtest_discover_tests(unity_tests)
