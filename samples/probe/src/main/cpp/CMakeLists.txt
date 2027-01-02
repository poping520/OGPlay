cmake_minimum_required(VERSION 3.10)
project(ogprobe LANGUAGES C CXX)
add_library(ogprobe SHARED probe.c bionic.c ndk.c network.c cpp.cpp)
target_compile_features(ogprobe PRIVATE c_std_11 cxx_std_11)
target_link_libraries(ogprobe PRIVATE android OpenSLES dl)
target_compile_options(ogprobe PRIVATE -Wall -Wextra -Werror -fvisibility=hidden)
# The NDK may link against API 21 stubs. ARMv7 API 19 has no GNU hash loader support.
target_link_options(ogprobe PRIVATE -Wl,--hash-style=sysv -Wl,--wrap=android_set_abort_message)

get_filename_component(PROBE_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party" ABSOLUTE)
foreach(input IN ITEMS lua/src/luaconf.h.orig bullet3/src/btBulletDynamicsCommon.h
        recastnavigation/Detour/Include/DetourNavMesh.h xhook/libxhook/jni/xhook.h)
    if(NOT EXISTS "${PROBE_DEPS}/${input}")
        message(FATAL_ERROR "Missing ${PROBE_DEPS}/${input}. From the repository root run: git submodule update --init -- samples/probe/third_party")
    endif()
endforeach()

# Only the strlen probe loads xHook. It calls the C API directly.
set(XHOOK_SRC "${PROBE_DEPS}/xhook/libxhook/jni")
add_library(xhook SHARED)
foreach(unit IN ITEMS xhook xh_core xh_elf xh_log xh_util xh_version)
    target_sources(xhook PRIVATE "${XHOOK_SRC}/${unit}.c")
endforeach()
target_include_directories(xhook PUBLIC "${XHOOK_SRC}")
target_compile_options(xhook PRIVATE -std=c11 -fvisibility=hidden)
target_link_libraries(xhook PRIVATE log)
target_link_options(xhook PRIVATE -Wl,--hash-style=sysv)

add_library(ogstrlen SHARED xhook_strlen.c)
target_compile_options(ogstrlen PRIVATE -Wall -Wextra -Werror -fvisibility=hidden -fno-builtin-strlen)
target_link_libraries(ogstrlen PRIVATE xhook)
target_link_options(ogstrlen PRIVATE -Wl,--hash-style=sysv)

# Probe 3D benchmark, kept out of the probe library so probes never see its GLES dependency.
# LuaDist ships the stock Lua 5.1.5 configuration as luaconf.h.orig.
set(LUA_SRC "${PROBE_DEPS}/lua/src")
configure_file("${LUA_SRC}/luaconf.h.orig" "${CMAKE_CURRENT_BINARY_DIR}/lua/luaconf.h" COPYONLY)
# Build only the VM and standard libraries, excluding LuaDist's alternate loader and CLI tools.
set(LUA_SOURCES)
foreach(unit IN ITEMS
        lapi lauxlib lbaselib lcode ldblib ldebug ldo ldump lfunc lgc linit liolib llex lmathlib
        lmem loadlib lobject lopcodes loslib lparser lstate lstring lstrlib ltable ltablib ltm lundump lvm lzio)
    list(APPEND LUA_SOURCES "${LUA_SRC}/${unit}.c")
endforeach()
# Lua keeps string bytes past the end of TString, which _FORTIFY_SOURCE misreads as an overflow.
set(LUA_OPTIONS "-w;-DLUA_USE_POSIX;-U_FORTIFY_SOURCE")
set_source_files_properties(${LUA_SOURCES} PROPERTIES COMPILE_OPTIONS "${LUA_OPTIONS}")
# API 19 Bionic declares localeconv but does not export it; the lexer gets the fixed C locale instead.
set_source_files_properties("${LUA_SRC}/llex.c"
    PROPERTIES COMPILE_OPTIONS "${LUA_OPTIONS};-Dlocaleconv=ogbench_localeconv")
# Bullet and Recast/Detour are the physics and navigation middleware of the scene.
file(GLOB_RECURSE BULLET_SOURCES
    "${PROBE_DEPS}/bullet3/src/LinearMath/*.cpp" "${PROBE_DEPS}/bullet3/src/BulletCollision/*.cpp"
    "${PROBE_DEPS}/bullet3/src/BulletDynamics/*.cpp" "${PROBE_DEPS}/bullet3/src/BulletSoftBody/*.cpp")
file(GLOB NAVIGATION_SOURCES
    "${PROBE_DEPS}/recastnavigation/Recast/Source/*.cpp" "${PROBE_DEPS}/recastnavigation/Detour/Source/*.cpp"
    "${PROBE_DEPS}/recastnavigation/DetourCrowd/Source/*.cpp")
set_source_files_properties(${NAVIGATION_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
# Engine code is A32 and game code Thumb-2, the mix prebuilt engines and game projects shipped.
set(ENGINE_SOURCES
    bench/assets.cpp bench/gfx.cpp bench/physics.cpp bench/renderer.cpp bench/sim_build.cpp bench/world.cpp)
set_source_files_properties(${BULLET_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-marm")
set_source_files_properties(${ENGINE_SOURCES} PROPERTIES COMPILE_OPTIONS "-marm")
add_library(ogbench SHARED
    bench/api19.cpp bench/audio.cpp bench/bench_jni.cpp bench/codegen.cpp bench/crowd.cpp bench/jobs.cpp
    bench/script.cpp bench/sim.cpp ${ENGINE_SOURCES} ${BULLET_SOURCES} ${NAVIGATION_SOURCES} ${LUA_SOURCES})
target_compile_features(ogbench PRIVATE cxx_std_17)
target_include_directories(ogbench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} "${LUA_SRC}" "${CMAKE_CURRENT_BINARY_DIR}/lua")
target_include_directories(ogbench SYSTEM PRIVATE "${PROBE_DEPS}/bullet3/src"
    "${PROBE_DEPS}/recastnavigation/Recast/Include" "${PROBE_DEPS}/recastnavigation/Detour/Include"
    "${PROBE_DEPS}/recastnavigation/DetourCrowd/Include")
target_link_libraries(ogbench PRIVATE GLESv2 OpenSLES android log m)
target_compile_options(ogbench PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Werror>
    -O2 -fvisibility=hidden -ffunction-sections -fdata-sections)
target_link_options(ogbench PRIVATE -Wl,--gc-sections -Wl,--hash-style=sysv -Wl,--wrap=android_set_abort_message)
