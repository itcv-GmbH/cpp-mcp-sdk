// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <algorithm>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/client/client_protocol_mode.hpp"

#include "client/client_core.hpp"
#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "mcp/client/client_initialize_configuration.hpp"
#include "mcp/client/discover_result.hpp"
#include "mcp/client/unsupported_protocol_version_error.hpp"
#include "mcp/detail/initialize_codec.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/client_capabilities.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/negotiated_parameters.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/transport/http/shared_header_state.hpp"
#include "mcp/transport/transport.hpp"

namespace mcp::client
{
using detail::AuthorizationFailure;
using detail::parseDiscoverResult;

// JSON-RPC error data for an exception message: strings as is, anything else
// serialized; cut at kMaxQuotedErrorDataBytes.
static auto quoteErrorData(const jsonrpc::JsonValue &data) -> std::string
{
  std::string text = data.is_string() ? data.as<std::string>() : data.to_string();
  if (text.size() > kMaxQuotedErrorDataBytes)
  {
    text.resize(kMaxQuotedErrorDataBytes);
    text += "...";
  }

  return text;
}

// Highest version usable in a legacy initialize handshake. The stateless
// revision (2026-07-28) is excluded: it defines no initialize/initialized
// handshake, so proposing it would break exact legacy behavior.
static auto latestLegacySupportedVersion(const std::vector<std::string> &supportedVersions) -> std::string
{
  std::string best;
  for (const auto &version : supportedVersions)
  {
    if (version == kStatelessProtocolVersion)
    {
      continue;
    }

    if (best.empty() || version > best)
    {
      best = version;
    }
  }

  if (best.empty())
  {
    return std::string(sdk::kProtocolVersion20251125);
  }

  return best;
}

// The revisions a stateless (2026-07-28 and later) exchange may select. The
// handshake-based revisions are left out: they have no per-request metadata, so
// a modern request or a -32022 retry must never be labelled with one. Revision
// names are ISO dates, which order as text.
static auto clientSupportedStatelessProtocolVersions() -> std::vector<std::string>
{
  std::vector<std::string> versions;
  for (const std::string_view version : sdk::kSupportedProtocolVersions)
  {
    if (version >= kStatelessProtocolVersion)
    {
      versions.emplace_back(version);
    }
  }

  return versions;
}

auto selectMutualProtocolVersion(const std::vector<std::string> &serverSupported, const std::vector<std::string> &clientSupported) -> std::optional<std::string>
{
  std::optional<std::string> best;
  for (const auto &version : serverSupported)
  {
    const bool clientHas = std::find(clientSupported.begin(), clientSupported.end(), version) != clientSupported.end();
    if (!clientHas)
    {
      continue;
    }

    if (!best.has_value() || version > *best)
    {
      best = version;
    }
  }

  return best;
}

// Extracts the server's advertised supported protocol versions from an
// UnsupportedProtocolVersionError (-32022) response body.
static auto errorSupportedVersions(const jsonrpc::Response &response) -> std::vector<std::string>
{
  std::vector<std::string> versions;
  if (!std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    return versions;
  }

  const auto &error = std::get<jsonrpc::ErrorResponse>(response).error;
  if (error.code != kUnsupportedProtocolVersionErrorCode || !error.data.has_value() || !error.data->is_object())
  {
    return versions;
  }

  const auto &data = *error.data;
  if (!data.contains("supported") || !data["supported"].is_array())
  {
    return versions;
  }

  for (const auto &versionJson : data["supported"].array_range())
  {
    if (versionJson.is_string())
    {
      versions.push_back(versionJson.as<std::string>());
    }
  }

  return versions;
}

auto Client::Core::setInitializeConfiguration(ClientInitializeConfiguration configuration) -> void
{
  ClientProtocolMode resolvedMode = ClientProtocolMode::kLegacy;
  {
    const std::scoped_lock lock(mutex_);
    initializeConfiguration_ = std::move(configuration);
    if (!declaredExtensions_.empty())
    {
      // declareExtension() declarations outlive a configuration change and
      // override the configuration's entry for the same id.
      lifecycle::session::ClientCapabilities capabilities = initializeConfiguration_.capabilities.value_or(lifecycle::session::ClientCapabilities {});
      for (const auto &[extensionId, settings] : declaredExtensions_)
      {
        capabilities.setExtension(extensionId, settings);
      }
      initializeConfiguration_.capabilities = std::move(capabilities);
    }

    if (!protocolModeExplicit_)
    {
      // A configuration whose protocolVersion is the stateless revision
      // selects kStateless unless setProtocolMode overrode it explicitly.
      const bool statelessConfigured = initializeConfiguration_.protocolVersion.has_value() && *initializeConfiguration_.protocolVersion == kStatelessProtocolVersion;
      const ClientProtocolMode nextMode = statelessConfigured ? ClientProtocolMode::kStateless : ClientProtocolMode::kLegacy;
      if (nextMode != protocolMode_)
      {
        protocolMode_ = nextMode;
        activeMode_ = nextMode;
        // Mode switch changes the result shape contract (resultType etc.):
        // cached results from the previous mode must not be replayed.
        resultCache_.clear();
        toolInputSchemas_.clear();
        discoveredServerCapabilities_.reset();
        if (nextMode == ClientProtocolMode::kStateless)
        {
          probeAttempted_ = false;
          activeProtocolVersion_ = std::string(kStatelessProtocolVersion);
        }
      }
    }

    resolvedMode = protocolMode_;
  }

  session_->setStatelessMode(resolvedMode == ClientProtocolMode::kStateless);
}

auto Client::Core::setProtocolMode(ClientProtocolMode mode) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    protocolModeExplicit_ = true;
    if (protocolMode_ == mode)
    {
      return;
    }

    protocolMode_ = mode;
    activeMode_ = mode;
    // Mode switch invalidates cached results (legacy results lack resultType
    // and must not satisfy modern validation).
    resultCache_.clear();
    toolInputSchemas_.clear();
    discoveredServerCapabilities_.reset();
    if (mode == ClientProtocolMode::kStateless)
    {
      // Allow a fresh probe: an earlier fallback may have classified the
      // peer as legacy, and the caller is now opting into stateless again.
      // It starts from the stateless revision, not from a version an earlier
      // -32022 retry selected.
      probeAttempted_ = false;
      activeProtocolVersion_ = std::string(kStatelessProtocolVersion);
    }
  }

  session_->setStatelessMode(mode == ClientProtocolMode::kStateless);
}

auto Client::Core::protocolMode() const noexcept -> ClientProtocolMode
{
  const std::scoped_lock lock(mutex_);
  return protocolMode_;
}

auto Client::Core::activeProtocolMode() const noexcept -> ClientProtocolMode
{
  const std::scoped_lock lock(mutex_);
  return activeMode_;
}

auto Client::Core::selectedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  {
    const std::scoped_lock lock(mutex_);
    if (activeMode_ == ClientProtocolMode::kStateless)
    {
      return std::string_view {activeProtocolVersion_};
    }
  }

  return session_->negotiatedProtocolVersion();
}

auto Client::Core::applyModernMeta(jsonrpc::Request &request, const lifecycle::session::RequestOptions &options) const -> void
{
  jsonrpc::JsonValue params = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  if (!params.is_object())
  {
    params = jsonrpc::JsonValue::object();
  }

  ClientInitializeConfiguration configuration;
  std::string activeVersion;
  {
    const std::scoped_lock lock(mutex_);
    configuration = initializeConfiguration_;
    activeVersion = activeProtocolVersion_;
  }

  jsonrpc::JsonValue meta = jsonrpc::JsonValue::object();
  meta[sdk::kMetaProtocolVersionKey] = activeVersion;
  meta[sdk::kMetaClientCapabilitiesKey] =
    configuration.capabilities.has_value() ? ::mcp::detail::clientCapabilitiesToJson(*configuration.capabilities) : jsonrpc::JsonValue::object();
  meta[sdk::kMetaClientInfoKey] = configuration.clientInfo.has_value()
    ? ::mcp::detail::implementationToJson(*configuration.clientInfo)
    : ::mcp::detail::implementationToJson(lifecycle::session::Implementation {std::string(kDefaultClientName), std::string(kSdkVersion)});
  if (options.logLevel.has_value())
  {
    meta[sdk::kMetaLogLevelKey] = *options.logLevel;
  }
  else if (configuration.logLevel.has_value())
  {
    meta[sdk::kMetaLogLevelKey] = *configuration.logLevel;
  }

  if (params.contains("_meta") && params["_meta"].is_object())
  {
    for (const auto &member : meta.object_range())
    {
      params["_meta"][member.key()] = member.value();
    }
  }
  else
  {
    params["_meta"] = std::move(meta);
  }

  // Last write wins for the version key: the selected protocol version always
  // reflects the current client state (a -32022 retry may have re-selected it
  // after this request was first built).
  params["_meta"][sdk::kMetaProtocolVersionKey] = activeVersion;

  request.params = std::move(params);
}

auto Client::Core::discover(lifecycle::session::RequestOptions options) -> DiscoverResult  // NOLINT(performance-unnecessary-value-param)
{
  try
  {
    return discoverPeer(std::move(options));
  }
  catch (const AuthorizationFailure &failure)
  {
    std::rethrow_exception(failure.cause());
  }
}

[[noreturn]] static auto throwDiscoverFailure(const std::string &requestedVersion, const jsonrpc::Response &response) -> void
{
  const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
  if (errorResponse.error.code == kUnsupportedProtocolVersionErrorCode)
  {
    // Confirmed modern server (recognized modern error) with no mutually
    // supported version: soft unsupported-version outcome. The typed
    // exception distinguishes this from a non-modern probe failure so the
    // caller never falls back to initialize against a modern peer.
    throw UnsupportedProtocolVersionError(requestedVersion, errorSupportedVersions(response));
  }

  std::string failure = "server/discover failed with code " + std::to_string(errorResponse.error.code) + ": " + errorResponse.error.message;
  if (errorResponse.error.data.has_value())
  {
    failure += " (" + quoteErrorData(*errorResponse.error.data) + ")";
  }

  throw std::runtime_error(failure + " (legacy server; fall back to the initialize handshake)");
}

auto Client::Core::sendDiscoverRequest(const lifecycle::session::RequestOptions &options, const std::shared_ptr<transport::http::SharedHeaderState> &headerState)
  -> std::pair<std::string, jsonrpc::Response>
{
  std::string requestedVersion;
  {
    const std::scoped_lock lock(mutex_);
    requestedVersion = activeProtocolVersion_;
  }

  // The probe itself must be a well-formed modern HTTP request, whatever mode
  // the client is in: push the requested version into the shared header state
  // up front so MCP-Protocol-Version and the Mcp-Method routing headers are
  // emitted. Without this a strict modern server rejects the probe at the
  // header layer and the peer is misclassified as legacy.
  if (headerState)
  {
    headerState->setProtocolVersion(requestedVersion);
  }

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::string(kServerDiscoverMethod);
  request.params = jsonrpc::JsonValue::object();
  applyModernMeta(request, options);

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = options.timeout;
  outboundOptions.cancelOnTimeout = options.cancelOnTimeout;
  const jsonrpc::RequestId requestId = request.id;
  auto responseFuture = router_.sendRequest(jsonrpc::RequestContext(), std::move(request), std::move(outboundOptions));
  jsonrpc::Response response = responseFuture.get();
  if (std::exception_ptr failure = takeAuthorizationFailure(requestId); failure != nullptr)
  {
    throw AuthorizationFailure(std::move(failure));
  }

  return {std::move(requestedVersion), std::move(response)};
}

auto Client::Core::adoptDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult
{
  DiscoverResult parsed = parseDiscoverResult(result);

  {
    const std::scoped_lock lock(mutex_);
    activeMode_ = ClientProtocolMode::kStateless;
    probeAttempted_ = true;
    const auto listedVersion = std::find(parsed.supportedVersions.begin(), parsed.supportedVersions.end(), activeProtocolVersion_);
    if (listedVersion == parsed.supportedVersions.end())
    {
      const auto mutual = selectMutualProtocolVersion(parsed.supportedVersions, clientSupportedStatelessProtocolVersions());
      if (mutual.has_value())
      {
        activeProtocolVersion_ = *mutual;
      }
    }
    discoveredServerCapabilities_ = parsed.capabilities;
  }

  syncHttpProtocolVersionHeader();
  session_->setStatelessMode(/*enabled=*/true);
  return parsed;
}

auto Client::Core::discoverPeer(lifecycle::session::RequestOptions options) -> DiscoverResult  // NOLINT(performance-unnecessary-value-param)
{
  std::shared_ptr<transport::http::SharedHeaderState> headerState;
  std::string initialVersion;
  {
    const std::scoped_lock lock(mutex_);
    headerState = httpHeaderState_;
    initialVersion = activeProtocolVersion_;
  }
  const std::optional<std::string> previousHeaderVersion = headerState ? headerState->negotiatedProtocolVersion() : std::nullopt;

  try
  {
    std::pair<std::string, jsonrpc::Response> exchange = sendDiscoverRequest(options, headerState);

    // Modern server, incompatible requested version (-32022): retry with a
    // mutually supported version (soft outcome — no lifecycle state is
    // corrupted). One retry only: a peer that names another version on every
    // answer must not keep the client probing.
    const std::optional<std::string> retryVersion = Client::Core::extractRetryVersion(exchange.second);
    if (retryVersion.has_value() && *retryVersion != exchange.first)
    {
      {
        const std::scoped_lock lock(mutex_);
        activeProtocolVersion_ = *retryVersion;
      }
      exchange = sendDiscoverRequest(options, headerState);
    }

    if (std::holds_alternative<jsonrpc::ErrorResponse>(exchange.second))
    {
      throwDiscoverFailure(exchange.first, exchange.second);
    }

    return adoptDiscoverResult(std::get<jsonrpc::SuccessResponse>(exchange.second).result);
  }
  catch (...)
  {
    // A probe that failed established nothing: a version its retry tried is
    // not kept. A client that is (still) in legacy mode also gets its legacy
    // header state back, so the pushed version does not label later requests.
    bool legacyActive = false;
    {
      const std::scoped_lock lock(mutex_);
      legacyActive = activeMode_ == ClientProtocolMode::kLegacy;
      activeProtocolVersion_ = initialVersion;
    }
    if (headerState)
    {
      headerState->setProtocolVersion(legacyActive ? previousHeaderVersion.value_or(std::string()) : initialVersion);
    }
    throw;
  }
}

auto Client::Core::claimProbeSlot(std::shared_ptr<transport::Transport> &transport, std::shared_ptr<std::promise<void>> &ownProbePromise) -> std::optional<ProbeGateOutcome>
{
  std::shared_ptr<transport::Transport> checkedRunningTransport;
  for (;;)
  {
    std::shared_ptr<transport::Transport> candidateTransport;
    std::shared_future<void> waitFuture;
    {
      const std::scoped_lock lock(mutex_);
      if (protocolMode_ != ClientProtocolMode::kStateless || activeMode_ != ClientProtocolMode::kStateless)
      {
        return ProbeGateOutcome::kProceed;
      }
      if (inFlightProbe_.valid())
      {
        if (inFlightProbeThread_.has_value() && *inFlightProbeThread_ == std::this_thread::get_id())
        {
          return ProbeGateOutcome::kProceed;
        }
        waitFuture = inFlightProbe_;
      }
      else if (probeAttempted_)
      {
        return ProbeGateOutcome::kProceed;
      }
      else if (!transport_)
      {
        return ProbeGateOutcome::kTransportNotAttached;
      }
      else if (checkedRunningTransport == transport_)
      {
        transport = transport_;
        ownProbePromise = std::make_shared<std::promise<void>>();
        inFlightProbe_ = ownProbePromise->get_future().share();
        inFlightProbeThread_ = std::this_thread::get_id();
      }
      else
      {
        candidateTransport = transport_;
      }
    }

    if (waitFuture.valid())
    {
      checkedRunningTransport.reset();
      waitFuture.get();
      continue;
    }

    if (ownProbePromise != nullptr)
    {
      return std::nullopt;
    }

    // Never publish a probe placeholder when the transport is not running
    // (e.g. before start() or after stop()): leave protocol mode intact and
    // let the caller fail with its normal not-running error path.
    if (!candidateTransport->isRunning())
    {
      return ProbeGateOutcome::kTransportNotRunning;
    }

    checkedRunningTransport = std::move(candidateTransport);
  }
}

auto Client::Core::resolveProtocolModeBeforeSend() -> ProbeGateOutcome
{
  // On stdio, a single readerLoop_ thread reads every response from the
  // subprocess. Blocking here for an in-flight probe (or starting discoverPeer)
  // would deadlock readerLoop_ for the full probe timeout and misclassify a
  // modern peer as legacy. Skipping leaves activeMode_/probeAttempted_ untouched
  // so the caller returns and readerLoop_ immediately delivers the probe reply.
  if (hasThreadRoleFor(this, ClientThreadRole::kStdioReader))
  {
    return ProbeGateOutcome::kProceed;
  }

  std::shared_ptr<transport::Transport> transport;
  std::shared_ptr<std::promise<void>> ownProbePromise;
  if (const auto immediate = claimProbeSlot(transport, ownProbePromise); immediate.has_value())
  {
    return *immediate;
  }

  class ProbeFinishGuard
  {
  public:
    ProbeFinishGuard(Core &client, std::shared_ptr<std::promise<void>> promise)
      : client_(client)
      , promise_(std::move(promise))
    {
    }

    ProbeFinishGuard(const ProbeFinishGuard &) = delete;
    auto operator=(const ProbeFinishGuard &) -> ProbeFinishGuard & = delete;
    ProbeFinishGuard(ProbeFinishGuard &&) = delete;
    auto operator=(ProbeFinishGuard &&) -> ProbeFinishGuard & = delete;

    ~ProbeFinishGuard() noexcept
    {
      try
      {
        settle(/*resolved=*/false, std::make_exception_ptr(std::runtime_error("server/discover probe aborted")));
      }
      catch (...)
      {
        suppressException();
      }
    }

    auto settle(bool resolved, std::exception_ptr failure = nullptr) -> void
    {
      if (settled_)
      {
        return;
      }
      settled_ = true;
      {
        const std::scoped_lock lock(client_.mutex_);
        client_.probeAttempted_ = resolved;
        client_.inFlightProbe_ = {};
        client_.inFlightProbeThread_.reset();
      }
      if (failure != nullptr)
      {
        promise_->set_exception(std::move(failure));
        return;
      }
      promise_->set_value();
    }

  private:
    Core &client_;
    std::shared_ptr<std::promise<void>> promise_;
    bool settled_ = false;
  };

  ProbeFinishGuard guard(*this, std::move(ownProbePromise));

  // If the transport stopped between the pre-publish check and publishing
  // inFlightProbe_, settle unresolved so waiting callers re-check and probe
  // themselves if the transport is running.
  if (!transport->isRunning())
  {
    guard.settle(/*resolved=*/false);
    return ProbeGateOutcome::kTransportNotRunning;
  }
  try
  {
    // Bounded probe: a silent legacy peer (no server/discover support) must
    // not hang the caller; the router turns the timeout into an error
    // response, which classifies as non-modern.
    lifecycle::session::RequestOptions probeOptions;
    probeOptions.timeout = kDiscoverProbeTimeout;
    probeOptions.cancelOnTimeout = true;
    static_cast<void>(discoverPeer(probeOptions));
    guard.settle(/*resolved=*/true);
  }
  catch (const AuthorizationFailure &failure)
  {
    // HTTP 401/403 or a token provider error says nothing about the server's
    // era: keep the 2026-07-28 mode and headers, leave the era unresolved so
    // the next request probes again, and report the failure to all waiters.
    guard.settle(/*resolved=*/false, failure.cause());
    std::rethrow_exception(failure.cause());
  }
  catch (const UnsupportedProtocolVersionError &)
  {
    // Confirmed MODERN peer with no mutually supported version: this is a
    // soft unsupported-version outcome, NOT a legacy signal. Stay stateless
    // — a modern server rejects the initialize handshake, so falling back
    // would poison the lifecycle. Individual requests surface -32022 as
    // ordinary error responses.
    session_->setStatelessMode(/*enabled=*/true);
    guard.settle(/*resolved=*/true);
  }
  catch (const std::exception &)
  {
    // If Client::stop() aborted the probe locally, do not misclassify as a
    // legacy peer: leave the era unresolved so callers hit the stopped-transport
    // error path cleanly.
    if (!asyncWorkEnabled_.load())
    {
      guard.settle(/*resolved=*/false);
      return ProbeGateOutcome::kTransportNotRunning;
    }
    // Legacy or unreachable peer: fall back to the initialize handshake
    // without corrupting lifecycle state (soft unsupported-version outcome).
    std::shared_ptr<transport::http::SharedHeaderState> headerState;
    {
      const std::scoped_lock lock(mutex_);
      activeMode_ = ClientProtocolMode::kLegacy;
      activeProtocolVersion_ = std::string(kStatelessProtocolVersion);
      discoveredServerCapabilities_.reset();
      headerState = httpHeaderState_;
    }

    // The failed modern probe seeded MCP-Protocol-Version. Clear it before
    // the legacy initialize request; otherwise the HTTP server classifies the
    // handshake as modern from the header alone.
    if (headerState)
    {
      // Preserve any captured legacy session id while removing only the
      // modern probe version; clear() would discard both pieces of state.
      headerState->setProtocolVersion({});
    }

    // Modern discovery temporarily disabled lifecycle enforcement; restore it
    // before the caller performs the legacy initialize handshake.
    session_->setStatelessMode(/*enabled=*/false);
    guard.settle(/*resolved=*/true);
  }

  return ProbeGateOutcome::kProceed;
}

auto Client::Core::ensureProtocolModeResolvedOrThrow() -> void
{
  const ProbeGateOutcome gate = resolveProtocolModeBeforeSend();
  if (gate == ProbeGateOutcome::kTransportNotAttached)
  {
    throw std::runtime_error("Client transport is not attached");
  }
  if (gate == ProbeGateOutcome::kTransportNotRunning)
  {
    throw std::runtime_error("Client transport must be running before sending messages");
  }
}

auto Client::Core::extractRetryVersion(const jsonrpc::Response &response) -> std::optional<std::string>
{
  return selectMutualProtocolVersion(errorSupportedVersions(response), clientSupportedStatelessProtocolVersions());
}

auto Client::Core::syncHttpProtocolVersionHeader() -> void
{
  std::shared_ptr<transport::http::SharedHeaderState> headerState;
  ClientProtocolMode activeMode = ClientProtocolMode::kLegacy;
  std::string activeVersion;
  {
    const std::scoped_lock lock(mutex_);
    headerState = httpHeaderState_;
    activeMode = activeMode_;
    activeVersion = activeProtocolVersion_;
  }

  if (headerState && activeMode == ClientProtocolMode::kStateless)
  {
    headerState->setProtocolVersion(activeVersion);
  }
}

auto Client::Core::isStatelessActive() const -> bool
{
  const std::scoped_lock lock(mutex_);
  return activeMode_ == ClientProtocolMode::kStateless;
}

auto Client::Core::initializeConfiguration() const -> ClientInitializeConfiguration
{
  const std::scoped_lock lock(mutex_);
  return initializeConfiguration_;
}

auto Client::Core::negotiatedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  return session_->negotiatedProtocolVersion();
}

auto Client::Core::negotiatedParameters() const -> std::optional<lifecycle::session::NegotiatedParameters>
{
  const auto &negotiated = session_->negotiatedParameters();
  if (!negotiated.has_value())
  {
    return std::nullopt;
  }

  return negotiated;
}

auto Client::Core::negotiatedClientCapabilities() const -> std::optional<lifecycle::session::ClientCapabilities>
{
  const auto negotiated = negotiatedParameters();
  if (!negotiated.has_value())
  {
    return std::nullopt;
  }

  return negotiated->clientCapabilities();
}

auto Client::Core::negotiatedServerCapabilities() const -> std::optional<lifecycle::session::ServerCapabilities>
{
  {
    const std::scoped_lock lock(mutex_);
    if (activeMode_ == ClientProtocolMode::kStateless && discoveredServerCapabilities_.has_value())
    {
      return discoveredServerCapabilities_;
    }
  }

  const auto negotiated = negotiatedParameters();
  if (!negotiated.has_value())
  {
    return std::nullopt;
  }

  return negotiated->serverCapabilities();
}

auto Client::Core::supportedProtocolVersions() const -> std::vector<std::string>
{
  return session_->supportedProtocolVersions();
}

auto Client::Core::applyInitializeDefaults(jsonrpc::Request &request) const -> void
{
  jsonrpc::JsonValue params = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  if (!params.is_object())
  {
    params = jsonrpc::JsonValue::object();
  }

  ClientInitializeConfiguration initializeConfiguration;
  {
    const std::scoped_lock lock(mutex_);
    initializeConfiguration = initializeConfiguration_;
  }

  if (!params.contains("protocolVersion") || !params["protocolVersion"].is_string())
  {
    if (initializeConfiguration.protocolVersion.has_value())
    {
      params["protocolVersion"] = *initializeConfiguration.protocolVersion;
    }
    else
    {
      params["protocolVersion"] = latestLegacySupportedVersion(session_->supportedProtocolVersions());
    }
  }

  if (!params.contains("capabilities") || !params["capabilities"].is_object())
  {
    if (initializeConfiguration.capabilities.has_value())
    {
      params["capabilities"] = ::mcp::detail::clientCapabilitiesToJson(*initializeConfiguration.capabilities);
    }
    else
    {
      params["capabilities"] = jsonrpc::JsonValue::object();
    }
  }

  if (!params.contains("clientInfo") || !params["clientInfo"].is_object())
  {
    if (initializeConfiguration.clientInfo.has_value())
    {
      params["clientInfo"] = ::mcp::detail::implementationToJson(*initializeConfiguration.clientInfo);
    }
    else
    {
      const lifecycle::session::Implementation clientInfo {std::string(kDefaultClientName), std::string(kSdkVersion)};
      params["clientInfo"] = ::mcp::detail::implementationToJson(clientInfo);
    }
  }

  request.params = std::move(params);
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
