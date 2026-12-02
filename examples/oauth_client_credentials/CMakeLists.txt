add_executable(mcp_sdk_example_oauth_client_credentials
  main.cpp
)

target_link_libraries(mcp_sdk_example_oauth_client_credentials
  PRIVATE
    mcp::sdk
)
