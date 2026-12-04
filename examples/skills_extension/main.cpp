// Skills over MCP (io.modelcontextprotocol/skills, beta).
//
// The server publishes every skill below a directory (a skill is a directory holding a
// SKILL.md; here `skills/git-workflow`). The host lists the skills, then reads SKILL.md and
// one supporting file; SkillsClient returns a file only after its size, SHA-256 digest and
// (for SKILL.md) frontmatter match the manifest the server listed. Server and host run in
// this process and talk Streamable HTTP over 127.0.0.1.
//
// Usage: mcp_sdk_example_skills_extension [skills-directory]

#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include <mcp/client/all.hpp>
#include <mcp/ext/skills/all.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

namespace skills = mcp::ext::skills;

static auto makeServerBuilder(const std::filesystem::path &skillsDirectory) -> std::shared_ptr<mcp::server::SimpleServer>
{
  // Hashes every file at registration; a skill that breaks a rule is refused with
  // std::invalid_argument and nothing is registered. Every file and skill whose response
  // would not fit the transport's message limit is reported through onWarning (standard
  // error when unset).
  skills::SkillCatalogOptions catalogOptions;
  catalogOptions.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;
  skills::SkillCatalog catalog(std::move(catalogOptions));
  catalog.addDirectory(skillsDirectory);

  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const skills::SkillsServer skillsServer(std::move(catalog), options);

  auto builder = std::make_shared<mcp::server::SimpleServer>(mcp::server::SimpleServer::create("example-skills-server", "1.0.0"));
  // Extensions are off unless enabled: this advertises io.modelcontextprotocol/skills
  // and serves skills/list, skills/get, resources/read and resources/directory/read.
  skillsServer.attach(*builder);
  return builder;
}

static auto printSkill(const skills::SkillsClient &host, const skills::RemoteSkill &skill) -> void
{
  std::cout << "[host] skill " << skill.entry.uri << ": " << skill.entry.frontmatter["description"].as<std::string>() << '\n';
  for (const skills::SkillResource &file : skill.entry.resources)
  {
    std::cout << "[host]   lists " << file.uri << " (" << file.size << " bytes, " << file.digest << ")\n";
  }

  // Reads exactly the file asked for; nothing is prefetched.
  const skills::SkillFileContent markdown = host.readSkillFile(skill);
  std::cout << "[host] read SKILL.md, verified: " << (markdown.verified ? "yes" : "no") << ", body " << markdown.body.value_or("").size() << " bytes\n";

  // One supporting file, when the skill lists any. A file the manifest does not
  // list cannot be read: readSkillFile() refuses it before any request.
  for (const skills::SkillResource &file : skill.entry.resources)
  {
    if (file.uri == skill.entry.uri)
    {
      continue;
    }
    const skills::SkillFileContent supporting = host.readSkillFile(skill, file.uri);
    std::cout << "[host] read " << supporting.uri << ", verified: " << (supporting.verified ? "yes" : "no") << '\n';
    break;
  }

  if (host.directoryRead())
  {
    for (const skills::SkillDirectoryEntry &entry : host.readDirectory(skill.entry.rootUri()).resources)
    {
      std::cout << "[host] directory entry " << entry.uri << (entry.isDirectory() ? " (directory)" : "") << '\n';
    }
  }
}

auto main(int argc, char *argv[]) -> int
{
  try
  {
    const std::filesystem::path skillsDirectory =
      argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path(MCP_EXAMPLE_SKILLS_DIR);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const std::shared_ptr<mcp::server::SimpleServer> builder = makeServerBuilder(skillsDirectory);

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    runnerOptions.transportOptions.http.endpoint.path = "/mcp";
    runnerOptions.transportOptions.http.endpoint.port = 0;
    // Each file travels whole in one resources/read response, and a skill may hold 16 MiB:
    // raise the 1 MiB default on both transports to the limit Skills needs (24 MiB).
    runnerOptions.transportOptions.http.limits.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;
    mcp::server::StreamableHttpServerRunner runner([builder]() -> std::shared_ptr<mcp::server::Server> { return builder->build(); }, runnerOptions);
    runner.start();

    const auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    mcp::transport::http::HttpClientOptions http;
    http.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    http.limits.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;
    client->connectHttp(http);
    client->start();
    // SkillsClient needs the server's advertisement: negotiate first.
    static_cast<void>(client->discover());

    // The label is the host's own name for this server, never the server's self-reported name.
    const skills::SkillsClient host(client, "local-example");
    if (!host.supported())
    {
      std::cerr << "The server does not advertise the Skills extension.\n";
      client->stop();
      runner.stop();
      return 1;
    }

    const skills::SkillListPage listing = host.listAllSkills();
    // Entries the server listed but the host must not load (invalid, or a URI listed twice).
    for (const skills::SkillEntryProblem &problem : listing.problems)
    {
      std::cerr << "[host] skipped entry " << problem.index << " (" << problem.uri << "): " << problem.message << '\n';
    }
    for (const skills::RemoteSkill &skill : listing.skills)
    {
      printSkill(host, skill);
    }

    client->stop();
    runner.stop();
    return 0;
  }
  catch (const skills::SkillVerificationError &error)
  {
    std::cerr << "verification failed for " << error.uri() << ": " << error.what() << '\n';
    return 1;
  }
  catch (const std::exception &error)
  {
    std::cerr << "skills_extension failed: " << error.what() << '\n';
    return 1;
  }
}
