# FastArm: standalone ARMv7 execution library. Configure directly for tests and benchmarks.
cmake_minimum_required(VERSION 3.25)
project(FastArm LANGUAGES C CXX)

if(MSVC)
    add_compile_options(/W4 /utf-8 /Zc:preprocessor)
    # MSBuild passes /Ob3 through as an additional option. Keep the default /Ob
    # on the other targets only, otherwise cl reports D9025 for fastarm_jit.
    set(_not_jit "$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,fastarm_jit>>")
    foreach(_config RELEASE RELWITHDEBINFO)
        set(_flags CMAKE_CXX_FLAGS_${_config})
        string(REGEX MATCH "[-/]Ob[0-3]" _inline "${${_flags}}")
        if(_inline)
            string(REPLACE "${_inline}" "" ${_flags} "${${_flags}}")
            add_compile_options("$<$<AND:$<CONFIG:${_config}>,$<COMPILE_LANGUAGE:CXX>,${_not_jit}>:${_inline}>")
        endif()
    endforeach()
else()
    set(_fastarm_warnings -Wall -Wextra)
endif()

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
elseif(CMAKE_VS_PLATFORM_NAME)
    set(_fastarm_arch "${CMAKE_VS_PLATFORM_NAME}")
elseif(WIN32 AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
    set(_fastarm_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
endif()
set(_fastarm_arm64 0)
if(_fastarm_arch MATCHES "^(arm64|aarch64)$" AND NOT MSVC)
    enable_language(ASM)
    set(_fastarm_arm64 1)
endif()

# Decoding, instruction semantics and the guest address space: what every execution engine needs. It has no include path
# to the engines, and it never runs guest code by itself.
add_library(fastarm_core STATIC
    src/address_space.cpp
    src/decode.cpp
    src/neon.cpp
    src/reference.cpp
    src/trace.cpp
    src/vfp.cpp)
target_include_directories(fastarm_core PUBLIC include PRIVATE src)

# The interpreter behind fastarm::Cpu. No executable memory and no generated code: an engine that needs them is a target
# of its own, which this one must not link.
add_library(fastarm STATIC
    src/interpreter/compact.cpp
    src/interpreter/cpu.cpp
    src/interpreter/kernel_goto.cpp
    src/interpreter/kernel_tail.cpp
    src/interpreter/translator.cpp)
target_include_directories(fastarm PRIVATE src src/interpreter)
target_link_libraries(fastarm PUBLIC fastarm_core)
if(MSVC AND _fastarm_arch MATCHES "^(x64|AMD64|amd64|x86_64)$")
    # Every op passes through the one dispatch of the switch. On Intel CPUs before Ice Lake a jump across a 32-byte
    # boundary is not cached there, and with it all guest code is up to a quarter slower, depending on the layout.
    set_source_files_properties(src/interpreter/kernel_goto.cpp PROPERTIES COMPILE_OPTIONS /QIntel-jcc-erratum)
endif()
if(_fastarm_arm64)
    target_sources(fastarm PRIVATE src/interpreter/kernel_arm64.S src/interpreter/kernel_arm64.cpp)
    set(_fastarm_kernel_inputs src/context.h)
    foreach(_file compact_shapes.def kernel_compact.inc kernel_neon.inc micro_ops.def neon_ops.def)
        list(APPEND _fastarm_kernel_inputs src/interpreter/${_file})
    endforeach()
    list(TRANSFORM _fastarm_kernel_inputs PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
    set_source_files_properties(src/interpreter/kernel_arm64.S PROPERTIES OBJECT_DEPENDS "${_fastarm_kernel_inputs}")
endif()

foreach(_target fastarm_core fastarm)
    target_compile_definitions(${_target} PRIVATE FASTARM_HAS_ARM64_KERNEL=${_fastarm_arm64})
    target_compile_options(${_target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${_fastarm_warnings}>")
endforeach()

if(_fastarm_arm64)
    set(_fastarm_jit_arch arm64)
    set(_fastarm_assembler oaknut/include)
elseif(_fastarm_arch MATCHES "^(x64|AMD64|amd64|x86_64)$" AND (WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    set(_fastarm_jit_arch x64)
    set(_fastarm_assembler xbyak)
endif()
if(_fastarm_jit_arch)
    add_library(fastarm_jit STATIC EXCLUDE_FROM_ALL src/jit/jit.cpp src/jit/${_fastarm_jit_arch}/emit.cpp)
    if(_fastarm_jit_arch STREQUAL "x64")
        # Match Dynarmic's inline Xbyak definitions when both engines share a test executable.
        target_compile_definitions(fastarm_jit PRIVATE XBYAK_OLD_DISP_CHECK=1)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        target_sources(fastarm_jit PRIVATE src/jit/code_memory_macos.cpp)
    elseif(IOS)
        target_sources(fastarm_jit PRIVATE src/jit/code_memory_ios.cpp)
    elseif(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(fastarm_jit PRIVATE src/jit/code_memory_linux.cpp)
    elseif(WIN32)
        target_sources(fastarm_jit PRIVATE src/jit/code_memory_windows.cpp)
    endif()
    target_link_libraries(fastarm_jit PUBLIC fastarm_core)
    target_include_directories(fastarm_jit PRIVATE src src/jit src/jit/${_fastarm_jit_arch})
    target_include_directories(fastarm_jit SYSTEM PRIVATE ../../third_party/dynarmic/externals/${_fastarm_assembler})
    target_compile_definitions(fastarm_jit PRIVATE FASTARM_HAS_ARM64_KERNEL=${_fastarm_arm64})
    target_compile_options(fastarm_jit PRIVATE ${_fastarm_warnings})
    if(MSVC)
        target_compile_options(fastarm_jit PRIVATE "$<$<CONFIG:Release,RelWithDebInfo>:/Ob3>")
    endif()
endif()

if(NOT FASTARM_BUILD_TOOLS)
    return()
endif()

add_library(fastarm_bench_core STATIC bench/bench.cpp)
target_include_directories(fastarm_bench_core PUBLIC bench)
target_link_libraries(fastarm_bench_core PUBLIC fastarm)
if(MSVC)
    target_compile_options(fastarm_bench_core PRIVATE /fp:precise)
endif()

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
    target_include_directories(fastarm_tests PRIVATE src src/interpreter)
    target_compile_definitions(fastarm_tests PRIVATE FASTARM_HAS_ARM64_KERNEL=${_fastarm_arm64})
    target_compile_options(fastarm_tests PRIVATE ${_fastarm_warnings})
    add_test(NAME fastarm_tests COMMAND fastarm_tests)
    if(TARGET fastarm_jit AND (CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR ANDROID OR _fastarm_jit_arch STREQUAL "x64"))
        add_executable(fastarm_jit_tests tests/jit_tests.cpp)
        target_link_libraries(fastarm_jit_tests PRIVATE fastarm fastarm_jit)
        target_include_directories(fastarm_jit_tests PRIVATE src)
        target_compile_options(fastarm_jit_tests PRIVATE ${_fastarm_warnings})
        add_test(NAME fastarm_jit_tests COMMAND fastarm_jit_tests)
        target_compile_definitions(fastarm_bench_core PRIVATE FASTARM_BENCH_JIT=1)
        target_link_libraries(fastarm_bench_core PRIVATE fastarm_jit)
    endif()
endif()

set(FASTARM_DYNARMIC_BUILD "" CACHE PATH "OGPlay build tree with a built Dynarmic; adds the oracle and benchmark comparison")
if(FASTARM_DYNARMIC_BUILD AND NOT IOS)
    set(_dynarmic "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/dynarmic")
    set(_dynarmic_build "${FASTARM_DYNARMIC_BUILD}/_deps/dynarmic-build")
    add_executable(fastarm_dynarmic_oracle tests/dynarmic_oracle.cpp)
    target_link_libraries(fastarm_dynarmic_oracle PRIVATE fastarm)
    target_include_directories(fastarm_dynarmic_oracle PRIVATE src)
    target_sources(fastarm_bench_core PRIVATE bench/dynarmic.cpp)
    target_compile_definitions(fastarm_bench_core PRIVATE FASTARM_BENCH_DYNARMIC=1)
    # Match the PUBLIC headers and definitions in cmake/DynarmicPatches.cmake.
    # The generated headers must precede upstream ones, or UserConfig and Jit differ in layout.
    set(_generated "${FASTARM_DYNARMIC_BUILD}/generated")
    add_library(fastarm_dynarmic INTERFACE)
    if(_fastarm_arm64)
        target_include_directories(fastarm_dynarmic SYSTEM INTERFACE "${_generated}/dynarmic-read-pages")
        target_compile_definitions(fastarm_dynarmic INTERFACE OGPLAY_DYNARMIC_READ_PAGES_ABI=13)
    elseif(_fastarm_arch MATCHES "^(AMD64|amd64|x86_64)$")
        if(WIN32)
            target_include_directories(fastarm_dynarmic SYSTEM INTERFACE "${_generated}/dynarmic-diagnostics")
            target_compile_definitions(fastarm_dynarmic INTERFACE OGPLAY_DYNARMIC_CACHE_STATS=1)
        endif()
        target_include_directories(fastarm_dynarmic SYSTEM INTERFACE "${_generated}/dynarmic-precise-faults")
        target_compile_definitions(fastarm_dynarmic INTERFACE OGPLAY_DYNARMIC_PRECISE_FAULTS_ABI=4)
    endif()
    target_include_directories(fastarm_dynarmic SYSTEM INTERFACE
        "${_dynarmic}/src" "${_dynarmic}/externals/mcl/include")

    function(fastarm_link_archive directory name)
        set(path "${_dynarmic_build}/${directory}")
        if(CMAKE_CONFIGURATION_TYPES)
            string(APPEND path "/$<CONFIG>")
        endif()
        target_link_libraries(fastarm_dynarmic INTERFACE
            "${path}/${CMAKE_STATIC_LIBRARY_PREFIX}${name}${CMAKE_STATIC_LIBRARY_SUFFIX}")
    endfunction()
    fastarm_link_archive(src/dynarmic dynarmic)
    fastarm_link_archive(externals/mcl/src mcl)
    fastarm_link_archive(externals/fmt fmt)
    if(_fastarm_arch MATCHES "^(AMD64|amd64|x86_64)$")
        fastarm_link_archive(externals/zydis Zydis)
        fastarm_link_archive(externals/zydis/zycore Zycore)
    endif()
    target_link_libraries(fastarm_dynarmic_oracle PRIVATE fastarm_dynarmic)
    target_link_libraries(fastarm_bench_core PRIVATE fastarm_dynarmic)
endif()
