add_executable(mcp_sdk_example_jwt_resource_server
  main.cpp
)

target_link_libraries(mcp_sdk_example_jwt_resource_server
  PRIVATE
    mcp::sdk
)
