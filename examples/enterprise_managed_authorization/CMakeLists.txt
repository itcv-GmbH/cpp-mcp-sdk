add_executable(mcp_sdk_example_enterprise_managed_authorization
  main.cpp
)

target_link_libraries(mcp_sdk_example_enterprise_managed_authorization
  PRIVATE
    mcp::sdk
)
