include(GoogleTest)

add_subdirectory(core)
add_subdirectory(io)

foreach(phase IN ITEMS unity processing exporter gui renderer parity)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${phase}/CMakeLists.txt")
        add_subdirectory("${phase}")
    endif()
endforeach()
