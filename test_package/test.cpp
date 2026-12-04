// Smoke test for the cpp-mcp-sdk Conan package: proves the consumer
// contract (find_package(mcp_sdk) -> mcp::mcp_sdk), that the public
// headers compile, and that a real exported library symbol links.
#include <cstdlib>
#include <iostream>
#include <string>

#include <mcp/client.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/stdio_client_options.hpp>
#if MCP_SDK_ENABLE_SKILLS
#  include <mcp/ext/skills/digest.hpp>
#  include <mcp/ext/skills/skill_markdown.hpp>
#endif

int main()
{
  const char* version = mcp::sdk::getLibraryVersion();
  if (version == nullptr || version[0] == '\0')
  {
    std::cerr << "mcp::sdk::getLibraryVersion() returned empty\n";
    return EXIT_FAILURE;
  }

  // Exercise a header-only API surface too (no runtime side effects).
  mcp::transport::StdioClientOptions options;
  options.executablePath = "/bin/true";

  std::cout << "cpp-mcp-sdk " << version << " linked; protocol "
            << mcp::kLatestProtocolVersion << "; client header OK ("
            << options.executablePath << ")\n";

#if MCP_SDK_ENABLE_SKILLS
  // Skills links yaml-cpp (SKILL.md frontmatter) and OpenSSL (SHA-256).
  const auto markdown = mcp::ext::skills::SkillMarkdown::parse("---\nname: smoke\ndescription: Consumer check\n---\n");
  if (markdown.frontmatter["name"].as<std::string>() != "smoke"
      || mcp::ext::skills::computeSkillDigest("abc") != "sha256:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
  {
    std::cerr << "Skills extension check failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "skills extension OK\n";
#endif
  return EXIT_SUCCESS;
}
