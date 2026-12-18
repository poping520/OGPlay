if(NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR NOT CMAKE_OSX_SYSROOT MATCHES "iPhoneOS|iphoneos")
    message(FATAL_ERROR "OGPlay requires an arm64 iPhoneOS device SDK")
endif()
set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
set(OGPLAY_ENABLE_DYNARMIC ON)
include(cmake/ThirdParty.cmake)
set(angle "${PROJECT_SOURCE_DIR}/third_party/angle-prebuilt")
set(sdk "${angle}/ios-arm64/release")
file(READ "${sdk}/manifest.json" manifest)
ogplay_verify_manifest_files("${manifest}" "${sdk}" ANGLE)

add_library(OGPlayProbe STATIC src/frontend/ios/probe.mm)
target_include_directories(OGPlayProbe PRIVATE include "${angle}/include")
target_compile_options(OGPlayProbe PRIVATE -fobjc-arc)
target_link_libraries(OGPlayProbe PRIVATE SDL3::SDL3-static dynarmic
    "${sdk}/lib/libEGL.framework" "${sdk}/lib/libGLESv2.framework"
    "-framework UIKit" "-framework QuartzCore")

include(cmake/IosDual.cmake)
target_include_directories(dynarmic PRIVATE src/frontend/ios)
target_include_directories(OGPlayProbe PRIVATE "${CMAKE_BINARY_DIR}/generated")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/probe-libs.txt" CONTENT
"$<TARGET_FILE:OGPlayProbe>
$<TARGET_FILE:SDL3-static>
$<TARGET_FILE:dynarmic>
$<TARGET_FILE:mcl>
$<TARGET_FILE:fmt>
")
