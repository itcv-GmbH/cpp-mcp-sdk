# cmake/Coverage.cmake — MCP_SDK_COVERAGE instrumentation and report/gate targets.
#
# Scope: library sources (src/ + include/mcp/), measured per protocol mode
# (legacy / stateless) with deterministic per-mode gates. Default builds are
# completely unaffected: everything below is inert unless MCP_SDK_COVERAGE=ON.
#
# Compiler families:
#   AppleClang / Clang  -> source-based coverage: -fprofile-instr-generate
#                          -fcoverage-mapping (LLVM .profraw data), consumed
#                          by llvm-profdata / llvm-cov.
#   GNU                 -> gcov-based coverage via --coverage (.gcno/.gcda),
#                          consumed by lcov/gcov.
#   MSVC / other        -> configuration error (rather than silently shipping
#                          an uninstrumented "coverage" run).
#
# Options:
#   MCP_SDK_COVERAGE                Instrument the build for coverage and expose
#                                   report/gate targets. Default OFF.
#   MCP_SDK_COVERAGE_THRESHOLD      Per-mode gate threshold in percent (string
#                                   cache entry, validated numerically).
#                                   Default 80.
#   MCP_SDK_COVERAGE_PROFILES_FILE  JSON defining the per-mode test selection
#                                   (see tools/coverage/coverage_profiles.json).
#                                   Default: <source>/tools/coverage/coverage_profiles.json
#   MCP_SDK_COVERAGE_MODES          Mode ids of the profiles file to collect and
#                                   gate (string cache entry, ;-separated list).
#                                   Default empty: every mode.
#
# Targets (only when MCP_SDK_COVERAGE=ON and a Python interpreter is found):
#   mcp-sdk-coverage       Run each selected mode's suite, merge/process coverage data,
#                          emit machine- and human-readable reports. Never
#                          fails on low coverage.
#   mcp-sdk-coverage-gate  Same pipeline, plus the per-mode >= threshold gate;
#                          exits non-zero below the threshold or when a mode
#                          produced no coverage data.
#
# The targets drive tools/coverage/mcp_coverage.py, which executes ctest per
# mode (see the profiles file), so the build must be complete before they are
# invoked: `cmake --build <dir>` first, then e.g.
#   cmake --build <dir> --target mcp-sdk-coverage-gate

option(MCP_SDK_COVERAGE "Instrument build for code coverage (llvm-cov on AppleClang/Clang, lcov/gcov on GNU)" OFF)
set(MCP_SDK_COVERAGE_THRESHOLD "80" CACHE STRING "Per-mode coverage gate threshold (percent, 0-100)")
set(MCP_SDK_COVERAGE_MODES "" CACHE STRING "Coverage modes to collect and gate (;-separated ids from the profiles file; empty = every mode)")

if(NOT MCP_SDK_COVERAGE)
    return()
endif()

message(STATUS "MCP_SDK_COVERAGE: instrumenting build for code coverage")

if(NOT MCP_SDK_COVERAGE_THRESHOLD MATCHES "^[0-9]+(\\.[0-9]+)?$")
    message(FATAL_ERROR "MCP_SDK_COVERAGE_THRESHOLD must be a number: '${MCP_SDK_COVERAGE_THRESHOLD}'")
endif()
if(MCP_SDK_COVERAGE_THRESHOLD GREATER 100)
    message(FATAL_ERROR "MCP_SDK_COVERAGE_THRESHOLD must be <= 100: '${MCP_SDK_COVERAGE_THRESHOLD}'")
endif()

if(NOT DEFINED MCP_SDK_COVERAGE_PROFILES_FILE)
    set(MCP_SDK_COVERAGE_PROFILES_FILE "${CMAKE_CURRENT_SOURCE_DIR}/tools/coverage/coverage_profiles.json")
endif()

if(NOT EXISTS "${MCP_SDK_COVERAGE_PROFILES_FILE}")
    message(FATAL_ERROR "MCP_SDK_COVERAGE_PROFILES_FILE does not exist: ${MCP_SDK_COVERAGE_PROFILES_FILE}")
endif()

# --- Toolchain selection ---------------------------------------------------

if(CMAKE_CXX_COMPILER_ID MATCHES "AppleClang|Clang")
    # LLVM source-based coverage: .profraw at process exit, merged with
    # llvm-profdata, reported with llvm-cov. (--coverage would select the
    # gcov-compatible format instead, which is not what the llvm backend of
    # tools/coverage/mcp_coverage.py consumes.)
    set(MCP_SDK_COVERAGE_BACKEND "llvm")
    set(MCP_SDK_COVERAGE_COMPILE_FLAGS "-fprofile-instr-generate" "-fcoverage-mapping")
    set(MCP_SDK_COVERAGE_LINK_FLAGS "-fprofile-instr-generate")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # -fprofile-update=atomic: the suites run handlers on several threads, and
    # gcov's default (non-atomic) counter updates race -> geninfo aborts with
    # "Unexpected negative count". Atomic updates cost a lock per counter bump,
    # which is irrelevant for an -O0 instrumentation build.
    set(MCP_SDK_COVERAGE_BACKEND "lcov")
    set(MCP_SDK_COVERAGE_COMPILE_FLAGS "--coverage" "-fprofile-update=atomic")
    set(MCP_SDK_COVERAGE_LINK_FLAGS "--coverage")
else()
    message(FATAL_ERROR
        "MCP_SDK_COVERAGE=ON is not supported with compiler ${CMAKE_CXX_COMPILER_ID}. "
        "Supported families: AppleClang/Clang (llvm-cov) and GNU (lcov/gcov).")
endif()

if(MCP_SDK_COVERAGE_MODES)
    set(_mcp_sdk_coverage_modes_label "${MCP_SDK_COVERAGE_MODES}")
else()
    set(_mcp_sdk_coverage_modes_label "all")
endif()
message(STATUS "MCP_SDK_COVERAGE: backend=${MCP_SDK_COVERAGE_BACKEND} "
    "compiler=${CMAKE_CXX_COMPILER_ID} threshold=${MCP_SDK_COVERAGE_THRESHOLD}% "
    "modes=${_mcp_sdk_coverage_modes_label}")

# Instrumentation flags.
#
# -O0 + -g: coverage mapping needs debug info and stable, uninlined code so
# line/statement counts are deterministic and comparable across runs and
# compilers.
#
# Applied at directory scope so every target (library, tests, examples) is
# instrumented; report processing later scopes the measurement to the library
# sources (src/ + include/mcp/) only.
#
# Warning/tidy interplay: clang-tidy analyses compile commands independently of
# these flags (see CMAKE_CXX_CLANG_TIDY in the root CMakeLists), and none of
# the existing warning options conflict with the instrumentation flags.
add_compile_options(-O0 -g ${MCP_SDK_COVERAGE_COMPILE_FLAGS})
add_link_options(${MCP_SDK_COVERAGE_LINK_FLAGS})

# --- Report / gate targets --------------------------------------------------
#
# Target registration is deferred to mcp_sdk_add_coverage_targets() so the
# $<TARGET_FILE:...> generator expression references an already-declared
# library target (called from the root CMakeLists after add_library(mcp_sdk)).

find_program(MCP_SDK_COVERAGE_PYTHON NAMES python3 python)

set(MCP_SDK_COVERAGE_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/tools/coverage/mcp_coverage.py")

function(mcp_sdk_add_coverage_targets SDK_TARGET)
    if(NOT MCP_SDK_COVERAGE)
        return()
    endif()
    if(NOT MCP_SDK_COVERAGE_PYTHON)
        message(WARNING "Python3 not found - mcp-sdk-coverage / mcp-sdk-coverage-gate targets disabled")
        return()
    endif()
    if(NOT TARGET "${SDK_TARGET}")
        message(FATAL_ERROR "mcp_sdk_add_coverage_targets: no target '${SDK_TARGET}'")
    endif()

    set(_mode_args)
    foreach(_mode IN LISTS MCP_SDK_COVERAGE_MODES)
        list(APPEND _mode_args --mode "${_mode}")
    endforeach()

    add_custom_target(mcp-sdk-coverage
        COMMAND ${MCP_SDK_COVERAGE_PYTHON} "${MCP_SDK_COVERAGE_SCRIPT}" report
                --build-dir "${CMAKE_BINARY_DIR}"
                --backend "${MCP_SDK_COVERAGE_BACKEND}"
                --library "$<TARGET_FILE:${SDK_TARGET}>"
                --profiles "${MCP_SDK_COVERAGE_PROFILES_FILE}"
                ${_mode_args}
                --threshold "${MCP_SDK_COVERAGE_THRESHOLD}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Collecting per-mode code coverage and writing reports"
        VERBATIM
    )

    add_custom_target(mcp-sdk-coverage-gate
        COMMAND ${MCP_SDK_COVERAGE_PYTHON} "${MCP_SDK_COVERAGE_SCRIPT}" gate
                --build-dir "${CMAKE_BINARY_DIR}"
                --backend "${MCP_SDK_COVERAGE_BACKEND}"
                --library "$<TARGET_FILE:${SDK_TARGET}>"
                --profiles "${MCP_SDK_COVERAGE_PROFILES_FILE}"
                ${_mode_args}
                --threshold "${MCP_SDK_COVERAGE_THRESHOLD}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Enforcing per-mode code coverage gate (threshold ${MCP_SDK_COVERAGE_THRESHOLD}%)"
        VERBATIM
    )
endfunction()
