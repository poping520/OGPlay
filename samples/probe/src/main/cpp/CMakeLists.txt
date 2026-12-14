cmake_minimum_required(VERSION 3.10)
project(ogprobe LANGUAGES C CXX)
add_library(ogprobe SHARED probe.c bionic.c ndk.c cpp.cpp)
target_compile_features(ogprobe PRIVATE c_std_11 cxx_std_11)
target_link_libraries(ogprobe PRIVATE android OpenSLES dl)
target_compile_options(ogprobe PRIVATE -Wall -Wextra -Werror -fvisibility=hidden)
# The NDK may link against API 21 stubs. ARMv7 API 19 has no GNU hash loader support.
target_link_options(ogprobe PRIVATE -Wl,--hash-style=sysv -Wl,--wrap=android_set_abort_message)

# Benchmark scene, kept out of the probe library so probes never see its GLES dependency.
add_library(ogbench SHARED bench.c)
target_compile_features(ogbench PRIVATE c_std_11)
target_link_libraries(ogbench PRIVATE GLESv2 log m)
target_compile_options(ogbench PRIVATE -Wall -Wextra -Werror -fvisibility=hidden)
target_link_options(ogbench PRIVATE -Wl,--hash-style=sysv)
