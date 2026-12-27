cmake_minimum_required(VERSION 3.24)

if(COMMAND build_loadable_extension)
    project(x12_scanner LANGUAGES C CXX)
else()
    # Apple Clang's ASan runtime deadlocks at startup on macOS 26.
    # Select Homebrew LLVM for sanitizer builds before project().
    set(DUCKDB_X12_HOMEBREW_LLVM /opt/homebrew/opt/llvm)
    if(APPLE AND DUCKDB_X12_USE_HOMEBREW_LLVM
       AND NOT CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX}
       AND EXISTS ${DUCKDB_X12_HOMEBREW_LLVM}/bin/clang++)
        set(CMAKE_CXX_COMPILER ${DUCKDB_X12_HOMEBREW_LLVM}/bin/clang++)
    endif()

    project(duckdb_x12 LANGUAGES CXX)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(MSVC)
    set(X12_WARNINGS /W4 /WX /permissive- /utf-8)
else()
    set(X12_WARNINGS -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror)
endif()

set(X12_READER_SOURCES src/x12/reader.cpp src/x12/text.cpp)

if(COMMAND build_loadable_extension)
    set(X12_SQL_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/sql/scalars.sql")
    string(REPLACE ";" "|" X12_SQL_FILES_PIPE "${X12_SQL_FILES}")
    set(X12_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(X12_EMBEDDED_SQL_HEADER "${X12_GEN_DIR}/embedded_sql.hpp")
    add_custom_command(
        OUTPUT "${X12_EMBEDDED_SQL_HEADER}"
        COMMAND "${CMAKE_COMMAND}"
            "-DOUTPUT_HEADER=${X12_EMBEDDED_SQL_HEADER}"
            "-DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DSQL_FILES_PIPE=${X12_SQL_FILES_PIPE}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_sql.cmake"
        DEPENDS ${X12_SQL_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_sql.cmake"
        COMMENT "Embedding X12 SQL macros"
        VERBATIM)

    set(X12_EXTENSION_SOURCES
        src/duckdb/extension.cpp
        src/duckdb/columns.cpp
        src/duckdb/read_x12.cpp
        src/duckdb/scalars.cpp
        src/duckdb/inspection.cpp
        src/duckdb/macros.cpp
        src/duckdb/tables.cpp
        "${X12_EMBEDDED_SQL_HEADER}"
        ${X12_READER_SOURCES})
    build_static_extension(x12_scanner ${X12_EXTENSION_SOURCES})
    build_loadable_extension(x12_scanner "" ${X12_EXTENSION_SOURCES})
    foreach(target IN ITEMS x12_scanner_extension x12_scanner_loadable_extension)
        target_compile_features(${target} PRIVATE cxx_std_20)
        set_target_properties(${target} PROPERTIES CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        target_include_directories(${target} PRIVATE src src/include "${X12_GEN_DIR}")
        target_include_directories(${target} SYSTEM PRIVATE "${DuckDB_SOURCE_DIR}/src/include")
        target_compile_options(${target} PRIVATE ${X12_WARNINGS})
    endforeach()
    install(TARGETS x12_scanner_extension
        EXPORT "${DUCKDB_EXPORT_SET}"
        LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
        ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
    return()
endif()

# Standalone parser tests and an optional libduckdb benchmark.
add_library(x12_core STATIC ${X12_READER_SOURCES})
target_compile_features(x12_core PUBLIC cxx_std_20)
set_target_properties(x12_core PROPERTIES CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(x12_core PUBLIC src)
target_compile_options(x12_core PRIVATE ${X12_WARNINGS})

set(DUCKDB_X12_LIBDUCKDB "${CMAKE_SOURCE_DIR}/third_party/libduckdb"
    CACHE PATH "libduckdb for the benchmark (scripts/download_duckdb.sh)")

enable_testing()

add_executable(core_tests test/core_tests.cpp)
target_compile_features(core_tests PRIVATE cxx_std_20)
set_target_properties(core_tests PROPERTIES CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_link_libraries(core_tests PRIVATE x12_core)
target_compile_options(core_tests PRIVATE ${X12_WARNINGS})
add_test(NAME core COMMAND core_tests ${CMAKE_SOURCE_DIR}/test/fixtures)

find_library(LIBDUCKDB duckdb PATHS ${DUCKDB_X12_LIBDUCKDB} NO_DEFAULT_PATH)
if(LIBDUCKDB)
    add_executable(x12_bench bench/x12_bench.cpp)
    target_compile_features(x12_bench PRIVATE cxx_std_20)
    target_include_directories(x12_bench PRIVATE ${DUCKDB_X12_LIBDUCKDB})
    target_link_libraries(x12_bench PRIVATE ${LIBDUCKDB})
    target_compile_options(x12_bench PRIVATE ${X12_WARNINGS})
    set_target_properties(x12_bench PROPERTIES
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        BUILD_RPATH ${DUCKDB_X12_LIBDUCKDB})
else()
    message(STATUS "Benchmark requires libduckdb (scripts/download_duckdb.sh)")
endif()
