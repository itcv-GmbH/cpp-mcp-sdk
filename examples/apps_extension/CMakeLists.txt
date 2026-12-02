add_executable(mcp_sdk_example_apps_extension
  main.cpp
)

target_link_libraries(mcp_sdk_example_apps_extension
  PRIVATE
    mcp::sdk
)
