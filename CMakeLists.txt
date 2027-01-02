cmake_minimum_required(VERSION 3.25)

# Oldest macOS the shipped bundle supports; std::format on floats requires 13.3. Must precede project().
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum macOS version" FORCE)
endif()

set(_ogplay_version_file "${CMAKE_CURRENT_SOURCE_DIR}/version.properties")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ogplay_version_file}")
file(STRINGS "${_ogplay_version_file}" _ogplay_version_name REGEX "^versionName=")
file(STRINGS "${_ogplay_version_file}" _ogplay_version_code REGEX "^versionCode=")
string(REGEX REPLACE "^versionName=" "" OGPLAY_VERSION "${_ogplay_version_name}")
string(REGEX REPLACE "^versionCode=" "" OGPLAY_VERSION_CODE "${_ogplay_version_code}")
if(NOT OGPLAY_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "versionName in version.properties must have the form major.minor.patch")
endif()
if(NOT OGPLAY_VERSION_CODE MATCHES "^[1-9][0-9]*$" OR OGPLAY_VERSION_CODE GREATER 2100000000)
    message(FATAL_ERROR "versionCode in version.properties must be an integer from 1 to 2100000000")
endif()

project(OGPlay VERSION "${OGPLAY_VERSION}" LANGUAGES C CXX)

if(WIN32)
    enable_language(RC)
    configure_file(cmake/ogplay.rc.in generated/ogplay.rc @ONLY)
    set(_ogplay_icon_resource "${CMAKE_CURRENT_BINARY_DIR}/generated/ogplay.rc")
endif()
if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
endif()

option(OGPLAY_USE_FASTARM "Select FastArm for guest execution" OFF)
option(OGPLAY_FASTARM_JIT "Use the FastArm JIT for guest execution" OFF)
if(OGPLAY_FASTARM_JIT AND NOT OGPLAY_USE_FASTARM)
    message(FATAL_ERROR "OGPLAY_FASTARM_JIT requires OGPLAY_USE_FASTARM=ON")
endif()

set(_ogplay_native_kind SHARED)
if(IOS)
    option(OGPLAY_IOS_PROBE "Build the standalone P0 probe" OFF)
    set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
    if(OGPLAY_IOS_PROBE)
        include(cmake/IosProbe.cmake)
        return()
    endif()
    set(_ogplay_native_kind STATIC)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OGPLAY_BUILD_TESTS "Build OGPlay unit and contract tests" ON)
option(OGPLAY_WARNINGS_AS_ERRORS "Treat OGPlay warnings as errors" OFF)
set(_ogplay_gui_default OFF)
if(WIN32 OR (APPLE AND NOT IOS) OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_ogplay_gui_default ON)
endif()
option(OGPLAY_BUILD_GUI "Build the desktop WebView host (Windows WebView2, macOS WKWebView, Linux WebKitGTK)" ${_ogplay_gui_default})
if(OGPLAY_BUILD_GUI AND NOT _ogplay_gui_default)
    message(FATAL_ERROR "OGPLAY_BUILD_GUI requires Windows, macOS or Linux")
endif()
# All internal and bundled static libraries must also be usable in ogplay_core.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Windows uses the release DLL CRT with iterator debugging off in every configuration: MSVC
# refuses to link objects with a different CRT or _ITERATOR_DEBUG_LEVEL, and prebuilt static
# SDKs such as Skia are /MD with level 0.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
if(MSVC)
    add_compile_definitions("$<$<COMPILE_LANGUAGE:C,CXX>:_ITERATOR_DEBUG_LEVEL=0>")
endif()
option(OGPLAY_ENABLE_DYNARMIC "Configure the bundled Dynarmic CPU dependency" ON)
if(OGPLAY_USE_FASTARM)
    if(ANDROID)
        if(NOT OGPLAY_FASTARM_JIT OR NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
            message(FATAL_ERROR "FastArm on Android requires arm64-v8a and OGPLAY_FASTARM_JIT=ON")
        endif()
    elseif(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(NOT OGPLAY_FASTARM_JIT)
            message(FATAL_ERROR "FastArm on Windows and Linux requires OGPLAY_FASTARM_JIT=ON (x64 JIT only)")
        endif()
        set(_fastarm_target "${CMAKE_SYSTEM_PROCESSOR}")
        if(CMAKE_VS_PLATFORM_NAME)
            set(_fastarm_target "${CMAKE_VS_PLATFORM_NAME}")
        elseif(WIN32 AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
            set(_fastarm_target "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
        endif()
        if(NOT _fastarm_target MATCHES "^(x64|AMD64|amd64|x86_64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
            message(FATAL_ERROR "FastArm on Windows and Linux requires an x64 target")
        endif()
    elseif(NOT APPLE OR NOT (CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
            (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")))
        message(FATAL_ERROR "FastArm requires Apple or Android arm64, or Windows or Linux x64")
    endif()
    # Desktop test fixtures also construct Dynarmic directly.
    if(IOS OR ANDROID OR NOT OGPLAY_BUILD_TESTS)
        set(OGPLAY_ENABLE_DYNARMIC OFF)
    endif()
elseif(NOT OGPLAY_ENABLE_DYNARMIC)
    message(FATAL_ERROR "A guest CPU backend is required")
endif()
option(OGPLAY_ENABLE_ANGLE "Link an externally GN-built ANGLE SDK" ON)
set(OGPLAY_ANGLE_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/angle-prebuilt"
    CACHE PATH "Root of the platform-partitioned ANGLE prebuilt SDK")
set(OGPLAY_ANGLE_SDK_CONFIGURATION "release" CACHE STRING
    "ANGLE SDK configuration to consume (release or debug)")
set_property(CACHE OGPLAY_ANGLE_SDK_CONFIGURATION PROPERTY STRINGS release debug)
set(OGPLAY_SKIA_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/skia-prebuilt"
    CACHE PATH "Root of the platform-partitioned Skia prebuilt SDK")
set(OGPLAY_FFMPEG_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg-prebuilt"
    CACHE PATH "Root of the platform-partitioned ogplay_ffmpeg prebuilt SDK")

# Release splits code and data so the linker can drop what is unreachable, bundled libraries
# included. Mach-O already splits by symbol and MSVC /O2 implies /Gy for functions.
set(_ogplay_release_c_cxx "$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>")
if(MSVC)
    add_compile_options("$<${_ogplay_release_c_cxx}:/Gw>")
elseif(NOT APPLE)
    add_compile_options(
        "$<${_ogplay_release_c_cxx}:-ffunction-sections>"
        "$<${_ogplay_release_c_cxx}:-fdata-sections>")
endif()
# Published binaries must not carry the build machine's absolute source paths.
if(NOT MSVC)
    add_compile_options(
        "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX,OBJCXX>>:-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.>")
endif()

include(GNUInstallDirs)
function(ogplay_set_project_warnings target)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX)
    endif()
    if(MSVC)
        # Visual Studio parallelizes projects with /m, but each large OGPlay
        # target still compiles its translation units serially unless cl.exe
        # receives /MP.  Keep this on our targets rather than applying it
        # globally to bundled third-party projects.
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /MP)
        if(OGPLAY_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
        )
        if(OGPLAY_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# Vendored sources compiled inside OGPlay targets keep upstream warnings silent.
function(ogplay_suppress_source_warnings)
    if(MSVC)
        set_source_files_properties(${ARGN} PROPERTIES COMPILE_OPTIONS "/w")
    else()
        set_source_files_properties(${ARGN} PROPERTIES COMPILE_OPTIONS "-w")
    endif()
endfunction()
include(cmake/ThirdParty.cmake)
include(cmake/SevenZip.cmake)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(OGPLAY_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")

# Internal static module: OGPlay::<alias>, public include/ tree, project warnings.
function(ogplay_add_module target alias)
    add_library(${target} STATIC ${ARGN})
    add_library(OGPlay::${alias} ALIAS ${target})
    target_include_directories(${target} PUBLIC "${PROJECT_SOURCE_DIR}/include")
    ogplay_set_project_warnings(${target})
endfunction()

# Regenerated on every build, so it stays a library of its own: a new commit recompiles one file.
add_custom_target(ogplay_version_source
    COMMAND "${CMAKE_COMMAND}" "-DROOT=${CMAKE_CURRENT_SOURCE_DIR}" "-DOUTPUT=${OGPLAY_GENERATED_DIR}/version.cpp"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BuildVersion.cmake"
    BYPRODUCTS "${OGPLAY_GENERATED_DIR}/version.cpp"
    VERBATIM)
ogplay_add_module(ogplay_version Version "${OGPLAY_GENERATED_DIR}/version.cpp")
add_dependencies(ogplay_version ogplay_version_source)

ogplay_add_module(ogplay_base Base
    src/base/sha256.cpp
    third_party/yyjson/src/yyjson.c
    src/base/cpu_time.cpp
    src/base/capability_ledger.cpp
    src/base/encoding.cpp
    src/base/frame_compare.cpp
    src/base/json.cpp
    src/base/layered_frame.cpp
    src/base/logger.cpp
    src/base/perf_counters.cpp
    src/base/software_surface.cpp
    src/base/text.cpp
)
target_include_directories(ogplay_base SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson/src)
ogplay_suppress_source_warnings(third_party/yyjson/src/yyjson.c)

ogplay_add_module(ogplay_hal Hal
    src/hal/clock.cpp
    src/hal/fs.cpp
    src/hal/gpu_adapter.cpp
    src/hal/host_network.cpp
    src/hal/host_system.cpp
    src/hal/sdl_audio_output.cpp
    src/hal/native_window.cpp
    src/hal/sdl_window_input.cpp
    src/hal/thread.cpp
)
target_link_libraries(ogplay_hal PRIVATE OGPlay::Base)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(ogplay_hal PRIVATE src/hal/game_identity.cpp)
endif()
if(WIN32)
    target_sources(ogplay_hal PRIVATE src/hal/rgb_surface_storage.cpp)
    # Khronos declarations from the pinned SDL checkout. ANGLE ships the Windows Vulkan loader.
    target_include_directories(ogplay_hal SYSTEM PRIVATE third_party/SDL/src/video/khronos)
    target_link_libraries(ogplay_hal PRIVATE bcrypt d2d1 dwmapi dwrite dxgi shell32 ws2_32)
    target_sources(ogplay_hal PRIVATE
        src/hal/windows/file_lock.cpp
        src/hal/windows/file_clone.cpp
        src/hal/windows/diagnostic_trigger.cpp
        src/hal/windows/close_dialog.cpp
        src/hal/windows/game_window.cpp
        src/hal/windows/gpu_adapter.cpp
        src/hal/from_chars.cpp
        src/hal/windows/host_environment.cpp
        src/hal/windows/host_events.cpp
        src/hal/windows/host_read_file.cpp
        src/hal/windows/host_replace_file.cpp
        src/hal/windows/host_system.cpp
        src/hal/windows/host_text.cpp
        src/hal/windows/host_trust.cpp
        src/hal/windows/native_socket.cpp
        src/hal/windows/shared_library.cpp
        src/hal/windows/virtual_memory.cpp
        src/hal/windows/window_icon.cpp)
elseif(APPLE)
    target_sources(ogplay_hal PRIVATE src/hal/darwin/web_content.mm src/hal/darwin/host_text.mm)
    set_source_files_properties(src/hal/darwin/host_text.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(ogplay_hal PRIVATE "-framework CoreText" "-framework CoreGraphics")
    if(IOS)
        target_sources(ogplay_hal PRIVATE src/hal/ios/to_chars.cpp
            src/hal/ios/motion_sensors.cpp src/hal/ios/close_dialog.mm src/hal/ios/game_window.mm)
        set_source_files_properties(src/hal/ios/close_dialog.mm src/hal/ios/game_window.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(ogplay_hal PRIVATE fmt "-framework UIKit")
    else()
        target_sources(ogplay_hal PRIVATE src/hal/macos/close_dialog.mm src/hal/macos/game_window.mm)
        set_source_files_properties(src/hal/macos/close_dialog.mm src/hal/macos/game_window.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(ogplay_hal PRIVATE "-framework Cocoa")
    endif()
    set_source_files_properties(src/hal/darwin/host_trust.cpp PROPERTIES COMPILE_OPTIONS "-fblocks")
    set_source_files_properties(src/hal/darwin/web_content.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations")
    target_link_libraries(ogplay_hal PRIVATE "-framework WebKit" "-framework Network" "-framework CFNetwork")
    target_link_libraries(ogplay_hal PRIVATE "-framework Metal" "-framework Foundation" "-framework QuartzCore")
    target_link_libraries(ogplay_hal PRIVATE "-framework CoreFoundation" "-framework IOSurface")
    target_sources(ogplay_hal PRIVATE
        src/hal/darwin/file_lock.cpp
        src/hal/darwin/file_clone.cpp
        src/hal/darwin/diagnostic_trigger.cpp
        src/hal/darwin/from_chars.cpp
        src/hal/darwin/host_events.mm
        src/hal/darwin/host_environment.cpp
        src/hal/darwin/host_read_file.cpp
        src/hal/darwin/host_resolver.cpp
        src/hal/darwin/host_system.cpp
        src/hal/darwin/host_trust.cpp
        src/hal/darwin/packed_rgb_surface_storage.mm
        src/hal/darwin/rgb_surface_storage.cpp
        src/hal/posix/native_socket.cpp
        src/hal/darwin/shared_library.cpp
        src/hal/darwin/virtual_memory.cpp)
elseif(UNIX)
    target_sources(ogplay_hal PRIVATE src/hal/rgb_surface_storage.cpp)
    if(ANDROID)
        target_link_libraries(ogplay_hal PRIVATE android)
        target_sources(ogplay_hal PRIVATE src/hal/android/host_paths.cpp src/hal/android/host_system.cpp src/hal/android/web_content.cpp src/hal/android/motion_sensors.cpp
            src/hal/android/close_dialog.cpp src/hal/android/host_text.cpp src/hal/android/launcher_task.cpp src/hal/android/host_resolver.cpp src/hal/android/native_surface.cpp)
    else()
        find_package(PkgConfig REQUIRED)
        find_package(X11 REQUIRED)
        pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
        pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
        pkg_check_modules(WEBKITGTK REQUIRED IMPORTED_TARGET webkit2gtk-4.1)
        target_sources(ogplay_hal PRIVATE src/hal/linux/host_paths.cpp src/hal/linux/host_resolver.cpp src/hal/linux/host_system.cpp
            src/hal/linux/web_content.cpp src/hal/linux/close_dialog.cpp src/hal/linux/host_text.cpp)
        target_link_libraries(ogplay_hal PRIVATE X11::X11 PkgConfig::GTK3 PkgConfig::FONTCONFIG PkgConfig::WEBKITGTK)
    endif()
    target_sources(ogplay_hal PRIVATE
        src/hal/linux/file_lock.cpp
        src/hal/linux/file_clone.cpp
        src/hal/linux/diagnostic_trigger.cpp
        src/hal/from_chars.cpp
        src/hal/linux/host_environment.cpp
        src/hal/linux/host_read_file.cpp
        src/hal/linux/host_trust.cpp
        src/hal/linux/shared_library.cpp
        src/hal/linux/virtual_memory.cpp
        src/hal/posix/native_socket.cpp)
else()
    message(FATAL_ERROR "OGPlay has no virtual memory HAL for this host platform")
endif()
target_sources(ogplay_hal PRIVATE src/hal/host_tls.cpp)
if(ANDROID OR IOS)
    target_sources(ogplay_hal PRIVATE src/hal/sdl_motion_sensors.cpp)
else()
    target_sources(ogplay_hal PRIVATE src/hal/desktop_motion_sensors.cpp)
endif()
target_link_libraries(ogplay_hal PRIVATE OpenSSL::Host)
if(APPLE)
    target_link_libraries(ogplay_hal PRIVATE "-framework Security")
elseif(WIN32)
    target_link_libraries(ogplay_hal PRIVATE crypt32)
endif()
target_link_libraries(ogplay_hal PRIVATE SDL3::SDL3)
if(NOT WIN32)
    target_link_libraries(ogplay_hal PRIVATE ${CMAKE_DL_LIBS})
endif()

ogplay_add_module(ogplay_audio Audio
    src/audio/java_sound_pool_mixer.cpp
    src/audio/open_sles_pcm_mixer.cpp
    src/audio/ogg_vorbis.cpp
    src/audio/pcm_mix.cpp
    src/audio/tone_generator.cpp
    src/audio/wav.cpp
    src/audio/encoded_audio.cpp
    src/audio/encoded_music.cpp
    src/audio/encoded_audio_stream.cpp
    third_party/stb/stb_vorbis.c
)
set_source_files_properties(third_party/stb/stb_vorbis.c PROPERTIES LANGUAGE CXX)
ogplay_suppress_source_warnings(third_party/stb/stb_vorbis.c)

ogplay_add_module(ogplay_video Video
    src/video/video_player.cpp
    src/video/fake_video_player.cpp
    src/video/buffered_video_player.cpp
    src/video/rgba_canvas.cpp
    src/video/ffmpeg_video_player.cpp
    src/video/media_extractor.cpp
    src/video/media_decoder.cpp
)
target_link_libraries(ogplay_video PRIVATE OGPlay::Audio OGPlay::Hal FFmpeg::FFmpeg)

ogplay_add_module(ogplay_input Input
    src/input/mouse_touch_mapper.cpp
    src/input/touch_mapper.cpp
    src/input/control_mapper.cpp
)
target_link_libraries(ogplay_input PUBLIC OGPlay::Hal OGPlay::Base)

ogplay_add_module(ogplay_memory Memory
    src/memory/address_space.cpp
    src/memory/bus.cpp
)
target_link_libraries(ogplay_memory PRIVATE OGPlay::Hal)

ogplay_add_module(ogplay_cpu Cpu
    src/cpu/execution_budget.cpp
    src/cpu/futex.cpp
    src/cpu/interpreter.cpp
    src/cpu/state.cpp
    src/cpu/thread_group.cpp
)
target_link_libraries(ogplay_cpu PUBLIC OGPlay::Memory PRIVATE OGPlay::Hal OGPlay::Base)
if(OGPLAY_USE_FASTARM)
    add_subdirectory(src/fastarm)
    target_sources(ogplay_cpu PRIVATE src/cpu/fastarm.cpp)
    target_compile_definitions(ogplay_cpu PUBLIC OGPLAY_USE_FASTARM=1)
    if(OGPLAY_FASTARM_JIT)
        target_compile_definitions(ogplay_cpu PRIVATE OGPLAY_FASTARM_JIT=1)
        target_link_libraries(ogplay_cpu PRIVATE fastarm_jit)
    else()
        target_link_libraries(ogplay_cpu PRIVATE fastarm)
    endif()
endif()
if(OGPLAY_ENABLE_DYNARMIC)
    target_sources(ogplay_cpu PRIVATE src/cpu/dynarmic.cpp)
    target_compile_definitions(ogplay_cpu PUBLIC OGPLAY_HAS_DYNARMIC=1)
    target_link_libraries(ogplay_cpu PRIVATE dynarmic)
else()
    target_compile_definitions(ogplay_cpu PUBLIC OGPLAY_HAS_DYNARMIC=0)
endif()

ogplay_add_module(ogplay_loader Loader
    src/loader/apk.cpp
    src/loader/apk_manifest.cpp
    src/loader/apk_native.cpp
    src/loader/apk_signatures.cpp
    src/loader/binary_xml.cpp
    src/loader/dex.cpp
    src/loader/dex_analysis.cpp
    src/loader/dex_class_data.cpp
    src/loader/resources/table.cpp
    src/loader/resources/string_pool.cpp
    src/loader/resources/configuration.cpp
    src/loader/dex_code.cpp
    src/loader/dynamic_linker.cpp
    src/loader/elf.cpp
    src/loader/lifecycle.cpp
    src/loader/link_namespace.cpp
    src/loader/module_loader.cpp
    src/loader/relocation.cpp
    src/loader/symbol_version.cpp
    src/loader/tls.cpp
)
target_link_libraries(ogplay_loader PUBLIC OGPlay::Memory PRIVATE OGPlay::Hal OGPlay::Base OpenSSL::Host)

add_library(ogplay_pvrtc_vendor OBJECT
    third_party/powervr/PVRTDecompress.cpp
)
target_include_directories(ogplay_pvrtc_vendor PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/powervr")

# Pinned upstream decoder inputs must remain byte-for-byte reproducible.
foreach(_atc_input IN ITEMS
    "compressonatori_tc.c:ceef7ffc0b97a3c8d624cd650f0adea3d5fd8cdb5c6459c2c5d4bbb9c2e4013d"
    "compressonator_tc.h:02871dd9632c093aaab7cc0d52adc08c68716dcb994aed3821ea3a9f2a2db653"
    "LICENSE.txt:a408ebd610b0e0390aaa4be2139808e84f1968a54cd8ef40de8a3bed43b38906")
    string(REPLACE ":" ";" _atc_parts "${_atc_input}")
    list(GET _atc_parts 0 _atc_file)
    list(GET _atc_parts 1 _atc_expected)
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/third_party/compressonator/${_atc_file}" _atc_actual)
    if(NOT _atc_actual STREQUAL _atc_expected)
        message(FATAL_ERROR "Pinned ATC vendor file changed: ${_atc_file}")
    endif()
endforeach()

add_library(ogplay_atc_vendor OBJECT
    third_party/compressonator/compressonatori_tc.c)
target_include_directories(ogplay_atc_vendor PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/compressonator")

ogplay_add_module(ogplay_gles Gles
    src/gles/window_presenter.cpp
    src/gles/private_buffers.cpp
    src/gles/angle_readback.cpp
    $<TARGET_OBJECTS:ogplay_atc_vendor>
    src/gles/atc.cpp
    src/gles/dxt.cpp
    $<TARGET_OBJECTS:ogplay_pvrtc_vendor>
    src/gles/angle_backend.cpp
    src/gles/angle_frame.cpp
    src/gles/angle_frame_dxt1.cpp
    src/gles/angle_frame_framebuffer.cpp
    src/gles/angle_frame_gles3.cpp
    src/gles/angle_frame_shader.cpp
    src/gles/angle_frame_state.cpp
    src/gles/egl_lifecycle.cpp
    src/gles/etc1.cpp
    src/gles/etc1_codec.cpp
    src/gles/gles_call_preparation.cpp
    src/gles/gles_dispatch.cpp
    src/gles/gles_transfer_state.cpp
    src/gles/guest_transfer.cpp
    src/gles/paletted.cpp
    src/gles/pvrtc.cpp
    src/gles/supersample.cpp
)
# Ported AOSP codec: keeps the original implicit integer conversions.
ogplay_suppress_source_warnings(src/gles/etc1_codec.cpp)
include(cmake/Codegen.cmake)
file(GLOB OGPLAY_DEXVM_INTRINSIC_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/dexvm/intrinsics/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/dexvm/intrinsics/conscrypt/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/dexvm/intrinsics/icu/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/dexvm/intrinsics/zip/*.cpp")
file(GLOB OGPLAY_DEXVM_ANDROID_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/integration/dexvm_android/*.cpp")
add_dependencies(ogplay_gles ogplay_gles_codegen)
target_include_directories(ogplay_gles PRIVATE
    "${OGPLAY_GENERATED_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/powervr"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/compressonator"
)
target_link_libraries(ogplay_gles PRIVATE OGPlay::Base OGPlay::Hal OGPlay::Memory)
if(OGPLAY_ENABLE_ANGLE)
    target_compile_definitions(ogplay_gles PRIVATE
        OGPLAY_HAS_ANGLE=1
        OGPLAY_ANGLE_HAS_SWIFTSHADER=$<BOOL:${_angle_has_swiftshader}>)
    target_link_libraries(ogplay_gles PRIVATE ANGLE::EGL ANGLE::GLESv2)
else()
    target_compile_definitions(ogplay_gles PRIVATE
        OGPLAY_HAS_ANGLE=0
        OGPLAY_ANGLE_HAS_SWIFTSHADER=0)
endif()

set(OGPLAY_BOOST_URL_CODEC_SOURCES
    third_party/ext-boost/libs/url/src/detail/decode.cpp
    third_party/ext-boost/libs/url/src/detail/except.cpp
    third_party/ext-boost/libs/url/src/error.cpp
    third_party/ext-boost/libs/url/src/grammar/error.cpp
    third_party/ext-boost/libs/url/src/pct_string_view.cpp
)

add_library(ogplay_sqlite STATIC third_party/sqlite-amalgamation/sqlite3.c)
target_include_directories(ogplay_sqlite PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite-amalgamation")
target_compile_definitions(ogplay_sqlite PRIVATE
    SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION=1
    SQLITE_DEFAULT_MEMSTATUS=0)
set_target_properties(ogplay_sqlite PROPERTIES C_EXTENSIONS ON)

add_library(ogplay_zlib STATIC
    third_party/zlib/adler32.c
    third_party/zlib/compress.c
    third_party/zlib/crc32.c
    third_party/zlib/deflate.c
    third_party/zlib/infback.c
    third_party/zlib/inffast.c
    third_party/zlib/inflate.c
    third_party/zlib/inftrees.c
    third_party/zlib/trees.c
    third_party/zlib/uncompr.c
    third_party/zlib/zutil.c
    third_party/zlib/gzlib.c
    third_party/zlib/gzread.c
    third_party/zlib/gzwrite.c
    third_party/zlib/gzclose.c
    third_party/zlib/ogplay_gz_io.c
    third_party/zlib/ogplay_header_state.c
)
target_include_directories(ogplay_zlib SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")
set_target_properties(ogplay_zlib PROPERTIES C_EXTENSIONS ON)
get_target_property(OGPLAY_ZLIB_SOURCES ogplay_zlib SOURCES)
ogplay_suppress_source_warnings(${OGPLAY_ZLIB_SOURCES})

ogplay_add_module(ogplay_resources Resources
    src/runtime/resources/xml.cpp
    src/runtime/resources/theme.cpp
    src/runtime/resources/assets.cpp
)
target_link_libraries(ogplay_resources PRIVATE OGPlay::Loader OGPlay::Base)

ogplay_add_module(ogplay_raster Raster
    src/runtime/raster/bitmap.cpp
    src/runtime/raster/canvas.cpp
    src/runtime/raster/effects.cpp
    src/runtime/raster/fonts.cpp
    src/runtime/raster/paint.cpp
    src/runtime/raster/bitmap_decode.cpp
    src/runtime/raster/image_decode.cpp
    src/runtime/raster/nine_patch.cpp
    src/runtime/raster/objects.cpp
)
target_link_libraries(ogplay_raster PRIVATE Skia::Skia)

file(GLOB OGPLAY_SKIA_BINDING_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/integration/dexvm_android/android_skia*.cpp")
list(REMOVE_ITEM OGPLAY_DEXVM_ANDROID_SOURCES ${OGPLAY_SKIA_BINDING_SOURCES})
add_library(ogplay_skia_bindings OBJECT ${OGPLAY_SKIA_BINDING_SOURCES})
target_include_directories(ogplay_skia_bindings PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${OGPLAY_GENERATED_DIR}")
target_link_libraries(ogplay_skia_bindings PRIVATE Skia::Skia)
ogplay_set_project_warnings(ogplay_skia_bindings)
add_dependencies(ogplay_skia_bindings ogplay_dexvm_codegen)

ogplay_add_module(ogplay_runtime Runtime
    $<TARGET_OBJECTS:ogplay_skia_bindings>
    src/runtime/database/database_runtime.cpp
    src/runtime/database/sqlite_vfs.cpp
    src/runtime/debug/stall_diagnostics.cpp
    src/runtime/syscall/arm_kernel_helpers.cpp
    src/runtime/bionic/bionic_module_set.cpp
    src/runtime/bionic/bionic_profile.cpp
    src/runtime/bionic/guest_symbol_override.cpp
    src/runtime/bionic/bionic_selfcheck.cpp
    src/runtime/bionic/bionic_tls.cpp
    src/runtime/framework/framework_asset.cpp
    src/runtime/framework/preferences_xml.cpp
    src/runtime/framework/framework_lifecycle.cpp
    src/runtime/framework/framework_locale.cpp
    src/runtime/framework/framework_package.cpp
    src/runtime/framework/framework_preferences.cpp
    src/runtime/execution/guest_lifecycle.cpp
    src/runtime/integration/guest_process_environment.cpp
    src/runtime/integration/api19_guest_process.cpp
    src/runtime/integration/api19_linker_view.cpp
    src/runtime/integration/android_guest_call_session.cpp
    src/runtime/integration/guest_cpu_environment.cpp
    src/runtime/integration/guest_kernel_config.cpp
    src/runtime/integration/guest_network_environment.cpp
    src/runtime/integration/java_payload_provider.cpp
    src/runtime/integration/guest_memory_facts.cpp
    src/runtime/integration/nested_guest_cpu_pool.cpp
    src/runtime/integration/android_guest_java_movie.cpp
    src/runtime/integration/android_guest_java_platform.cpp
    src/runtime/integration/native_activity_runtime.cpp
    src/runtime/integration/native_library_loader.cpp
    src/runtime/integration/headless_bionic_runner.cpp
    src/runtime/boundary/core/a32_call_frame.cpp
    src/runtime/boundary/core/boundary_catalog.cpp
    src/runtime/boundary/core/boundary_fast_router.cpp
    src/runtime/boundary/core/boundary_fault.cpp
    src/runtime/boundary/core/boundary_symbols.cpp
    src/runtime/boundary/core/boundary_thunk_arena.cpp
    src/runtime/boundary/services/direct_presentation.cpp
    src/runtime/boundary/services/frame_service.cpp
    src/runtime/boundary/services/graphics_dispatch.cpp
    src/runtime/boundary/services/buffer_mapping.cpp
    src/runtime/boundary/services/guest_gl_context.cpp
    src/runtime/boundary/modules/zlib/zlib_module.cpp
    src/runtime/boundary/modules/zlib/zlib_resources.cpp
    src/runtime/boundary/modules/zlib/zlib_headers.cpp
    src/runtime/boundary/modules/zlib/zlib_a32.cpp
    src/runtime/boundary/modules/bitmap/bitmap_module.cpp
    src/runtime/boundary/modules/android/android_module.cpp
    src/runtime/boundary/modules/android/android_input.cpp
    src/runtime/boundary/modules/android/android_looper.cpp
    src/runtime/boundary/modules/android/android_surface.cpp
    src/runtime/boundary/modules/android/android_sensor.cpp
    src/runtime/boundary/modules/android/android_sensor_source.cpp
    src/runtime/boundary/modules/android/android_motion_transform.cpp
    src/runtime/boundary/modules/android/android_asset.cpp
    src/runtime/boundary/modules/android/android_configuration.cpp
    src/runtime/boundary/modules/android/android_obb.cpp
    src/runtime/boundary/modules/egl/egl_api19.cpp
    src/runtime/boundary/modules/egl/egl_module.cpp
    src/runtime/boundary/modules/gles1/gles1_bounds.cpp
    src/runtime/boundary/modules/gles1/gles1_completion.cpp
    src/runtime/boundary/modules/gles1/gles1_dispatch.cpp
    src/runtime/boundary/modules/gles1/gles1_draw_texture.cpp
    src/runtime/boundary/modules/gles1/gles1_draw.cpp
    src/runtime/boundary/modules/gles1/gles1_fixed.cpp
    src/runtime/boundary/modules/gles1/gles1_query.cpp
    src/runtime/boundary/modules/gles1/gles1_remaining.cpp
    src/runtime/boundary/modules/gles2/gles2_shader_completion.cpp
    src/runtime/boundary/modules/gles2/gles2_transfer.cpp
    src/runtime/boundary/modules/gles2/gles2_vertex_completion.cpp
    src/runtime/boundary/modules/log/log_format.cpp
    src/runtime/boundary/modules/log/log_module.cpp
    src/runtime/boundary/modules/opensles/opensles_abi.cpp
    src/runtime/boundary/modules/opensles/opensles_module.cpp
    src/runtime/boundary/modules/module_catalog.cpp
    src/runtime/boundary/facade/android_boundary_hle.cpp
    src/runtime/integration/android_link_preflight.cpp
    ${OGPLAY_DEXVM_ANDROID_SOURCES}
    src/runtime/integration/surface_stream.cpp
    src/runtime/integration/apk_assets.cpp
    src/runtime/integration/dexvm_bridge.cpp
    src/runtime/integration/dexvm_io_vfs.cpp
    src/runtime/jni_guest/jni_guest_abi.cpp
    src/runtime/jni_guest/jni_guest_bindings.cpp
    src/runtime/jni_guest/jni_guest_array_bindings.cpp
    src/runtime/jni_guest/jni_guest_dispatch.cpp
    src/runtime/jni_guest/jni_guest_library_lifecycle.cpp
    src/runtime/jni_guest/jni_guest_static_calls.cpp
    src/runtime/jni_guest/jni_guest_static_fields.cpp
    src/runtime/jni_guest/jni_guest_string_bindings.cpp
    src/runtime/integration/native_activity_runner.cpp
    src/runtime/dexvm/class_name_codec.cpp
    src/runtime/dexvm/class_loader_facade.cpp
    src/runtime/dexvm/big_int_runtime.cpp
    src/runtime/dexvm/io_runtime.cpp
    src/runtime/dexvm/proxy_runtime.cpp
    src/runtime/dexvm/unsafe_runtime.cpp
    src/runtime/dexvm/guest_memory.cpp
    src/runtime/dexvm/nio_buffer_access.cpp
    src/runtime/dexvm/zip_runtime.cpp
    src/runtime/dexvm/reflection.cpp
    src/runtime/dexvm/reflection_codec.cpp
    src/runtime/dexvm/annotation_runtime.cpp
    src/runtime/dexvm/class_linker.cpp
    src/runtime/dexvm/class_linker_resolve.cpp
    src/runtime/dexvm/diagnostics.cpp
    src/runtime/dexvm/fault_invoke_diagnostics.cpp
    src/runtime/dexvm/fast_code.cpp
    ${OGPLAY_DEXVM_INTRINSIC_SOURCES}
    src/runtime/dexvm/gap_survey.cpp
    src/runtime/dexvm/method_precheck.cpp
    src/runtime/dexvm/object_model.cpp
    src/runtime/dexvm/interpreter.cpp
    src/runtime/dexvm/interpreter_context.cpp
    src/runtime/dexvm/vm_monitors.cpp
    src/runtime/dexvm/vm_threads.cpp
    src/runtime/dexvm/interp_exec.cpp
    src/runtime/dexvm/interp_threaded.cpp
    src/runtime/dexvm/interp_object.cpp
    src/runtime/dexvm/interp_arith.cpp
    src/runtime/dexvm/intrinsic_builder.cpp
    src/runtime/jni/jni.cpp
    src/runtime/jni/jni_exception.cpp
    src/runtime/jni/jni_field_store.cpp
    src/runtime/jni/jni_environment.cpp
    src/runtime/jni/jni_java_vm.cpp
    src/runtime/jni/host_copy_payload_provider.cpp
    src/runtime/jni/jni_array.cpp
    src/runtime/jni/jni_class_registry.cpp
    src/runtime/jni/jni_invocation.cpp
    src/runtime/jni/jni_native_registry.cpp
    src/runtime/jni/jni_native_export.cpp
    src/runtime/jni/jni_object.cpp
    src/runtime/jni/jni_object_array.cpp
    src/runtime/jni/jni_signature.cpp
    src/runtime/jni/jni_utf.cpp
    src/runtime/syscall/guest_thread_lifecycle.cpp
    src/runtime/execution/guest_clone_thread_runtime.cpp
    src/runtime/execution/guest_thread_runner.cpp
    src/runtime/syscall/syscall.cpp
    src/runtime/syscall/syscall_arm.cpp
    src/runtime/syscall/syscall_bridge.cpp
    src/runtime/syscall/syscall_file_metadata.cpp
    src/runtime/syscall/syscall_inotify.cpp
    src/runtime/syscall/syscall_eventfd.cpp
    src/runtime/syscall/syscall_poll.cpp
    src/runtime/syscall/syscall_process.cpp
    src/runtime/syscall/itimer.cpp
    src/runtime/syscall/syscall_signal.cpp
    src/runtime/syscall/syscall_process_spawn.cpp
    src/runtime/syscall/syscall_thread_lifecycle.cpp
    src/runtime/process/process_commands.cpp
    src/runtime/process/shell.cpp
    src/runtime/process/virtual_process_kernel.cpp
    src/runtime/net/dns_proxy.cpp
    src/runtime/net/dns_server.cpp
    src/runtime/net/guest_network.cpp
    src/runtime/net/http_download.cpp
    src/runtime/webview/proxy.cpp
    src/runtime/syscall/syscall_socket.cpp
    src/runtime/vfs/sandbox_store.cpp
    src/runtime/vfs/vfs_inotify.cpp
    src/runtime/storage/obb/fat_image.cpp
    src/runtime/storage/obb/obb_mount_manager.cpp
    src/runtime/vfs/vfs.cpp
    src/runtime/vfs/host_file_backing.cpp
    src/runtime/vfs/vfs_sandbox.cpp
    ${OGPLAY_BOOST_URL_CODEC_SOURCES}
)
# Instantiating the boundary dispatch and shared texture metadata exceeds the
# standard COFF section limit in MSVC debug builds.
if(MSVC)
    set_property(SOURCE src/runtime/boundary/facade/android_boundary_hle.cpp APPEND PROPERTY COMPILE_OPTIONS /bigobj)
endif()
target_link_libraries(ogplay_runtime PUBLIC
    OGPlay::Audio OGPlay::Base OGPlay::Cpu OGPlay::Hal OGPlay::Loader OGPlay::Memory
    OGPlay::Video
)
target_link_libraries(ogplay_runtime PRIVATE OGPlay::Resources OGPlay::Gles OGPlay::Raster ogplay_sqlite ogplay_zlib)
target_link_libraries(ogplay_runtime PRIVATE OpenSSL::Host ICU51::Host)
target_include_directories(ogplay_runtime PRIVATE
    "${OGPLAY_GENERATED_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
add_dependencies(ogplay_runtime ogplay_dexvm_codegen)
target_include_directories(ogplay_runtime SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ext-boost
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)
target_compile_definitions(ogplay_runtime PRIVATE BOOST_URL_NO_LIB=1)
ogplay_suppress_source_warnings(${OGPLAY_BOOST_URL_CODEC_SOURCES})

ogplay_add_module(ogplay_session Session
    src/session/android_input_mapping.cpp
    src/session/android_app_process.cpp
    src/session/audio_output_pump.cpp
    src/session/dex_activity_lifecycle.cpp
    src/session/lifecycle.cpp
    src/session/profile_apk.cpp
    src/session/session.cpp
    src/session/device_preset.cpp
    src/session/title_profile.cpp
    src/session/title_profile_toml.cpp
    src/session/control_config.cpp
)
target_link_libraries(ogplay_session PUBLIC
    OGPlay::Audio OGPlay::Base OGPlay::Hal OGPlay::Input OGPlay::Memory
    OGPlay::Runtime
)

ogplay_add_module(ogplay_agent Agent
    src/agent/dashboard.cpp
    src/agent/control_service.cpp
    src/agent/control_editor.cpp
    src/agent/coordinate_overlay.cpp
    src/agent/mcp_input.cpp
    src/agent/mcp_protocol.cpp
    src/agent/mcp_session_control.cpp
    src/agent/stb_image_write.cpp
)
target_link_libraries(ogplay_agent PUBLIC OGPlay::Base OGPlay::Session OGPlay::Version)
target_include_directories(ogplay_agent SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)
ogplay_suppress_source_warnings(src/agent/stb_image_write.cpp)

add_library(ogplay_library STATIC
    src/frontend/library/model.cpp src/frontend/library/import.cpp
    src/frontend/library/visuals.cpp src/frontend/library/settings.cpp
    src/frontend/library/game_settings.cpp src/frontend/library/profiles.cpp
    src/frontend/library/resolve_launch.cpp src/frontend/library/locks.cpp
    src/frontend/library/external_data.cpp src/frontend/library/data_hint.cpp
    src/frontend/library/running_icon.cpp src/frontend/library/demos.cpp
    src/frontend/library/archive_plan.cpp src/frontend/library/archive_zip.cpp
    src/frontend/library/archive_7z.cpp src/frontend/library/archive_tar.cpp
    src/frontend/library/data_layout.cpp src/frontend/library/game_data.cpp
    src/frontend/library/game_data_export.cpp src/frontend/library/play_history.cpp
    src/frontend/library/screen_settings.cpp src/frontend/library/diagnostic_report.cpp
    "${OGPLAY_GENERATED_DIR}/ogplay/app/gbk_table.h")
add_custom_command(
    OUTPUT "${OGPLAY_GENERATED_DIR}/ogplay/app/gbk_table.h"
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_gbk_table.py"
        --output "${OGPLAY_GENERATED_DIR}/ogplay/app/gbk_table.h"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_gbk_table.py"
    VERBATIM)
target_link_libraries(ogplay_library PRIVATE
    OGPlay::Runtime OGPlay::Session OGPlay::Agent OGPlay::Raster OGPlay::Version ogplay_7z
    ogplay_zlib)
target_include_directories(ogplay_library PRIVATE "${OGPLAY_GENERATED_DIR}")
target_include_directories(ogplay_library SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb")
target_compile_definitions(ogplay_library PRIVATE ogplay_core_EXPORTS)
set_target_properties(ogplay_library PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
ogplay_set_project_warnings(ogplay_library)

ogplay_add_module(ogplay_frontend Frontend
    src/frontend/data_directory.cpp
    src/frontend/control_overlay.cpp
    src/frontend/control_requests.cpp
    src/frontend/host_shortcuts.cpp
    src/frontend/mcp_http_server.cpp
    src/frontend/mcp_input_dispatch.cpp
    src/frontend/run_apk_progress.cpp
    src/frontend/game/run_game_vfs.cpp
    src/frontend/user_data_dir.cpp
)
target_link_libraries(ogplay_frontend PUBLIC
    OGPlay::Agent OGPlay::Input OGPlay::Runtime)
target_include_directories(ogplay_frontend SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ext-boost
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)
target_compile_definitions(ogplay_frontend PRIVATE
    "$<$<NOT:$<CONFIG:Release>>:OGPLAY_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\">")
if(WIN32)
    target_link_libraries(ogplay_frontend PRIVATE ws2_32)
endif()

# Application facade aggregates runtime and shared library domain only.
add_library(ogplay_core ${_ogplay_native_kind}
    src/frontend/app/json.cpp src/frontend/app/logging.cpp src/frontend/app/encoding.cpp
    src/frontend/app/dex_surface.cpp src/frontend/app/dex_run.cpp src/frontend/app/ui_text.cpp src/frontend/app/game_run.cpp src/frontend/app/services.cpp src/frontend/app/https.cpp src/frontend/game/run_options.cpp
    src/frontend/game/run_game.cpp src/frontend/game/run_report.cpp)
target_link_libraries(ogplay_core PRIVATE
    OGPlay::Frontend "$<LINK_LIBRARY:WHOLE_ARCHIVE,ogplay_library>" OGPlay::Hal OGPlay::Loader OGPlay::Runtime)
target_link_libraries(ogplay_core PRIVATE SDL3::SDL3)
if(WIN32)
    set(OGPLAY_NATIVE_ANGLE_RENDERER d3d11)
elseif(APPLE)
    set(OGPLAY_NATIVE_ANGLE_RENDERER metal)
elseif(UNIX)
    set(OGPLAY_NATIVE_ANGLE_RENDERER vulkan)
else()
    message(FATAL_ERROR "OGPlay has no ANGLE renderer default for this host platform")
endif()
target_compile_definitions(ogplay_core PRIVATE
    OGPLAY_NATIVE_ANGLE_RENDERER="${OGPLAY_NATIVE_ANGLE_RENDERER}")
include(GenerateExportHeader)
generate_export_header(ogplay_core BASE_NAME OGPLAYCORE
    EXPORT_FILE_NAME "${OGPLAY_GENERATED_DIR}/ogplay/app/export.h"
    EXPORT_MACRO_NAME OGPLAYCORE_API)
if(MSVC)
    # Same-build /MD facade deliberately carries STL/Pimpl and std exceptions.
    target_compile_options(ogplay_core PUBLIC /wd4251 /wd4275)
    target_compile_options(ogplay_library PRIVATE /wd4251 /wd4275)
endif()

target_include_directories(ogplay_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${OGPLAY_GENERATED_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
set_target_properties(ogplay_core PROPERTIES
    OUTPUT_NAME ogplay
    PDB_NAME ogplay_core
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
ogplay_set_project_warnings(ogplay_core)

# Launcher RPC model shared by desktop and phone launchers; no SDL or WebView.
add_library(ogplay_launcher_rpc STATIC EXCLUDE_FROM_ALL
    src/frontend/gui/launch.cpp src/frontend/gui/dashboard.cpp
    src/frontend/gui/rpc.cpp src/frontend/gui/rpc_import.cpp
    src/frontend/gui/rpc_settings.cpp src/frontend/gui/rpc_data_hint.cpp src/frontend/gui/rpc_game_data.cpp src/frontend/gui/view_model.cpp
    src/frontend/gui/credits.cpp src/frontend/gui/platform.cpp src/frontend/gui/launcher_services.cpp
    src/frontend/gui/update_check.cpp)
target_link_libraries(ogplay_launcher_rpc PUBLIC ogplay_core PRIVATE OGPlay::Version)
target_include_directories(ogplay_launcher_rpc PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(ogplay_launcher_rpc SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ext-boost")
if(WIN32)
    target_link_libraries(ogplay_launcher_rpc PRIVATE ws2_32)
endif()
ogplay_set_project_warnings(ogplay_launcher_rpc)

if(IOS)
    add_library(OGPlayHost SHARED src/frontend/ios/main.mm src/frontend/ios/launcher.mm)
    if(OGPLAY_FASTARM_JIT)
        target_compile_definitions(OGPlayHost PRIVATE OGPLAY_IOS_JIT="FastArm JIT")
    elseif(NOT OGPLAY_USE_FASTARM)
        target_compile_definitions(OGPlayHost PRIVATE OGPLAY_IOS_JIT="Dynarmic")
        include(cmake/IosDual.cmake)
    endif()
    target_include_directories(OGPlayHost PRIVATE src third_party/SDL/src/video/uikit)
    add_custom_target(ogplay_ios_webui
        COMMAND "${CMAKE_COMMAND}" -DWEBUI_ROOT=${PROJECT_SOURCE_DIR}/data/webui/ios/gui
            -DWEBUI_PLATFORM=iOS -P "${PROJECT_SOURCE_DIR}/cmake/CheckWebUi.cmake"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${PROJECT_SOURCE_DIR}/data/webui/ios/gui"
            "${CMAKE_CURRENT_BINARY_DIR}/data/webui/gui" VERBATIM)
    add_dependencies(OGPlayHost ogplay_ios_webui)
    option(OGPLAY_IOS_HOST_SELFTEST "Run iOS HAL checks before the game" OFF)
    if(OGPLAY_IOS_HOST_SELFTEST)
        target_sources(OGPlayHost PRIVATE tests/hal/ios_host_selftest.cpp)
        target_compile_definitions(OGPlayHost PRIVATE OGPLAY_IOS_HOST_SELFTEST)
    endif()
    set_target_properties(OGPlayHost PROPERTIES FRAMEWORK TRUE
        MACOSX_FRAMEWORK_IDENTIFIER org.poping520.ogplay.host
        MACOSX_FRAMEWORK_BUNDLE_VERSION "${OGPLAY_VERSION_CODE}"
        MACOSX_FRAMEWORK_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        BUILD_WITH_INSTALL_RPATH ON INSTALL_NAME_DIR "@rpath")
    target_compile_options(OGPlayHost PRIVATE -fobjc-arc)
    target_link_libraries(OGPlayHost PRIVATE ogplay_launcher_rpc SDL3::SDL3 "-framework UIKit"
        "-framework UniformTypeIdentifiers" "-framework WebKit")
    target_link_options(OGPlayHost PRIVATE "LINKER:-dead_strip" "LINKER:-exported_symbol,_OGPlayIosMain")
    include(cmake/RuntimePackaging.cmake)
    return()
endif()

add_custom_command(TARGET ogplay_core POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:SDL3::SDL3> $<TARGET_FILE_DIR:ogplay_core>)
install(TARGETS SDL3-shared RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Runtime
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Runtime)

include(cmake/WebUi.cmake)

if(OGPLAY_BUILD_GUI OR OGPLAY_BUILD_TESTS)
    add_library(ogplay_desktop_app STATIC
        src/frontend/gui/process_manager.cpp src/frontend/gui/webview_shell.cpp)
    target_link_libraries(ogplay_desktop_app PUBLIC ogplay_launcher_rpc PRIVATE ogplay_desktop_webview SDL3::SDL3)
    target_include_directories(ogplay_desktop_app PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_include_directories(ogplay_desktop_app SYSTEM PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ext-boost")
    if(WIN32)
        target_link_libraries(ogplay_desktop_app PRIVATE ws2_32)
    endif()
    ogplay_set_project_warnings(ogplay_desktop_app)
    if(OGPLAY_BUILD_GUI)
        add_dependencies(ogplay_desktop_app ogplay_check_webui)
    endif()
endif()

add_library(ogplay_cli_app STATIC src/frontend/cli/commands.cpp src/frontend/cli/library_commands.cpp)
target_link_libraries(ogplay_cli_app PUBLIC ogplay_core PRIVATE OGPlay::Version)
ogplay_set_project_warnings(ogplay_cli_app)

if(WIN32)
    add_executable(ogplay-cli src/frontend/cli/main.cpp src/hal/windows/cli_entry.cpp ${_ogplay_icon_resource})
else()
    add_executable(ogplay-cli src/frontend/cli/main.cpp)
endif()
target_link_libraries(ogplay-cli PRIVATE ogplay_cli_app ogplay_core)
target_compile_definitions(ogplay-cli PRIVATE OGPLAY_NATIVE_ENTRY_ADAPTER=$<BOOL:${WIN32}>)
ogplay_set_project_warnings(ogplay-cli)

if(OGPLAY_BUILD_GUI)
    set(_desktop_target ogplay)
    if(WIN32)
        add_executable(ogplay WIN32 src/frontend/desktop/main.cpp src/hal/windows/desktop_entry.cpp ${_ogplay_icon_resource})
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Choose the EGL provider before the desktop module pulls in the game runtime.
        add_executable(ogplay src/hal/linux/desktop_entry.cpp)
        target_link_libraries(ogplay PRIVATE PkgConfig::GTK3 ${CMAKE_DL_LIBS})
        set(_desktop_target ogplay_desktop)
        add_library(ogplay_desktop MODULE src/frontend/desktop/main.cpp)
        add_dependencies(ogplay ogplay_desktop)
        set_target_properties(ogplay_desktop PROPERTIES INSTALL_RPATH "$ORIGIN")
        install(TARGETS ogplay_desktop LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Runtime)
        ogplay_set_project_warnings(ogplay)
        set_target_properties(ogplay PROPERTIES INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
    else()
        # OGPlay.app: executable in Contents/MacOS, shared runtime in Contents/Frameworks.
        add_executable(ogplay MACOSX_BUNDLE src/frontend/desktop/main.cpp)
        target_sources(ogplay PRIVATE assets/icons/ogplay.icns)
        set_source_files_properties(assets/icons/ogplay.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
        set_target_properties(ogplay PROPERTIES
            OUTPUT_NAME OGPlay
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/cmake/macos/Info.plist.in"
            MACOSX_BUNDLE_BUNDLE_NAME OGPlay
            MACOSX_BUNDLE_ICON_FILE ogplay.icns
            MACOSX_BUNDLE_GUI_IDENTIFIER org.ogplay.OGPlay
            MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
            BUILD_WITH_INSTALL_RPATH ON
            INSTALL_RPATH "@executable_path/../Frameworks")
    endif()
    target_link_libraries(${_desktop_target} PRIVATE ogplay_desktop_app ogplay_core OGPlay::Version)
    target_include_directories(${_desktop_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(${_desktop_target} PRIVATE
        OGPLAY_NATIVE_ENTRY_ADAPTER=$<OR:$<BOOL:${WIN32}>,$<PLATFORM_ID:Linux>>)
    ogplay_set_project_warnings(${_desktop_target})
    set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT ogplay)
endif()
if(WIN32)
    target_link_libraries(ogplay-cli PRIVATE shell32)
    if(TARGET ogplay)
        target_link_libraries(ogplay PRIVATE shell32)
    endif()
elseif(APPLE)
    set_target_properties(ogplay_core PROPERTIES INSTALL_NAME_DIR "@rpath")
    target_link_options(ogplay_core PRIVATE
        "LINKER:-exported_symbol,__ZN6ogplay3app*"
        "LINKER:-exported_symbol,__ZNK6ogplay3app*"
        "LINKER:-exported_symbol,__ZT?N6ogplay3app*")
    # ogplay_core and its runtime dependencies always sit in one directory (build tree,
    # lib/ install or Contents/Frameworks), so it carries no absolute build paths.
    set_target_properties(ogplay_core PROPERTIES
        BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "@loader_path")
    set_target_properties(ogplay-cli PROPERTIES
        BUILD_RPATH "@loader_path" INSTALL_RPATH "@loader_path/../${CMAKE_INSTALL_LIBDIR}")
else()
    set(_ogplay_android_webview_exports "")
    if(ANDROID)
        set(_ogplay_android_webview_exports "Java_org_poping520_ogplay_game_HostWebContent_*; Java_org_poping520_ogplay_game_GameActivity_nativeSurface*;")
    endif()
    file(WRITE "${OGPLAY_GENERATED_DIR}/ogplay_core.exports"
        "{ global: extern \"C++\" { ogplay::app::*; }; _ZT?N6ogplay3app*; ${_ogplay_android_webview_exports} local: *; };\n")
    target_link_options(ogplay_core PRIVATE
        "LINKER:--version-script,${OGPLAY_GENERATED_DIR}/ogplay_core.exports")
    set_target_properties(ogplay_core ogplay-cli PROPERTIES
        BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
endif()

# Release drops unreachable code and non-exported symbols; dev/ci keep function names.
if(MSVC)
    set(_ogplay_slim_link_options /OPT:REF /OPT:ICF)
elseif(APPLE)
    set(_ogplay_slim_link_options LINKER:-dead_strip LINKER:-x)
else()
    set(_ogplay_slim_link_options LINKER:--gc-sections LINKER:-s)
endif()
foreach(_ogplay_slim_target IN ITEMS ogplay_core ogplay-cli ogplay ogplay_desktop SDL3-shared ogplay_7z)
    if(TARGET ${_ogplay_slim_target})
        foreach(_ogplay_slim_option IN LISTS _ogplay_slim_link_options)
            target_link_options(${_ogplay_slim_target} PRIVATE
                "$<$<CONFIG:Release>:${_ogplay_slim_option}>")
        endforeach()
    endif()
endforeach()

include(cmake/RuntimePackaging.cmake)
if(ANDROID)
    include(cmake/AndroidPackaging.cmake)
endif()

if(OGPLAY_BUILD_TESTS)
    include(cmake/Tests.cmake)
endif()

# Explicit host benchmark, excluded from normal production/test builds.
add_executable(ogplay_resources_benchmark EXCLUDE_FROM_ALL tools/resources_benchmark.cpp)
target_link_libraries(ogplay_resources_benchmark PRIVATE OGPlay::Resources OGPlay::Base OGPlay::Hal)
if(WIN32)
    target_compile_definitions(ogplay_resources_benchmark PRIVATE NOMINMAX)
    target_link_libraries(ogplay_resources_benchmark PRIVATE psapi)
endif()
