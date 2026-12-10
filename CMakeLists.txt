cmake_minimum_required(VERSION 3.16)
project(FixtureIntegrity LANGUAGES CXX)
enable_testing()
add_test(NAME bench_1 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/lot_alpha.inp")
add_test(NAME bench_2 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/lot_beta.inp")
add_executable(fixture_probe fixture_probe.cpp)
target_compile_features(fixture_probe PRIVATE cxx_std_17)
add_test(NAME tables COMMAND fixture_probe "${CMAKE_CURRENT_SOURCE_DIR}/data/teach_path_nominal.csv")
add_test(NAME grid_1 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/cal_grid.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/grid_main.txt")
add_test(NAME grid_2 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/cal_grid.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/grid_spare.txt")

# Rerunnable tray-overlap review workbench (single self-contained C++17 TU).
add_executable(review_tool review_tool.cpp)
target_compile_features(review_tool PRIVATE cxx_std_17)
target_compile_options(review_tool PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(review_tool PRIVATE -O2)
endif()
add_test(NAME review_selftest COMMAND review_tool --selftest)
add_test(
    NAME review_fixture
    COMMAND review_tool
            --workspace "${CMAKE_CURRENT_SOURCE_DIR}"
            --out-dir "${CMAKE_BINARY_DIR}/review_out"
            --verify-frozen)
set_tests_properties(review_fixture PROPERTIES TIMEOUT 60)

# Descriptive alias target built from the same single source.
add_executable(path_review review_tool.cpp)
target_compile_features(path_review PRIVATE cxx_std_17)
target_compile_options(path_review PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(path_review PRIVATE -O2)
endif()
add_test(NAME path_review_selftest COMMAND path_review --selftest)
