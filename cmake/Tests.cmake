# Included from the project root; source/binary paths use that directory scope.
include(CTest)
set(_ogplay_gui_test_path "")
if(TARGET ogplay)
    set(_ogplay_gui_test_path "$<TARGET_FILE:ogplay>")
endif()
add_test(NAME frontend.app_entrypoints
    COMMAND ${CMAKE_COMMAND}
        -DOGPLAY_CLI=$<TARGET_FILE:ogplay-cli>
        -DOGPLAY_CORE=$<TARGET_FILE:ogplay_core>
        -DOGPLAY_GUI=${_ogplay_gui_test_path}
        -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckAppEntrypoints.cmake)
set_tests_properties(frontend.app_entrypoints PROPERTIES LABELS "integration;frontend" TIMEOUT 30)
# doctest 2.4.11 still declares a pre-3.5 policy baseline. CMake 4 removed the
# implicit compatibility mode, so keep the exception local to test dependencies.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

set(doctest_SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/doctest")
if(NOT EXISTS "${doctest_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "doctest submodule is missing. Run: git submodule update --init --recursive")
endif()

set(DOCTEST_WITH_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${doctest_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/doctest-build"
    EXCLUDE_FROM_ALL)
set(OGPLAY_DOCTEST_CMAKE_MODULE "${doctest_SOURCE_DIR}/scripts/cmake/doctest.cmake")

# Test fixtures intentionally use partial aggregate initialization for
# request structs; production targets keep the warning enabled.
function(ogplay_add_test_executable target)
    add_executable(${target} tests/test_main.cpp ${ARGN})
    target_link_libraries(${target} PRIVATE doctest::doctest)
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src")
    ogplay_set_project_warnings(${target})
    if(MSVC)
        target_compile_options(${target} PRIVATE /wd5285)
    else()
        target_compile_options(${target} PRIVATE -Wno-missing-field-initializers)
    endif()
endfunction()

set(OGPLAY_TEST_SOURCES
    tests/frontend/apk_fixture.cpp
    tests/runtime/resources_table_tests.cpp
    tests/runtime/resources_theme_tests.cpp
    tests/runtime/resources_xml_tests.cpp
    tests/runtime/resources_assets_tests.cpp
    tests/runtime/resources_test_support.cpp
    tests/base/capability_ledger_tests.cpp
    tests/base/encoding_tests.cpp
    tests/base/json_tests.cpp
    tests/base/logger_tests.cpp
    tests/agent/control_service_tests.cpp
    tests/agent/dashboard_sources_tests.cpp
    tests/agent/dashboard_tests.cpp
    tests/agent/mcp_protocol_tests.cpp
    tests/frontend/mcp_input_dispatch_tests.cpp
    tests/frontend/frame_orientation_tests.cpp
    tests/frontend/run_apk_progress_tests.cpp
    tests/frontend/data_directory_tests.cpp
    tests/frontend/user_data_dir_tests.cpp
    tests/golden/golden_frame_tests.cpp
    tests/gles/angle_backend_tests.cpp
    tests/gles/angle_frame_tests.cpp
    tests/runtime/java_payload_provider_tests.cpp
    tests/runtime/surface_stream_tests.cpp
    tests/gles/egl_lifecycle_tests.cpp
    tests/gles/atc_tests.cpp
    tests/gles/dxt_tests.cpp
    tests/gles/etc1_tests.cpp
    tests/gles/gles_call_preparation_tests.cpp
    tests/gles/gles_dispatch_tests.cpp
    tests/gles/gles_transfer_state_tests.cpp
    tests/gles/guest_transfer_tests.cpp
    tests/gles/paletted_tests.cpp
    tests/gles/supersample_tests.cpp
    tests/hal/clock_tests.cpp
    tests/hal/from_chars_tests.cpp
    tests/hal/audio_output_tests.cpp
    tests/hal/host_environment_tests.cpp
    tests/hal/host_network_tests.cpp
    tests/hal/service_contract_tests.cpp
    tests/hal/thread_tests.cpp
    tests/hal/window_input_tests.cpp
    tests/hal/virtual_memory_tests.cpp
    tests/input/mouse_touch_mapper_tests.cpp
    tests/input/touch_mapper_tests.cpp
    tests/input/control_mapper_tests.cpp
    tests/session/control_config_tests.cpp
    tests/agent/control_editor_tests.cpp
    tests/frontend/control_requests_tests.cpp
    tests/frontend/key_hints_tests.cpp
    tests/memory/address_tests.cpp
    tests/memory/address_space_tests.cpp
    tests/memory/bus_tests.cpp
    tests/memory/snapshot_tests.cpp
    tests/runtime/syscall_tests.cpp
    tests/runtime/syscall_memory_tests.cpp
    tests/runtime/syscall_file_mapping_tests.cpp
    tests/runtime/syscall_thread_tests.cpp
    tests/runtime/syscall_file_io_tests.cpp
    tests/runtime/syscall_file_metadata_tests.cpp
    tests/runtime/syscall_file_fixture.cpp
    tests/runtime/syscall_file_fixture.h
    tests/runtime/syscall_statfs_tests.cpp
    tests/runtime/stall_diagnostics_tests.cpp
    tests/runtime/syscall_bridge_tests.cpp
    tests/runtime/syscall_process_tests.cpp
    tests/runtime/syscall_poll_tests.cpp
    tests/runtime/syscall_signal_tests.cpp
    tests/runtime/bionic_module_set_tests.cpp
    tests/runtime/bionic_profile_tests.cpp
    tests/runtime/bionic_selfcheck_tests.cpp
    tests/runtime/bionic_tls_tests.cpp
    tests/runtime/framework_asset_tests.cpp
    tests/runtime/framework_lifecycle_tests.cpp
    tests/runtime/framework_locale_tests.cpp
    tests/runtime/framework_package_tests.cpp
    tests/runtime/framework_preferences_tests.cpp
    tests/runtime/guest_lifecycle_tests.cpp
    tests/runtime/headless_bionic_runner_tests.cpp
    tests/runtime/headless_jni_contract.cpp
    tests/runtime/jni_string_fixture.cpp
    tests/runtime/headless_jni_contract_tests.cpp
    tests/runtime/jni_tests.cpp
    tests/runtime/jni_exception_tests.cpp
    tests/runtime/jni_field_store_tests.cpp
    tests/runtime/jni_environment_tests.cpp
    tests/runtime/jni_guest_abi_tests.cpp
    tests/runtime/jni_guest_bindings_tests.cpp
    tests/runtime/jni_guest_instance_calls_tests.cpp
    tests/runtime/jni_guest_library_lifecycle_tests.cpp
    tests/runtime/jni_java_vm_tests.cpp
    tests/runtime/jni_array_tests.cpp
    tests/runtime/jni_class_registry_tests.cpp
    tests/runtime/jni_invocation_tests.cpp
    tests/runtime/jni_native_registry_tests.cpp
    tests/runtime/jni_native_export_tests.cpp
    tests/runtime/jni_object_tests.cpp
    tests/runtime/jni_object_array_tests.cpp
    tests/runtime/jni_signature_tests.cpp
    tests/runtime/jni_utf_tests.cpp
    tests/runtime/guest_thread_lifecycle_tests.cpp
    tests/runtime/guest_clone_thread_runtime_tests.cpp
    tests/runtime/guest_thread_runner_tests.cpp
    tests/runtime/api19_guest_process_tests.cpp
    tests/runtime/android_guest_call_session_tests.cpp
    tests/runtime/android_thread_identity_tests.cpp
    tests/runtime/guest_cpu_environment_tests.cpp
    tests/runtime/guest_looper_tests.cpp
    tests/runtime/android_guest_framework_platform_tests.cpp
    tests/runtime/android_guest_java_media_tests.cpp
    tests/runtime/boundary/integration/android_boundary_zlib_tests.cpp
    tests/runtime/boundary/integration/android_boundary_hle_tests.cpp
    tests/runtime/boundary/integration/android_boundary_liblog_tests.cpp
    tests/runtime/boundary/integration/android_egl_lifecycle_tests.cpp
    tests/runtime/boundary/integration/android_boundary_libc_libdl_tests.cpp
    tests/runtime/boundary/integration/android_boundary_opensles_tests.cpp
    tests/runtime/boundary/integration/android_gles2_shaders_tests.cpp
    tests/runtime/boundary/integration/android_gles1_exports_tests.cpp
    tests/runtime/boundary/integration/android_gles_shared_resources_tests.cpp
    tests/runtime/boundary/integration/android_gles1_state_tests.cpp
    tests/runtime/boundary/integration/android_gles1_rendering_tests.cpp
    tests/runtime/boundary/integration/android_boundary_looper_tests.cpp
    tests/runtime/boundary/integration/android_boundary_sensor_tests.cpp
    tests/runtime/boundary/integration/android_motion_transform_tests.cpp
    tests/runtime/boundary/integration/android_egl_sharing_tests.cpp
    tests/runtime/boundary/integration/android_frame_presentation_tests.cpp
    tests/runtime/boundary/integration/android_native_activity_io_tests.cpp
    tests/runtime/boundary/integration/android_gles_texture_formats_tests.cpp
    tests/runtime/boundary/integration/android_boundary_fixture.cpp
    tests/runtime/boundary/modules/gles1_fixed_tests.cpp
    tests/runtime/android_link_preflight_tests.cpp
    tests/runtime/native_activity_runner_tests.cpp
    tests/runtime/application_startup_tests.cpp
    tests/runtime/native_library_loader_tests.cpp
    tests/runtime/jni_bridge_framework_tests.cpp
    tests/runtime/jni_bridge_objects_tests.cpp
    tests/runtime/jni_bridge_threads_tests.cpp
    tests/runtime/property_animation_tests.cpp
    tests/runtime/choreographer_frame_source_tests.cpp
    tests/runtime/jni_android_platform_tests.cpp
    tests/runtime/guest_native_values_tests.cpp
    tests/runtime/java_zip_native_tests.cpp
    tests/runtime/icu_native_tests.cpp
    tests/runtime/icu_break_iterator_tests.cpp
    tests/runtime/guest_crypto_bks_tests.cpp
    tests/runtime/guest_crypto_certificates_tests.cpp
    tests/runtime/guest_crypto_ec_tests.cpp
    tests/runtime/guest_crypto_rsa_tests.cpp
    tests/runtime/application_exit_tests.cpp
    tests/runtime/native_activity_process_tests.cpp
    tests/runtime/native_dlopen_tests.cpp
    tests/runtime/native_library_fixture.cpp
    tests/runtime/rom_window_integration_tests.cpp
    tests/runtime/tls_trust_tests.cpp
    tests/runtime/guest_network_tests.cpp
    tests/runtime/android_downloads_tests.cpp
    tests/runtime/host_network_fixture.cpp
    tests/runtime/webview_proxy_tests.cpp
    tests/runtime/preferences_xml_tests.cpp
    tests/runtime/sandbox_store_tests.cpp
    tests/runtime/vfs_descriptor_table_tests.cpp
    tests/runtime/virtual_process_tests.cpp
    tests/runtime/vfs_sandbox_tests.cpp
    tests/runtime/vfs_inotify_tests.cpp
    tests/runtime/syscall_inotify_tests.cpp
    tests/runtime/syscall_eventfd_tests.cpp
    tests/runtime/storage/obb_mount_tests.cpp
    tests/runtime/vfs_tests.cpp
    tests/frontend/run_apk_vfs_tests.cpp
    tests/loader/apk_tests.cpp
    tests/loader/apk_manifest_tests.cpp
    tests/loader/apk_signatures_tests.cpp
    tests/loader/binary_xml_tests.cpp
    tests/loader/apk_native_tests.cpp
    tests/loader/elf_tests.cpp
    tests/loader/dex_tests.cpp
    tests/loader/dex_analysis_tests.cpp
    tests/loader/dex_class_data_tests.cpp
    tests/loader/dynamic_linker_tests.cpp
    tests/loader/lifecycle_tests.cpp
    tests/loader/link_namespace_tests.cpp
    tests/loader/module_loader_tests.cpp
    tests/loader/relocation_tests.cpp
    tests/loader/symbol_version_tests.cpp
    tests/loader/tls_tests.cpp
    tests/cpu/state_tests.cpp
    tests/cpu/execution_budget_tests.cpp
    tests/cpu/futex_tests.cpp
    tests/cpu/interpreter_tests.cpp
    tests/cpu/m1_guest_sample_tests.cpp
    tests/cpu/thread_group_tests.cpp
    tests/gles/pvrtc_tests.cpp
    tests/audio/ogg_vorbis_tests.cpp
    tests/audio/mp3_tests.cpp
    tests/audio/wav_tests.cpp
    tests/audio/encoded_audio_tests.cpp
    tests/audio/encoded_music_tests.cpp
    tests/audio/java_sound_pool_mixer_tests.cpp
    tests/audio/open_sles_pcm_mixer_tests.cpp
    tests/audio/tone_generator_tests.cpp
    tests/session/audio_output_pump_tests.cpp
    tests/video/video_player_tests.cpp
    tests/video/ffmpeg_video_player_tests.cpp
    tests/session/android_input_mapping_tests.cpp
    tests/session/lifecycle_tests.cpp
    tests/session/profile_apk_tests.cpp
    tests/session/profile_entry_scope_tests.cpp
    tests/session/session_tests.cpp
    tests/session/device_preset_tests.cpp
    tests/session/title_profile_tests.cpp
    tests/dexvm/class_loader_tests.cpp
    tests/dexvm/class_name_codec_tests.cpp
    tests/dexvm/reflection_tests.cpp
    tests/dexvm/dexasm_readback_tests.cpp
    tests/dexvm/file_vfs_tests.cpp
    tests/dexvm/file_streams_tests.cpp
    tests/dexvm/file_application_storage_tests.cpp
    tests/dexvm/file_assets_resources_tests.cpp
    tests/dexvm/file_media_descriptors_tests.cpp
    tests/dexvm/file_serialization_tests.cpp
    tests/dexvm/file_vfs_fixture.cpp
    tests/dexvm/fast_code_tests.cpp
    tests/dexvm/egl_facade_tests.cpp
    tests/dexvm/audio_track_tests.cpp
    tests/dexvm/android_capture_tests.cpp
    tests/dexvm/scheduler_tests.cpp
    tests/dexvm/android_context_services_tests.cpp
    tests/dexvm/android_intent_uri_tests.cpp
    tests/dexvm/android_parcel_bundle_tests.cpp
    tests/dexvm/android_resources_bitmap_tests.cpp
    tests/dexvm/graphics_camera_tests.cpp
    tests/dexvm/graphics_nine_patch_tests.cpp
    tests/dexvm/graphics_effects_tests.cpp
    tests/dexvm/graphics_geometry_tests.cpp
    tests/dexvm/graphics_canvas_tests.cpp
    tests/dexvm/graphics_text_tests.cpp
    tests/dexvm/graphics_bitmap_tests.cpp
    tests/dexvm/android_view_state_tests.cpp
    tests/dexvm/container_traversal_fixture.cpp
    tests/dexvm/xml_block_tests.cpp
    tests/dexvm/progressbar_tests.cpp
    tests/dexvm/theme_resources_tests.cpp
    tests/dexvm/scrollview_constructor_tests.cpp
    tests/dexvm/paint_measure_tests.cpp
    tests/dexvm/android_pending_notifications_tests.cpp
    tests/dexvm/android_value_tests.cpp
    tests/dexvm/android_logging_tests.cpp
    tests/dexvm/android_component_services_tests.cpp
    tests/dexvm/android_play_licensing_tests.cpp
    tests/dexvm/android_play_services_tests.cpp
    tests/dexvm/android_package_metadata_tests.cpp
    tests/dexvm/android_text_drawable_tests.cpp
    tests/dexvm/android_preferences_tests.cpp
    tests/dexvm/android_webview_tests.cpp
    tests/dexvm/android_webview_host_tests.cpp
    tests/dexvm/android_webview_interaction_tests.cpp
    tests/dexvm/android_webview_network_tests.cpp
    tests/dexvm/android_input_values_tests.cpp
    tests/dexvm/rom_window_system_tests.cpp
    tests/dexvm/rom_window_services_tests.cpp
    tests/dexvm/rom_activity_service_tests.cpp
    tests/dexvm/android_wifi_locks_tests.cpp
    tests/dexvm/android_value_fixture.cpp
    tests/dexvm/gap_survey_tests.cpp
    tests/dexvm/gc_tests.cpp
    tests/dexvm/dex_code_tests.cpp
    tests/dexvm/intrinsic_contract_tests.cpp
    tests/dexvm/core_catalog_tests.cpp
    tests/dexvm/throwable_contract_tests.cpp
    tests/dexvm/interpreter_tests.cpp
    tests/dexvm/interpreter_backend_tests.cpp
    tests/dexvm/interpreter_diagnostics_tests.cpp
    tests/dexvm/interpreter_fixture.cpp
    tests/dexvm/nio_runtime_tests.cpp
    tests/dexvm/unsafe_tests.cpp
    tests/dexvm/bootdex_concurrency_tests.cpp
    tests/dexvm/bootdex_library_tests.cpp
    tests/dexvm/bootdex_datetime_tests.cpp
    tests/dexvm/bootdex_security_tests.cpp
    tests/dexvm/bootdex_math_tests.cpp
    tests/dexvm/bootdex_collections_io_tests.cpp
    tests/dexvm/bootdex_shutdown_tests.cpp
    tests/dexvm/bootdex_library_fixture.cpp
    tests/dexvm/boot_dex.cpp
    tests/dexvm/observable_tests.cpp
    tests/dexvm/network_sqlite_tests.cpp
    tests/dexvm/string_rom_tests.cpp
    tests/dexvm/intrinsics_p1_tests.cpp
    tests/dexvm/thread_intrinsic_tests.cpp
    tests/dexvm/vm_monitor_tests.cpp
    tests/dexvm/vm_thread_tests.cpp
)
if(OGPLAY_USE_FASTARM)
    list(APPEND OGPLAY_TEST_SOURCES tests/cpu/fastarm_tests.cpp)
    if(OGPLAY_FASTARM_JIT)
        set_source_files_properties(tests/cpu/fastarm_tests.cpp PROPERTIES COMPILE_DEFINITIONS OGPLAY_FASTARM_JIT=1)
    endif()
endif()
if(OGPLAY_ENABLE_DYNARMIC)
    list(APPEND OGPLAY_TEST_SOURCES
        tests/cpu/dynarmic_tests.cpp
        tests/runtime/arm_kernel_helpers_tests.cpp
    )
endif()
if(APPLE)
    list(APPEND OGPLAY_TEST_SOURCES tests/hal/macos_close_dialog_tests.mm tests/hal/macos_game_window_tests.mm
        tests/hal/macos_web_content_tests.mm)
    set_source_files_properties(tests/hal/macos_close_dialog_tests.mm tests/hal/macos_game_window_tests.mm
        tests/hal/macos_web_content_tests.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()
ogplay_add_test_executable(ogplay_desktop_integration_tests
    tests/frontend/mcp_http_server_tests.cpp tests/frontend/gui_dashboard_window_tests.cpp)
if(WIN32)
    target_sources(ogplay_desktop_integration_tests PRIVATE ${_ogplay_icon_resource})
endif()
target_link_libraries(ogplay_desktop_integration_tests PRIVATE OGPlay::Frontend ogplay_desktop_app ogplay_desktop_webview)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND OGPLAY_BUILD_GUI)
    target_sources(ogplay_desktop_integration_tests PRIVATE tests/frontend/gui_linux_tray_tests.cpp)
    target_link_libraries(ogplay_desktop_integration_tests PRIVATE PkgConfig::GTK3)
    add_test(NAME frontend.gui_linux_tray
        COMMAND dbus-run-session --config-file=${CMAKE_CURRENT_SOURCE_DIR}/tests/frontend/tray-session.conf
            -- $<TARGET_FILE:ogplay_desktop_integration_tests> "--test-case=Linux tray*" --no-skip=true)
    set_tests_properties(frontend.gui_linux_tray PROPERTIES LABELS "integration;frontend" TIMEOUT 30
        ENVIRONMENT "NO_AT_BRIDGE=1;OGPLAY_TEST_TRAY_SESSION=1")
elseif(APPLE AND OGPLAY_BUILD_GUI)
    target_sources(ogplay_desktop_integration_tests PRIVATE tests/frontend/gui_window_test_support.mm)
    target_compile_options(ogplay_desktop_integration_tests PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    target_link_libraries(ogplay_desktop_integration_tests PRIVATE "-framework Cocoa")
endif()
target_include_directories(ogplay_desktop_integration_tests SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ext-boost")
target_compile_definitions(ogplay_desktop_integration_tests PRIVATE OGPLAY_TEST_HAS_GUI=$<BOOL:${OGPLAY_BUILD_GUI}>
    OGPLAY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    target_link_libraries(ogplay_desktop_integration_tests PRIVATE ws2_32)
endif()
target_link_libraries(ogplay_desktop_integration_tests PRIVATE SDL3::SDL3)
ogplay_add_test_executable(ogplay_file_lock_tests tests/hal/file_lock_tests.cpp
    tests/frontend/library_lock_contention_tests.cpp)
target_link_libraries(ogplay_file_lock_tests PRIVATE OGPlay::Hal ogplay_core ogplay_desktop_app)
ogplay_add_test_executable(ogplay_app_tests
    tests/frontend/surface_export_tests.cpp
    tests/frontend/run_dex_tests.cpp
    tests/frontend/game_run_args_tests.cpp tests/frontend/ui_text_tests.cpp
    tests/frontend/library_store_tests.cpp tests/frontend/library_lock_tests.cpp
    tests/frontend/cli_library_tests.cpp tests/frontend/apk_fixture.cpp tests/frontend/app_serialization_tests.cpp
    tests/frontend/gui_import_tests.cpp tests/frontend/gui_launch_tests.cpp
    tests/frontend/gui_rpc_tests.cpp tests/frontend/gui_update_check_tests.cpp tests/frontend/gui_view_model_tests.cpp
    tests/frontend/library_visuals_tests.cpp tests/frontend/data_hint_tests.cpp
    tests/frontend/archive_import_tests.cpp tests/frontend/game_data_tests.cpp tests/frontend/zip_fixture.cpp
    tests/frontend/play_history_tests.cpp)
target_link_libraries(ogplay_app_tests PRIVATE ogplay_zlib ogplay_core ogplay_cli_app ogplay_desktop_app)
target_compile_definitions(ogplay_app_tests PRIVATE OGPLAY_TEST_HAS_GUI=$<BOOL:${OGPLAY_BUILD_GUI}>
    OGPLAY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    OGPLAY_DEXVM_FIXTURE_DIR="${OGPLAY_DEXVM_FIXTURE_DIR}")
add_dependencies(ogplay_app_tests ogplay_stage_data ogplay_dexvm_fixtures)

ogplay_add_test_executable(ogplay_tests ${OGPLAY_TEST_SOURCES})
target_link_libraries(ogplay_tests PRIVATE
    OGPlay::Frontend OGPlay::Cpu OGPlay::Gles OGPlay::Loader OGPlay::Runtime OGPlay::Resources OGPlay::Video Skia::Skia ogplay_zlib
)
target_include_directories(ogplay_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/samples/m1_guest/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
)
target_include_directories(ogplay_tests SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ext-boost)
target_link_libraries(ogplay_tests PRIVATE SDL3::SDL3)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(X11 REQUIRED)
    target_sources(ogplay_tests PRIVATE tests/hal/x11_presentation_tests.cpp)
    target_link_libraries(ogplay_tests PRIVATE X11::X11)
endif()
target_compile_definitions(ogplay_tests PRIVATE
    OGPLAY_TEST_HAS_GUI=$<BOOL:${OGPLAY_BUILD_GUI}>
    OGPLAY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    OGPLAY_DEXVM_FIXTURE_DIR="${OGPLAY_DEXVM_FIXTURE_DIR}"
    OGPLAY_ANGLE_HAS_SWIFTSHADER=$<BOOL:${_angle_has_swiftshader}>
)
add_dependencies(ogplay_tests ogplay_dexvm_fixtures)
add_dependencies(ogplay_tests ogplay_stage_data)
if(MSVC)
    target_link_libraries(ogplay_tests PRIVATE ws2_32)
endif()
if(CYGWIN)
    target_compile_definitions(ogplay_tests PRIVATE DOCTEST_CONFIG_NO_POSIX_SIGNALS)
endif()

ogplay_stage_angle_runtime(ogplay_tests)
ogplay_stage_ffmpeg_runtime(ogplay_tests)

include(${OGPLAY_DOCTEST_CMAKE_MODULE})
doctest_discover_tests(ogplay_desktop_integration_tests PROPERTIES LABELS "frontend;integration")
doctest_discover_tests(ogplay_file_lock_tests PROPERTIES LABELS "hal;contract")
doctest_discover_tests(ogplay_app_tests PROPERTIES LABELS "app;contract")
doctest_discover_tests(ogplay_tests
    PROPERTIES LABELS "unit;contract"
)

set(_src "${CMAKE_CURRENT_SOURCE_DIR}")
function(ogplay_add_tool_test name labels)
    add_test(NAME ${name} COMMAND ${Python3_EXECUTABLE} ${ARGN})
    set_tests_properties(${name} PROPERTIES LABELS "${labels}")
endfunction()

ogplay_add_tool_test(tools.capabilities_current tools ${_src}/tools/capabilities.py check)
add_test(
    NAME architecture.source_rules
    COMMAND ${CMAKE_COMMAND}
        -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckArchitecture.cmake
)
set_tests_properties(architecture.source_rules PROPERTIES LABELS architecture)

add_test(
    NAME tools.build_version
    COMMAND ${CMAKE_COMMAND}
        -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -DWORK=${CMAKE_CURRENT_BINARY_DIR}/build-version-test
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckBuildVersion.cmake
)
set_tests_properties(tools.build_version PROPERTIES LABELS tools)

add_test(
    NAME frontend.run_apk_options
    COMMAND ${CMAKE_COMMAND}
        -DOGPLAY_CLI=$<TARGET_FILE:ogplay-cli>
        -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckRunApkOptions.cmake
)
set_tests_properties(frontend.run_apk_options PROPERTIES LABELS "unit;frontend")

if(OGPLAY_BUILD_GUI)
    add_test(NAME frontend.gui_dashboard_window
        COMMAND ogplay_desktop_integration_tests "--test-case=GUI Dashboard windows*" --no-skip=true)
    set_tests_properties(frontend.gui_dashboard_window PROPERTIES LABELS "integration;frontend" TIMEOUT 30)
    add_test(NAME frontend.dashboard_http
        COMMAND ogplay_desktop_integration_tests "--test-case=Dashboard HTTP*,MCP HTTP*")
    add_test(NAME frontend.dashboard_manifest
        COMMAND ${CMAKE_COMMAND} -DWEBUI_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/data/webui/dashboard
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckWebUi.cmake)
    add_test(NAME frontend.key_editor_manifest
        COMMAND ${CMAKE_COMMAND} -DWEBUI_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/data/webui/controls
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckWebUi.cmake)
    set_tests_properties(frontend.dashboard_http frontend.dashboard_manifest frontend.key_editor_manifest
        PROPERTIES LABELS "unit;frontend" TIMEOUT 30)
    add_test(
        NAME frontend.gui_webui_manifest
        COMMAND ${CMAKE_COMMAND} -DWEBUI_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/data/webui/gui
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckWebUi.cmake)
    add_test(
        NAME frontend.gui_smoke
        COMMAND $<TARGET_FILE:ogplay>
            --library-root ${CMAKE_CURRENT_BINARY_DIR}/gui-smoke-library
            --smoke-frames 3
    )
    set_tests_properties(frontend.gui_smoke PROPERTIES
        LABELS "integration;frontend"
        TIMEOUT 30)

    add_test(
        NAME frontend.gui_library_smoke
        COMMAND ${CMAKE_COMMAND}
            -DOGPLAY_GUI=$<TARGET_FILE:ogplay>
            -DGUI_LIBRARY_ROOT=${CMAKE_CURRENT_BINARY_DIR}/gui-library-smoke
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckAppEntrypoints.cmake
    )
    set_tests_properties(frontend.gui_library_smoke PROPERTIES
        LABELS "integration;frontend"
        TIMEOUT 30)

endif()

ogplay_add_tool_test(tools.gles_idl_generator_self_test tools ${_src}/tools/generate_gles_api.py
    --self-test)
ogplay_add_tool_test(tools.dexvm_api19_surface_self_test tools ${_src}/tools/dexvm_api19_surface.py
    --self-test)
ogplay_add_tool_test(tools.framework_contract_self_test tools
    ${_src}/tools/conformance/framework_contract.py --self-test)
ogplay_add_tool_test(tools.boundary_exports_self_test tools
    ${_src}/tools/conformance/boundary_exports.py --self-test)
ogplay_add_tool_test(tools.title_preflight_self_test tools ${_src}/tools/title_preflight.py
    --self-test)
ogplay_add_tool_test(tools.diagnostics_align_host_threads tools
    ${_src}/tests/tools/test_align_host_threads.py)
ogplay_add_tool_test(tools.gles2_extensions_catalog_current tools ${_src}/tools/generate_gles_api.py
    --idl ${_src}/data/gles/gles2_extensions.json --output ${OGPLAY_GLES2_EXTENSIONS_CATALOG}
    --check --verify-header ${OGPLAY_ANGLE_SDK_ROOT}/include/GLES2/gl2ext.h)
ogplay_add_tool_test(tools.gles2_catalog_current tools ${_src}/tools/generate_gles_api.py --idl
    ${_src}/data/gles/gles2.json --output ${OGPLAY_GLES2_CATALOG} --check --verify-header
    ${OGPLAY_ANGLE_SDK_ROOT}/include/GLES2/gl2.h)
ogplay_add_tool_test(tools.gles3_catalog_current tools ${_src}/tools/generate_gles_api.py --idl
    ${_src}/data/gles/gles3.json --output ${OGPLAY_GLES3_CATALOG} --check --verify-header
    ${OGPLAY_ANGLE_SDK_ROOT}/include/GLES3/gl3.h)
ogplay_add_tool_test(tools.gles1_catalog_current tools ${_src}/tools/generate_gles_api.py --idl
    ${_src}/data/gles/gles1.json --output ${OGPLAY_GLES1_CATALOG} --check --verify-header
    ${OGPLAY_ANGLE_SDK_ROOT}/include/GLES/gl.h)
ogplay_add_tool_test(tools.gles1_extensions_catalog_current tools ${_src}/tools/generate_gles_api.py
    --idl ${_src}/data/gles/gles1_extensions.json --output ${OGPLAY_GLES1_EXTENSIONS_CATALOG}
    --check --verify-header ${OGPLAY_ANGLE_SDK_ROOT}/include/GLES/glext.h)
ogplay_add_tool_test(tools.android_payload_current "tools;bionic;distribution"
    ${_src}/tools/validate_android_payload.py --root ${_src}/data/android/19)
ogplay_add_tool_test(tools.title_profile_validator_self_test "tools;profiles"
    ${_src}/tools/validate_title_profiles.py --schema
    ${_src}/data/profiles/title-profile-v4.schema.json --self-test)
ogplay_add_tool_test(tools.title_profiles_current "tools;profiles"
    ${_src}/tools/validate_title_profiles.py --schema
    ${_src}/data/profiles/title-profile-v4.schema.json --profiles ${_src}/data/profiles)
ogplay_add_tool_test(tools.scenario_validator_self_test "tools;automation;scenarios"
    ${_src}/tools/validate_scenarios.py --schema ${_src}/tests/scenarios/scenario-v1.schema.json
    --self-test)
ogplay_add_tool_test(tools.scenarios_current "tools;automation;scenarios"
    ${_src}/tools/validate_scenarios.py --schema ${_src}/tests/scenarios/scenario-v1.schema.json
    --scenarios ${_src}/tests/scenarios --profiles ${_src}/data/profiles)
ogplay_add_tool_test(tools.scenario_model_self_test "tools;automation;scenarios"
    ${_src}/tools/scenario_model.py --result-schema
    ${_src}/tests/scenarios/scenario-result-v1.schema.json --self-test)
ogplay_add_tool_test(tools.scenario_runner_self_test "tools;automation;scenarios"
    ${_src}/tools/run_scenario.py --result-schema
    ${_src}/tests/scenarios/scenario-result-v1.schema.json --self-test)
ogplay_add_tool_test(tools.device_presets_current "tools;devices" ${_src}/tools/validate_devices.py
    --devices ${_src}/data/devices)
ogplay_add_tool_test(tools.device_presets_validator "tools;devices"
    ${_src}/tests/tools/test_validate_devices.py)
ogplay_add_tool_test(tools.m4_exit_sample_contract "tools;fixtures"
    ${_src}/samples/m4_exit/tools/build.py --contract-only)
ogplay_add_tool_test(tools.remote_incremental_self_test tools ${_src}/tools/remote_incremental.py
    --self-test)
ogplay_add_tool_test(tools.dexvm_opcode_generator_self_test "tools;dexvm"
    ${_src}/tools/generate_dexvm_opcodes.py --self-test)
ogplay_add_tool_test(tools.dexvm_opcode_catalog_current "tools;dexvm"
    ${_src}/tools/generate_dexvm_opcodes.py --catalog ${_src}/data/dexvm/dalvik_opcodes.json
    --output ${OGPLAY_DEXVM_OPCODE_TABLE} --check)
ogplay_add_tool_test(tools.dalvik_tests_self_test "tools;dexvm"
    ${_src}/tools/conformance/dalvik_tests.py --self-test)
ogplay_add_tool_test(tools.dexasm_self_test "tools;dexvm" ${_src}/tools/dexasm.py --catalog
    ${_src}/data/dexvm/dalvik_opcodes.json --self-test)
ogplay_add_tool_test(tools.m4_local_exit_self_test "tools;fixtures" ${_src}/tools/m4_exit.py
    --self-test)
ogplay_add_tool_test(tools.angle_build_driver_self_test tools
    ${_src}/third_party/angle-prebuilt/tools/build_angle.py --self-test)
ogplay_add_tool_test(tools.angle_sdk_packager_self_test tools
    ${_src}/third_party/angle-prebuilt/tools/package_angle_sdk.py --self-test)
