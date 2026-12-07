add_executable(PathSpaceBench
    pathspace_bench.cpp
)

target_link_libraries(PathSpaceBench
    PRIVATE
    PathSpace
)

pathspace_enable_warnings(PathSpaceBench)

# Keep includes aligned with main library usage

target_include_directories(PathSpaceBench
    PRIVATE
    ${PROJECT_SOURCE_DIR}/src/pathspace
    ${PROJECT_SOURCE_DIR}/src
)

# Generic-lane codec micro-benchmark (Alpaca vs. the C++26 reflection codec when it is built in).
add_executable(PathSpaceSerializationBench
    serialization_bench.cpp
)

target_link_libraries(PathSpaceSerializationBench
    PRIVATE
    PathSpace
)

pathspace_enable_warnings(PathSpaceSerializationBench)
