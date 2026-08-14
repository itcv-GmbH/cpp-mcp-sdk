add_executable(mcp_sdk_example_simple_stdio_server
  main.cpp
)

# This example uses C++20 designated initializers (see main.cpp); the SDK
# itself builds at C++17.
set_target_properties(mcp_sdk_example_simple_stdio_server PROPERTIES
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)

target_link_libraries(mcp_sdk_example_simple_stdio_server
  PRIVATE
    mcp::sdk
)
