add_executable(mcp_sdk_example_skills_extension
  main.cpp
)

# Default skills directory: the sample skill next to this file.
target_compile_definitions(mcp_sdk_example_skills_extension
  PRIVATE
    MCP_EXAMPLE_SKILLS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/skills"
)

target_link_libraries(mcp_sdk_example_skills_extension
  PRIVATE
    mcp::sdk
)
