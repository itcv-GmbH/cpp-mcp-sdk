// C++ client for the Python reference interop of the extension framework and MCP Apps.
//
// --mode modern|legacy      2026-07-28 (server/discover, per-request _meta) or initialize.
// --scenario framework|apps
// --check <name>            repeatable; which observable to assert (see runFramework/runApps).
// --declare-apps yes|no     apps only: whether the client declares MCP Apps support.
//
// Exits 0 and prints one JSON summary line when every requested check holds; otherwise
// prints the failed check to stderr and exits 1.

#include <algorithm>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <mcp/client.hpp>
#include <mcp/ext/apps/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/transport/all.hpp>

namespace
{

constexpr std::string_view kProbeExtensionId = "com.example.interop/probe";
constexpr std::string_view kPythonAppToolName = "python_app_tool";
constexpr std::string_view kPythonAppResourceUri = "ui://python-interop/app.html";
constexpr std::string_view kFutureExtensionId = "com.example.interop/future";

struct Options
{
  std::string endpoint;
  std::string mode = "modern";
  std::string scenario;
  std::vector<std::string> checks;
  bool declareApps = false;
};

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

    if (argument == "--endpoint")
    {
      options.endpoint = requireValue(argument);
    }
    else if (argument == "--mode")
    {
      options.mode = requireValue(argument);
    }
    else if (argument == "--scenario")
    {
      options.scenario = requireValue(argument);
    }
    else if (argument == "--check")
    {
      options.checks.push_back(requireValue(argument));
    }
    else if (argument == "--declare-apps")
    {
      options.declareApps = requireValue(argument) == "yes";
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.endpoint.empty() || options.scenario.empty() || options.checks.empty())
  {
    throw std::invalid_argument("--endpoint, --scenario and at least one --check are required");
  }
  if (options.mode != "modern" && options.mode != "legacy")
  {
    throw std::invalid_argument("--mode must be modern or legacy");
  }
  return options;
}

auto require(bool condition, const std::string &message) -> void
{
  if (!condition)
  {
    throw std::runtime_error(message);
  }
}

auto wants(const Options &options, std::string_view check) -> bool
{
  return std::find(options.checks.begin(), options.checks.end(), check) != options.checks.end();
}

auto firstText(const mcp::server::CallToolResult &result) -> std::string
{
  if (!result.content.is_array() || result.content.empty())
  {
    return {};
  }
  const mcp::jsonrpc::JsonValue &entry = result.content[0];
  return entry.is_object() && entry.contains("text") && entry["text"].is_string() ? entry["text"].as<std::string>() : std::string {};
}

/// Sets the protocol revision and identity. Must precede the extension declarations:
/// setInitializeConfiguration replaces the configured capabilities, declarations included.
auto configure(mcp::client::Client &client, const Options &options) -> void
{
  mcp::client::ClientInitializeConfiguration configuration;
  if (options.mode == "modern")
  {
    configuration.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
  }
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities {};
  configuration.clientInfo = mcp::lifecycle::session::Implementation("cpp-extensions-interop-client", "1.0.0");
  client.setInitializeConfiguration(std::move(configuration));
}

/// Connects and negotiates: server/discover on 2026-07-28, initialize otherwise.
auto connect(mcp::client::Client &client, const Options &options) -> void
{
  mcp::transport::http::HttpClientOptions transportOptions;
  transportOptions.endpointUrl = options.endpoint;
  transportOptions.enableGetListen = false;
  client.connectHttp(transportOptions);
  client.start();

  if (options.mode == "modern")
  {
    static_cast<void>(client.discover());
    require(client.activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless && client.selectedProtocolVersion().has_value()
              && *client.selectedProtocolVersion() == mcp::sdk::kProtocolVersion20260728,
            "server/discover did not select protocol revision 2026-07-28");
    return;
  }

  const mcp::jsonrpc::Response response = client.initialize().get();
  require(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response), "initialize failed");
  require(client.activeProtocolMode() == mcp::client::ClientProtocolMode::kLegacy, "initialize did not keep the legacy protocol mode");
}

/// F1 checks:
/// - client-declaration: the Python server's probe tool saw this client's declaration with
///   the exact settings (peer-side view of F1-02 client opt-in).
/// - server-advertisement: this client sees the Python server's advertisement with its
///   exact settings (F1-09).
/// - unknown-revision-refused: an advertisement whose `revision` this client does not know
///   is not treated as supported (F1-08).
/// - undeclared-extension-absent: the peer does not see an id this client never declared.
auto runFramework(mcp::client::Client &client, const Options &options) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue summary = mcp::jsonrpc::JsonValue::object();

  if (wants(options, "server-advertisement"))
  {
    const std::optional<mcp::jsonrpc::JsonValue> settings = client.serverExtensionSettings(kProbeExtensionId);
    require(client.serverSupportsExtension(kProbeExtensionId) && settings.has_value(),
            "the Python server's advertisement of " + std::string(kProbeExtensionId) + " is not visible to the C++ client");
    require(settings->is_object() && settings->contains("side") && (*settings)["side"] == "python", "the Python server advertised unexpected settings: " + settings->to_string());
    summary["serverSettings"] = *settings;
  }

  if (wants(options, "unknown-revision-refused"))
  {
    // Control: the probe advertisement from the same result is visible, so the absence
    // below comes from the revision rule and not from missing advertisements.
    require(client.serverSupportsExtension(kProbeExtensionId), "control failed: no server advertisement is visible at all");
    require(!client.serverSupportsExtension(kFutureExtensionId) && !client.serverExtensionSettings(kFutureExtensionId).has_value(),
            "the C++ client accepted an advertisement with an unknown revision");
    summary["unknownRevisionRefused"] = true;
  }

  if (wants(options, "client-declaration"))
  {
    const mcp::server::CallToolResult result = client.callTool("probe_extension");
    require(!result.isError, "probe_extension returned an error: " + firstText(result));
    const mcp::jsonrpc::JsonValue report = mcp::jsonrpc::JsonValue::parse(firstText(result));
    require(report.contains("declared") && report["declared"].as<bool>(), "the Python server did not see the C++ client's declaration: " + report.to_string());
    const mcp::jsonrpc::JsonValue &seen = report["settings"];
    require(seen.is_object() && seen.contains("side") && seen["side"] == "cpp" && seen.contains("revisionless") && seen["revisionless"] == true,
            "the Python server saw unexpected client settings: " + seen.to_string());
    summary["peerSaw"] = report;
  }

  if (wants(options, "undeclared-extension-absent"))
  {
    // Negative: the client never declared this id; the peer must not see it.
    const mcp::server::CallToolResult result = client.callTool("probe_extension", mcp::jsonrpc::JsonValue::parse(R"({"id":"com.example.interop/undeclared"})"));
    const mcp::jsonrpc::JsonValue report = mcp::jsonrpc::JsonValue::parse(firstText(result));
    require(report.contains("declared") && !report["declared"].as<bool>(), "the Python server saw an extension the C++ client never declared: " + report.to_string());
    summary["undeclared"] = report;
  }

  return summary;
}

/// APP checks:
/// - server-advertisement: serverSupportsApps (APP-07 seen from the C++ side).
/// - ui-resource: tool _meta.ui resolves to the ui:// resource, which reads with the exact
///   MIME type and parses into the _meta.ui the Python server configured (APP-09..11).
/// - tool-text: the linked tool's text shows whether the Python server saw the declaration.
auto runApps(mcp::client::Client &client, const Options &options) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue summary = mcp::jsonrpc::JsonValue::object();

  if (wants(options, "server-advertisement"))
  {
    require(mcp::ext::apps::serverSupportsApps(client), "the Python server's io.modelcontextprotocol/ui advertisement is not visible to the C++ client");
    summary["serverSupportsApps"] = true;
  }

  if (wants(options, "ui-resource"))
  {
    const mcp::client::ListToolsResult tools = client.listTools();
    const auto tool =
      std::find_if(tools.tools.begin(), tools.tools.end(), [](const mcp::server::ToolDefinition &definition) -> bool { return definition.name == kPythonAppToolName; });
    require(tool != tools.tools.end(), "python_app_tool was not listed");

    const std::optional<std::string> resourceUri = mcp::ext::apps::resolveToolUiResourceUri(*tool);
    require(resourceUri.has_value() && *resourceUri == kPythonAppResourceUri, "python_app_tool did not resolve to its ui:// resource");
    const std::optional<mcp::ext::apps::UiToolMeta> toolMeta = mcp::ext::apps::UiToolMeta::fromMeta(tool->metadata);
    require(toolMeta.has_value() && toolMeta->visibility.has_value() && *toolMeta->visibility == std::vector<std::string> {"model", "app"},
            "python_app_tool _meta.ui.visibility did not parse as [model, app]");
    require(toolMeta->visibleToModel() && toolMeta->callableByApp(), "python_app_tool visibility helpers disagree with [model, app]");

    const mcp::client::ListResourcesResult resources = client.listResources();
    const auto listed = std::find_if(
      resources.resources.begin(), resources.resources.end(), [](const mcp::server::ResourceDefinition &definition) -> bool { return definition.uri == kPythonAppResourceUri; });
    require(listed != resources.resources.end(), "the ui:// resource was not listed");
    require(listed->mimeType.has_value() && *listed->mimeType == mcp::ext::apps::kMimeType, "the listed ui:// resource has the wrong MIME type");

    const mcp::client::ReadResourceResult read = client.readResource(*resourceUri);
    require(read.contents.size() == 1, "resources/read of the ui:// resource did not return exactly one content item");
    const mcp::server::ResourceContent &content = read.contents[0];
    require(content.uri == kPythonAppResourceUri, "resources/read returned content for another URI");
    require(content.mimeType.has_value() && *content.mimeType == mcp::ext::apps::kMimeType, "resources/read returned the wrong MIME type");
    require(content.kind == mcp::server::ResourceContentKind::kText && content.value.find("python interop app") != std::string::npos, "resources/read returned unexpected HTML");

    // APP-09/11: the content item and the list entry each carry the configured _meta.ui
    // (plus a key the stable schema does not define, which the typed parse must tolerate).
    const auto requireConfiguredUi = [](const std::optional<mcp::jsonrpc::JsonValue> &meta, const std::string &where) -> void
    {
      require(meta.has_value() && meta->is_object() && meta->contains("ui") && (*meta)["ui"].is_object() && (*meta)["ui"].contains("x-python-interop"),
              "the " + where + " did not pass _meta.ui through unchanged (unknown key missing)");
      const std::optional<mcp::ext::apps::UiResourceMeta> ui = mcp::ext::apps::UiResourceMeta::fromMeta(meta);
      require(ui.has_value(), "no typed _meta.ui on the " + where);
      require(ui->csp.has_value() && ui->csp->connectDomains == std::optional<std::vector<std::string>>(std::vector<std::string> {"https://api.python-interop.example"}),
              where + " _meta.ui.csp.connectDomains did not round-trip");
      require(ui->csp->resourceDomains == std::optional<std::vector<std::string>>(std::vector<std::string> {"https://cdn.python-interop.example"}),
              where + " _meta.ui.csp.resourceDomains did not round-trip");
      require(ui->permissions.has_value() && ui->permissions->camera && !ui->permissions->microphone && !ui->permissions->geolocation && !ui->permissions->clipboardWrite,
              where + " _meta.ui.permissions did not round-trip as {camera}");
      require(ui->domain == std::optional<std::string>("python-interop.apps.example"), where + " _meta.ui.domain did not round-trip");
      require(ui->prefersBorder == std::optional<bool>(false), where + " _meta.ui.prefersBorder did not round-trip as false");
    };
    requireConfiguredUi(content.metadata, "resources/read content item");
    requireConfiguredUi(listed->metadata, "resources/list entry");
    summary["uiResource"] = *resourceUri;
  }

  if (wants(options, "tool-text"))
  {
    const mcp::server::CallToolResult result = client.callTool(std::string(kPythonAppToolName));
    require(!result.isError, "python_app_tool returned an error: " + firstText(result));
    const std::string expected = options.declareApps ? "python app tool: apps-ui" : "python app tool: text-fallback";
    require(firstText(result) == expected, "python_app_tool answered '" + firstText(result) + "', expected '" + expected + "'");
    summary["toolText"] = firstText(result);
  }

  return summary;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    auto client = mcp::client::Client::create();
    configure(*client, options);

    if (options.scenario == "framework")
    {
      mcp::jsonrpc::JsonValue settings = mcp::jsonrpc::JsonValue::object();
      settings["side"] = "cpp";
      settings["revisionless"] = true;
      client->declareExtension(std::string(kProbeExtensionId), settings);
    }
    else if (options.scenario == "apps")
    {
      if (options.declareApps)
      {
        mcp::ext::apps::declareAppsSupport(*client);
      }
    }
    else
    {
      throw std::invalid_argument("Unknown scenario: " + options.scenario);
    }

    connect(*client, options);

    mcp::jsonrpc::JsonValue summary = options.scenario == "framework" ? runFramework(*client, options) : runApps(*client, options);
    summary["mode"] = options.mode;
    summary["scenario"] = options.scenario;
    client->stop();
    std::cout << summary.to_string() << '\n';
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_client_extensions_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
