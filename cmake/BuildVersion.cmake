# Build version shown to users, decided from version.properties and git at build time:
#   versionName has no tag yet, or HEAD is not past that tag -> release, "0.7.0"
#   HEAD has commits after the versionName tag               -> test build of the next minor version,
#                                                               "0.7.0-dev.57+b5b82aa5f[.dirty]" after 0.6.0
# Test builds are SemVer pre-releases: newer than the last release, older than the one they lead to.
#   cmake -DROOT=<repo> -P BuildVersion.cmake                    prints the version on stdout
#   cmake -DROOT=<repo> -DOUTPUT=<version.cpp> -P BuildVersion.cmake   writes the source file if it changed
cmake_minimum_required(VERSION 3.25)
if(NOT ROOT)
    message(FATAL_ERROR "ROOT is required")
endif()

file(STRINGS "${ROOT}/version.properties" _version REGEX "^versionName=")
string(REGEX REPLACE "^versionName=" "" _version "${_version}")
if(NOT _version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "versionName in version.properties must have the form major.minor.patch")
endif()

# Sets <out> to the output of a git command run in ROOT and <out>_ok to whether it succeeded.
function(_git out)
    execute_process(COMMAND "${GIT_EXECUTABLE}" --no-optional-locks ${ARGN}
        WORKING_DIRECTORY "${ROOT}" RESULT_VARIABLE _status OUTPUT_VARIABLE _text ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(${out} "${_text}" PARENT_SCOPE)
    if(_status STREQUAL "0")
        set(${out}_ok TRUE PARENT_SCOPE)
    else()
        set(${out}_ok FALSE PARENT_SCOPE)
    endif()
endfunction()

find_package(Git QUIET)
set(_prefix_ok FALSE)
if(GIT_EXECUTABLE)
    # A non-empty prefix means ROOT is an unpacked copy inside some other repository.
    _git(_prefix rev-parse --show-prefix)
endif()
if(NOT _prefix_ok OR NOT _prefix STREQUAL "")
    message(WARNING "No git information; a test build cannot be told from release ${_version}")
else()
    _git(_tag rev-parse --verify --quiet "refs/tags/${_version}^{commit}")
    if(_tag_ok)
        _git(_commits rev-list --count "${_tag}..HEAD")
        _git(_hash rev-parse --short=9 HEAD)
        _git(_changes status --porcelain --untracked-files=no --ignore-submodules=untracked)
        if(NOT _commits_ok OR NOT _hash_ok OR NOT _changes_ok)
            message(FATAL_ERROR "Cannot read the git state of ${ROOT}")
        endif()
        if(_commits GREATER 0)
            string(REGEX MATCH "^([0-9]+)\\.([0-9]+)" _ "${_version}")
            math(EXPR _next_minor "${CMAKE_MATCH_2} + 1")
            set(_version "${CMAKE_MATCH_1}.${_next_minor}.0-dev.${_commits}+${_hash}")
            if(NOT _changes STREQUAL "")
                string(APPEND _version ".dirty")
            endif()
        endif()
    else()
        _git(_tags tag --list)
        if(_tags STREQUAL "")
            message(WARNING "No git tags; fetch them, or a test build cannot be told from release ${_version}")
        endif()
    endif()
endif()

if(OUTPUT)
    file(CONFIGURE OUTPUT "${OUTPUT}" @ONLY CONTENT [[
#include "ogplay/base/version.h"

namespace ogplay::base {
std::string_view Version() noexcept { return "@_version@"; }
}  // namespace ogplay::base
]])
else()
    # message() would go to stderr.
    execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "${_version}")
endif()
