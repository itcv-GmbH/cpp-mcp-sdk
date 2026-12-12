# cmake/Sanitizers.cmake — MCP_SDK_SANITIZER instrumentation (default: none).
#
#   MCP_SDK_SANITIZER=address   AddressSanitizer + UndefinedBehaviorSanitizer;
#                               undefined behaviour is fatal.
#   MCP_SDK_SANITIZER=thread    ThreadSanitizer.
#
# The flags apply at directory scope, so the library, tests and examples are
# all instrumented. Dependencies are not. Normal builds are unaffected.

set(MCP_SDK_SANITIZER "" CACHE STRING "Sanitizer instrumentation: empty (none), 'address' (ASan + UBSan) or 'thread' (TSan)")
set_property(CACHE MCP_SDK_SANITIZER PROPERTY STRINGS "" "address" "thread")

if(MCP_SDK_SANITIZER STREQUAL "")
    return()
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "MCP_SDK_SANITIZER is supported with GCC and Clang only, not ${CMAKE_CXX_COMPILER_ID}.")
endif()

if(MCP_SDK_SANITIZER STREQUAL "address")
    set(MCP_SDK_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
elseif(MCP_SDK_SANITIZER STREQUAL "thread")
    set(MCP_SDK_SANITIZER_FLAGS -fsanitize=thread)
else()
    message(FATAL_ERROR "MCP_SDK_SANITIZER must be empty, 'address' or 'thread': '${MCP_SDK_SANITIZER}'")
endif()

set(MCP_SDK_SANITIZER_COMPILE_FLAGS ${MCP_SDK_SANITIZER_FLAGS} -fno-omit-frame-pointer)
# GCC's vptr (dynamic type cache) check false-positives under combined ASan+UBSan: the
# gap_router lane died on a member call through any_executor's impl_base on freshly
# created objects, single-threaded, with ASan silent and the fault site moving with the
# heap layout (GCC sanitizer bugs 67258/67515 class; captured stack in the plan's K.3
# record). Real lifetime violations on these objects are heap violations, which ASan
# catches; the vptr check therefore adds no detection this lane keeps, and it fails the
# lane on toolchain noise. Clang keeps the check (no known false-positive there).
if(MCP_SDK_SANITIZER STREQUAL "address" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND MCP_SDK_SANITIZER_COMPILE_FLAGS -fno-sanitize=vptr)
endif()

# Reports name source lines only with debug info; line tables are enough.
if(NOT CMAKE_BUILD_TYPE MATCHES "^(Debug|RelWithDebInfo)$")
    list(APPEND MCP_SDK_SANITIZER_COMPILE_FLAGS -g1)
endif()

# Boost.Asio brackets handler invocations with std::atomic_thread_fence, which
# GCC's ThreadSanitizer cannot model; GCC says so once per instantiation
# (-Wtsan, about 2 000 times in this build). A fence only adds ordering, so the
# missing model can produce a false report but cannot hide a race.
if(MCP_SDK_SANITIZER STREQUAL "thread" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND MCP_SDK_SANITIZER_COMPILE_FLAGS -Wno-tsan)
endif()

# GCC before 13.4 and 14.3 never releases the use-after-return ("fake stack")
# frames of functions with small frames: the flag clear is missing from the
# function epilogue (fixed upstream by "asan: Fix missing FakeStack flag
# cleanup", 2025-01-28). The runtime enables use-after-return detection by
# default, so after some 16 000 calls on a thread the fake stack is full, every
# further instrumented call scans all of it before falling back to the real
# stack, and detection is lost anyway. A schema compilation that takes
# milliseconds then takes seconds. Ubuntu 24.04 ships affected compilers
# (13.3, 14.2). Use-after-return instrumentation is therefore left out there.
if(MCP_SDK_SANITIZER STREQUAL "address"
   AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND (CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13.4
        OR (CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 14 AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14.3)))
    message(STATUS "MCP_SDK_SANITIZER: GCC ${CMAKE_CXX_COMPILER_VERSION} leaks fake stack frames; "
        "building without use-after-return detection")
    list(APPEND MCP_SDK_SANITIZER_COMPILE_FLAGS --param=asan-use-after-return=0)
endif()

message(STATUS "MCP_SDK_SANITIZER: ${MCP_SDK_SANITIZER} (${MCP_SDK_SANITIZER_COMPILE_FLAGS})")

add_compile_options(${MCP_SDK_SANITIZER_COMPILE_FLAGS})
add_link_options(${MCP_SDK_SANITIZER_FLAGS})
