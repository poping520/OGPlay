# The pinned Apple branch ignores RX failures and leaks both aliases on destruction.
set(dual "${PROJECT_SOURCE_DIR}/third_party/dynarmic/externals/oaknut/include/oaknut/dual_code_block.hpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${dual}")
file(SHA256 "${dual}" hash)
if(NOT hash STREQUAL "619a01b3c69e107cc1c13c79b0dfbe97b09395e70a6c705b77e0531894a69620")
    message(FATAL_ERROR "Review oaknut DualCodeBlock iOS cleanup and error handling")
endif()
file(READ "${dual}" source)
string(REPLACE "if (ret != KERN_SUCCESS)\n            throw std::bad_alloc{};"
    "if (ret != KERN_SUCCESS) { munmap(m_wmem, size); throw std::runtime_error(mach_error_string(ret)); }"
    source "${source}")
string(REPLACE "mprotect(m_xmem, size, PROT_READ | PROT_EXEC);"
    "if (mprotect(m_xmem, size, PROT_READ | PROT_EXEC)) {
            const int error = errno;
            munmap(m_wmem, size);
            munmap(m_xmem, size);
            throw std::system_error(error, std::generic_category(), \"dual RX\");
        }" source "${source}")
string(REPLACE "#elif defined(__APPLE__)\n#else\n        munmap" "#else\n        munmap" source "${source}")
string(REPLACE "        close(fd);" "#if !defined(__APPLE__)\n        close(fd);\n#endif" source "${source}")
file(CONFIGURE OUTPUT generated/probe_dual.hpp CONTENT "${source}" @ONLY)
target_include_directories(dynarmic PRIVATE include "${CMAKE_BINARY_DIR}/generated")
