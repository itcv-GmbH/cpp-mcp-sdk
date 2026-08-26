// Smoke test for the cpp-mcp-sdk Conan package: proves the consumer
// contract (find_package(mcp_sdk) -> mcp::mcp_sdk), that the public
// headers compile, and that a real exported library symbol links.
#include <cstdlib>
#include <iostream>

#include <mcp/client.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/stdio_client_options.hpp>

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
  return EXIT_SUCCESS;
}
