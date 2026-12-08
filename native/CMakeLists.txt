cmake_minimum_required(VERSION 3.16)
project(pg_ngt_native LANGUAGES C CXX)

# Keep upstream untouched. Override target settings after it defines targets.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../vendor/NGT" upstream)
set_target_properties(ngtstatic PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION FALSE
    POSITION_INDEPENDENT_CODE TRUE
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/NGT")
