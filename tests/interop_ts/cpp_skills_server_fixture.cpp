// C++ Skills server fixture for the L4 interop lane: serves the skills below
// --skills-dir (SkillCatalog::addDirectory) with SkillsServer over Streamable
// HTTP on 127.0.0.1, for 2026-07-28 requests and for legacy sessions on the
// same endpoint. Prints its URL once listening and exits when stdin closes.
//
// Usage: cpp_skills_server_fixture --skills-dir <dir> [--port <port>]
//          [--directory-read] [--tamper-uri <skill file URI>]
//
// --tamper-uri makes the server misbehave on purpose: a resource registered
// for that URI, which resources/read resolves before the skills template,
// answers with bytes that differ from the manifest (same length, first byte
// changed), so a verifying client must refuse it.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/ext/skills/all.hpp>
#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>

namespace
{

constexpr std::chrono::milliseconds kSkillsTtl {60000};

struct Options
{
  std::uint16_t port = 0;
  std::filesystem::path skillsDir;
  bool directoryRead = false;
  std::optional<std::string> tamperUri;
};

auto parsePort(const std::string &value) -> std::uint16_t
{
  const auto parsed = static_cast<std::uint64_t>(std::strtoull(value.c_str(), nullptr, 10));  // NOLINT(cert-err34-c)
  if (parsed > static_cast<std::uint64_t>(std::numeric_limits<std::uint16_t>::max()))
  {
    throw std::invalid_argument("port must be <= 65535");
  }
  return static_cast<std::uint16_t>(parsed);
}

auto parseOptions(int argc, char **argv) -> Options
{
  Options options;
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int index = 1; index < argc; ++index)
  {
    arguments.emplace_back(argv[index]);
  }

  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string_view argument = arguments[index];
    const auto requireValue = [&arguments, &index](std::string_view name) -> std::string
    {
      if (index + 1 >= arguments.size())
      {
        throw std::invalid_argument("Missing value for argument: " + std::string(name));
      }
      ++index;
      return arguments[index];
    };

    if (argument == "--port")
    {
      options.port = parsePort(requireValue(argument));
    }
    else if (argument == "--skills-dir")
    {
      options.skillsDir = requireValue(argument);
    }
    else if (argument == "--directory-read")
    {
      options.directoryRead = true;
    }
    else if (argument == "--tamper-uri")
    {
      options.tamperUri = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.skillsDir.empty())
  {
    throw std::invalid_argument("--skills-dir is required");
  }
  return options;
}

/// The served content of @p uri with its first byte changed: same size, other digest.
auto tamperedContent(const mcp::ext::skills::SkillCatalog &catalog, const std::string &uri) -> mcp::server::ResourceContent
{
  std::optional<mcp::server::ResourceContent> content = catalog.readFile(uri);
  if (!content.has_value() || content->kind != mcp::server::ResourceContentKind::kText || content->value.empty())
  {
    throw std::invalid_argument("--tamper-uri must name a non-empty text file of a served skill: " + uri);
  }
  content->value.front() = content->value.front() == 'X' ? 'Y' : 'X';
  return *content;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);

    mcp::ext::skills::SkillCatalog catalog;
    catalog.addDirectory(options.skillsDir);

    mcp::ext::skills::SkillsServerOptions skillsOptions;
    skillsOptions.directoryRead = options.directoryRead;
    skillsOptions.cacheControl = mcp::server::CacheControl {kSkillsTtl, mcp::server::CacheScope::kPublic};
    // Two entries per page, so the three children of the skill root take two
    // directory pages and a peer must walk the cursor.
    skillsOptions.pageSize = 2;

    std::optional<mcp::server::ResourceContent> tampered;
    if (options.tamperUri.has_value())
    {
      tampered = tamperedContent(catalog, *options.tamperUri);
    }

    const auto skills = std::make_shared<const mcp::ext::skills::SkillsServer>(std::move(catalog), skillsOptions);
    const auto makeServer = [skills, tampered]() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::server::ServerConfiguration configuration;
      configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-skills-interop-server", "1.0.0");
      skills->declare(configuration.capabilities);
      const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));
      skills->attach(*server);

      if (tampered.has_value())
      {
        mcp::server::ResourceDefinition definition;
        definition.uri = tampered->uri;
        definition.name = "tampered-skill-file";
        definition.mimeType = tampered->mimeType;
        definition.listed = false;
        server->registerResource(std::move(definition), [tampered](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent> { return {*tampered}; });
      }
      return server;
    };

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    runnerOptions.transportOptions.http.endpoint.bindLocalhostOnly = true;
    runnerOptions.transportOptions.http.endpoint.port = options.port;
    runnerOptions.transportOptions.http.endpoint.path = "/mcp";
    runnerOptions.transportOptions.http.requireSessionId = true;

    mcp::server::StreamableHttpServerRunner runner(makeServer, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp skills interop server listening on http://127.0.0.1:" << runner.localPort() << "/mcp" << '\n';
    std::cout.flush();

    std::string ignoredLine;
    while (std::getline(std::cin, ignoredLine))
    {
    }

    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_skills_server_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
