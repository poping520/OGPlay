if(NOT DEFINED OGPLAY_CLI OR NOT DEFINED ROOT)
    message(FATAL_ERROR "OGPLAY_CLI and ROOT are required")
endif()

set(_missing_apk "${ROOT}/.local/run-apk-options-missing.apk")

function(expect_failure label expected)
    execute_process(
        COMMAND "${OGPLAY_CLI}" ${ARGN}
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
        TIMEOUT 5
    )
    if(NOT result EQUAL 1)
        message(FATAL_ERROR "${label}: expected exit 1, got ${result}; stdout=${output}; stderr=${error}")
    endif()
    string(FIND "${error}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "${label}: missing '${expected}' in stderr: ${error}")
    endif()
endfunction()

function(expect_usage expected)
    execute_process(
        COMMAND "${OGPLAY_CLI}" --help
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
        TIMEOUT 5)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "help: expected exit 0, got ${result}; stderr=${error}")
    endif()
    string(FIND "${output}" "${expected}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "help: missing '${expected}' in stdout: ${output}")
    endif()
endfunction()

if(NOT DEFINED OGPLAY_RUN_COMMAND)
    set(OGPLAY_RUN_COMMAND run-apk)
endif()
set(_base ${OGPLAY_RUN_COMMAND} "${_missing_apk}")
if(NOT OGPLAY_GAME_MODE)
    expect_usage("--mcp")
    expect_usage("--mcp-manual-step")
    expect_usage("--key-editor-port <1..65535>")
    expect_usage("--surface-width <1..4096>")
    expect_usage("--surface-height <1..4096>")
    expect_usage("--density-dpi <72..1280>")
endif()
expect_failure(removed_system_dir
    "unknown or incomplete run-apk option: --system-dir"
    ${_base} --system-dir old-bionic)
expect_failure(zero "--supersample requires an integer in 1..4"
    ${_base} --supersample 0)
expect_failure(too_large "--supersample requires an integer in 1..4"
    ${_base} --supersample 5)
expect_failure(malformed "--supersample requires an integer in 1..4"
    ${_base} --supersample 2x)
expect_failure(missing_value "unknown or incomplete run-apk option: --supersample"
    ${_base} --supersample)
expect_failure(valid_one "cannot map APK" ${_base} --supersample 1)
expect_failure(valid_two "cannot map APK" ${_base} --supersample 2)
expect_failure(valid_four "cannot map APK" ${_base} --supersample 4)
expect_failure(default_one "cannot map APK" ${_base})
expect_failure(density_low "--density-dpi requires an integer in 72..1280"
    ${_base} --density-dpi 71)
expect_failure(density_high "--density-dpi requires an integer in 72..1280"
    ${_base} --density-dpi 1281)
expect_failure(density_valid "cannot map APK" ${_base} --density-dpi 240)
expect_failure(external_missing "unknown or incomplete run-apk option: --external-dir"
    ${_base} --external-dir)
expect_failure(external_once "run-apk accepts --external-dir only once"
    ${_base} --external-dir first --external-dir second)
expect_failure(external_valid "cannot map APK"
    ${_base} --external-dir host-data)
expect_failure(obb_missing "unknown or incomplete run-apk option: --obb"
    ${_base} --obb)
expect_failure(obb_once "run-apk accepts --obb only once"
    ${_base} --obb first.obb --obb second.obb)
expect_failure(obb_valid "cannot map APK" ${_base} --obb data.obb)
expect_failure(mcp_zero "--mcp-port requires an integer in 1..65535"
    ${_base} --mcp-port 0)
expect_failure(mcp_too_large "--mcp-port requires an integer in 1..65535"
    ${_base} --mcp-port 65536)
expect_failure(mcp_malformed "--mcp-port requires an integer in 1..65535"
    ${_base} --mcp-port 3000x)
expect_failure(mcp_missing "unknown or incomplete run-apk option: --mcp-port"
    ${_base} --mcp-port)
expect_failure(mcp_duplicate "run-apk accepts --mcp-port only once"
    ${_base} --mcp-port 3000 --mcp-port 3001)
expect_failure(mcp_preflight "--mcp-port cannot be combined with --preflight"
    ${_base} --mcp-port 3000 --preflight)
expect_failure(mcp_valid "cannot map APK" ${_base} --mcp-port 3000)
expect_failure(mcp_default_duplicate "run-apk accepts --mcp only once"
    ${_base} --mcp --mcp)
expect_failure(mcp_default_preflight "--mcp cannot be combined with --preflight"
    ${_base} --mcp --preflight)
expect_failure(mcp_default_custom_conflict "--mcp and --mcp-port cannot be combined"
    ${_base} --mcp --mcp-port 3000)
expect_failure(mcp_custom_default_conflict "--mcp and --mcp-port cannot be combined"
    ${_base} --mcp-port 3000 --mcp)
expect_failure(mcp_default_valid "cannot map APK" ${_base} --mcp)
expect_failure(mcp_manual_requires_transport
    "--mcp-manual-step requires --mcp or --mcp-port"
    ${_base} --mcp-manual-step)
expect_failure(mcp_manual_duplicate
    "run-apk accepts --mcp-manual-step only once"
    ${_base} --mcp --mcp-manual-step --mcp-manual-step)
expect_failure(mcp_manual_default_valid "cannot map APK"
    ${_base} --mcp --mcp-manual-step)
expect_failure(mcp_manual_custom_valid "cannot map APK"
    ${_base} --mcp-port 3000 --mcp-manual-step)
expect_failure(sandbox_missing_value
    "unknown or incomplete run-apk option: --sandbox-dir"
    ${_base} --sandbox-dir)
# An empty argument cannot survive a CMake argument list, so the non-empty
# check is covered by the CLI itself rather than here.
expect_failure(sandbox_conflict
    "--ephemeral-sandbox and --sandbox-dir cannot be combined"
    ${_base} --ephemeral-sandbox --sandbox-dir saves)
expect_failure(sandbox_conflict_reversed
    "--ephemeral-sandbox and --sandbox-dir cannot be combined"
    ${_base} --sandbox-dir saves --ephemeral-sandbox)
expect_failure(sandbox_valid "cannot map APK" ${_base} --sandbox-dir saves)
expect_failure(ephemeral_valid "cannot map APK" ${_base} --ephemeral-sandbox)
expect_failure(key_editor_zero "--key-editor-port requires an integer in 1..65535"
    ${_base} --key-editor-port 0)
expect_failure(key_editor_duplicate "run-apk accepts --key-editor-port only once"
    ${_base} --key-editor-port 3000 --key-editor-port 3001)
expect_failure(key_editor_with_mcp "--key-editor-port cannot be combined with MCP"
    ${_base} --key-editor-port 3000 --mcp)
expect_failure(key_editor_preflight "--key-editor-port cannot be combined with --preflight"
    ${_base} --key-editor-port 3000 --preflight)
