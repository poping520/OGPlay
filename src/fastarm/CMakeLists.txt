# FastArm: standalone ARMv7 interpreter library. Configure directly for tests and benchmarks.
cmake_minimum_required(VERSION 3.25)
project(FastArm LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
option(FASTARM_BUILD_TOOLS "Build the FastArm tests and benchmark" ${PROJECT_IS_TOP_LEVEL})

set(_fastarm_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_fastarm_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
set(_fastarm_arm64 0)
if(_fastarm_arch MATCHES "^(arm64|aarch64)$" AND NOT MSVC)
    set(_fastarm_arm64 1)
endif()

add_library(fastarm STATIC
    src/address_space.cpp
    src/compact.cpp
    src/cpu.cpp
    src/decode.cpp
    src/neon.cpp
    src/kernel_goto.cpp
    src/kernel_tail.cpp
    src/reference.cpp
    src/translator.cpp
    src/vfp.cpp)
if(_fastarm_arm64)
    target_sources(fastarm PRIVATE src/kernel_arm64.S src/kernel_arm64.cpp)
    set_source_files_properties(src/kernel_arm64.S PROPERTIES OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/micro_ops.def;${CMAKE_CURRENT_SOURCE_DIR}/src/kernel_neon.inc;${CMAKE_CURRENT_SOURCE_DIR}/src/kernel_compact.inc;${CMAKE_CURRENT_SOURCE_DIR}/src/compact_shapes.def;${CMAKE_CURRENT_SOURCE_DIR}/src/neon_ops.def;${CMAKE_CURRENT_SOURCE_DIR}/src/context.h")
endif()
target_include_directories(fastarm PUBLIC include PRIVATE src)
target_compile_definitions(fastarm PRIVATE FASTARM_HAS_ARM64_KERNEL=${_fastarm_arm64})
target_compile_options(fastarm PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

if(NOT FASTARM_BUILD_TOOLS)
    return()
endif()

add_library(fastarm_bench_core STATIC bench/bench.cpp)
target_include_directories(fastarm_bench_core PUBLIC bench)
target_link_libraries(fastarm_bench_core PUBLIC fastarm)

if(IOS)
    enable_language(OBJCXX)
    set(CMAKE_XCODE_GENERATE_SCHEME ON)
    set(FASTARM_IOS_TEAM "" CACHE STRING "Development team for automatic signing")
    set(FASTARM_IOS_BUNDLE_ID "org.poping520.fastarm.bench" CACHE STRING "Bundle identifier of the benchmark app")
    add_executable(fastarm_ios_bench MACOSX_BUNDLE bench/ios/main.mm)
    target_link_libraries(fastarm_ios_bench PRIVATE fastarm_bench_core "-framework UIKit")
    target_compile_options(fastarm_ios_bench PRIVATE -fobjc-arc)
    set_target_properties(fastarm_ios_bench PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/bench/ios/Info.plist.in"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${FASTARM_IOS_BUNDLE_ID}"
        XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
        XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${FASTARM_IOS_TEAM}"
        XCODE_ATTRIBUTE_CLANG_CXX_LANGUAGE_STANDARD c++20)
endif()

if(NOT IOS)
    add_executable(fastarm_bench bench/main.cpp)
    target_link_libraries(fastarm_bench PRIVATE fastarm_bench_core)
    enable_testing()
    add_executable(fastarm_tests tests/fastarm_tests.cpp)
    target_link_libraries(fastarm_tests PRIVATE fastarm)
    target_include_directories(fastarm_tests PRIVATE src)
    target_compile_definitions(fastarm_tests PRIVATE FASTARM_HAS_ARM64_KERNEL=${_fastarm_arm64})
    target_compile_options(fastarm_tests PRIVATE -Wall -Wextra)
    add_test(NAME fastarm_tests COMMAND fastarm_tests)
endif()

set(FASTARM_DYNARMIC_BUILD "" CACHE PATH "OGPlay build tree with a built Dynarmic; adds fastarm_dynarmic_oracle")
if(FASTARM_DYNARMIC_BUILD AND NOT IOS)
    set(_dynarmic "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/dynarmic")
    set(_dynarmic_build "${FASTARM_DYNARMIC_BUILD}/_deps/dynarmic-build")
    add_executable(fastarm_dynarmic_oracle tests/dynarmic_oracle.cpp)
    # The OGPlay build patches config.h; its copy must win or the ABI differs.
    target_include_directories(fastarm_dynarmic_oracle SYSTEM PRIVATE
        "${FASTARM_DYNARMIC_BUILD}/generated/dynarmic-read-pages"
        "${_dynarmic}/src" "${_dynarmic}/externals/mcl/include")
    target_link_libraries(fastarm_dynarmic_oracle PRIVATE fastarm
        "${_dynarmic_build}/src/dynarmic/libdynarmic.a" "${_dynarmic_build}/externals/mcl/src/libmcl.a"
        "${_dynarmic_build}/externals/fmt/libfmt.a")
endif()
