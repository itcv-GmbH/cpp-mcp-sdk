cmake_minimum_required(VERSION 3.16)
project(mcp_sdk_test_package CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The consumer contract: the package's own installed config provides the
# mcp::mcp_sdk target; its dependencies are find_dependency()d by it.
find_package(mcp_sdk CONFIG REQUIRED)

enable_testing()

add_executable(mcp_sdk_test test.cpp)

target_link_libraries(mcp_sdk_test PRIVATE mcp::mcp_sdk)

add_test(NAME mcp_sdk_test COMMAND mcp_sdk_test)
