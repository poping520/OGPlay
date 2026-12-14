cmake_minimum_required(VERSION 3.10)
project(ogprobe LANGUAGES C CXX)
add_library(ogprobe SHARED probe.c bionic.c ndk.c cpp.cpp)
target_compile_features(ogprobe PRIVATE c_std_11 cxx_std_11)
target_link_libraries(ogprobe PRIVATE android OpenSLES dl)
target_compile_options(ogprobe PRIVATE -Wall -Wextra -Werror -fvisibility=hidden)
# The NDK may link against API 21 stubs. ARMv7 API 19 has no GNU hash loader support.
target_link_options(ogprobe PRIVATE -Wl,--hash-style=sysv -Wl,--wrap=android_set_abort_message)

# Probe 3D benchmark, kept out of the probe library so probes never see its GLES dependency.
# LuaDist ships the stock Lua 5.1.5 configuration as luaconf.h.orig.
get_filename_component(LUA_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/lua/src" ABSOLUTE)
if(NOT EXISTS "${LUA_SRC}/luaconf.h.orig")
    message(FATAL_ERROR "Missing Probe Lua 5.1.5. From the repository root run: git submodule update --init -- samples/probe/third_party/lua")
endif()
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
add_library(ogbench SHARED
    bench/api19.cpp bench/assets.cpp bench/audio.cpp bench/bench_jni.cpp bench/gfx.cpp bench/jobs.cpp bench/renderer.cpp
    bench/script.cpp bench/sim.cpp bench/sim_build.cpp bench/world.cpp ${LUA_SOURCES})
target_compile_features(ogbench PRIVATE cxx_std_17)
target_include_directories(ogbench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} "${LUA_SRC}" "${CMAKE_CURRENT_BINARY_DIR}/lua")
target_link_libraries(ogbench PRIVATE GLESv2 OpenSLES android log m)
target_compile_options(ogbench PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Werror> -fvisibility=hidden)
target_link_options(ogbench PRIVATE -Wl,--hash-style=sysv -Wl,--wrap=android_set_abort_message)
