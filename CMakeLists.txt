cmake_minimum_required(VERSION 3.20)
include(cmake/utils.cmake)

ctar_extract_version()



project(ctar VERSION ${CTAR_VERSION} LANGUAGES C CXX)

message(STATUS "${PROJECT_NAME} ${CTAR_VERSION} (file format ${CTAR_FORMAT_VERSION})")

# Must come before any target that records an INSTALL_INTERFACE: the install
# include directory has to be defined when the interface is evaluated.
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_CLI "Build command‑line executable" ON)
option(BUILD_TEST "Build unit tests" ON)
option(BUILD_BENCHMARKS "Enable benchmarks" OFF)
option(BUILD_ASAN "Enable AddressSanitizer + UBSan for the whole build" OFF)
option(BUILD_TSAN "Enable ThreadSanitizer for the whole build" OFF)
option(BUILD_FUZZERS "Build libFuzzer targets (Clang only)" OFF)
option(BUILD_PYTHON "Build the Python extension module" OFF)

# Python builds promise macOS 13.3+, matching the C++ release artifacts. Default
# the deployment target so building on a newer macOS SDK does not produce a
# module that only loads on the newest OS. Callers can still override it.
if (BUILD_PYTHON AND APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    # project() already created an empty cache entry, so FORCE is required for
    # this default to take effect; an explicit -D value skips this branch.
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum supported macOS version" FORCE)
endif()

find_package(PkgConfig QUIET)
# std::thread is used by the thread pool. On glibc < 2.34 the pthread symbols
# live in a separate library, so -pthread must be added explicitly; on newer
# glibc they were merged into libc and the flag becomes a no-op. Relying on that
# merge made the project fail to link on RHEL 8 and Ubuntu 20.04.
find_package(Threads REQUIRED)
include(FetchContent)

set(LZ4_LOCAL_DIR "${PROJECT_SOURCE_DIR}/third_party/lz4")

if (EXISTS "${LZ4_LOCAL_DIR}/lib/lz4.c")
    message(STATUS "==== Found local LZ4 source at ${LZ4_LOCAL_DIR}, skip fetch ====")
    set(lz4_SOURCE_DIR "${LZ4_LOCAL_DIR}")
else ()
    message(STATUS "==== Fetch LZ4 from GitHub into ${LZ4_LOCAL_DIR} ====")
    FetchContent_Declare(
            lz4
            GIT_REPOSITORY https://github.com/lz4/lz4.git
            GIT_TAG v1.10.0
            SOURCE_DIR "${LZ4_LOCAL_DIR}"
    )
    FetchContent_MakeAvailable(lz4)
    set(lz4_SOURCE_DIR "${LZ4_LOCAL_DIR}")
endif ()

# Object library, not a separate static archive: its objects are merged into
# libctar.a so the installed library is self-contained and consumers do not need
# lz4 installed. lz4frame.c is not built because the project never uses the
# frame API (no LZ4F_* references); leaving it out keeps the bundled symbol set
# smaller.
add_library(lz4 OBJECT
        ${lz4_SOURCE_DIR}/lib/lz4.c
        ${lz4_SOURCE_DIR}/lib/lz4hc.c
        ${lz4_SOURCE_DIR}/lib/xxhash.c
)
target_include_directories(lz4 PUBLIC ${lz4_SOURCE_DIR}/lib)
set_target_properties(lz4 PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Warning flags as variable, no INTERFACE target
if (MSVC)
    set(PROJECT_WARNING_FLAGS /W4)
else ()
    set(PROJECT_WARNING_FLAGS -Wall -Wextra -Wpedantic)
endif()

# AddressSanitizer + UBSan for the whole build: test-only flags would leave the
# library objects uninstrumented, so an out-of-bounds access inside the library
# would go unnoticed. Opt-in, and used by the dedicated CI job.
if (BUILD_ASAN AND BUILD_TSAN)
    message(FATAL_ERROR "BUILD_ASAN and BUILD_TSAN cannot be enabled together")
endif ()
if (BUILD_ASAN)
    if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(STATUS "==== AddressSanitizer + UBSan enabled ====")
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
        add_link_options(-fsanitize=address,undefined)
    else ()
        message(FATAL_ERROR "BUILD_ASAN supports GCC and Clang only (compiler: ${CMAKE_CXX_COMPILER_ID})")
    endif ()
endif ()

# ThreadSanitizer for the whole build: used by the dedicated concurrency CI job.
if (BUILD_TSAN)
    if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(STATUS "==== ThreadSanitizer enabled ====")
        add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
        add_link_options(-fsanitize=thread)
    else ()
        message(FATAL_ERROR "BUILD_TSAN supports GCC and Clang only (compiler: ${CMAKE_CXX_COMPILER_ID})")
    endif ()
endif ()

# libFuzzer targets: Clang-only, with ASan + UBSan instrumentation for the
# library objects as well as the fuzz harness.
if (BUILD_FUZZERS AND (BUILD_ASAN OR BUILD_TSAN))
    message(FATAL_ERROR "BUILD_FUZZERS cannot be combined with BUILD_ASAN or BUILD_TSAN")
endif ()
if (BUILD_FUZZERS)
    if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(STATUS "==== libFuzzer + AddressSanitizer + UBSan enabled ====")
        add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer
                -fno-sanitize-recover=undefined)
        add_link_options(-fsanitize=address,undefined)
    else ()
        message(FATAL_ERROR "BUILD_FUZZERS requires Clang with libFuzzer support (compiler: ${CMAKE_CXX_COMPILER_ID})")
    endif ()
endif ()

# ========= Core Library =========
set(CORE_SOURCES
        src/core/archive_reader.cpp
        src/core/archive_writer.cpp
        src/core/block_store.cpp
        src/core/file_format.cpp
        src/core/file_handle.cpp
        src/core/unpack_budget.cpp
        src/core/version.cpp
        src/utils/coding.cpp
        src/thread_pool/thread_pool.cpp
)

add_library(${PROJECT_NAME}_lib STATIC ${CORE_SOURCES} $<TARGET_OBJECTS:lz4>)
target_compile_options(${PROJECT_NAME}_lib PRIVATE ${PROJECT_WARNING_FLAGS})
target_compile_features(${PROJECT_NAME}_lib PUBLIC cxx_std_23)
target_include_directories(${PROJECT_NAME}_lib PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${lz4_SOURCE_DIR}/lib>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)


target_link_libraries(${PROJECT_NAME}_lib PRIVATE Threads::Threads)
# Threads::Threads is intentionally NOT wrapped in $<BUILD_INTERFACE:...>: because
# ctar_lib is a static library, consumers have to link pthread as well.
# LZ4 objects are part of this target, so there is no lz4 link dependency.
set_target_properties(${PROJECT_NAME}_lib PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        OUTPUT_NAME ${PROJECT_NAME}
        EXPORT_NAME ${PROJECT_NAME})

# ========= Fuzzers =========
if (BUILD_FUZZERS)
    add_executable(fuzz_archive_metadata fuzz/fuzz_archive_metadata.cpp)
    target_compile_options(fuzz_archive_metadata PRIVATE ${PROJECT_WARNING_FLAGS})
    target_include_directories(fuzz_archive_metadata PRIVATE
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
    )
    target_link_libraries(fuzz_archive_metadata PRIVATE ${PROJECT_NAME}_lib)
    target_link_options(fuzz_archive_metadata PRIVATE -fsanitize=fuzzer)

    add_executable(fuzz_seed_corpus fuzz/seed_corpus.cpp)
    target_compile_options(fuzz_seed_corpus PRIVATE ${PROJECT_WARNING_FLAGS})
    target_include_directories(fuzz_seed_corpus PRIVATE
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
    )
    target_link_libraries(fuzz_seed_corpus PRIVATE ${PROJECT_NAME}_lib)
endif ()

# ========= CLI =========
if (BUILD_CLI)
    set(CLI_LIB_SOURCES
            src/cli/arg_parser.cpp
    )

    add_library(${PROJECT_NAME}_cli_lib STATIC ${CLI_LIB_SOURCES})
    target_compile_options(${PROJECT_NAME}_cli_lib PRIVATE ${PROJECT_WARNING_FLAGS})
    target_include_directories(${PROJECT_NAME}_cli_lib PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )
    target_link_libraries(${PROJECT_NAME}_cli_lib PUBLIC ${PROJECT_NAME}_lib)

    add_executable(${PROJECT_NAME} src/cli/main.cpp)
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME ${PROJECT_NAME})
    target_compile_options(${PROJECT_NAME} PRIVATE ${PROJECT_WARNING_FLAGS})
    target_link_libraries(${PROJECT_NAME} PRIVATE ${PROJECT_NAME}_cli_lib)
endif ()

# ========= Python bindings =========
if (BUILD_PYTHON)
    # pyproject.toml carries the wheel version for scikit-build-core; keep it in
    # lockstep with the C++ source of truth so a wheel can never claim a
    # different version than the module itself.
    file(READ "${PROJECT_SOURCE_DIR}/pyproject.toml" _pyproject)
    string(REGEX MATCH "version[ \t]*=[ \t]*\"([0-9]+\\.[0-9]+\\.[0-9]+)\"" _pyproject_version "${_pyproject}")
    if (NOT _pyproject_version)
        message(FATAL_ERROR "BUILD_PYTHON: cannot read the package version from pyproject.toml")
    endif()
    if (NOT CMAKE_MATCH_1 STREQUAL CTAR_VERSION)
        message(FATAL_ERROR "BUILD_PYTHON: pyproject.toml version ${CMAKE_MATCH_1} must match ${CTAR_VERSION}")
    endif()

    find_package(Python 3.8 COMPONENTS Interpreter Development.Module REQUIRED)
    # scikit-build-core passes pybind11_DIR when pybind11 is in the build
    # requirements; a plain CMake build falls back to fetching it.
    find_package(pybind11 2.12 CONFIG QUIET)
    if (NOT pybind11_FOUND)
        message(STATUS "==== Fetch pybind11 into third_party/pybind11 ====")
        FetchContent_Declare(
                pybind11
                GIT_REPOSITORY https://github.com/pybind/pybind11.git
                GIT_TAG v2.13.6
                SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/pybind11"
        )
        FetchContent_MakeAvailable(pybind11)
    endif()

    pybind11_add_module(${PROJECT_NAME}_python MODULE python/bindings.cpp)
    target_link_libraries(${PROJECT_NAME}_python PRIVATE ${PROJECT_NAME}_lib)
    # The imported Python module is called `ctar`; the CMake target gets a
    # suffix because the CLI executable already uses that target name.
    set_target_properties(${PROJECT_NAME}_python PROPERTIES OUTPUT_NAME ${PROJECT_NAME})
    install(TARGETS ${PROJECT_NAME}_python LIBRARY DESTINATION . COMPONENT python)
endif()

# ========= Standalone file_generator =========
if (BUILD_TEST)
    add_executable(file_generator test/tools/file_generator.cpp)
    target_compile_options(file_generator PRIVATE ${PROJECT_WARNING_FLAGS})
    target_compile_definitions(file_generator PRIVATE FILE_GENERATOR_STANDALONE)
endif()

if (BUILD_TEST OR BUILD_BENCHMARKS)
    add_library(test_tools STATIC
            test/tools/dir_compare.cpp
            test/tools/file_generator.cpp
    )
    target_compile_options(test_tools PRIVATE ${PROJECT_WARNING_FLAGS})
    target_include_directories(test_tools PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )
    target_link_libraries(test_tools PUBLIC ${PROJECT_NAME}_lib)
endif()

# ========= Unit Tests =========
if (BUILD_TEST)
    add_custom_target(all_tests)
    enable_testing()
    message(STATUS "BUILD_TEST enabled")

    add_library(test_warning_fix INTERFACE)
    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_warning_fix INTERFACE "-Wno-maybe-uninitialized")
    endif ()

    # Googletest adds install rules (headers, libraries, .pc files) by default.
    # Keep them out of the ctar install prefix; the tests only need the targets.
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)

    set(GTEST_SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/googletest")
    if (EXISTS "${GTEST_SOURCE_DIR}/CMakeLists.txt")
        message(STATUS "[TEST] Use local googletest at third_party/googletest")
        add_subdirectory(${GTEST_SOURCE_DIR} EXCLUDE_FROM_ALL)
    else ()
        message(STATUS "[TEST] Fetch googletest from GitHub")
        FetchContent_Declare(
                googletest
                GIT_REPOSITORY https://github.com/google/googletest.git
                GIT_TAG v1.15.2
                SOURCE_DIR "${GTEST_SOURCE_DIR}"
        )
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif ()

    include(GoogleTest)

    set(TEST_SOURCES
            test/cases/test_archive_reader.cpp
            test/cases/test_archive_writer.cpp
            test/cases/test_block_store.cpp
            test/cases/test_cli.cpp
            test/cases/test_compress.cpp
            test/cases/test_file_format.cpp
            test/cases/test_file_generator.cpp
            test/cases/test_file_handle.cpp
            test/cases/test_serialize_helper.cpp
            test/cases/test_sorted_map.cpp
            test/cases/test_status.cpp
            test/cases/test_thread_pool.cpp
            test/cases/test_unpack_budget.cpp
            test/cases/test_version.cpp
            test/cases/test_xxhash.cpp
    )

    foreach (TEST_SOURCE ${TEST_SOURCES})
        get_filename_component(TEST_NAME ${TEST_SOURCE} NAME_WE)
        add_executable(${TEST_NAME} ${TEST_SOURCE})
        target_compile_options(${TEST_NAME} PRIVATE ${PROJECT_WARNING_FLAGS})
        set(BASE_TEST_LIBS
                gmock
                gtest_main
                test_tools
        )
        if (BUILD_CLI AND TEST_NAME MATCHES "test_cli")
            list(APPEND BASE_TEST_LIBS ${PROJECT_NAME}_cli_lib)
        endif ()
        target_link_libraries(${TEST_NAME}
                PRIVATE
                ${BASE_TEST_LIBS}
                test_warning_fix
        )
        target_include_directories(${TEST_NAME} PRIVATE
                $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
        )
        gtest_discover_tests(${TEST_NAME})
        add_dependencies(all_tests ${TEST_NAME})
    endforeach ()
endif ()

# ========= Benchmarks =========
if (BUILD_BENCHMARKS)
    include(FetchContent)
    add_library(benchmark_warning_fix INTERFACE)
    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(benchmark_warning_fix INTERFACE "-Wno-maybe-uninitialized")
    endif ()

    set(BENCHMARK_SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/benchmark")
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    if (EXISTS "${BENCHMARK_SOURCE_DIR}/CMakeLists.txt")
        message(STATUS "[BENCHMARK] Use local benchmark at third_party/benchmark")
        add_subdirectory(${BENCHMARK_SOURCE_DIR} EXCLUDE_FROM_ALL)
    else ()
        message(STATUS "[BENCHMARK] Fetch benchmark from GitHub")
        FetchContent_Declare(
                benchmark
                GIT_REPOSITORY https://github.com/google/benchmark.git
                GIT_TAG v1.9.0
                SOURCE_DIR "${BENCHMARK_SOURCE_DIR}"
                BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/benchmark-build"
        )
        FetchContent_MakeAvailable(benchmark)
    endif ()

    set(BENCHMARK_SOURCES
            benchmarks/bench_block_store.cpp
    )
    foreach (BENCHMARK_SOURCE ${BENCHMARK_SOURCES})
        get_filename_component(BENCHMARK_NAME ${BENCHMARK_SOURCE} NAME_WE)
        add_executable(${BENCHMARK_NAME} ${BENCHMARK_SOURCE})
        target_compile_options(${BENCHMARK_NAME} PRIVATE ${PROJECT_WARNING_FLAGS})
        target_link_libraries(${BENCHMARK_NAME}
                PRIVATE
                benchmark::benchmark
                test_tools
                benchmark_warning_fix
        )
        target_include_directories(${BENCHMARK_NAME} PRIVATE
                $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
        )
    endforeach ()
endif ()

# ========= Install & CMake package export =========

# Install library targets. ctar_cli_lib is an internal implementation detail of
# the CLI executable, so it is installed but not exported.
install(TARGETS ${PROJECT_NAME}_lib
        EXPORT ${PROJECT_NAME}Targets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT ctar_sdk
)

if (BUILD_CLI)
    install(TARGETS ${PROJECT_NAME}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            COMPONENT ctar_sdk
    )
endif()

# Public headers only. Internal headers under src/ are implementation details and
# are deliberately not installed.
install(DIRECTORY
        ${PROJECT_SOURCE_DIR}/include/ctar
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        COMPONENT ctar_sdk
)

install(EXPORT ${PROJECT_NAME}Targets
        FILE ${PROJECT_NAME}Targets.cmake
        NAMESPACE ${PROJECT_NAME}::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
        COMPONENT ctar_sdk
)

include(CMakePackageConfigHelpers)

configure_package_config_file(
        ${PROJECT_SOURCE_DIR}/cmake/${PROJECT_NAME}Config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}Config.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
)

write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
)

install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}Config.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
        COMPONENT ctar_sdk
)

install(FILES
        ${PROJECT_SOURCE_DIR}/LICENSE
        ${PROJECT_SOURCE_DIR}/NOTICE
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/${PROJECT_NAME}
        COMPONENT ctar_sdk
)

# ========= pkg-config .pc file =========
# Relocatable prefix: derive it from the .pc file location so
# `cmake --install <build> --prefix <dir>` still points at the real prefix.
file(RELATIVE_PATH CTAR_PC_PREFIX_REL
        "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
        "${CMAKE_INSTALL_PREFIX}")
set(prefix "\${pcfiledir}/${CTAR_PC_PREFIX_REL}")
set(exec_prefix "\${prefix}")
set(libdir "\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}")
set(includedir "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")

configure_file(
        ${PROJECT_SOURCE_DIR}/cmake/${PROJECT_NAME}.pc.in
        ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.pc
        @ONLY
)

install(FILES
        ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
        COMPONENT ctar_sdk
)