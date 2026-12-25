function(ogplay_require_submodule relative_path display_name)
    if(NOT EXISTS "${PROJECT_SOURCE_DIR}/${relative_path}/CMakeLists.txt")
        message(FATAL_ERROR
            "${display_name} submodule is missing. "
            "Run: git submodule update --init --recursive")
    endif()
endfunction()

function(ogplay_verify_manifest_files manifest root label)
    string(JSON _file_count ERROR_VARIABLE _json_error
        LENGTH "${manifest}" files)
    if(_json_error OR _file_count LESS 1)
        message(FATAL_ERROR "${label} manifest has no valid file list")
    endif()
    math(EXPR _last_file "${_file_count} - 1")
    foreach(_index RANGE 0 ${_last_file})
        string(JSON _relative GET "${manifest}" files ${_index} path)
        string(JSON _expected_size GET "${manifest}" files ${_index} size)
        string(JSON _expected_hash GET "${manifest}" files ${_index} sha256)
        if(_relative MATCHES "^[A-Za-z]:" OR
           _relative MATCHES "^/" OR
           _relative MATCHES "(^|/)\\.\\.(/|$)")
            message(FATAL_ERROR "${label} manifest contains unsafe path: ${_relative}")
        endif()
        set(_file "${root}/${_relative}")
        if(NOT EXISTS "${_file}")
            message(FATAL_ERROR "${label} file is missing: ${_relative}")
        endif()
        file(SIZE "${_file}" _actual_size)
        file(SHA256 "${_file}" _actual_hash)
        if(NOT _actual_size EQUAL _expected_size OR
           NOT _actual_hash STREQUAL _expected_hash)
            message(FATAL_ERROR "${label} file failed integrity check: ${_relative}")
        endif()
    endforeach()
endfunction()

if(WIN32)
    set(_webview2_sdk "${PROJECT_SOURCE_DIR}/third_party/webview2-windows")
    set(_webview2_cpu "${CMAKE_SYSTEM_PROCESSOR}")
    if(CMAKE_VS_PLATFORM_NAME)
        set(_webview2_cpu "${CMAKE_VS_PLATFORM_NAME}")
    endif()
    string(TOLOWER "${_webview2_cpu}" _webview2_cpu)
    if(NOT _webview2_cpu MATCHES "^(x64|amd64|x86_64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "The bundled WebView2 SDK requires Windows x64")
    endif()
    file(READ "${_webview2_sdk}/manifest.json" _webview2_manifest)
    ogplay_verify_manifest_files("${_webview2_manifest}" "${_webview2_sdk}" "WebView2 SDK")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_webview2_sdk}/manifest.json"
        "${_webview2_sdk}/include/WebView2.h" "${_webview2_sdk}/include/WebView2EnvironmentOptions.h"
        "${_webview2_sdk}/lib/x64/WebView2LoaderStatic.lib"
        "${_webview2_sdk}/LICENSE.txt" "${_webview2_sdk}/NOTICE.txt")
    add_library(WebView2::Loader STATIC IMPORTED)
    set_target_properties(WebView2::Loader PROPERTIES
        IMPORTED_LOCATION "${_webview2_sdk}/lib/x64/WebView2LoaderStatic.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${_webview2_sdk}/include")
endif()

ogplay_require_submodule("third_party/SDL" "SDL3")
ogplay_require_submodule("third_party/dynarmic" "Dynarmic")
ogplay_require_submodule("third_party/yyjson" "yyjson")
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/ext-boost/boost/url/encode.hpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/ext-boost/libs/url/src/pct_string_view.cpp")
    message(FATAL_ERROR
        "ext-boost Boost.URL sources are missing. "
        "Run: git submodule update --init --recursive")
endif()

if(IOS)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
else()
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
endif()
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_UNINSTALL OFF CACHE BOOL "" FORCE)
# The Android app compiles SDL's Java sources itself.
set(SDL_ANDROID_JAR OFF CACHE BOOL "" FORCE)
add_subdirectory("${PROJECT_SOURCE_DIR}/third_party/SDL"
    "${CMAKE_BINARY_DIR}/_deps/sdl-build" EXCLUDE_FROM_ALL)

if(OGPLAY_ENABLE_DYNARMIC)
    if(NOT EXISTS
       "${PROJECT_SOURCE_DIR}/third_party/boost-pool/include/boost/pool/pool_alloc.hpp")
        message(FATAL_ERROR
            "Boost.Pool submodule is missing. "
            "Run: git submodule update --init --recursive")
    endif()
    set(Boost_INCLUDE_DIR
        "${PROJECT_SOURCE_DIR}/third_party/ext-boost"
        CACHE PATH "Bundled ext-boost include directory" FORCE)
    set(Boost_NO_SYSTEM_PATHS ON CACHE BOOL "Use bundled ext-boost only" FORCE)
    set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
    set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_USE_LLVM OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
    set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PROJECT_SOURCE_DIR}/third_party/dynarmic"
        "${CMAKE_BINARY_DIR}/_deps/dynarmic-build" EXCLUDE_FROM_ALL)
    if(ANDROID)
        # The pinned fmt's format.h uses malloc/free without <cstdlib>, which NDK r30's libc++
        # does not pull in transitively.
        target_compile_options(fmt PRIVATE -include cstdlib)
    endif()
    include("${CMAKE_CURRENT_LIST_DIR}/DynarmicPatches.cmake")
    target_include_directories(dynarmic SYSTEM PRIVATE
        "${PROJECT_SOURCE_DIR}/third_party/boost-pool/include")
elseif(IOS)
    # iOS 14 floating-point to_chars uses the same pinned fmt independently of the JIT.
    add_subdirectory(third_party/dynarmic/externals/fmt _deps/fmt-build EXCLUDE_FROM_ALL)
endif()

if(IOS AND OGPLAY_IOS_PROBE)
    return()
endif()

if(OGPLAY_ENABLE_ANGLE)
    if(NOT IS_ABSOLUTE "${OGPLAY_ANGLE_SDK_ROOT}")
        message(FATAL_ERROR "OGPLAY_ANGLE_SDK_ROOT must be an absolute path")
    endif()
    if(NOT OGPLAY_ANGLE_SDK_CONFIGURATION MATCHES "^(release|debug)$")
        message(FATAL_ERROR
            "OGPLAY_ANGLE_SDK_CONFIGURATION must be release or debug")
    endif()

    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _angle_processor)
    if(_angle_processor MATCHES "^(amd64|x86_64)$")
        set(_angle_cpu "x64")
    elseif(_angle_processor MATCHES "^(arm64|aarch64)$")
        set(_angle_cpu "arm64")
    else()
        message(FATAL_ERROR
            "ANGLE prebuilt SDK does not support CPU ${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(WIN32)
        set(_angle_platform "windows")
    elseif(IOS)
        set(_angle_platform "ios")
    elseif(APPLE)
        set(_angle_platform "macos")
    elseif(ANDROID)
        set(_angle_platform "android")
    elseif(UNIX)
        set(_angle_platform "linux")
    else()
        message(FATAL_ERROR "ANGLE prebuilt SDK does not support this platform")
    endif()

    set(_angle_sdk
        "${OGPLAY_ANGLE_SDK_ROOT}/${_angle_platform}-${_angle_cpu}/${OGPLAY_ANGLE_SDK_CONFIGURATION}")
    set(_angle_manifest_path "${_angle_sdk}/manifest.json")
    if(NOT EXISTS "${_angle_manifest_path}")
        message(FATAL_ERROR
            "ANGLE prebuilt SDK is missing at ${_angle_sdk}. "
            "Initialize third_party/angle-prebuilt or set OGPLAY_ANGLE_SDK_ROOT.")
    endif()
    file(READ "${_angle_manifest_path}" _angle_manifest)
    foreach(_angle_field schema_version angle_commit platform target_cpu configuration)
        string(JSON _angle_value ERROR_VARIABLE _angle_json_error
            GET "${_angle_manifest}" "${_angle_field}")
        if(_angle_json_error)
            message(FATAL_ERROR
                "ANGLE SDK manifest has no valid ${_angle_field}: ${_angle_json_error}")
        endif()
        set("_angle_manifest_${_angle_field}" "${_angle_value}")
    endforeach()
    if(NOT _angle_manifest_schema_version EQUAL 1 OR
       NOT _angle_manifest_platform STREQUAL _angle_platform OR
       NOT _angle_manifest_target_cpu STREQUAL _angle_cpu OR
       NOT _angle_manifest_configuration STREQUAL OGPLAY_ANGLE_SDK_CONFIGURATION)
        message(FATAL_ERROR
            "ANGLE SDK manifest does not match requested "
            "${_angle_platform}-${_angle_cpu}/${OGPLAY_ANGLE_SDK_CONFIGURATION}")
    endif()

    ogplay_verify_manifest_files("${_angle_manifest}" "${_angle_sdk}" "ANGLE SDK")

    set(_angle_include_dir "${_angle_sdk}/include")
    string(JSON _angle_shared_headers ERROR_VARIABLE _angle_shared_error
        GET "${_angle_manifest}" shared_headers)
    if(NOT _angle_shared_error)
        if(_angle_shared_headers MATCHES "^[A-Za-z]:" OR
           _angle_shared_headers MATCHES "^/" OR
           _angle_shared_headers MATCHES "(^|/)\\.\\.(/|$)")
            message(FATAL_ERROR
                "ANGLE SDK manifest contains unsafe shared_headers: ${_angle_shared_headers}")
        endif()
        set(_angle_include_dir "${OGPLAY_ANGLE_SDK_ROOT}/${_angle_shared_headers}")
        set(_angle_header_manifest_path "${_angle_include_dir}/manifest.json")
        if(NOT EXISTS "${_angle_header_manifest_path}")
            message(FATAL_ERROR "ANGLE shared header manifest is missing")
        endif()
        file(READ "${_angle_header_manifest_path}" _angle_header_manifest)
        foreach(_angle_header_field schema_version kind angle_commit)
            string(JSON _angle_header_value ERROR_VARIABLE _angle_json_error
                GET "${_angle_header_manifest}" "${_angle_header_field}")
            if(_angle_json_error)
                message(FATAL_ERROR
                    "ANGLE shared header manifest has no valid ${_angle_header_field}")
            endif()
            set("_angle_header_${_angle_header_field}" "${_angle_header_value}")
        endforeach()
        if(NOT _angle_header_schema_version EQUAL 1 OR
           NOT _angle_header_kind STREQUAL "headers" OR
           NOT _angle_header_angle_commit STREQUAL _angle_manifest_angle_commit)
            message(FATAL_ERROR
                "ANGLE shared headers do not match the platform SDK commit")
        endif()
        ogplay_verify_manifest_files(
            "${_angle_header_manifest}" "${_angle_include_dir}" "ANGLE headers")
    endif()

    if(NOT EXISTS "${_angle_include_dir}/EGL/egl.h")
        message(FATAL_ERROR "ANGLE SDK does not contain EGL headers")
    endif()

    set(_angle_has_swiftshader FALSE)
    set(_angle_has_swiftshader_declaration FALSE)
    string(JSON _angle_gn_arg_count ERROR_VARIABLE _angle_json_error
        LENGTH "${_angle_manifest}" gn_args)
    if(_angle_json_error OR _angle_gn_arg_count LESS 1)
        message(FATAL_ERROR "ANGLE SDK manifest has no valid GN arguments")
    endif()
    math(EXPR _angle_last_gn_arg "${_angle_gn_arg_count} - 1")
    foreach(_angle_index RANGE 0 ${_angle_last_gn_arg})
        string(JSON _angle_gn_arg GET "${_angle_manifest}" gn_args ${_angle_index})
        if(_angle_gn_arg STREQUAL "angle_enable_swiftshader=true")
            set(_angle_has_swiftshader TRUE)
            set(_angle_has_swiftshader_declaration TRUE)
        elseif(_angle_gn_arg STREQUAL "angle_enable_swiftshader=false")
            set(_angle_has_swiftshader FALSE)
            set(_angle_has_swiftshader_declaration TRUE)
        endif()
    endforeach()
    if(NOT _angle_has_swiftshader_declaration)
        message(FATAL_ERROR
            "ANGLE SDK manifest does not declare angle_enable_swiftshader")
    endif()
    if(WIN32)
        find_file(_angle_egl_library NAMES libEGL.dll.lib libEGL.lib
            PATHS "${_angle_sdk}/lib" NO_DEFAULT_PATH NO_CACHE)
        find_file(_angle_glesv2_library NAMES libGLESv2.dll.lib libGLESv2.lib
            PATHS "${_angle_sdk}/lib" NO_DEFAULT_PATH NO_CACHE)
        find_file(_angle_egl_runtime NAMES libEGL.dll EGL.dll
            PATHS "${_angle_sdk}/bin" NO_DEFAULT_PATH NO_CACHE)
        find_file(_angle_glesv2_runtime NAMES libGLESv2.dll GLESv2.dll
            PATHS "${_angle_sdk}/bin" NO_DEFAULT_PATH NO_CACHE)
    elseif(IOS)
        set(_angle_egl_library "${_angle_sdk}/lib/libEGL.framework/libEGL")
        set(_angle_glesv2_library "${_angle_sdk}/lib/libGLESv2.framework/libGLESv2")
    elseif(APPLE)
        # The prebuilt dylibs carry ./libEGL.dylib install names, which resolve against
        # the process working directory. Link relocatable copies named @rpath/... so the
        # CLI and the .app load them beside ogplay_core from any directory.
        set(OGPLAY_ANGLE_RUNTIME_DIR "${CMAKE_BINARY_DIR}/angle-runtime")
        file(MAKE_DIRECTORY "${OGPLAY_ANGLE_RUNTIME_DIR}")
        foreach(_angle_dylib IN ITEMS libEGL.dylib libGLESv2.dylib)
            set(_angle_dylib_source "${_angle_sdk}/lib/${_angle_dylib}")
            set(_angle_dylib_copy "${OGPLAY_ANGLE_RUNTIME_DIR}/${_angle_dylib}")
            if(NOT EXISTS "${_angle_dylib_source}")
                message(FATAL_ERROR "ANGLE SDK has no ${_angle_dylib}: ${_angle_sdk}")
            endif()
            if(NOT EXISTS "${_angle_dylib_copy}" OR
               "${_angle_dylib_source}" IS_NEWER_THAN "${_angle_dylib_copy}")
                file(COPY_FILE "${_angle_dylib_source}" "${_angle_dylib_copy}")
                execute_process(COMMAND install_name_tool -id "@rpath/${_angle_dylib}" "${_angle_dylib_copy}"
                    RESULT_VARIABLE _angle_rename_result ERROR_VARIABLE _angle_rename_error)
                # Rewriting the install name invalidates the linker signature.
                execute_process(COMMAND codesign --force --sign - "${_angle_dylib_copy}"
                    RESULT_VARIABLE _angle_sign_result ERROR_VARIABLE _angle_sign_error)
                if(NOT _angle_rename_result EQUAL 0 OR NOT _angle_sign_result EQUAL 0)
                    file(REMOVE "${_angle_dylib_copy}")
                    message(FATAL_ERROR "cannot relocate ${_angle_dylib}: ${_angle_rename_error}${_angle_sign_error}")
                endif()
            endif()
        endforeach()
        set(_angle_egl_library "${OGPLAY_ANGLE_RUNTIME_DIR}/libEGL.dylib")
        set(_angle_glesv2_library "${OGPLAY_ANGLE_RUNTIME_DIR}/libGLESv2.dylib")
    elseif(ANDROID)
        # The _angle suffix keeps these apart from the system libEGL/libGLESv2. The NDK
        # toolchain re-roots find_file into the sysroot, so the manifest-verified paths are used.
        set(_angle_egl_library "${_angle_sdk}/lib/libEGL_angle.so")
        set(_angle_glesv2_library "${_angle_sdk}/lib/libGLESv2_angle.so")
    else()
        find_file(_angle_egl_library NAMES libEGL.so libEGL.so.1
            PATHS "${_angle_sdk}/lib" NO_DEFAULT_PATH NO_CACHE)
        find_file(_angle_glesv2_library NAMES libGLESv2.so libGLESv2.so.2
            PATHS "${_angle_sdk}/lib" NO_DEFAULT_PATH NO_CACHE)
    endif()
    if(NOT _angle_egl_library OR NOT _angle_glesv2_library OR
       (WIN32 AND (NOT _angle_egl_runtime OR NOT _angle_glesv2_runtime)))
        message(FATAL_ERROR "ANGLE SDK has no usable EGL/GLESv2 artifacts: ${_angle_sdk}")
    endif()

    if(WIN32)
        add_library(ANGLE::EGL SHARED IMPORTED GLOBAL)
        set_target_properties(ANGLE::EGL PROPERTIES
            IMPORTED_IMPLIB "${_angle_egl_library}"
            IMPORTED_LOCATION "${_angle_egl_runtime}")
        add_library(ANGLE::GLESv2 SHARED IMPORTED GLOBAL)
        set_target_properties(ANGLE::GLESv2 PROPERTIES
            IMPORTED_IMPLIB "${_angle_glesv2_library}"
            IMPORTED_LOCATION "${_angle_glesv2_runtime}")
    elseif(APPLE AND NOT IOS)
        # SHARED with an @rpath soname lets CMake add the runtime path to consumers.
        add_library(ANGLE::EGL SHARED IMPORTED GLOBAL)
        set_target_properties(ANGLE::EGL PROPERTIES
            IMPORTED_LOCATION "${_angle_egl_library}" IMPORTED_SONAME "@rpath/libEGL.dylib")
        add_library(ANGLE::GLESv2 SHARED IMPORTED GLOBAL)
        set_target_properties(ANGLE::GLESv2 PROPERTIES
            IMPORTED_LOCATION "${_angle_glesv2_library}" IMPORTED_SONAME "@rpath/libGLESv2.dylib")
    else()
        add_library(ANGLE::EGL UNKNOWN IMPORTED GLOBAL)
        set_target_properties(ANGLE::EGL PROPERTIES
            IMPORTED_LOCATION "${_angle_egl_library}")
        add_library(ANGLE::GLESv2 UNKNOWN IMPORTED GLOBAL)
        set_target_properties(ANGLE::GLESv2 PROPERTIES
            IMPORTED_LOCATION "${_angle_glesv2_library}")
    endif()
    set_target_properties(ANGLE::EGL ANGLE::GLESv2 PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_angle_include_dir}")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/Skia.cmake")

# ogplay_ffmpeg: trimmed FFmpeg merged into one shared library, built by the
# separate OGPlay-ffmpeg repository and required at configure time (ADR-0136).
if(NOT IS_ABSOLUTE "${OGPLAY_FFMPEG_SDK_ROOT}")
    message(FATAL_ERROR "OGPLAY_FFMPEG_SDK_ROOT must be an absolute path")
endif()
set(_ffmpeg_processor "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_ffmpeg_processor "${CMAKE_OSX_ARCHITECTURES}")
elseif(WIN32 AND CMAKE_VS_PLATFORM_NAME)
    set(_ffmpeg_processor "${CMAKE_VS_PLATFORM_NAME}")
endif()
string(TOLOWER "${_ffmpeg_processor}" _ffmpeg_processor)
if(_ffmpeg_processor MATCHES "^(x64|amd64|x86_64)$")
    set(_ffmpeg_cpu "x64")
elseif(_ffmpeg_processor MATCHES "^(arm64|aarch64)$")
    set(_ffmpeg_cpu "arm64")
else()
    set(_ffmpeg_cpu "${_ffmpeg_processor}")
endif()
if(WIN32)
    set(_ffmpeg_os "windows")
elseif(IOS)
    set(_ffmpeg_os "ios")
elseif(APPLE)
    set(_ffmpeg_os "macos")
elseif(ANDROID)
    set(_ffmpeg_os "android")
else()
    set(_ffmpeg_os "linux")
endif()
set(_ffmpeg_platform "${_ffmpeg_os}-${_ffmpeg_cpu}")
set(_ffmpeg_sdk "${OGPLAY_FFMPEG_SDK_ROOT}/${_ffmpeg_platform}")

if(NOT EXISTS "${_ffmpeg_sdk}/manifest.json")
    message(FATAL_ERROR "Required ogplay_ffmpeg SDK for ${_ffmpeg_platform} is missing: "
        "${_ffmpeg_sdk}/manifest.json. "
        "Run: git submodule update --init third_party/ffmpeg-prebuilt")
endif()
file(READ "${_ffmpeg_sdk}/manifest.json" _ffmpeg_manifest)
foreach(_ffmpeg_field schema_version kind platform ffmpeg_commit library shared_headers)
    string(JSON _ffmpeg_value ERROR_VARIABLE _ffmpeg_json_error
        GET "${_ffmpeg_manifest}" "${_ffmpeg_field}")
    if(_ffmpeg_json_error)
        message(FATAL_ERROR
            "ogplay_ffmpeg manifest has no valid ${_ffmpeg_field}: ${_ffmpeg_json_error}")
    endif()
    set("_ffmpeg_manifest_${_ffmpeg_field}" "${_ffmpeg_value}")
endforeach()
if(NOT _ffmpeg_manifest_schema_version EQUAL 1 OR
   NOT _ffmpeg_manifest_kind STREQUAL "platform" OR
   NOT _ffmpeg_manifest_platform STREQUAL _ffmpeg_platform)
    message(FATAL_ERROR "ogplay_ffmpeg manifest does not match ${_ffmpeg_platform}")
endif()
foreach(_ffmpeg_relative IN ITEMS
        "${_ffmpeg_manifest_library}" "${_ffmpeg_manifest_shared_headers}")
    if(_ffmpeg_relative MATCHES "^[A-Za-z]:" OR _ffmpeg_relative MATCHES "^/" OR
       _ffmpeg_relative MATCHES "(^|/)\\.\\.(/|$)")
        message(FATAL_ERROR "ogplay_ffmpeg manifest contains unsafe path: ${_ffmpeg_relative}")
    endif()
endforeach()
ogplay_verify_manifest_files("${_ffmpeg_manifest}" "${_ffmpeg_sdk}" "ogplay_ffmpeg SDK")

set(_ffmpeg_include_dir "${OGPLAY_FFMPEG_SDK_ROOT}/${_ffmpeg_manifest_shared_headers}")
if(NOT EXISTS "${_ffmpeg_include_dir}/manifest.json")
    message(FATAL_ERROR "ogplay_ffmpeg shared header manifest is missing")
endif()
file(READ "${_ffmpeg_include_dir}/manifest.json" _ffmpeg_header_manifest)
string(JSON _ffmpeg_header_kind GET "${_ffmpeg_header_manifest}" kind)
string(JSON _ffmpeg_header_commit GET "${_ffmpeg_header_manifest}" ffmpeg_commit)
if(NOT _ffmpeg_header_kind STREQUAL "headers" OR
   NOT _ffmpeg_header_commit STREQUAL _ffmpeg_manifest_ffmpeg_commit)
    message(FATAL_ERROR "ogplay_ffmpeg headers do not match the platform package commit")
endif()
ogplay_verify_manifest_files(
    "${_ffmpeg_header_manifest}" "${_ffmpeg_include_dir}" "ogplay_ffmpeg headers")

set(OGPLAY_FFMPEG_RUNTIME "${_ffmpeg_sdk}/${_ffmpeg_manifest_library}")
add_library(FFmpeg::FFmpeg SHARED IMPORTED GLOBAL)
set_target_properties(FFmpeg::FFmpeg PROPERTIES
    IMPORTED_LOCATION "${OGPLAY_FFMPEG_RUNTIME}"
    INTERFACE_INCLUDE_DIRECTORIES "${_ffmpeg_include_dir}")
if(WIN32)
    string(JSON _ffmpeg_import_library GET "${_ffmpeg_manifest}" import_library)
    set_target_properties(FFmpeg::FFmpeg PROPERTIES
        IMPORTED_IMPLIB "${_ffmpeg_sdk}/${_ffmpeg_import_library}")
elseif(APPLE AND NOT IOS)
    get_filename_component(_ffmpeg_library_name "${OGPLAY_FFMPEG_RUNTIME}" NAME)
    set_target_properties(FFmpeg::FFmpeg PROPERTIES
        IMPORTED_SONAME "@rpath/${_ffmpeg_library_name}")
endif()
message(STATUS "ogplay_ffmpeg: ${_ffmpeg_platform} (FFmpeg ${_ffmpeg_manifest_ffmpeg_commit})")

# OpenSSL 3.5 LTS static SDK is required for every supported host.
set(OGPLAY_OPENSSL_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openssl-prebuilt"
    CACHE PATH "Root of the platform-partitioned OpenSSL static SDK")
if(WIN32)
    set(_openssl_os "windows")
elseif(IOS)
    set(_openssl_os "ios")
elseif(APPLE)
    set(_openssl_os "macos")
elseif(ANDROID)
    set(_openssl_os "android")
else()
    set(_openssl_os "linux")
endif()
set(_openssl_platform "${_openssl_os}-${_ffmpeg_cpu}")
set(_openssl_sdk "${OGPLAY_OPENSSL_SDK_ROOT}/${_openssl_platform}/release")
if(NOT EXISTS "${_openssl_sdk}/manifest.json")
    message(FATAL_ERROR "Required OpenSSL SDK missing for ${_openssl_platform}: ${_openssl_sdk}/manifest.json")
endif()
file(READ "${_openssl_sdk}/manifest.json" _openssl_manifest)
string(JSON _openssl_version GET "${_openssl_manifest}" openssl_version)
string(JSON _openssl_headers GET "${_openssl_manifest}" shared_headers)
string(JSON _openssl_link_count LENGTH "${_openssl_manifest}" link_order)
set(_openssl_libraries)
math(EXPR _openssl_last "${_openssl_link_count} - 1")
foreach(_openssl_index RANGE ${_openssl_last})
    string(JSON _openssl_library GET "${_openssl_manifest}" link_order ${_openssl_index})
    list(APPEND _openssl_libraries "${_openssl_sdk}/${_openssl_library}")
endforeach()
set(_openssl_system)
string(JSON _openssl_system_count LENGTH "${_openssl_manifest}" system_libraries)
if(_openssl_system_count GREATER 0)
    math(EXPR _openssl_last "${_openssl_system_count} - 1")
    foreach(_openssl_index RANGE ${_openssl_last})
        string(JSON _openssl_library GET "${_openssl_manifest}" system_libraries ${_openssl_index})
        list(APPEND _openssl_system "${_openssl_library}")
    endforeach()
endif()
set(_openssl_link_options)
string(JSON _openssl_option_count LENGTH "${_openssl_manifest}" consumer_link_options)
if(_openssl_option_count GREATER 0)
    math(EXPR _openssl_last "${_openssl_option_count} - 1")
    foreach(_openssl_index RANGE ${_openssl_last})
        string(JSON _openssl_option GET "${_openssl_manifest}" consumer_link_options ${_openssl_index})
        list(APPEND _openssl_link_options "${_openssl_option}")
    endforeach()
endif()
add_library(OpenSSL::Host INTERFACE IMPORTED GLOBAL)
set_target_properties(OpenSSL::Host PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${OGPLAY_OPENSSL_SDK_ROOT}/${_openssl_headers}"
    INTERFACE_LINK_LIBRARIES "${_openssl_libraries};${_openssl_system}"
    INTERFACE_LINK_OPTIONS "${_openssl_link_options}")
message(STATUS "OpenSSL host TLS: ${_openssl_platform} (OpenSSL ${_openssl_version})")

# API19 host ICU uses the ROM's ICU version and external common data (ADR-0175).
set(OGPLAY_ICU_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/icu-prebuilt"
    CACHE PATH "Root of the version- and platform-partitioned ICU static SDK")
set(_icu_root "${OGPLAY_ICU_SDK_ROOT}/icu51")
set(_icu_platform "${_ffmpeg_os}-${_ffmpeg_cpu}")
set(_icu_sdk "${_icu_root}/${_icu_platform}/release")
if(NOT EXISTS "${_icu_sdk}/manifest.json")
    message(FATAL_ERROR
        "Required ICU51 SDK missing for ${_icu_platform}: ${_icu_sdk}/manifest.json. "
        "Run: git submodule update --init third_party/icu-prebuilt")
endif()
file(READ "${_icu_sdk}/manifest.json" _icu_manifest)
string(JSON _icu_schema GET "${_icu_manifest}" schema_version)
string(JSON _icu_target GET "${_icu_manifest}" target)
string(JSON _icu_version GET "${_icu_manifest}" icu_version)
string(JSON _icu_configuration GET "${_icu_manifest}" configuration)
if(NOT _icu_schema EQUAL 1 OR NOT _icu_target STREQUAL _icu_platform OR
   NOT _icu_version STREQUAL "51.1.0.1" OR NOT _icu_configuration STREQUAL "release")
    message(FATAL_ERROR "ICU51 manifest does not match ${_icu_platform}/release (ICU 51.1.0.1)")
endif()
ogplay_verify_manifest_files("${_icu_manifest}" "${_icu_sdk}" "ICU51 SDK")

string(JSON _icu_headers GET "${_icu_manifest}" shared_headers)
if(_icu_headers MATCHES "^[A-Za-z]:" OR _icu_headers MATCHES "^/" OR
   _icu_headers MATCHES "(^|/)\\.\\.(/|$)")
    message(FATAL_ERROR "ICU51 manifest contains unsafe header path: ${_icu_headers}")
endif()
set(_icu_include_dir "${_icu_root}/${_icu_headers}")
if(NOT EXISTS "${_icu_include_dir}/manifest.json")
    message(FATAL_ERROR "ICU51 shared header manifest is missing")
endif()
string(JSON _icu_header_hash GET "${_icu_manifest}" shared_manifest_sha256 "${_icu_headers}")
file(SHA256 "${_icu_include_dir}/manifest.json" _icu_actual_header_hash)
if(NOT _icu_actual_header_hash STREQUAL _icu_header_hash)
    message(FATAL_ERROR "ICU51 shared header manifest failed integrity check")
endif()
file(READ "${_icu_include_dir}/manifest.json" _icu_header_manifest)
string(JSON _icu_header_kind GET "${_icu_header_manifest}" kind)
string(JSON _icu_header_version GET "${_icu_header_manifest}" icu_version)
string(JSON _icu_header_commit GET "${_icu_header_manifest}" source_commit)
string(JSON _icu_commit GET "${_icu_manifest}" source commit)
if(NOT _icu_header_kind STREQUAL "headers" OR
   NOT _icu_header_version STREQUAL _icu_version OR
   NOT _icu_header_commit STREQUAL _icu_commit)
    message(FATAL_ERROR "ICU51 headers do not match the platform package")
endif()
ogplay_verify_manifest_files("${_icu_header_manifest}" "${_icu_include_dir}" "ICU51 headers")

foreach(_icu_field IN ITEMS link_order consumer_defines consumer_link_options system_libraries)
    set(_icu_${_icu_field})
    string(JSON _icu_count LENGTH "${_icu_manifest}" "${_icu_field}")
    if(_icu_count GREATER 0)
        math(EXPR _icu_last "${_icu_count} - 1")
        foreach(_icu_index RANGE ${_icu_last})
            string(JSON _icu_value GET "${_icu_manifest}" "${_icu_field}" ${_icu_index})
            list(APPEND _icu_${_icu_field} "${_icu_value}")
        endforeach()
    endif()
endforeach()
if(ANDROID)
    # The SDK's standalone smoke executable uses a static STL; its README
    # also permits a shared STL. OGPlay's C++ API crosses shared libraries,
    # so keep the NDK toolchain's required c++_shared selection.
    list(REMOVE_ITEM _icu_consumer_link_options "-static-libstdc++")
endif()
if(NOT _icu_link_order)
    message(FATAL_ERROR "ICU51 manifest has no link order")
endif()
set(_icu_libraries)
foreach(_icu_library IN LISTS _icu_link_order)
    if(_icu_library MATCHES "^[A-Za-z]:" OR _icu_library MATCHES "^/" OR
       _icu_library MATCHES "(^|/)\\.\\.(/|$)")
        message(FATAL_ERROR "ICU51 manifest contains unsafe library path: ${_icu_library}")
    endif()
    if(NOT EXISTS "${_icu_sdk}/${_icu_library}")
        message(FATAL_ERROR "ICU51 library is missing: ${_icu_library}")
    endif()
    list(APPEND _icu_libraries "${_icu_sdk}/${_icu_library}")
endforeach()
add_library(ICU51::Host INTERFACE IMPORTED GLOBAL)
set_target_properties(ICU51::Host PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_icu_include_dir}"
    INTERFACE_COMPILE_DEFINITIONS "${_icu_consumer_defines}"
    INTERFACE_LINK_LIBRARIES "${_icu_libraries};${_icu_system_libraries}"
    INTERFACE_LINK_OPTIONS "${_icu_consumer_link_options}")
message(STATUS "ICU51 host native: ${_icu_platform} (ICU ${_icu_version})")
