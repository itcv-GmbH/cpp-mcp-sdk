#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/client/client.hpp"

#include "client/client_core.hpp"

// The public Client is a handle: every member function forwards to the shared core.
namespace mcp::client
{

auto Client::create(lifecycle::session::SessionOptions options) -> std::shared_ptr<Client>
{
  // The session gets the options without the error reporter, as it always did.
  sdk::ErrorReporter errorReporter = std::move(options.errorReporter);
  return std::make_shared<Client>(std::make_shared<lifecycle::Session>(std::move(options)), std::move(errorReporter));
}

Client::Client(std::shared_ptr<Session> session, sdk::ErrorReporter errorReporter)
  : core_(Core::create(std::move(session), std::move(errorReporter)))
{
}

Client::~Client() noexcept
{
  core_->destroy();
}

auto Client::session() const noexcept -> const std::shared_ptr<Session> &
{
  return core_->session();
}

auto Client::attachTransport(std::shared_ptr<transport::Transport> transport) -> void
{
  core_->attachTransport(std::move(transport));
}

auto Client::connectStdio(const transport::StdioClientOptions &options) -> void
{
  core_->connectStdio(options);
}

auto Client::connectHttp(const transport::http::HttpClientOptions &options) -> void
{
  core_->connectHttp(options);
}

auto Client::connectHttp(transport::http::StreamableHttpClientOptions options, transport::http::StreamableHttpClient::RequestExecutor requestExecutor) -> void
{
  core_->connectHttp(std::move(options), std::move(requestExecutor));
}

auto Client::setInitializeConfiguration(ClientInitializeConfiguration configuration) -> void
{
  core_->setInitializeConfiguration(std::move(configuration));
}

auto Client::initializeConfiguration() const -> ClientInitializeConfiguration
{
  return core_->initializeConfiguration();
}

auto Client::initialize(lifecycle::session::RequestOptions options) -> std::future<jsonrpc::Response>
{
  return core_->initialize(std::move(options));
}

auto Client::setProtocolMode(ClientProtocolMode mode) -> void
{
  core_->setProtocolMode(mode);
}

auto Client::protocolMode() const noexcept -> ClientProtocolMode
{
  return core_->protocolMode();
}

auto Client::activeProtocolMode() const noexcept -> ClientProtocolMode
{
  return core_->activeProtocolMode();
}

auto Client::selectedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  return core_->selectedProtocolVersion();
}

auto Client::discover(lifecycle::session::RequestOptions options) -> DiscoverResult
{
  return core_->discover(std::move(options));
}

auto Client::setMrtrInputFetcher(mrtr::MrtrRoundTrip::InputFetcher fetcher) -> void
{
  core_->setMrtrInputFetcher(std::move(fetcher));
}

auto Client::getTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  return core_->getTask(taskId, std::move(options));
}

auto Client::updateTask(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  return core_->updateTask(taskId, std::move(inputResponses), std::move(options));
}

auto Client::cancelTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  return core_->cancelTask(taskId, std::move(options));
}

auto Client::callToolOrTask(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> ToolCallOutcome
{
  return core_->callToolOrTask(name, std::move(arguments), std::move(options));
}

auto Client::fetchTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> util::Task
{
  return core_->fetchTask(taskId, std::move(options));
}

auto Client::provideTaskInput(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options) -> void
{
  core_->provideTaskInput(taskId, std::move(inputResponses), std::move(options));
}

auto Client::requestTaskCancellation(const std::string &taskId, lifecycle::session::RequestOptions options) -> void
{
  core_->requestTaskCancellation(taskId, std::move(options));
}

auto Client::waitForTask(TaskHandle &handle, TaskWaitOptions options) -> util::Task
{
  return core_->waitForTask(handle, std::move(options));
}

auto Client::listenTasks(std::vector<std::string> taskIds, std::function<void(const util::Task &)> handler, lifecycle::session::RequestOptions options)
  -> std::shared_ptr<ClientSubscription>
{
  return core_->listenTasks(std::move(taskIds), std::move(handler), std::move(options));
}

auto Client::dispatchSubscriptionListen(jsonrpc::JsonValue params, lifecycle::session::RequestOptions options, jsonrpc::NotificationHandler handler)
  -> std::pair<jsonrpc::RequestId, std::future<jsonrpc::Response>>
{
  return core_->dispatchSubscriptionListen(std::move(params), std::move(options), std::move(handler));
}

auto Client::registerSubscriptionHandler(std::string subscriptionId, jsonrpc::NotificationHandler handler) -> void
{
  core_->registerSubscriptionHandler(std::move(subscriptionId), std::move(handler));
}

auto Client::unregisterSubscriptionHandler(const std::string &subscriptionId) -> void
{
  core_->unregisterSubscriptionHandler(subscriptionId);
}

auto Client::cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void
{
  core_->cancelSubscription(subscriptionId);
}

auto Client::listen(const server::SubscriptionFilter &filter, jsonrpc::NotificationHandler handler, lifecycle::session::RequestOptions options)
  -> std::shared_ptr<ClientSubscription>
{
  return core_->listen(filter, std::move(handler), std::move(options));
}

auto Client::setMaxConcurrentSubscriptions(std::size_t limit) -> void
{
  core_->setMaxConcurrentSubscriptions(limit);
}

auto Client::maxConcurrentSubscriptions() const noexcept -> std::size_t
{
  return core_->maxConcurrentSubscriptions();
}

auto Client::listTools(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListToolsResult
{
  return core_->listTools(std::move(cursor), std::move(options));
}

auto Client::callTool(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> server::CallToolResult
{
  return core_->callTool(name, std::move(arguments), std::move(options));
}

auto Client::listResources(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListResourcesResult
{
  return core_->listResources(std::move(cursor), std::move(options));
}

auto Client::readResource(const std::string &uri, lifecycle::session::RequestOptions options) -> ReadResourceResult
{
  return core_->readResource(uri, std::move(options));
}

auto Client::listResourceTemplates(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListResourceTemplatesResult
{
  return core_->listResourceTemplates(std::move(cursor), std::move(options));
}

auto Client::listPrompts(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListPromptsResult
{
  return core_->listPrompts(std::move(cursor), std::move(options));
}

auto Client::getPrompt(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> server::PromptGetResult
{
  return core_->getPrompt(name, std::move(arguments), std::move(options));
}

auto Client::setRootsProvider(RootsProvider provider) -> void
{
  core_->setRootsProvider(std::move(provider));
}

auto Client::clearRootsProvider() -> void
{
  core_->clearRootsProvider();
}

auto Client::notifyRootsListChanged() -> bool
{
  return core_->notifyRootsListChanged();
}

auto Client::setSamplingCreateMessageHandler(SamplingCreateMessageHandler handler) -> void
{
  core_->setSamplingCreateMessageHandler(std::move(handler));
}

auto Client::clearSamplingCreateMessageHandler() -> void
{
  core_->clearSamplingCreateMessageHandler();
}

auto Client::setFormElicitationHandler(FormElicitationHandler handler) -> void
{
  core_->setFormElicitationHandler(std::move(handler));
}

auto Client::clearFormElicitationHandler() -> void
{
  core_->clearFormElicitationHandler();
}

auto Client::setUrlElicitationHandler(UrlElicitationHandler handler) -> void
{
  core_->setUrlElicitationHandler(std::move(handler));
}

auto Client::clearUrlElicitationHandler() -> void
{
  core_->clearUrlElicitationHandler();
}

auto Client::setUrlElicitationCompletionHandler(UrlElicitationCompletionHandler handler) -> void
{
  core_->setUrlElicitationCompletionHandler(std::move(handler));
}

auto Client::clearUrlElicitationCompletionHandler() -> void
{
  core_->clearUrlElicitationCompletionHandler();
}

auto Client::start() -> void
{
  core_->start();
}

auto Client::stop() -> void
{
  core_->stop();
}

auto Client::stop(std::chrono::milliseconds timeout) -> bool
{
  return core_->stop(timeout);
}

auto Client::sendRequest(std::string method, jsonrpc::JsonValue params, lifecycle::session::RequestOptions options) -> std::future<jsonrpc::Response>
{
  return core_->sendRequest(std::move(method), std::move(params), std::move(options));
}

auto Client::sendRequestAsync(std::string method, jsonrpc::JsonValue params, const lifecycle::session::ResponseCallback &callback, lifecycle::session::RequestOptions options)
  -> void
{
  core_->sendRequestAsync(std::move(method), std::move(params), callback, std::move(options));
}

auto Client::sendNotification(std::string method, std::optional<jsonrpc::JsonValue> params) -> void
{
  core_->sendNotification(std::move(method), std::move(params));
}

auto Client::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  core_->registerRequestHandler(std::move(method), std::move(handler));
}

auto Client::registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  core_->registerRequestHandler(std::move(method), std::move(handler));
}

auto Client::registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  core_->registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Client::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
{
  core_->registerNotificationHandler(std::move(method), std::move(handler));
}

auto Client::handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
{
  return core_->handleRequest(context, request);
}

auto Client::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  core_->handleNotification(context, notification);
}

auto Client::handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
{
  return core_->handleResponse(context, response);
}

auto Client::handleMessage(const jsonrpc::RequestContext &context, const jsonrpc::Message &message) -> void
{
  core_->handleMessage(context, message);
}

auto Client::negotiatedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  return core_->negotiatedProtocolVersion();
}

auto Client::negotiatedParameters() const -> std::optional<lifecycle::session::NegotiatedParameters>
{
  return core_->negotiatedParameters();
}

auto Client::negotiatedClientCapabilities() const -> std::optional<lifecycle::session::ClientCapabilities>
{
  return core_->negotiatedClientCapabilities();
}

auto Client::negotiatedServerCapabilities() const -> std::optional<lifecycle::session::ServerCapabilities>
{
  return core_->negotiatedServerCapabilities();
}

auto Client::supportedProtocolVersions() const -> std::vector<std::string>
{
  return core_->supportedProtocolVersions();
}

auto Client::extensionRegistry() noexcept -> ext::ExtensionRegistry &
{
  return core_->extensionRegistry();
}

auto Client::extensionRegistry() const noexcept -> const ext::ExtensionRegistry &
{
  return std::as_const(*core_).extensionRegistry();
}

auto Client::declareExtension(std::string extensionId, jsoncons::json settings) -> void
{
  core_->declareExtension(std::move(extensionId), std::move(settings));
}

auto Client::withdrawExtension(std::string_view extensionId) -> bool
{
  return core_->withdrawExtension(extensionId);
}

auto Client::serverExtensions() const -> sdk::ExtensionsMap
{
  return core_->serverExtensions();
}

auto Client::serverExtensionSettings(std::string_view extensionId) const -> std::optional<jsoncons::json>
{
  return core_->serverExtensionSettings(extensionId);
}

auto Client::serverSupportsExtension(std::string_view extensionId) const -> bool
{
  return core_->serverSupportsExtension(extensionId);
}

auto Client::validateResultType(std::string_view method, const jsonrpc::JsonValue &result) const -> std::string
{
  return core_->validateResultType(method, result);
}

}  // namespace mcp::client
