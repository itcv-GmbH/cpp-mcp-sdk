// Revision matrix tests: profile consistency, delta encoding, the
// deterministic 45-lane computation, and the executable lane driver.
//
// Every lane is derived from tests/conformance/revision_profile.hpp data
// (transport, client revision, server revision) and executed against real
// SDK client/server objects and transports, branching on the era-derived
// expectation:
//   kLegacyInterop         legacy initialize handshake at the server's
//                          revision, version-appropriate session semantics
//   kDiscoverAndFallback   a modern-revision client against a legacy-revision
//                          server of this dual-era SDK: the lazy
//                          server/discover probe succeeds (the SDK's server
//                          answers discover on the modern path), so the pair
//                          interoperates statelessly; the initialize fallback
//                          machinery itself is exercised against a foreign
//                          legacy peer in modern_conformance_test.cpp
//   kUnsupportedVersion    a genuinely legacy client (modern revision absent
//                          from its supported set) against a 2026-07-28-only
//                          server: negotiation yields 2026-07-28 and the
//                          client must reject the handshake
//   kStatelessInterop      modern client and server: no initialize, stateless
//                          request/response with _meta + resultType
//
// Concrete assertions cover lifecycle (initialize/negotiated version or
// stateless mode), header (MCP-Protocol-Version capture/replay), session
// (MCP-Session-Id capture/replay on legacy HTTP lanes; absence on stateless
// lanes), and result (tools/list round trip + cache-control surface).

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/client/list_tools_result.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/call_tool_result.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/server/tool_definition.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/shared_header_state.hpp>
#include <mcp/transport/stdio_client_options.hpp>
#include <mcp/transport/stdio_subprocess.hpp>

#include "revision_profile.hpp"

#ifndef MCP_TEST_MATRIX_STDIO_SERVER_PATH
#  error "MCP_TEST_MATRIX_STDIO_SERVER_PATH must be defined by CMake."
#endif

namespace
{

using mcp::test::matrix::Lane;
using mcp::test::matrix::LaneExpectation;
using mcp::test::matrix::ProtocolEra;
using mcp::test::matrix::RevisionProfile;

constexpr std::string_view kModernRevision = "2026-07-28";

[[nodiscard]] auto revisionCountInTransport(std::string_view transportId) -> std::size_t
{
  for (const auto &transport : mcp::test::matrix::kTransportProfiles)
  {
    if (transport.id == transportId)
    {
      return transport.revisionCount;
    }
  }
  return 0;
}

[[nodiscard]] auto transportCarries(std::string_view transportId, std::string_view revisionId) -> bool
{
  for (const auto &transport : mcp::test::matrix::kTransportProfiles)
  {
    if (transport.id != transportId)
    {
      continue;
    }
    for (std::size_t i = 0; i < transport.revisionCount; ++i)
    {
      if (transport.revisions[i] == revisionId)
      {
        return true;
      }
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// Lane fixtures.
// ---------------------------------------------------------------------------

auto makeMatrixServer(std::string_view serverRevision) -> std::shared_ptr<mcp::server::Server>
{
  // The server gates tools/list (and the modern path) on the advertised tools
  // capability; a default ServerConfiguration advertises none, so tools/list
  // would answer method-not-found and every listTools-based lane would fail.
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = false;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt,  // logging
                                                           std::nullopt,  // completions
                                                           std::nullopt,  // prompts
                                                           std::nullopt,  // resources
                                                           toolsCapability,  // tools
                                                           std::nullopt,  // tasks
                                                           std::nullopt,  // experimental
                                                           std::nullopt);  // extensions

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = std::move(capabilities);
  configuration.sessionOptions.supportedProtocolVersions = {std::string(serverRevision)};
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = "echo";
  tool.description = "Revision matrix echo tool";
  tool.inputSchema = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["type"] = "object";
  tool.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  server->registerTool(std::move(tool),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         result.content.push_back(mcp::jsonrpc::JsonValue::object());
                         result.content[0]["type"] = "text";
                         result.content[0]["text"] = "echoed";
                         return result;
                       });

  return server;
}

/// Client for a lane. A lane client proposing the modern revision is a
/// stateless client (the SDK selects kStateless automatically from the
/// configuration); a genuinely legacy client (kUnsupportedVersion lanes) has
/// the modern revision removed from its supported set so the incompatible
/// negotiation must fail instead of being silently accepted.
auto makeLaneClient(const Lane &lane) -> std::shared_ptr<mcp::client::Client>
{
  mcp::lifecycle::session::SessionOptions sessionOptions;
  if (lane.expectation == LaneExpectation::kUnsupportedVersion)
  {
    sessionOptions.supportedProtocolVersions = {
      std::string(mcp::sdk::kProtocolVersion20251125),
      std::string(mcp::sdk::kProtocolVersion20250618),
      std::string(mcp::sdk::kProtocolVersion20250326),
      std::string(mcp::sdk::kProtocolVersion20241105),
    };
  }

  auto client = mcp::client::Client::create(std::move(sessionOptions));
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.protocolVersion = std::string(lane.clientRevision);
  client->setInitializeConfiguration(std::move(configuration));
  return client;
}

// ---------------------------------------------------------------------------
// Surface assertions.
// ---------------------------------------------------------------------------

/// Legacy lane surface: initialize handshake, negotiated version == the
/// selection-rule mirror (== server revision for singleton server sets),
/// session semantics per transport, tools/list + conservative cache-control.
auto assertLegacyLaneSurface(const std::shared_ptr<mcp::client::Client> &client,
                             std::string_view expectedNegotiated,
                             const std::shared_ptr<mcp::transport::http::SharedHeaderState> &headerState = nullptr,
                             bool assertSessionId = false) -> void
{
  auto initializeFuture = client->initialize();
  REQUIRE(initializeFuture.wait_for(std::chrono::seconds {30}) == std::future_status::ready);
  REQUIRE_NOTHROW(initializeFuture.get());

  const auto negotiated = client->negotiatedProtocolVersion();
  REQUIRE(negotiated.has_value());
  REQUIRE(*negotiated == expectedNegotiated);

  const auto parameters = client->negotiatedParameters();
  REQUIRE(parameters.has_value());
  REQUIRE(parameters->protocolVersion() == expectedNegotiated);
  const auto supported = client->supportedProtocolVersions();
  REQUIRE(std::find(supported.begin(), supported.end(), expectedNegotiated) != supported.end());

  if (headerState != nullptr)
  {
    // Header surface (legacy): the transport captures the MCP-Session-Id from
    // the initialize response and replays it; the SDK server does not emit
    // MCP-Protocol-Version on responses, so the version header state stays
    // empty on the legacy path (session lookup infers the version instead).
    if (assertSessionId)
    {
      const auto sessionId = headerState->sessionId();
      REQUIRE(sessionId.has_value());
      REQUIRE_FALSE(sessionId->empty());
    }
    else
    {
      REQUIRE_FALSE(headerState->sessionId().has_value());
    }
  }

  mcp::client::ListToolsResult toolsResult;
  REQUIRE_NOTHROW(toolsResult = client->listTools());
  REQUIRE(toolsResult.tools.size() >= 1);
  REQUIRE(toolsResult.cacheControl.ttl == std::chrono::milliseconds {0});
  REQUIRE(toolsResult.cacheControl.scope == mcp::server::CacheScope::kPrivate);
}

/// Stateless lane surface: no initialize handshake, the client's lazy
/// server/discover probe resolved to the stateless mode, and a modern
/// tools/list round trip at the 2026-07-28 revision. No session may be
/// captured on HTTP.
auto assertStatelessLaneSurface(const std::shared_ptr<mcp::client::Client> &client, const std::shared_ptr<mcp::transport::http::SharedHeaderState> &headerState = nullptr) -> void
{
  // The first request triggers the lazy server/discover probe; against this
  // dual-era SDK's server the probe succeeds and the client stays stateless.
  mcp::client::ListToolsResult toolsResult;
  REQUIRE_NOTHROW(toolsResult = client->listTools());
  REQUIRE(toolsResult.tools.size() >= 1);

  // Modern tools/call round trip at the 2026-07-28 revision.
  mcp::server::CallToolResult callResult;
  REQUIRE_NOTHROW(callResult = client->callTool("echo", mcp::jsonrpc::JsonValue::object()));
  REQUIRE(callResult.content.is_array());
  REQUIRE(callResult.content.size() >= 1);

  REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);
  const auto selectedVersion = client->selectedProtocolVersion();
  REQUIRE(selectedVersion.has_value());
  REQUIRE(*selectedVersion == kModernRevision);
  REQUIRE_FALSE(client->negotiatedProtocolVersion().has_value());

  if (headerState != nullptr)
  {
    // Header surface (stateless): after the probe the client syncs the
    // MCP-Protocol-Version header state to the selected revision for every
    // subsequent request; modern peers never capture a session id.
    REQUIRE_FALSE(headerState->sessionId().has_value());
    const auto headerVersion = headerState->negotiatedProtocolVersion();
    REQUIRE(headerVersion.has_value());
    REQUIRE(*headerVersion == kModernRevision);
  }
}

/// Legacy client against a modern-only server: the wire-level initialize
/// response arrives (the negotiation completes), but the genuinely legacy
/// client cannot adopt the negotiated 2026-07-28 revision. The client resets
/// to kCreated (the LifecycleError is reported through the error reporter,
/// not thrown to the caller), so the observable contract is: no negotiated
/// version and every subsequent request is lifecycle-rejected.
auto assertInitializeUnsupported(const std::shared_ptr<mcp::client::Client> &client) -> void
{
  auto initializeFuture = client->initialize();
  REQUIRE(initializeFuture.wait_for(std::chrono::seconds {30}) == std::future_status::ready);
  REQUIRE_NOTHROW(initializeFuture.get());

  // The incompatible negotiation was never adopted: no version is negotiated
  // (the session reset to kCreated).
  REQUIRE_FALSE(client->negotiatedProtocolVersion().has_value());

  // And the client cannot proceed: tools/list is lifecycle-rejected until a
  // negotiable handshake completes.
  REQUIRE_THROWS(client->listTools());
}

// ---------------------------------------------------------------------------
// Per-transport lane drivers.
// ---------------------------------------------------------------------------

auto runLegacyStdioLane(const Lane &lane) -> void
{
  auto client = makeLaneClient(lane);
  mcp::transport::StdioClientOptions options;
  options.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  options.arguments = {"--server-revision", std::string(lane.serverRevision)};
  REQUIRE_NOTHROW(client->connectStdio(std::move(options)));
  client->start();

  const auto expected = mcp::test::matrix::expectedNegotiatedProtocolVersion(lane.clientRevision, {std::string(lane.serverRevision)});
  REQUIRE(expected.has_value());
  assertLegacyLaneSurface(client, *expected);
  client->stop();
}

auto runLegacyStreamableLane(const Lane &lane) -> void
{
  mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
  auto &endpoint = runnerOptions.transportOptions.http.endpoint;
  endpoint.path = "/mcp";
  endpoint.bindAddress = "127.0.0.1";
  endpoint.bindLocalhostOnly = true;
  endpoint.port = 0;
  // Pin the transport's supported set to the lane's server revision so the
  // post-initialize MCP-Protocol-Version header validation matches the lane.
  runnerOptions.transportOptions.http.supportedProtocolVersions = {std::string(lane.serverRevision)};
  // Legacy HTTP lanes are sessionful: require MCP-Session-Id capture/replay;
  // the completed round trip proves the session machine works at the lane's
  // negotiated revision.
  runnerOptions.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner([lane] { return makeMatrixServer(lane.serverRevision); }, std::move(runnerOptions));
  REQUIRE_NOTHROW(runner.start());

  const auto headerState = std::make_shared<mcp::transport::http::SharedHeaderState>();
  auto client = makeLaneClient(lane);
  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  clientOptions.headerState = headerState;
  REQUIRE_NOTHROW(client->connectHttp(std::move(clientOptions)));
  client->start();

  const auto expected = mcp::test::matrix::expectedNegotiatedProtocolVersion(lane.clientRevision, {std::string(lane.serverRevision)});
  REQUIRE(expected.has_value());
  assertLegacyLaneSurface(client, *expected, headerState, /*assertSessionId=*/true);
  client->stop();
}

auto runHttpSseLane(const Lane &lane) -> void
{
  REQUIRE(lane.expectation == LaneExpectation::kLegacyInterop);

  mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
  auto &endpoint = runnerOptions.transportOptions.http.endpoint;
  // The modern streamable endpoint is parked on an unused path so the
  // legacy-era client's POST to /mcp is refused and it falls back to the
  // opt-in legacy HTTP+SSE endpoints (/rpc POST, /events GET).
  endpoint.path = "/modern-unused";
  endpoint.bindAddress = "127.0.0.1";
  endpoint.bindLocalhostOnly = true;
  endpoint.port = 0;
  runnerOptions.transportOptions.http.supportedProtocolVersions = {std::string(lane.serverRevision)};
  runnerOptions.transportOptions.enableLegacyHttpSseCompatibility = true;

  mcp::server::StreamableHttpServerRunner runner([lane] { return makeMatrixServer(lane.serverRevision); }, std::move(runnerOptions));
  REQUIRE_NOTHROW(runner.start());

  const auto headerState = std::make_shared<mcp::transport::http::SharedHeaderState>();
  auto client = makeLaneClient(lane);
  mcp::transport::http::HttpClientOptions clientOptions;
  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort());
  clientOptions.endpointUrl = baseUrl + "/mcp";
  clientOptions.headerState = headerState;
  clientOptions.enableLegacyHttpSseFallback = true;
  clientOptions.legacyFallbackPostPath = baseUrl + "/rpc";
  clientOptions.legacyFallbackSsePath = baseUrl + "/events";
  REQUIRE_NOTHROW(client->connectHttp(std::move(clientOptions)));
  client->start();

  // HTTP+SSE lanes are legacy-only (2024-11-05 / 2025-03-26 peers); the
  // legacy transport predates MCP-Session-Id, so sessions must be absent.
  assertLegacyLaneSurface(client,
                          *mcp::test::matrix::expectedNegotiatedProtocolVersion(lane.clientRevision, {std::string(lane.serverRevision)}),
                          headerState,
                          /*assertSessionId=*/false);
  client->stop();
}

/// Modern-client lane (kDiscoverAndFallback or kStatelessInterop) over stdio.
/// Against this dual-era SDK's server the lazy server/discover probe
/// succeeds, so the lane interoperates statelessly at 2026-07-28.
auto runStatelessStdioLane(const Lane &lane) -> void
{
  auto client = makeLaneClient(lane);
  mcp::transport::StdioClientOptions options;
  options.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  options.arguments = {"--server-revision", std::string(lane.serverRevision)};
  REQUIRE_NOTHROW(client->connectStdio(std::move(options)));
  client->start();
  assertStatelessLaneSurface(client);
  client->stop();
}

/// Modern-client lane (kDiscoverAndFallback or kStatelessInterop) over
/// Streamable HTTP. Stateless wire shape: no sessions, no GET listen.
auto runStatelessStreamableLane(const Lane &lane) -> void
{
  mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
  auto &endpoint = runnerOptions.transportOptions.http.endpoint;
  endpoint.path = "/mcp";
  endpoint.bindAddress = "127.0.0.1";
  endpoint.bindLocalhostOnly = true;
  endpoint.port = 0;
  runnerOptions.transportOptions.http.supportedProtocolVersions = {std::string(kModernRevision)};
  // Stateless modern traffic never uses sessions or GET streams.
  runnerOptions.transportOptions.http.requireSessionId = false;
  runnerOptions.transportOptions.allowGetSse = false;

  mcp::server::StreamableHttpServerRunner runner([lane] { return makeMatrixServer(lane.serverRevision); }, std::move(runnerOptions));
  REQUIRE_NOTHROW(runner.start());

  const auto headerState = std::make_shared<mcp::transport::http::SharedHeaderState>();
  auto client = makeLaneClient(lane);
  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  clientOptions.headerState = headerState;
  REQUIRE_NOTHROW(client->connectHttp(std::move(clientOptions)));
  client->start();
  assertStatelessLaneSurface(client, headerState);
  client->stop();
}

/// Legacy client against a 2026-07-28-only server (kUnsupportedVersion) over
/// stdio: the real server negotiates 2026-07-28 and the genuinely legacy
/// client must reject the handshake.
auto runUnsupportedVersionStdioLane(const Lane &lane) -> void
{
  auto client = makeLaneClient(lane);
  mcp::transport::StdioClientOptions options;
  options.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  options.arguments = {"--server-revision", std::string(kModernRevision)};
  REQUIRE_NOTHROW(client->connectStdio(std::move(options)));
  client->start();
  assertInitializeUnsupported(client);
  client->stop();
}

/// Legacy client against a 2026-07-28-only server (kUnsupportedVersion) over
/// Streamable HTTP: same incompatible negotiation through the real runner.
auto runUnsupportedVersionStreamableLane(const Lane &lane) -> void
{
  mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
  auto &endpoint = runnerOptions.transportOptions.http.endpoint;
  endpoint.path = "/mcp";
  endpoint.bindAddress = "127.0.0.1";
  endpoint.bindLocalhostOnly = true;
  endpoint.port = 0;
  runnerOptions.transportOptions.http.supportedProtocolVersions = {std::string(kModernRevision)};
  runnerOptions.transportOptions.http.requireSessionId = false;

  mcp::server::StreamableHttpServerRunner runner([] { return makeMatrixServer(kModernRevision); }, std::move(runnerOptions));
  REQUIRE_NOTHROW(runner.start());

  auto client = makeLaneClient(lane);
  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  REQUIRE_NOTHROW(client->connectHttp(std::move(clientOptions)));
  client->start();
  assertInitializeUnsupported(client);
  client->stop();
}

auto runLane(const Lane &lane) -> void
{
  if (lane.transport == "stdio")
  {
    switch (lane.expectation)
    {
      case LaneExpectation::kStatelessInterop:
      case LaneExpectation::kDiscoverAndFallback:
        runStatelessStdioLane(lane);
        return;
      case LaneExpectation::kUnsupportedVersion:
        runUnsupportedVersionStdioLane(lane);
        return;
      case LaneExpectation::kLegacyInterop:
        runLegacyStdioLane(lane);
        return;
    }
  }
  else if (lane.transport == "streamable_http")
  {
    switch (lane.expectation)
    {
      case LaneExpectation::kStatelessInterop:
      case LaneExpectation::kDiscoverAndFallback:
        runStatelessStreamableLane(lane);
        return;
      case LaneExpectation::kUnsupportedVersion:
        runUnsupportedVersionStreamableLane(lane);
        return;
      case LaneExpectation::kLegacyInterop:
        runLegacyStreamableLane(lane);
        return;
    }
  }
  else
  {
    REQUIRE(lane.transport == "http_sse");
    runHttpSseLane(lane);
  }
}

}  // namespace

// ===========================================================================
// Model tests: profiles, deltas, and the deterministic 45-lane computation.
// ===========================================================================

TEST_CASE("revision profiles cover all five revisions with unique ranks", "[conformance][revision_matrix][profiles]")
{
  REQUIRE(mcp::test::matrix::kRevisionProfiles.size() == 5);

  std::set<std::string_view> ids;
  std::set<std::size_t> ranks;
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    REQUIRE_FALSE(profile.id.empty());
    INFO("duplicate revision id: " << profile.id);
    REQUIRE(ids.insert(profile.id).second);
    INFO("duplicate rank: " << profile.rank);
    REQUIRE(ranks.insert(profile.rank).second);
  }

  // The five wire ids are pinned by the compatibility contract.
  REQUIRE(ids == std::set<std::string_view>({"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25", "2026-07-28"}));

  // Evolution order must be chronological so lane ordering is unambiguous.
  REQUIRE(mcp::test::matrix::kRevisionProfiles[0].id == "2024-11-05");
  REQUIRE(mcp::test::matrix::kRevisionProfiles[4].id == "2026-07-28");
  for (std::size_t i = 1; i < mcp::test::matrix::kRevisionProfiles.size(); ++i)
  {
    REQUIRE(mcp::test::matrix::kRevisionProfiles[i].rank > mcp::test::matrix::kRevisionProfiles[i - 1].rank);
  }
}

TEST_CASE("revision eras classify exactly one modern revision", "[conformance][revision_matrix][profiles]")
{
  std::size_t modernCount = 0;
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    if (profile.era == ProtocolEra::kModern)
    {
      ++modernCount;
      REQUIRE(profile.id == mcp::test::matrix::kModernRevisionId);
      REQUIRE(profile.rank == mcp::test::matrix::kRevisionProfiles.size() - 1);
    }
    else
    {
      REQUIRE(profile.era == ProtocolEra::kLegacy);
    }
  }
  REQUIRE(modernCount == 1);
}

TEST_CASE("revision deltas are encoded as data, not code", "[conformance][revision_matrix][profiles]")
{
  const auto &revisionOf = [](std::string_view id) -> const RevisionProfile & { return mcp::test::matrix::findRevision(id); };

  // JSON-RPC batching was defined in exactly 2025-03-26 (removed 2025-06-18).
  REQUIRE(revisionOf("2025-03-26").jsonRpcBatching);
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    if (profile.id != "2025-03-26")
    {
      INFO("batching flag on " << profile.id);
      REQUIRE_FALSE(profile.jsonRpcBatching);
    }
  }

  // MCP-Protocol-Version: exists from 2025-03-26, MUST-carry from 2025-06-18.
  REQUIRE_FALSE(revisionOf("2024-11-05").versionHeaderDefined);
  REQUIRE(revisionOf("2025-03-26").versionHeaderDefined);
  REQUIRE_FALSE(revisionOf("2025-03-26").versionHeaderRequired);
  REQUIRE(revisionOf("2025-06-18").versionHeaderRequired);
  REQUIRE(revisionOf("2025-11-25").versionHeaderRequired);
  REQUIRE(revisionOf("2026-07-28").versionHeaderRequired);

  // SSE event-id resumability exists in exactly 2025-11-25.
  REQUIRE(revisionOf("2025-11-25").sseResumability);
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    if (profile.id != "2025-11-25")
    {
      INFO("resumability flag on " << profile.id);
      REQUIRE_FALSE(profile.sseResumability);
    }
  }

  // Sessionful semantics end with the stateless core.
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    if (profile.era == ProtocolEra::kModern)
    {
      REQUIRE_FALSE(profile.sessionful);
      REQUIRE(profile.stateless);
    }
    else
    {
      REQUIRE(profile.sessionful);
      REQUIRE_FALSE(profile.stateless);
    }
  }
}

TEST_CASE("transport availability follows the revision table", "[conformance][revision_matrix][profiles]")
{
  REQUIRE(revisionCountInTransport("stdio") == 5);
  REQUIRE(revisionCountInTransport("streamable_http") == 4);
  REQUIRE(revisionCountInTransport("http_sse") == 2);

  // stdio: all five revisions.
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    REQUIRE(transportCarries("stdio", profile.id));
  }

  // Streamable HTTP: 2025-03-26 and later; 2024-11-05 predates the transport.
  REQUIRE_FALSE(transportCarries("streamable_http", "2024-11-05"));
  REQUIRE(transportCarries("streamable_http", "2025-03-26"));
  REQUIRE(transportCarries("streamable_http", "2026-07-28"));

  // Legacy HTTP+SSE: only 2024-11-05 / 2025-03-26 peers.
  REQUIRE(transportCarries("http_sse", "2024-11-05"));
  REQUIRE(transportCarries("http_sse", "2025-03-26"));
  REQUIRE_FALSE(transportCarries("http_sse", "2025-06-18"));
  REQUIRE_FALSE(transportCarries("http_sse", "2025-11-25"));
  REQUIRE_FALSE(transportCarries("http_sse", "2026-07-28"));

  // Transport revision lists must be ascending by profile rank (deterministic
  // lane ordering contract).
  for (const auto &transport : mcp::test::matrix::kTransportProfiles)
  {
    for (std::size_t i = 1; i < transport.revisionCount; ++i)
    {
      REQUIRE(mcp::test::matrix::findRevision(transport.revisions[i]).rank > mcp::test::matrix::findRevision(transport.revisions[i - 1]).rank);
    }
  }
}

TEST_CASE("matrix computes exactly 45 lanes deterministically", "[conformance][revision_matrix][lanes]")
{
  REQUIRE(mcp::test::matrix::kLaneCount == 45);
  REQUIRE(mcp::test::matrix::kMatrixLanes.size() == 45);

  // Per-transport arithmetic: stdio 5x5 + Streamable HTTP 4x4 + HTTP+SSE 2x2.
  std::size_t stdioLanes = 0;
  std::size_t streamableHttpLanes = 0;
  std::size_t httpSseLanes = 0;
  for (const auto &lane : mcp::test::matrix::kMatrixLanes)
  {
    if (lane.transport == "stdio")
    {
      ++stdioLanes;
    }
    else if (lane.transport == "streamable_http")
    {
      ++streamableHttpLanes;
    }
    else
    {
      REQUIRE(lane.transport == "http_sse");
      ++httpSseLanes;
    }
  }
  REQUIRE(stdioLanes == 25);
  REQUIRE(streamableHttpLanes == 16);
  REQUIRE(httpSseLanes == 4);

  // No duplicate (transport, client, server) triples.
  std::set<std::string> laneIds;
  for (const auto &lane : mcp::test::matrix::kMatrixLanes)
  {
    INFO("duplicate lane: " << mcp::test::matrix::laneId(lane));
    REQUIRE(laneIds.insert(mcp::test::matrix::laneId(lane)).second);
    REQUIRE(lane.index == static_cast<std::size_t>(&lane - mcp::test::matrix::kMatrixLanes.data()));
  }

  // Ordering contract: lanes are grouped by transport, then by ascending
  // client revision rank, then by ascending server revision rank. Spot-check
  // the first lanes of each transport group and the final lane.
  REQUIRE(mcp::test::matrix::laneId(mcp::test::matrix::kMatrixLanes[0]) == "stdio/2024-11-05_x_2024-11-05");
  REQUIRE(mcp::test::matrix::laneId(mcp::test::matrix::kMatrixLanes[1]) == "stdio/2024-11-05_x_2025-03-26");
  REQUIRE(mcp::test::matrix::laneId(mcp::test::matrix::kMatrixLanes[25]) == "streamable_http/2025-03-26_x_2025-03-26");
  REQUIRE(mcp::test::matrix::laneId(mcp::test::matrix::kMatrixLanes[41]) == "http_sse/2024-11-05_x_2024-11-05");
  REQUIRE(mcp::test::matrix::laneId(mcp::test::matrix::kMatrixLanes[44]) == "http_sse/2025-03-26_x_2025-03-26");

  // Same-revision (client == server) lanes exist for every revision:
  // old-old regression pins for the four legacy revisions, new-new for the
  // modern revision.
  for (const auto &profile : mcp::test::matrix::kRevisionProfiles)
  {
    const auto &lane = mcp::test::matrix::findLane("stdio", profile.id, profile.id);
    REQUIRE(lane.expectation != LaneExpectation::kUnsupportedVersion);
  }
}

TEST_CASE("every lane has an explicit, era-derived expectation", "[conformance][revision_matrix][lanes]")
{
  std::size_t legacyInterop = 0;
  std::size_t discoverAndFallback = 0;
  std::size_t unsupportedVersion = 0;
  std::size_t statelessInterop = 0;

  for (const auto &lane : mcp::test::matrix::kMatrixLanes)
  {
    // Era fields must match the profile data (consistency, not restated).
    REQUIRE(lane.clientEra == mcp::test::matrix::findRevision(lane.clientRevision).era);
    REQUIRE(lane.serverEra == mcp::test::matrix::findRevision(lane.serverRevision).era);

    switch (lane.expectation)
    {
      case LaneExpectation::kLegacyInterop:
        REQUIRE(lane.clientEra == ProtocolEra::kLegacy);
        REQUIRE(lane.serverEra == ProtocolEra::kLegacy);
        ++legacyInterop;
        break;
      case LaneExpectation::kDiscoverAndFallback:
        REQUIRE(lane.clientEra == ProtocolEra::kModern);
        REQUIRE(lane.serverEra == ProtocolEra::kLegacy);
        ++discoverAndFallback;
        break;
      case LaneExpectation::kUnsupportedVersion:
        REQUIRE(lane.clientEra == ProtocolEra::kLegacy);
        REQUIRE(lane.serverEra == ProtocolEra::kModern);
        ++unsupportedVersion;
        break;
      case LaneExpectation::kStatelessInterop:
        REQUIRE(lane.clientEra == ProtocolEra::kModern);
        REQUIRE(lane.serverEra == ProtocolEra::kModern);
        ++statelessInterop;
        break;
    }
  }

  // 4x4 + 3x3 + 2x2 = 29 legacy/legacy; 4 + 3 = 7 modern-client fallbacks;
  // 4 + 3 = 7 legacy-client rejections; 1 + 1 = 2 stateless pairs.
  REQUIRE(legacyInterop == 29);
  REQUIRE(discoverAndFallback == 7);
  REQUIRE(unsupportedVersion == 7);
  REQUIRE(statelessInterop == 2);

  // Both roles appear for every era pair: same count of NL and LM lanes.
  REQUIRE(discoverAndFallback == unsupportedVersion);
}

TEST_CASE("every modern lane exists on an appropriate transport for both roles", "[conformance][revision_matrix][lanes]")
{
  // Modern server role: legacy client against 2026-07-28 server on stdio and
  // Streamable HTTP (spec: stateless servers answer -32022 to legacy peers).
  REQUIRE(mcp::test::matrix::findLane("stdio", "2025-11-25", "2026-07-28").expectation == LaneExpectation::kUnsupportedVersion);
  REQUIRE(mcp::test::matrix::findLane("streamable_http", "2025-11-25", "2026-07-28").expectation == LaneExpectation::kUnsupportedVersion);
  REQUIRE(mcp::test::matrix::findLane("stdio", "2024-11-05", "2026-07-28").expectation == LaneExpectation::kUnsupportedVersion);

  // Modern client role: 2026-07-28 client against every legacy revision on
  // stdio and against 2025-03-26..2025-11-25 on Streamable HTTP.
  REQUIRE(mcp::test::matrix::findLane("stdio", "2026-07-28", "2025-11-25").expectation == LaneExpectation::kDiscoverAndFallback);
  REQUIRE(mcp::test::matrix::findLane("stdio", "2026-07-28", "2024-11-05").expectation == LaneExpectation::kDiscoverAndFallback);
  REQUIRE(mcp::test::matrix::findLane("streamable_http", "2026-07-28", "2025-11-25").expectation == LaneExpectation::kDiscoverAndFallback);
  REQUIRE(mcp::test::matrix::findLane("streamable_http", "2026-07-28", "2025-03-26").expectation == LaneExpectation::kDiscoverAndFallback);

  // The incompatible negotiation (legacy client / modern server) stays in
  // the matrix with its explicit expected outcome instead of disappearing.
  const auto &legacyClientModernServer = mcp::test::matrix::findLane("stdio", "2025-06-18", "2026-07-28");
  REQUIRE(legacyClientModernServer.expectation == LaneExpectation::kUnsupportedVersion);
}

TEST_CASE("negotiated version follows the selection-rule mirror", "[conformance][revision_matrix][negotiation]")
{
  using mcp::test::matrix::expectedNegotiatedProtocolVersion;

  // Proposal accepted when the server supports it.
  REQUIRE(expectedNegotiatedProtocolVersion("2025-11-25", {"2025-11-25", "2026-07-28"}) == std::optional<std::string> {"2025-11-25"});
  REQUIRE(expectedNegotiatedProtocolVersion("2026-07-28", {"2026-07-28"}) == std::optional<std::string> {"2026-07-28"});

  // Otherwise the newest supported revision is negotiated (chronological
  // order == lexicographic order for YYYY-MM-DD revision strings).
  REQUIRE(expectedNegotiatedProtocolVersion("2026-07-28", {"2025-06-18", "2025-11-25"}) == std::optional<std::string> {"2025-11-25"});
  REQUIRE(expectedNegotiatedProtocolVersion("2024-11-05", {"2025-03-26", "2025-06-18"}) == std::optional<std::string> {"2025-06-18"});

  // Empty supported set: no negotiation possible.
  REQUIRE_FALSE(expectedNegotiatedProtocolVersion("2025-11-25", {}).has_value());

  // Every lane's singleton server set negotiates exactly the server revision.
  for (const auto &lane : mcp::test::matrix::kMatrixLanes)
  {
    const auto expected = expectedNegotiatedProtocolVersion(lane.clientRevision, {std::string(lane.serverRevision)});
    REQUIRE(expected.has_value());
    REQUIRE(*expected == lane.serverRevision);
  }
}

// ===========================================================================
// Executable lane driver: every lane runs against real SDK objects and
// transports, branching on its era-derived expectation.
// ===========================================================================

/// Coverage-mode lane filtering (MCP_SDK_PROTOCOL_MODE).
///
/// The per-mode coverage gate runs this executable twice: once under
/// MCP_SDK_PROTOCOL_MODE=legacy (only legacy-era interop lanes) and once
/// under MCP_SDK_PROTOCOL_MODE=2026-07-28 (only lanes involving the modern
/// era: modern-client discover-and-fallback, legacy-client rejection of a
/// modern server, and stateless interop). This keeps the two gate runs
/// mode-isolated instead of measuring the same 45 lanes twice. Absent or
/// unknown values run the full deterministic 45-lane matrix (the default
/// contract of this suite). The model/invariant test cases above are
/// mode-neutral and always run.
[[nodiscard]] auto coverageLaneEnabled(const Lane &lane) -> bool
{
  const char *rawMode = std::getenv("MCP_SDK_PROTOCOL_MODE");
  const std::string_view mode = rawMode == nullptr ? std::string_view {} : std::string_view {rawMode};
  if (mode == "legacy")
  {
    return lane.expectation == LaneExpectation::kLegacyInterop;
  }
  if (mode == "2026-07-28")
  {
    return lane.expectation == LaneExpectation::kDiscoverAndFallback || lane.expectation == LaneExpectation::kUnsupportedVersion
      || lane.expectation == LaneExpectation::kStatelessInterop;
  }
  return true;
}

TEST_CASE("revision matrix executes all 45 lanes", "[conformance][revision_matrix][lanes][executable]")
{
  const char *rawMode = std::getenv("MCP_SDK_PROTOCOL_MODE");
  INFO("coverage lane filter: MCP_SDK_PROTOCOL_MODE=" << (rawMode == nullptr ? "(unset, all 45 lanes)" : rawMode));
  for (const auto &lane : mcp::test::matrix::kMatrixLanes)
  {
    if (!coverageLaneEnabled(lane))
    {
      WARN("lane skipped under MCP_SDK_PROTOCOL_MODE: " << mcp::test::matrix::laneId(lane));
      continue;
    }
    SECTION(mcp::test::matrix::laneId(lane))
    {
      INFO("expectation: " << (lane.expectation == LaneExpectation::kLegacyInterop           ? "legacy interop"
                                 : lane.expectation == LaneExpectation::kDiscoverAndFallback ? "discover+fallback (dual-era stateless interop)"
                                 : lane.expectation == LaneExpectation::kUnsupportedVersion  ? "unsupported version (client rejects 2026-07-28)"
                                                                                             : "stateless interop"));
      runLane(lane);
    }
  }
}
