// C++ Skills server fixture for the official MCP conformance suite
// (@modelcontextprotocol/conformance, server mode): the extension scenarios
// sep-2640-skills-enumeration, sep-2640-skills-manifest and
// sep-2640-skills-directory, which the suite runs at protocol revision
// 2026-07-28 (server/discover first).
//
// The scenarios discover everything through server/discover, skills/list and
// resources/list and hardcode no skill, so the catalog is shaped to give every
// check something to inspect: a nested skill path (the first entry, whose
// directory holds subdirectories), frontmatter with optional and nested
// fields, supporting files, a generated ("dynamic") skill, `directoryRead`,
// and a page size of 1 so skills/list and directory reads paginate. Only the
// SDK's public API is used.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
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

namespace skills = mcp::ext::skills;

constexpr std::chrono::milliseconds kCacheTtl {60000};

struct Options
{
  std::string bindAddress = "127.0.0.1";
  std::uint16_t port = 0;
  std::string path = "/mcp";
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
    arguments.emplace_back(argv[index]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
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

    if (argument == "--bind")
    {
      options.bindAddress = requireValue(argument);
    }
    else if (argument == "--port")
    {
      options.port = parsePort(requireValue(argument));
    }
    else if (argument == "--path")
    {
      options.path = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }
  return options;
}

// skill://acme/billing/refunds/SKILL.md sorts first, so the directory and
// read-back checks run on a nested skill with subdirectories.
auto catalogFiles() -> std::vector<skills::SkillFile>
{
  return {
    {"acme/billing/refunds/SKILL.md",
     "---\n"
     "name: refunds\n"
     "description: Process customer refund requests per company policy\n"
     "license: Apache-2.0\n"
     "metadata:\n"
     "  owner: billing\n"
     "  version: \"1.2\"\n"
     "---\n"
     "\n"
     "# Refunds\n"
     "\n"
     "Answer with the template in `templates/` that matches the region.\n"},
    {"acme/billing/refunds/examples/email.md", "Dear customer,\n\nYour refund was approved.\n"},
    {"acme/billing/refunds/templates/default.md", "# Refund\n\nAmount:\nReason:\n"},
    {"acme/billing/refunds/templates/regional/eu.md", "# Refund (EU)\n\nAmount:\nVAT:\n"},
    {"pdf-processing/SKILL.md",
     "---\n"
     "name: pdf-processing\n"
     "description: Extract, fill, and assemble PDF documents\n"
     "---\n"
     "\n"
     "# PDF processing\n"
     "\n"
     "Fill forms with `references/FORMS.md`.\n"},
    {"pdf-processing/references/FORMS.md", "# Forms\n\nUse the field names printed on the form.\n"},
  };
}

constexpr std::string_view kGeneratedSkillMarkdown =
  "---\n"
  "name: daily-report\n"
  "description: Summarize the events of the current day\n"
  "---\n"
  "\n"
  "# Daily report\n";

auto generatedSkill() -> skills::DynamicSkill
{
  skills::DynamicSkill skill;
  skill.skillPath = "reports/daily-report";
  skill.readFile = [](std::string_view relativePath) -> std::optional<std::string>
  {
    if (relativePath == "SKILL.md")
    {
      return std::string(kGeneratedSkillMarkdown);
    }
    return std::nullopt;
  };
  skill.listDirectory = [](std::string_view relativeDirectory) -> std::optional<std::vector<std::string>>
  {
    if (relativeDirectory.empty())
    {
      return std::vector<std::string> {"SKILL.md"};
    }
    return std::nullopt;
  };
  return skill;
}

auto makeSkillsServer() -> skills::SkillsServer
{
  skills::SkillCatalog catalog;
  catalog.addFiles(catalogFiles());
  catalog.addDynamicSkill(generatedSkill());

  skills::SkillsServerOptions options;
  options.directoryRead = true;
  options.cacheControl = mcp::server::CacheControl {kCacheTtl, mcp::server::CacheScope::kPublic};
  options.pageSize = 1;
  return skills::SkillsServer(std::move(catalog), std::move(options));
}

auto makeServer(const skills::SkillsServer &skillsServer) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-conformance-skills-server", "1.0.0");
  const mcp::server::CacheControl cache {kCacheTtl, mcp::server::CacheScope::kPublic};
  configuration.resourcesListCacheControl = cache;
  configuration.resourceTemplatesListCacheControl = cache;
  configuration.resourcesReadCacheControl = cache;
  skillsServer.declare(configuration.capabilities);

  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));
  skillsServer.attach(*server);
  return server;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    const skills::SkillsServer skillsServer = makeSkillsServer();

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = options.bindAddress;
    runnerOptions.transportOptions.http.endpoint.bindLocalhostOnly = true;
    runnerOptions.transportOptions.http.endpoint.port = options.port;
    runnerOptions.transportOptions.http.endpoint.path = options.path;

    mcp::server::StreamableHttpServerRunner runner([skillsServer]() -> std::shared_ptr<mcp::server::Server> { return makeServer(skillsServer); }, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp conformance skills server listening on http://" << options.bindAddress << ':' << runner.localPort() << options.path << '\n';
    std::cout.flush();

    // The runner script owns this process: closing stdin stops the server.
    std::string ignoredLine;
    while (std::getline(std::cin, ignoredLine))
    {
    }

    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_conformance_skills_server_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
