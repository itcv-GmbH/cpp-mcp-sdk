add_executable(mcp_sdk_example_server_card
  main.cpp
)

target_link_libraries(mcp_sdk_example_server_card
  PRIVATE
    mcp::sdk
)
