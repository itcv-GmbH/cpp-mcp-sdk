#include <algorithm>
#include <cstddef>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/lifecycle/session.hpp"

#include <jsoncons/basic_json.hpp>

#include "mcp/detail/completion.hpp"
#include "mcp/detail/initialize_codec.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/router_options.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/client_capabilities.hpp"
#include "mcp/lifecycle/session/completions_capability.hpp"
#include "mcp/lifecycle/session/elicitation_capability.hpp"
#include "mcp/lifecycle/session/icon.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/lifecycle_error.hpp"
#include "mcp/lifecycle/session/logging_capability.hpp"
#include "mcp/lifecycle/session/negotiated_parameters.hpp"
#include "mcp/lifecycle/session/prompts_capability.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/lifecycle/session/resources_capability.hpp"
#include "mcp/lifecycle/session/response_callback.hpp"
#include "mcp/lifecycle/session/roots_capability.hpp"
#include "mcp/lifecycle/session/sampling_capability.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/lifecycle/session/session_options.hpp"
#include "mcp/lifecycle/session/session_role.hpp"
#include "mcp/lifecycle/session/session_state.hpp"
#include "mcp/lifecycle/session/tasks_capability.hpp"
#include "mcp/lifecycle/session/tools_capability.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/transport/transport.hpp"

namespace mcp::lifecycle
{

// Bring session types into lifecycle namespace for implementation
using namespace session;  // NOLINT(google-build-using-namespace)

static constexpr std::string_view kInitializeMethod = "initialize";
static constexpr std::string_view kPingMethod = "ping";
static constexpr std::string_view kLoggingSetLevelMethod = "logging/setLevel";
static constexpr std::string_view kNotificationInitialized = "notifications/initialized";
static constexpr std::string_view kNotificationMessage = "notifications/message";
static constexpr std::string_view kDefaultClientName = "mcp-cpp-client";
static constexpr std::string_view kDefaultServerName = "mcp-cpp-sdk";

static auto isVersionSupported(const std::vector<std::string> &supportedVersions, std::string_view version) -> bool
{
  return std::any_of(supportedVersions.begin(), supportedVersions.end(), [version](const std::string &supportedVersion) -> bool { return supportedVersion == version; });
}

static auto setExtensionEntry(std::optional<sdk::ExtensionsMap> &extensions, std::string identifier, jsoncons::json settings) -> void
{
  if (!sdk::isValidExtensionIdentifier(identifier))
  {
    throw std::invalid_argument("Invalid extension identifier: " + identifier);
  }

  if (!settings.is_object())
  {
    throw std::invalid_argument("Extension settings must be a JSON object");
  }

  if (!extensions.has_value())
  {
    extensions.emplace();
  }

  extensions->insert_or_assign(std::move(identifier), std::move(settings));
}

static auto removeExtensionEntry(std::optional<sdk::ExtensionsMap> &extensions, std::string_view identifier) -> bool
{
  if (!extensions.has_value())
  {
    return false;
  }

  const auto entry = extensions->find(identifier);
  if (entry == extensions->end())
  {
    return false;
  }

  extensions->erase(entry);
  if (extensions->empty())
  {
    extensions.reset();
  }

  return true;
}

static auto extensionEntry(const std::optional<sdk::ExtensionsMap> &extensions, std::string_view identifier) -> std::optional<jsoncons::json>
{
  if (!extensions.has_value())
  {
    return std::nullopt;
  }

  const auto entry = extensions->find(identifier);
  if (entry == extensions->end())
  {
    return std::nullopt;
  }

  return entry->second;
}

static auto selectServerProtocolVersion(std::string_view clientProposed, const std::vector<std::string> &serverSupported) -> std::optional<std::string>
{
  if (isVersionSupported(serverSupported, clientProposed))
  {
    return std::string(clientProposed);
  }

  if (serverSupported.empty())
  {
    return std::nullopt;
  }

  return *std::max_element(serverSupported.begin(), serverSupported.end());
}

static auto jsonArrayFromStrings(const std::vector<std::string> &values) -> jsoncons::json
{
  return jsoncons::json::array(values.begin(), values.end());
}

static auto negotiationFailureData(std::string_view requested, const std::vector<std::string> &supported) -> jsoncons::json
{
  jsoncons::json data = jsoncons::json::object();
  data["requested"] = std::string(requested);
  data["supported"] = jsonArrayFromStrings(supported);
  return data;
}

static auto joinedVersions(const std::vector<std::string> &versions) -> std::string
{
  std::ostringstream stream;
  for (std::size_t index = 0; index < versions.size(); ++index)
  {
    if (index > 0)
    {
      stream << ", ";
    }

    stream << versions[index];
  }

  return stream.str();
}

static auto formatVersionList(const std::vector<std::string> &versions) -> std::string
{
  return "[" + joinedVersions(versions) + "]";
}

static auto negotiationFailureMessage(std::string_view requested, const std::vector<std::string> &supported) -> std::string
{
  return "Protocol negotiation failed: requested '" + std::string(requested) + "', supported: " + formatVersionList(supported);
}

static auto ensureClientInitializeDefaults(jsonrpc::JsonValue &params) -> void
{
  if (!params.is_object())
  {
    params = jsoncons::json::object();
  }

  if (!params.contains("protocolVersion") || !params["protocolVersion"].is_string())
  {
    // A missing proposal comes from a legacy-era peer: default to the newest
    // legacy revision, never the modern (stateless) 2026-07-28 revision,
    // which legacy peers cannot negotiate over the initialize handshake.
    params["protocolVersion"] = std::string(sdk::kProtocolVersion20251125);
  }

  if (!params.contains("capabilities") || !params["capabilities"].is_object())
  {
    params["capabilities"] = jsoncons::json::object();
  }

  if (!params.contains("clientInfo") || !params["clientInfo"].is_object())
  {
    params["clientInfo"] = jsoncons::json::object();
  }

  if (!params["clientInfo"].contains("name") || !params["clientInfo"]["name"].is_string())
  {
    params["clientInfo"]["name"] = std::string(kDefaultClientName);
  }

  if (!params["clientInfo"].contains("version") || !params["clientInfo"]["version"].is_string())
  {
    params["clientInfo"]["version"] = std::string(kSdkVersion);
  }
}

// Icon implementation
Icon::Icon(std::string src, std::optional<std::string> mimeType, std::optional<std::vector<std::string>> sizes, std::optional<std::string> theme)
  : src_(std::move(src))
  , mimeType_(std::move(mimeType))
  , sizes_(std::move(sizes))
  , theme_(std::move(theme))
{
}

// Implementation implementation
Implementation::Implementation(std::string name,
                               std::string version,
                               std::optional<std::string> title,
                               std::optional<std::string> description,
                               std::optional<std::string> websiteUrl,
                               std::optional<std::vector<Icon>> icons)
  : name_(std::move(name))
  , version_(std::move(version))
  , title_(std::move(title))
  , description_(std::move(description))
  , websiteUrl_(std::move(websiteUrl))
  , icons_(std::move(icons))
{
}

// ClientCapabilities implementation
ClientCapabilities::ClientCapabilities(std::optional<RootsCapability> roots,
                                       std::optional<SamplingCapability> sampling,
                                       std::optional<ElicitationCapability> elicitation,
                                       std::optional<TasksCapability> tasks,
                                       std::optional<jsoncons::json> experimental,
                                       std::optional<sdk::ExtensionsMap> extensions)
  : roots_(roots)
  , sampling_(sampling)
  , elicitation_(elicitation)
  , tasks_(tasks)
  , experimental_(std::move(experimental))
  , extensions_(std::move(extensions))
{
}

auto ClientCapabilities::roots() const noexcept -> const std::optional<RootsCapability> &
{
  return roots_;
}

auto ClientCapabilities::sampling() const noexcept -> const std::optional<SamplingCapability> &
{
  return sampling_;
}

auto ClientCapabilities::elicitation() const noexcept -> const std::optional<ElicitationCapability> &
{
  return elicitation_;
}

auto ClientCapabilities::tasks() const noexcept -> const std::optional<TasksCapability> &
{
  return tasks_;
}

auto ClientCapabilities::experimental() const noexcept -> const std::optional<jsoncons::json> &
{
  return experimental_;
}

auto ClientCapabilities::extensions() const noexcept -> const std::optional<sdk::ExtensionsMap> &
{
  return extensions_;
}

auto ClientCapabilities::hasCapability(std::string_view capability) const -> bool
{
  return (capability == "roots" && roots_.has_value()) || (capability == "sampling" && sampling_.has_value()) || (capability == "elicitation" && elicitation_.has_value())
    || (capability == "tasks" && tasks_.has_value()) || (capability == "experimental" && experimental_.has_value());
}

auto ClientCapabilities::hasExtension(std::string_view identifier) const -> bool
{
  return extensions_.has_value() && extensions_->find(std::string(identifier)) != extensions_->end();
}

auto ClientCapabilities::setExtension(std::string identifier, jsoncons::json settings) -> void
{
  setExtensionEntry(extensions_, std::move(identifier), std::move(settings));
}

auto ClientCapabilities::removeExtension(std::string_view identifier) -> bool
{
  return removeExtensionEntry(extensions_, identifier);
}

auto ClientCapabilities::extensionSettings(std::string_view identifier) const -> std::optional<jsoncons::json>
{
  return extensionEntry(extensions_, identifier);
}

// ServerCapabilities implementation
ServerCapabilities::ServerCapabilities(std::optional<LoggingCapability> logging,
                                       std::optional<CompletionsCapability> completions,
                                       std::optional<PromptsCapability> prompts,
                                       std::optional<ResourcesCapability> resources,
                                       std::optional<ToolsCapability> tools,
                                       std::optional<TasksCapability> tasks,
                                       std::optional<jsoncons::json> experimental,
                                       std::optional<sdk::ExtensionsMap> extensions)
  : logging_(logging)
  , completions_(completions)
  , prompts_(prompts)
  , resources_(resources)
  , tools_(tools)
  , tasks_(tasks)
  , experimental_(std::move(experimental))
  , extensions_(std::move(extensions))
{
}

auto ServerCapabilities::logging() const noexcept -> const std::optional<LoggingCapability> &
{
  return logging_;
}

auto ServerCapabilities::completions() const noexcept -> const std::optional<CompletionsCapability> &
{
  return completions_;
}

auto ServerCapabilities::prompts() const noexcept -> const std::optional<PromptsCapability> &
{
  return prompts_;
}

auto ServerCapabilities::resources() const noexcept -> const std::optional<ResourcesCapability> &
{
  return resources_;
}

auto ServerCapabilities::tools() const noexcept -> const std::optional<ToolsCapability> &
{
  return tools_;
}

auto ServerCapabilities::tasks() const noexcept -> const std::optional<TasksCapability> &
{
  return tasks_;
}

auto ServerCapabilities::experimental() const noexcept -> const std::optional<jsoncons::json> &
{
  return experimental_;
}

auto ServerCapabilities::extensions() const noexcept -> const std::optional<sdk::ExtensionsMap> &
{
  return extensions_;
}

auto ServerCapabilities::hasCapability(std::string_view capability) const -> bool
{
  return (capability == "logging" && logging_.has_value()) || (capability == "completions" && completions_.has_value()) || (capability == "prompts" && prompts_.has_value())
    || (capability == "resources" && resources_.has_value()) || (capability == "tools" && tools_.has_value()) || (capability == "tasks" && tasks_.has_value())
    || (capability == "experimental" && experimental_.has_value());
}

auto ServerCapabilities::hasExtension(std::string_view identifier) const -> bool
{
  return extensions_.has_value() && extensions_->find(std::string(identifier)) != extensions_->end();
}

auto ServerCapabilities::setExtension(std::string identifier, jsoncons::json settings) -> void
{
  setExtensionEntry(extensions_, std::move(identifier), std::move(settings));
}

auto ServerCapabilities::removeExtension(std::string_view identifier) -> bool
{
  return removeExtensionEntry(extensions_, identifier);
}

auto ServerCapabilities::extensionSettings(std::string_view identifier) const -> std::optional<jsoncons::json>
{
  return extensionEntry(extensions_, identifier);
}

// NegotiatedParameters implementation
NegotiatedParameters::NegotiatedParameters(std::string protocolVersion,
                                           ClientCapabilities clientCaps,
                                           ServerCapabilities serverCaps,
                                           Implementation clientInfo,
                                           Implementation serverInfo,
                                           std::optional<std::string> instructions)
  : protocolVersion_(std::move(protocolVersion))
  , clientCapabilities_(std::move(clientCaps))
  , serverCapabilities_(std::move(serverCaps))
  , clientInfo_(std::move(clientInfo))
  , serverInfo_(std::move(serverInfo))
  , instructions_(std::move(instructions))
{
}

auto NegotiatedParameters::protocolVersion() const noexcept -> std::string_view
{
  return protocolVersion_;
}

auto NegotiatedParameters::clientCapabilities() const noexcept -> const ClientCapabilities &
{
  return clientCapabilities_;
}

auto NegotiatedParameters::serverCapabilities() const noexcept -> const ServerCapabilities &
{
  return serverCapabilities_;
}

auto NegotiatedParameters::clientInfo() const noexcept -> const Implementation &
{
  return clientInfo_;
}

auto NegotiatedParameters::serverInfo() const noexcept -> const Implementation &
{
  return serverInfo_;
}

auto NegotiatedParameters::instructions() const noexcept -> const std::optional<std::string> &
{
  return instructions_;
}

/// The history a session starts with: before the first negotiation the current value is an
/// empty one.
static auto initialNegotiatedHistory() -> std::vector<std::unique_ptr<const std::optional<NegotiatedParameters>>>
{
  std::vector<std::unique_ptr<const std::optional<NegotiatedParameters>>> history;
  history.push_back(std::make_unique<const std::optional<NegotiatedParameters>>());
  return history;
}

// Session implementation
Session::Session(SessionOptions options)
  : options_(std::move(options))
  , configuredServerInfo_(std::string(kDefaultServerName), std::string(kSdkVersion))
  , router_(
      [errorReporter = options_.errorReporter, runtimePtr = options_.runtime]() -> jsonrpc::RouterOptions
      {
        jsonrpc::RouterOptions opts;
        opts.errorReporter = errorReporter;
        opts.runtime = runtimePtr;
        return opts;
      }())
  , negotiatedHistory_(initialNegotiatedHistory())
  , negotiatedParams_(negotiatedHistory_.front().get())
{
}

auto Session::publishNegotiatedParameters(NegotiatedParameters parameters) -> void
{
  negotiatedHistory_.push_back(std::make_unique<const std::optional<NegotiatedParameters>>(std::move(parameters)));
  negotiatedParams_ = negotiatedHistory_.back().get();
}

auto Session::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  const std::scoped_lock lock(mutex_);
  router_.registerRequestHandler(std::move(method), std::move(handler));
}

auto Session::registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Session::registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  const std::scoped_lock lock(mutex_);
  router_.registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Session::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
{
  const std::scoped_lock lock(mutex_);
  router_.registerNotificationHandler(std::move(method), std::move(handler));
}

auto Session::enforceOutboundRequestLifecycle(std::string_view method, jsonrpc::JsonValue params, const RequestOptions &options) -> void
{
  static_cast<void>(options);

  {
    const std::scoped_lock lock(mutex_);

    if (role_ == SessionRole::kClient)
    {
      if (statelessMode_)
      {
        // Stateless clients (2026-07-28 and later) never run the initialize
        // state machine: every request self-describes via _meta, so lifecycle
        // gating is suspended.
        return;
      }

      if (state_ == SessionState::kCreated && method != kInitializeMethod)
      {
        throw LifecycleError("Client must send 'initialize' as the first request");
      }

      if (state_ == SessionState::kInitializing && method != kPingMethod)
      {
        throw LifecycleError("Client can only send 'ping' requests while waiting for initialize response");
      }

      if (state_ == SessionState::kInitialized)
      {
        throw LifecycleError("Client must send 'notifications/initialized' before normal requests");
      }

      if (method == kInitializeMethod)
      {
        if (state_ != SessionState::kCreated)
        {
          throw LifecycleError("Client can only send 'initialize' from Created state");
        }

        ensureClientInitializeDefaults(params);
        pendingClientCapabilities_ = detail::parseClientCapabilities(params["capabilities"]);
        pendingClientInfo_ = detail::parseImplementation(params["clientInfo"], std::string(kDefaultClientName), std::string(kSdkVersion));
        state_ = SessionState::kInitializing;
      }
    }

    if (role_ == SessionRole::kServer && state_ != SessionState::kOperating && method != kPingMethod)
    {
      throw LifecycleError("Server cannot send feature requests before receiving 'notifications/initialized'");
    }
  }
}

auto Session::sendRequest(const std::string &method, jsonrpc::JsonValue params, const RequestOptions &options) -> std::future<jsonrpc::Response>
{
  enforceOutboundRequestLifecycle(method, std::move(params), options);

  // Compatibility wrapper: Session no longer performs transport I/O for requests.
  std::promise<jsonrpc::Response> promise;
  promise.set_value(jsonrpc::ErrorResponse {});  // Placeholder
  return promise.get_future();
}

auto Session::sendRequestAsync(const std::string &method, jsonrpc::JsonValue params, const ResponseCallback &callback, const RequestOptions &options) -> void
{
  enforceOutboundRequestLifecycle(method, std::move(params), options);

  // Compatibility wrapper, like sendRequest(): the callback gets the placeholder.
  callback(jsonrpc::Response {jsonrpc::ErrorResponse {}});
}

static auto makeNotificationMessage(std::string method, std::optional<jsonrpc::JsonValue> params) -> jsonrpc::Message
{
  jsonrpc::Notification notification;
  notification.method = std::move(method);
  notification.params = std::move(params);
  return jsonrpc::Message {std::move(notification)};
}

auto Session::admitNotification(std::string_view method) -> std::shared_ptr<transport::Transport>
{
  const std::scoped_lock lock(mutex_);

  if (role_ == SessionRole::kClient)
  {
    // Stateless mode: notifications self-describe via _meta and do not depend on the
    // initialize handshake.
    if (!statelessMode_ && state_ == SessionState::kInitialized && method != kNotificationInitialized)
    {
      throw LifecycleError("Client must send 'notifications/initialized' before other notifications");
    }

    if (method == kNotificationInitialized && !statelessMode_)
    {
      if (state_ != SessionState::kInitialized)
      {
        throw LifecycleError("Client cannot send 'notifications/initialized' before initialize completes");
      }

      state_ = SessionState::kOperating;
    }
  }

  if (role_ == SessionRole::kServer && state_ != SessionState::kOperating)
  {
    const bool loggingNotificationAllowed = state_ == SessionState::kInitialized && method == kNotificationMessage;
    if (!loggingNotificationAllowed)
    {
      throw LifecycleError("Server cannot send notifications before initialization completes");
    }
  }

  return transport_;
}

auto Session::sendNotification(std::string method, std::optional<jsonrpc::JsonValue> params) -> void
{
  if (const std::shared_ptr<transport::Transport> transport = admitNotification(method))
  {
    transport->send(makeNotificationMessage(std::move(method), std::move(params)));
  }
}

auto Session::attachTransport(std::shared_ptr<transport::Transport> transport) -> void
{
  const std::scoped_lock lock(mutex_);
  transport_ = std::move(transport);
}

auto Session::start() -> void
{
  const std::scoped_lock lock(mutex_);
  if (state_ != SessionState::kCreated)
  {
    throw LifecycleError("Session can only be started from Created state");
  }
  // State remains kCreated until initialize is sent (client) or received (server)
}

auto Session::stop() noexcept -> void
{
  const std::scoped_lock lock(mutex_);
  if (state_ == SessionState::kStopped)
  {
    return;
  }
  state_ = SessionState::kStopping;
  // Transport and request-dispatch shutdown are owned by Client/Server and Router.
  state_ = SessionState::kStopped;
}

auto Session::state() const noexcept -> SessionState
{
  const std::scoped_lock lock(mutex_);
  return state_;
}

auto Session::negotiatedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  const std::scoped_lock lock(mutex_);
  if (!negotiatedParams_->has_value())
  {
    return std::nullopt;
  }
  return (*negotiatedParams_)->protocolVersion();
}

auto Session::supportedProtocolVersions() const -> const std::vector<std::string> &
{
  return options_.supportedProtocolVersions;
}

auto Session::negotiatedParameters() const -> const std::optional<NegotiatedParameters> &
{
  const std::scoped_lock lock(mutex_);
  return *negotiatedParams_;
}

auto Session::setStatelessMode(bool enabled) -> void
{
  const std::scoped_lock lock(mutex_);
  statelessMode_ = enabled;
}

auto Session::statelessMode() const noexcept -> bool
{
  const std::scoped_lock lock(mutex_);
  return statelessMode_;
}

auto Session::setRole(SessionRole role) -> void
{
  const std::scoped_lock lock(mutex_);
  role_ = role;
}

auto Session::role() const noexcept -> SessionRole
{
  const std::scoped_lock lock(mutex_);
  return role_;
}

auto Session::handleInitializeRequest(const jsonrpc::Request &request) -> jsonrpc::Response
{
  const std::scoped_lock lock(mutex_);

  if (role_ != SessionRole::kServer)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, "Only a server session can handle initialize requests"), request.id);
  }

  if (request.method != kInitializeMethod)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, "Expected 'initialize' request"), request.id);
  }

  // Server enforcement: initialize must be the first request
  if (state_ != SessionState::kCreated)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, "Initialize must be the first request"), request.id);
  }

  // Parse initialize request params
  if (!request.params || !request.params->is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Missing initialize params object"), request.id);
  }

  const auto &params = *request.params;

  // Extract protocol version from client
  if (!params.contains("protocolVersion") || !params["protocolVersion"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Missing or invalid protocolVersion"), request.id);
  }

  const std::string clientProposedVersion = params["protocolVersion"].as<std::string>();

  if (!params.contains("capabilities") || !params["capabilities"].is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Missing or invalid capabilities object"), request.id);
  }

  if (!params.contains("clientInfo") || !params["clientInfo"].is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Missing or invalid clientInfo object"), request.id);
  }

  const ClientCapabilities clientCaps = detail::parseClientCapabilities(params["capabilities"]);
  const Implementation clientInfo = detail::parseImplementation(params["clientInfo"], std::string(kDefaultClientName), std::string(kSdkVersion));

  const auto negotiatedVersion = selectServerProtocolVersion(clientProposedVersion, options_.supportedProtocolVersions);

  if (!negotiatedVersion)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(negotiationFailureData(clientProposedVersion, options_.supportedProtocolVersions),
                                                                      negotiationFailureMessage(clientProposedVersion, options_.supportedProtocolVersions)),
                                      request.id);
  }

  // Store negotiated parameters
  publishNegotiatedParameters(
    NegotiatedParameters(*negotiatedVersion, clientCaps, configuredServerCapabilities_, clientInfo, configuredServerInfo_, configuredServerInstructions_));

  // Transition to initialized state
  state_ = SessionState::kInitialized;

  // Build initialize result
  jsoncons::json result = jsoncons::json::object();
  result["protocolVersion"] = *negotiatedVersion;
  result["capabilities"] = detail::serverCapabilitiesToJson(configuredServerCapabilities_);
  result["serverInfo"] = detail::implementationToJson(configuredServerInfo_);
  if (configuredServerInstructions_.has_value())
  {
    result["instructions"] = *configuredServerInstructions_;
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = std::move(result);
  return response;
}

auto Session::acceptInitializeResponse(const jsonrpc::Response &response) -> void
{
  const std::scoped_lock lock(mutex_);

  if (role_ != SessionRole::kClient)
  {
    throw LifecycleError("Only a client session can handle initialize responses");
  }

  if (state_ != SessionState::kInitializing)
  {
    throw LifecycleError("Received initialize response while session is not initializing");
  }

  if (std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
    state_ = SessionState::kCreated;

    std::string message = "Initialize failed";
    if (!errorResponse.error.message.empty())
    {
      message += ": " + errorResponse.error.message;
    }

    throw LifecycleError(message);
  }

  const auto &successResp = std::get<jsonrpc::SuccessResponse>(response);

  // Parse negotiated version from response
  if (!successResp.result.contains("protocolVersion") || !successResp.result["protocolVersion"].is_string())
  {
    state_ = SessionState::kCreated;
    throw LifecycleError("Initialize response missing required 'protocolVersion'");
  }

  const std::string serverVersion = successResp.result["protocolVersion"].as<std::string>();

  // Check if we support the server's chosen version
  if (!isVersionSupported(options_.supportedProtocolVersions, serverVersion))
  {
    state_ = SessionState::kCreated;
    throw LifecycleError("Server selected unsupported protocol version '" + serverVersion + "'. Client supports: [" + joinedVersions(options_.supportedProtocolVersions) + "]");
  }

  if (!successResp.result.contains("capabilities") || !successResp.result["capabilities"].is_object())
  {
    state_ = SessionState::kCreated;
    throw LifecycleError("Initialize response missing required 'capabilities' object");
  }

  if (!successResp.result.contains("serverInfo") || !successResp.result["serverInfo"].is_object())
  {
    state_ = SessionState::kCreated;
    throw LifecycleError("Initialize response missing required 'serverInfo' object");
  }

  const ServerCapabilities serverCaps = detail::parseServerCapabilities(successResp.result["capabilities"]);
  const Implementation serverInfo = detail::parseImplementation(successResp.result["serverInfo"], std::string(kDefaultServerName), std::string(kSdkVersion));

  // Parse instructions if present
  std::optional<std::string> instructions;
  if (successResp.result.contains("instructions") && successResp.result["instructions"].is_string())
  {
    instructions = successResp.result["instructions"].as<std::string>();
  }

  ClientCapabilities clientCaps;
  if (pendingClientCapabilities_.has_value())
  {
    clientCaps = *pendingClientCapabilities_;
  }

  Implementation clientInfo {std::string(kDefaultClientName), std::string(kSdkVersion)};
  if (pendingClientInfo_.has_value())
  {
    clientInfo = *pendingClientInfo_;
  }

  publishNegotiatedParameters(NegotiatedParameters(serverVersion, std::move(clientCaps), serverCaps, std::move(clientInfo), serverInfo, std::move(instructions)));
  pendingClientCapabilities_.reset();
  pendingClientInfo_.reset();

  state_ = SessionState::kInitialized;
}

auto Session::handleInitializeResponse(const jsonrpc::Response &response) -> void
{
  acceptInitializeResponse(response);
  sendNotification(std::string(kNotificationInitialized));
}

auto Session::handleInitializeResponse(const jsonrpc::Response &response, InitializedSentHandler onInitializedSent) -> void
{
  using SendCompletion = ::mcp::detail::Completion<void>;

  acceptInitializeResponse(response);
  const std::shared_ptr<transport::Transport> transport = admitNotification(kNotificationInitialized);
  if (!transport)
  {
    if (onInitializedSent)
    {
      onInitializedSent(nullptr);
    }
    return;
  }

  transport->asyncSend(makeNotificationMessage(std::string(kNotificationInitialized), std::nullopt),
                       SendCompletion(
                         [handler = std::move(onInitializedSent)](const SendCompletion::Result &result) -> void
                         {
                           if (!handler)
                           {
                             return;
                           }
                           const auto *error = std::get_if<SendCompletion::Error>(&result);
                           if (error == nullptr)
                           {
                             handler(nullptr);
                             return;
                           }
                           if (error->exception != nullptr)
                           {
                             handler(error->exception);
                             return;
                           }
                           handler(std::make_exception_ptr(std::runtime_error(error->isDropped() ? "The transport dropped the message without sending it." : error->message)));
                         }));
}

auto Session::handleInitializedNotification() -> void
{
  const std::scoped_lock lock(mutex_);

  // Server enforcement: only transition to operating after receiving initialized
  if (state_ == SessionState::kInitialized)
  {
    state_ = SessionState::kOperating;
  }
}

auto Session::configureServerInitialization(ServerCapabilities capabilities, Implementation serverInfo, std::optional<std::string> instructions) -> void
{
  const std::scoped_lock lock(mutex_);

  if (state_ != SessionState::kCreated)
  {
    throw LifecycleError("Server initialization configuration must be set before the session starts initialization");
  }

  configuredServerCapabilities_ = std::move(capabilities);
  configuredServerInfo_ = std::move(serverInfo);
  configuredServerInstructions_ = std::move(instructions);
}

auto Session::canHandleRequest(std::string_view method) const -> bool
{
  const std::scoped_lock lock(mutex_);

  // Server enforcement: pre-initialization request handling
  if (role_ == SessionRole::kServer && state_ != SessionState::kOperating)
  {
    // Only allow initialize, ping, and logging/setLevel before initialized
    if (method == kInitializeMethod)
    {
      return state_ == SessionState::kCreated;
    }
    if (method == kPingMethod)
    {
      return true;  // Always allowed
    }
    if (method == kLoggingSetLevelMethod)
    {
      // Only allowed if server is in initialized state (after initialize response but before notifications/initialized)
      return state_ == SessionState::kInitialized;
    }
    return false;
  }

  return true;
}

auto Session::canSendRequest(std::string_view method) const -> bool
{
  const std::scoped_lock lock(mutex_);

  // Client enforcement: pre-initialization request sending
  if (role_ == SessionRole::kClient)
  {
    if (statelessMode_)
    {
      return true;
    }

    if (state_ == SessionState::kCreated)
    {
      // Only initialize allowed
      return method == kInitializeMethod;
    }
    if (state_ == SessionState::kInitializing)
    {
      // Only ping allowed
      return method == kPingMethod;
    }
    if (state_ == SessionState::kInitialized)
    {
      // Only initialized notification allowed
      return false;  // Use sendNotification for this
    }
  }

  // Server enforcement: pre-initialized request sending
  if (role_ == SessionRole::kServer && state_ != SessionState::kOperating)
  {
    return method == kPingMethod;
  }

  return true;
}

auto Session::canSendNotification(std::string_view method) const -> bool
{
  const std::scoped_lock lock(mutex_);

  if (role_ == SessionRole::kClient)
  {
    if (statelessMode_)
    {
      return true;
    }

    if (method == kNotificationInitialized)
    {
      return state_ == SessionState::kInitialized;
    }

    if (state_ == SessionState::kInitialized)
    {
      return false;
    }
  }

  // Server enforcement: logging notifications
  if (role_ == SessionRole::kServer && method == kNotificationMessage)
  {
    return state_ == SessionState::kInitialized || state_ == SessionState::kOperating;
  }

  return role_ != SessionRole::kServer || state_ == SessionState::kOperating;
}

auto Session::checkCapability(std::string_view capability) const -> bool
{
  const std::scoped_lock lock(mutex_);

  if (!negotiatedParams_->has_value())
  {
    return false;
  }

  // Check client capabilities if we're the server
  if (role_ == SessionRole::kServer)
  {
    return (*negotiatedParams_)->clientCapabilities().hasCapability(capability);
  }

  // Check server capabilities if we're the client
  if (role_ == SessionRole::kClient)
  {
    return (*negotiatedParams_)->serverCapabilities().hasCapability(capability);
  }

  return false;
}

}  // namespace mcp::lifecycle
