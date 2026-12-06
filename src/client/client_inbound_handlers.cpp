// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mcp/client/client.hpp"

#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "mcp/client/elicitation_action.hpp"
#include "mcp/client/elicitation_context.hpp"
#include "mcp/client/form_elicitation_handler.hpp"
#include "mcp/client/form_elicitation_request.hpp"
#include "mcp/client/form_elicitation_result.hpp"
#include "mcp/client/root_entry.hpp"
#include "mcp/client/roots_list_context.hpp"
#include "mcp/client/roots_provider.hpp"
#include "mcp/client/sampling.hpp"
#include "mcp/client/sampling_create_message_context.hpp"
#include "mcp/client/url_elicitation_completion.hpp"
#include "mcp/client/url_elicitation_handler.hpp"
#include "mcp/client/url_elicitation_request.hpp"
#include "mcp/client/url_elicitation_result.hpp"
#include "mcp/detail/input_request_validation.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/util/create_task_result.hpp"
#include "mcp/util/task_augmentation_request.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::client
{
using detail::ensureValidResultSchema;

static auto makeRootsUnsupportedResponse(const jsonrpc::RequestId &requestId, const std::string &reason) -> jsonrpc::Response
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["reason"] = reason;
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::move(errorData), "Roots not supported"), requestId);
}

static auto makeSamplingUnsupportedResponse(const jsonrpc::RequestId &requestId, const std::string &reason) -> jsonrpc::Response
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["reason"] = reason;
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::move(errorData), "Sampling not supported"), requestId);
}

static auto makeSamplingInvalidParamsResponse(const jsonrpc::RequestId &requestId, std::string message) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, std::move(message)), requestId);
}

static auto makeElicitationUnsupportedResponse(const jsonrpc::RequestId &requestId, const std::string &reason) -> jsonrpc::Response
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["reason"] = reason;
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::move(errorData), "Elicitation not supported"), requestId);
}

static auto makeElicitationInvalidParamsResponse(const jsonrpc::RequestId &requestId, std::string message) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, std::move(message)), requestId);
}

static auto toActionString(ElicitationAction action) -> const char *
{
  switch (action)
  {
    case ElicitationAction::kAccept:
      return "accept";
    case ElicitationAction::kDecline:
      return "decline";
    case ElicitationAction::kCancel:
      return "cancel";
  }

  return "cancel";
}

auto Client::registerInboundHandlers() -> void
{
  registerPingHandler();
  registerRootsHandler();
  registerSamplingHandler();
  registerElicitationHandler();
  registerTaskHandlers();
  registerElicitationCompleteHandler();
}

auto Client::registerPingHandler() -> void
{
  router_.registerAsyncRequestHandler(std::string(kPingMethod),
                                      [](const jsonrpc::RequestContext &, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
                                      {
                                        jsonrpc::SuccessResponse response;
                                        response.id = request.id;
                                        response.result = jsonrpc::JsonValue::object();
                                        static_cast<void>(responder.respond(jsonrpc::Response {std::move(response)}));
                                      });
}

auto Client::registerRootsHandler() -> void
{
  router_.registerAsyncRequestHandler(
    std::string(kRootsListMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      static_cast<void>(responder.respond(
        [&]() -> jsonrpc::Response
        {
          const auto negotiatedCapabilities = negotiatedClientCapabilities();
          if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->roots().has_value())
          {
            return makeRootsUnsupportedResponse(request.id, "Client does not have roots capability");
          }

          std::optional<RootsProvider> rootsProvider;
          {
            const std::scoped_lock lock(mutex_);
            rootsProvider = rootsProvider_;
          }

          if (!rootsProvider.has_value())
          {
            return makeRootsUnsupportedResponse(request.id, "Client does not have a registered roots provider");
          }

          std::vector<RootEntry> roots;
          try
          {
            roots = (*rootsProvider)(RootsListContext {context});
          }
          catch (const std::exception &error)
          {
            return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("roots/list failed: ") + error.what()), request.id);
          }

          jsonrpc::JsonValue rootsJson = jsonrpc::JsonValue::array();
          for (const auto &root : roots)
          {
            if (!::mcp::detail::isFileUri(root.uri))
            {
              return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "roots/list provider returned invalid root URI; expected file://"), request.id);
            }

            jsonrpc::JsonValue rootJson = jsonrpc::JsonValue::object();
            rootJson["uri"] = root.uri;
            if (root.name.has_value())
            {
              rootJson["name"] = *root.name;
            }
            if (root.metadata.has_value())
            {
              rootJson["_meta"] = *root.metadata;
            }

            rootsJson.push_back(std::move(rootJson));
          }

          jsonrpc::SuccessResponse response;
          response.id = request.id;
          response.result = jsonrpc::JsonValue::object();
          response.result["roots"] = std::move(rootsJson);
          return jsonrpc::Response {std::move(response)};
        }()));
    });
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Client::registerSamplingHandler() -> void
{
  router_.registerAsyncRequestHandler(
    std::string(kSamplingCreateMessageMethod),
    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      static_cast<void>(responder.respond(
        // NOLINTNEXTLINE(readability-function-cognitive-complexity)
        [&]() -> jsonrpc::Response
        {
          const auto negotiatedCapabilities = negotiatedClientCapabilities();
          if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->sampling().has_value())
          {
            return makeSamplingUnsupportedResponse(request.id, "Client does not have sampling capability");
          }

          std::optional<SamplingCreateMessageHandler> samplingCreateMessageHandler;
          {
            const std::scoped_lock lock(mutex_);
            samplingCreateMessageHandler = samplingCreateMessageHandler_;
          }

          if (!samplingCreateMessageHandler.has_value())
          {
            return makeSamplingUnsupportedResponse(request.id, "Client does not have a registered sampling/createMessage handler");
          }

          const bool samplingTaskSupported = negotiatedCapabilities->tasks().has_value() && negotiatedCapabilities->tasks()->samplingCreateMessage;
          util::TaskAugmentationRequest taskAugmentation;
          if (samplingTaskSupported)
          {
            std::string taskParseError;
            taskAugmentation = util::parseTaskAugmentation(request.params, &taskParseError);
            if (!taskParseError.empty())
            {
              return makeSamplingInvalidParamsResponse(request.id, taskParseError);
            }
          }

          jsonrpc::JsonValue effectiveParams = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
          if (effectiveParams.is_object() && effectiveParams.contains("task"))
          {
            effectiveParams.erase("task");
          }

          if (const auto semanticError = ::mcp::detail::validateSamplingRequestSemantics(negotiatedCapabilities->sampling()->tools, effectiveParams); semanticError.has_value())
          {
            return makeSamplingInvalidParamsResponse(request.id, *semanticError);
          }

          if (samplingTaskSupported && taskAugmentation.requested)
          {
            util::CreateTaskResult createTaskResult;
            try
            {
              createTaskResult = taskReceiver_->createTask(context, taskAugmentation);
            }
            catch (const std::exception &error)
            {
              return makeSamplingInvalidParamsResponse(request.id, std::string("Task creation rejected: ") + error.what());
            }

            const std::string taskId = createTaskResult.task.taskId;
            const SamplingCreateMessageHandler taskHandler = *samplingCreateMessageHandler;
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - Copy required for thread capture
            const jsonrpc::RequestContext taskContext = context;
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - Copy required for thread capture
            const jsonrpc::JsonValue taskParams = effectiveParams;
            const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;

            const std::function<void()> taskWorker =
              // NOLINTNEXTLINE(bugprone-exception-escape) - Exception handling is intentional
              [taskReceiver, taskId, taskHandler, taskContext, taskParams]() mutable -> void
            {
              jsonrpc::Response taskResponse;
              try
              {
                std::optional<jsonrpc::JsonValue> result = taskHandler(SamplingCreateMessageContext {taskContext}, taskParams);
                if (!result.has_value())
                {
                  JsonRpcError rejectionError;
                  rejectionError.code = -1;
                  rejectionError.message = "User rejected sampling request";
                  taskResponse = jsonrpc::makeErrorResponse(std::move(rejectionError), std::int64_t {0});
                }
                else
                {
                  ensureValidResultSchema(*result, "CreateMessageResult", kSamplingCreateMessageMethod);
                  jsonrpc::SuccessResponse success;
                  success.id = std::int64_t {0};
                  success.result = std::move(*result);
                  taskResponse = std::move(success);
                }
              }
              catch (const std::exception &error)
              {
                taskResponse =
                  jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("sampling/createMessage failed: ") + error.what()), std::int64_t {0});
              }

              static_cast<void>(taskReceiver->completeTaskWithResponse(taskContext, taskId, taskResponse, util::TaskStatus::kCompleted));
            };

            if (!postManagedTask(taskWorker))
            {
              static_cast<void>(taskReceiver->cancelTask(taskContext, taskId, std::string("Task cancelled because client is stopping.")));
            }

            jsonrpc::SuccessResponse response;
            response.id = request.id;
            response.result = util::createTaskResultToJson(createTaskResult);
            return jsonrpc::Response {std::move(response)};
          }

          std::optional<jsonrpc::JsonValue> result;
          try
          {
            result = (*samplingCreateMessageHandler)(SamplingCreateMessageContext {context}, effectiveParams);
          }
          catch (const std::exception &error)
          {
            return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("sampling/createMessage failed: ") + error.what()), request.id);
          }

          if (!result.has_value())
          {
            JsonRpcError rejectionError;
            rejectionError.code = -1;
            rejectionError.message = "User rejected sampling request";
            return jsonrpc::makeErrorResponse(std::move(rejectionError), request.id);
          }

          ensureValidResultSchema(*result, "CreateMessageResult", kSamplingCreateMessageMethod);

          jsonrpc::SuccessResponse response;
          response.id = request.id;
          response.result = std::move(*result);
          return jsonrpc::Response {std::move(response)};
        }()));
    });
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Complex initialization required by MCP protocol
auto Client::registerElicitationHandler() -> void
{
  router_.registerAsyncRequestHandler(
    std::string(kElicitationCreateMethod),
    // NOLINTNEXTLINE(readability-function-cognitive-complexity) - Elicitation protocol handling requires multiple branches
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      static_cast<void>(responder.respond(
        // NOLINTNEXTLINE(readability-function-cognitive-complexity)
        [&]() -> jsonrpc::Response
        {
          const auto negotiatedCapabilities = negotiatedClientCapabilities();
          if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->elicitation().has_value())
          {
            return makeElicitationUnsupportedResponse(request.id, "Client does not have elicitation capability");
          }

          std::optional<FormElicitationHandler> formElicitationHandler;
          std::optional<UrlElicitationHandler> urlElicitationHandler;
          {
            const std::scoped_lock lock(mutex_);
            formElicitationHandler = formElicitationHandler_;
            urlElicitationHandler = urlElicitationHandler_;
          }

          const jsonrpc::JsonValue params = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
          if (!params.is_object())
          {
            return makeElicitationInvalidParamsResponse(request.id, "elicitation/create requires object params");
          }

          const bool elicitationTaskSupported = negotiatedCapabilities->tasks().has_value() && negotiatedCapabilities->tasks()->elicitationCreate;
          if (elicitationTaskSupported)
          {
            std::string taskParseError;
            const util::TaskAugmentationRequest taskAugmentation = util::parseTaskAugmentation(request.params, &taskParseError);
            if (!taskParseError.empty())
            {
              return makeElicitationInvalidParamsResponse(request.id, taskParseError);
            }

            if (taskAugmentation.requested)
            {
              util::CreateTaskResult createTaskResult;
              try
              {
                createTaskResult = taskReceiver_->createTask(context, taskAugmentation);
              }
              catch (const std::exception &error)
              {
                return makeElicitationInvalidParamsResponse(request.id, std::string("Task creation rejected: ") + error.what());
              }

              const std::string taskId = createTaskResult.task.taskId;

              jsonrpc::Request internalRequest = request;
              internalRequest.id = std::string("elicitation-task-") + taskId;
              if (internalRequest.params.has_value() && internalRequest.params->is_object() && internalRequest.params->contains("task"))
              {
                internalRequest.params->erase("task");
              }

              const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;
              // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - Copy required for thread capture
              const jsonrpc::RequestContext taskContext = context;
              std::weak_ptr<Client> weakClient;
              try
              {
                weakClient = shared_from_this();
              }
              catch (const std::bad_weak_ptr &)
              {
                weakClient.reset();
              }

              // The worker runs on asyncWorkPool_, which stop() joins before the client is destroyed, so `this` stays
              // valid for as long as it runs. It must not own the client: a worker that dropped the last reference would
              // push the destruction onto the deletion pool, where nothing can wait for it before the process exits.
              const std::function<void()> taskWorker =
                // NOLINTNEXTLINE(bugprone-exception-escape) - Exception handling is intentional
                [this, weakClient, taskReceiver, taskContext, internalRequest, taskId]() mutable -> void
              {
                jsonrpc::Response taskResponse;
                if (!weakClient.expired())
                {
                  taskResponse = handleRequest(taskContext, internalRequest).get();
                }
                else
                {
                  taskResponse = jsonrpc::makeErrorResponse(
                    jsonrpc::makeInternalError(std::nullopt, "Task worker could not continue because the client instance is no longer available"), std::int64_t {0});
                }

                static_cast<void>(taskReceiver->completeTaskWithResponse(taskContext, taskId, taskResponse, util::TaskStatus::kCompleted));
              };

              if (!postManagedTask(taskWorker))
              {
                static_cast<void>(taskReceiver->cancelTask(taskContext, taskId, std::string("Task cancelled because client is stopping.")));
              }

              jsonrpc::SuccessResponse response;
              response.id = request.id;
              response.result = util::createTaskResultToJson(createTaskResult);
              return jsonrpc::Response {std::move(response)};
            }
          }

          std::string mode = "form";
          if (params.contains("mode"))
          {
            if (!params["mode"].is_string())
            {
              return makeElicitationInvalidParamsResponse(request.id, "elicitation/create params.mode must be a string when present");
            }

            mode = params["mode"].as<std::string>();
          }

          if (mode == "form")
          {
            if (!negotiatedCapabilities->elicitation()->form)
            {
              return makeElicitationInvalidParamsResponse(request.id, "Server requested unsupported elicitation mode 'form'");
            }

            if (!formElicitationHandler.has_value())
            {
              return makeElicitationUnsupportedResponse(request.id, "Client does not have a registered form elicitation handler");
            }

            if (!params.contains("message") || !params["message"].is_string())
            {
              return makeElicitationInvalidParamsResponse(request.id, "elicitation/create form mode requires string params.message");
            }

            if (const auto schemaError = ::mcp::detail::validateFormRequestedSchema(params); schemaError.has_value())
            {
              return makeElicitationInvalidParamsResponse(request.id, *schemaError);
            }

            FormElicitationRequest formRequest;
            formRequest.message = params["message"].as<std::string>();
            formRequest.requestedSchema = params["requestedSchema"];
            if (params.contains("_meta"))
            {
              formRequest.metadata = params["_meta"];
            }

            FormElicitationResult formResult;
            try
            {
              formResult = (*formElicitationHandler)(ElicitationCreateContext {context}, formRequest);
            }
            catch (const std::exception &error)
            {
              return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("elicitation/create form handling failed: ") + error.what()), request.id);
            }

            jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
            result["action"] = toActionString(formResult.action);

            if (formResult.action == ElicitationAction::kAccept)
            {
              if (!formResult.content.has_value() || !::mcp::detail::validateFormResultContent(*formResult.content))
              {
                return jsonrpc::makeErrorResponse(
                  jsonrpc::makeInternalError(std::nullopt, "elicitation/create form handler returned invalid accept content; expected flat primitive object"), request.id);
              }

              if (const auto contentError = ::mcp::detail::validateFormResultContentAgainstSchema(params["requestedSchema"], *formResult.content); contentError.has_value())
              {
                return jsonrpc::makeErrorResponse(
                  jsonrpc::makeInternalError(std::nullopt, "elicitation/create form handler returned content violating requestedSchema: " + *contentError), request.id);
              }

              result["content"] = *formResult.content;
            }
            else if (formResult.content.has_value())
            {
              return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "elicitation/create form handler must omit content unless action is 'accept'"),
                                                request.id);
            }

            ensureValidResultSchema(result, "ElicitResult", kElicitationCreateMethod);

            jsonrpc::SuccessResponse response;
            response.id = request.id;
            response.result = std::move(result);
            return jsonrpc::Response {std::move(response)};
          }

          if (mode == "url")
          {
            if (!negotiatedCapabilities->elicitation()->url)
            {
              return makeElicitationInvalidParamsResponse(request.id, "Server requested unsupported elicitation mode 'url'");
            }

            if (!urlElicitationHandler.has_value())
            {
              return makeElicitationUnsupportedResponse(request.id, "Client does not have a registered URL elicitation handler");
            }

            if (!params.contains("message") || !params["message"].is_string())
            {
              return makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires string params.message");
            }

            if (!params.contains("url") || !params["url"].is_string())
            {
              return makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires string params.url");
            }

            if (!params.contains("elicitationId") || !params["elicitationId"].is_string())
            {
              return makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires string params.elicitationId");
            }

            const std::string url = params["url"].as<std::string>();
            if (!::mcp::detail::isValidAbsoluteUrlForElicitation(url))
            {
              return makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires a valid absolute URL");
            }

            UrlElicitationRequest urlRequest;
            urlRequest.elicitationId = params["elicitationId"].as<std::string>();
            urlRequest.message = params["message"].as<std::string>();
            urlRequest.url = url;
            if (params.contains("_meta"))
            {
              urlRequest.metadata = params["_meta"];
            }

            UrlElicitationResult urlResult;
            try
            {
              urlResult = (*urlElicitationHandler)(ElicitationCreateContext {context}, urlRequest);
            }
            catch (const std::exception &error)
            {
              return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("elicitation/create url handling failed: ") + error.what()), request.id);
            }

            jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
            result["action"] = toActionString(urlResult.action);
            ensureValidResultSchema(result, "ElicitResult", kElicitationCreateMethod);

            if (urlResult.action == ElicitationAction::kAccept)
            {
              const std::scoped_lock lock(mutex_);
              pendingUrlElicitationIds_.insert(urlRequest.elicitationId);
            }

            jsonrpc::SuccessResponse response;
            response.id = request.id;
            response.result = std::move(result);
            return jsonrpc::Response {std::move(response)};
          }

          return makeElicitationInvalidParamsResponse(request.id, "elicitation/create mode must be 'form' or 'url'");
        }()));
    });
}

auto Client::registerTaskHandlers() -> void
{
  router_.registerAsyncRequestHandler(
    std::string(kTasksGetMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value())
      {
        static_cast<void>(responder.respond(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Tasks are not supported by this client"), request.id)));
        return;
      }

      static_cast<void>(responder.respond(taskReceiver_->handleTasksGetRequest(context, request)));
    });

  router_.registerAsyncRequestHandler(
    std::string(kTasksResultMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value())
      {
        static_cast<void>(responder.respond(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Tasks are not supported by this client"), request.id)));
        return;
      }

      static_cast<void>(responder.respond(taskReceiver_->handleTasksResultRequest(context, request)));
    });

  router_.registerAsyncRequestHandler(
    std::string(kTasksListMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value() || !negotiatedCapabilities->tasks()->list)
      {
        static_cast<void>(responder.respond(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "tasks/list is not supported by this client"), request.id)));
        return;
      }

      static_cast<void>(responder.respond(taskReceiver_->handleTasksListRequest(context, request)));
    });

  router_.registerAsyncRequestHandler(std::string(kTasksCancelMethod),
                                      [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
                                      {
                                        const auto negotiatedCapabilities = negotiatedClientCapabilities();
                                        if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value() || !negotiatedCapabilities->tasks()->cancel)
                                        {
                                          static_cast<void>(responder.respond(jsonrpc::makeErrorResponse(
                                            jsonrpc::makeMethodNotFoundError(std::nullopt, "tasks/cancel is not supported by this client"), request.id)));
                                          return;
                                        }

                                        static_cast<void>(responder.respond(taskReceiver_->handleTasksCancelRequest(context, request)));
                                      });
}

auto Client::registerElicitationCompleteHandler() -> void
{
  router_.registerNotificationHandler(std::string(kElicitationCompleteNotificationMethod),
                                      [this](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
                                      {
                                        if (!notification.params.has_value() || !notification.params->is_object() || !notification.params->contains("elicitationId")
                                            || !(*notification.params)["elicitationId"].is_string())
                                        {
                                          return;
                                        }

                                        const std::string elicitationId = (*notification.params)["elicitationId"].as<std::string>();
                                        std::optional<UrlElicitationCompletionHandler> completionHandler;
                                        {
                                          const std::scoped_lock lock(mutex_);
                                          const auto pendingElicitation = pendingUrlElicitationIds_.find(elicitationId);
                                          if (pendingElicitation == pendingUrlElicitationIds_.end())
                                          {
                                            return;
                                          }

                                          pendingUrlElicitationIds_.erase(pendingElicitation);
                                          completionHandler = urlElicitationCompletionHandler_;
                                        }

                                        if (completionHandler.has_value())
                                        {
                                          (*completionHandler)(ElicitationCreateContext {context}, elicitationId);
                                        }
                                      });
}

auto Client::setRootsProvider(RootsProvider provider) -> void
{
  std::optional<RootsProvider> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(rootsProvider_);
    rootsProvider_ = std::move(provider);
  }
}

auto Client::clearRootsProvider() -> void
{
  std::optional<RootsProvider> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(rootsProvider_);
    rootsProvider_.reset();
  }
}

auto Client::notifyRootsListChanged() -> bool
{
  const auto negotiatedCapabilities = negotiatedClientCapabilities();
  if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->roots().has_value() || !negotiatedCapabilities->roots()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(kRootsListChangedNotificationMethod))
  {
    return false;
  }

  sendNotification(std::string(kRootsListChangedNotificationMethod), jsonrpc::JsonValue::object());
  return true;
}

auto Client::setSamplingCreateMessageHandler(SamplingCreateMessageHandler handler) -> void
{
  std::optional<SamplingCreateMessageHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(samplingCreateMessageHandler_);
    samplingCreateMessageHandler_ = std::move(handler);
  }
}

auto Client::clearSamplingCreateMessageHandler() -> void
{
  std::optional<SamplingCreateMessageHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(samplingCreateMessageHandler_);
    samplingCreateMessageHandler_.reset();
  }
}

auto Client::setFormElicitationHandler(FormElicitationHandler handler) -> void
{
  std::optional<FormElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(formElicitationHandler_);
    formElicitationHandler_ = std::move(handler);
  }
}

auto Client::clearFormElicitationHandler() -> void
{
  std::optional<FormElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(formElicitationHandler_);
    formElicitationHandler_.reset();
  }
}

auto Client::setUrlElicitationHandler(UrlElicitationHandler handler) -> void
{
  std::optional<UrlElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationHandler_);
    urlElicitationHandler_ = std::move(handler);
  }
}

auto Client::clearUrlElicitationHandler() -> void
{
  std::optional<UrlElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationHandler_);
    urlElicitationHandler_.reset();
  }
}

auto Client::setUrlElicitationCompletionHandler(UrlElicitationCompletionHandler handler) -> void
{
  std::optional<UrlElicitationCompletionHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationCompletionHandler_);
    urlElicitationCompletionHandler_ = std::move(handler);
  }
}

auto Client::clearUrlElicitationCompletionHandler() -> void
{
  std::optional<UrlElicitationCompletionHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationCompletionHandler_);
    urlElicitationCompletionHandler_.reset();
  }
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
