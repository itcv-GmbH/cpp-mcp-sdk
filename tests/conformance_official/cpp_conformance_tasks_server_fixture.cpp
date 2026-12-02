// C++ tasks server fixture for the official MCP conformance suite
// (@modelcontextprotocol/conformance, server mode): the tasks-* extension
// scenarios (io.modelcontextprotocol/tasks), which the suite runs at protocol
// revision 2026-07-28. The L4 lane runs the TypeScript ext-tasks requester
// against the same binary.
//
// It serves the tools the scenario descriptions name, through the SDK's
// public API only:
//   greet               sync only: "Hello, {name}!"
//   slow_compute        task-supporting (handler-directed runAsTask): waits
//                       `seconds`, wakes early on tasks/cancel
//   failing_job         task support "required" (static policy): a tool
//                       execution error (isError) after about one second
//   protocol_error_job  task-supporting: the work throws ToolCallError, a
//                       JSON-RPC error that fails the task
//   confirm_delete      task support "optional" (static policy): a multi
//                       round-trip handler asking for one confirmation, which
//                       the SDK turns into in-task input
//   multi_input         task-supporting: asks for two inputs at once
//   test_tool_with_task multi round-trip input on tools/call first, then the
//                       task (MRTR before task creation)

#include <algorithm>
#include <chrono>
#include <cmath>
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

#include <mcp/ext/extension_errors.hpp>
#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/server/tool_call_error.hpp>
#include <mcp/server/tool_task_context.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::server::CallToolResult;
using mcp::server::ToolCallContext;
using mcp::server::ToolTaskContext;

// Tasks stay readable for five minutes; clients are told to poll every 250 ms.
constexpr std::int64_t kTaskTtlMs = 300000;
constexpr std::int64_t kPollIntervalMs = 250;
constexpr double kMaxComputeSeconds = 120.0;
constexpr std::chrono::milliseconds kFailingJobDelay {1000};
constexpr std::chrono::milliseconds kProtocolErrorDelay {200};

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

auto stringArgument(const JsonValue &arguments, std::string_view name, std::string_view fallback) -> std::string
{
  if (arguments.is_object() && arguments.contains(name) && arguments[name].is_string())
  {
    return arguments[name].as<std::string>();
  }
  return std::string(fallback);
}

/// `seconds` of slow_compute, clamped to [0, kMaxComputeSeconds].
auto computeDuration(const JsonValue &arguments) -> std::chrono::milliseconds
{
  double seconds = 0.0;
  if (arguments.is_object() && arguments.contains("seconds") && arguments["seconds"].is_number())
  {
    seconds = arguments["seconds"].as<double>();
  }
  if (!std::isfinite(seconds))
  {
    seconds = 0.0;
  }
  seconds = std::clamp(seconds, 0.0, kMaxComputeSeconds);
  return std::chrono::milliseconds(static_cast<std::int64_t>(std::llround(seconds * 1000.0)));
}

auto elicitationRequest(std::string_view message, std::string_view field, std::string_view fieldType) -> JsonValue
{
  JsonValue property = JsonValue::object();
  property["type"] = std::string(fieldType);

  JsonValue schema = JsonValue::object();
  schema["type"] = "object";
  schema["properties"] = JsonValue::object();
  schema["properties"][field] = std::move(property);
  schema["required"] = JsonValue::array();
  schema["required"].push_back(std::string(field));

  JsonValue params = JsonValue::object();
  params["mode"] = "form";
  params["message"] = std::string(message);
  params["requestedSchema"] = std::move(schema);

  JsonValue request = JsonValue::object();
  request["method"] = std::string(mcp::mrtr::kElicitationCreateMethod);
  request["params"] = std::move(params);
  return request;
}

/// `content.<field>` of an accepted elicitation response, if present.
auto acceptedContent(const JsonValue &response, std::string_view field) -> std::optional<JsonValue>
{
  if (!response.is_object() || !response.contains("action") || !response["action"].is_string() || response["action"].as<std::string>() != "accept")
  {
    return std::nullopt;
  }
  if (!response.contains("content") || !response["content"].is_object() || !response["content"].contains(field))
  {
    return std::nullopt;
  }
  return response["content"][field];
}

/// The client's answer for @p key on a retried request, or nullptr.
auto findResponse(const ToolCallContext &context, const std::string &key) -> const JsonValue *
{
  if (!context.inputResponses.has_value())
  {
    return nullptr;
  }
  const auto found = context.inputResponses->find(key);
  return found == context.inputResponses->end() ? nullptr : &found->second;
}

auto objectSchema(std::string_view json = R"({"type":"object"})") -> JsonValue
{
  return JsonValue::parse(json);
}

auto toolDefinition(std::string name, std::string description, JsonValue inputSchema, std::optional<std::string> staticTaskSupport = std::nullopt) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.inputSchema = std::move(inputSchema);
  if (staticTaskSupport.has_value())
  {
    // 2025-11-25 `execution.taskSupport`; on 2026-07-28 the SDK applies it as
    // the server-side policy (required: -32021 without a declaration).
    definition.execution = JsonValue::object();
    (*definition.execution)["taskSupport"] = *staticTaskSupport;
  }
  return definition;
}

auto taskOptions() -> mcp::server::ToolTaskOptions
{
  mcp::server::ToolTaskOptions options;
  options.ttlMs = kTaskTtlMs;
  options.pollIntervalMs = kPollIntervalMs;
  return options;
}

auto registerSyncTools(mcp::server::Server &server) -> void
{
  server.registerTool(
    toolDefinition("greet", "Returns a greeting (never a task)", objectSchema(R"({"type":"object","properties":{"name":{"type":"string"}},"required":["name"]})")),
    [](const ToolCallContext &context) -> CallToolResult { return CallToolResult::text("Hello, " + stringArgument(context.arguments, "name", "World") + "!"); });
}

auto registerComputeTools(mcp::server::Server &server) -> void
{
  // The handler decides per request: a task when the request may be answered
  // with one, else the same work inline.
  server.registerTool(toolDefinition("slow_compute",
                                     "Waits `seconds` seconds, then returns a result; settles to cancelled on tasks/cancel",
                                     objectSchema(R"({"type":"object","properties":{"seconds":{"type":"number","minimum":0},"label":{"type":"string"}},"required":["seconds"]})")),
                      [](const ToolCallContext &context) -> CallToolResult
                      {
                        const std::chrono::milliseconds duration = computeDuration(context.arguments);
                        const std::string label = stringArgument(context.arguments, "label", "unlabelled");
                        return CallToolResult::runAsTask(
                          [duration, label](ToolTaskContext &task) -> CallToolResult
                          {
                            if (task.waitForCancellation(duration))
                            {
                              // Discarded: a cancelled task keeps its cancelled status.
                              return CallToolResult::errorText("slow_compute " + label + " was cancelled");
                            }
                            return CallToolResult::text("slow_compute " + label + " finished after " + std::to_string(duration.count()) + " ms");
                          },
                          taskOptions());
                      });

  server.registerTool(toolDefinition("failing_job", "Always fails with a tool execution error after about one second (task required)", objectSchema(), "required"),
                      [](const ToolCallContext &) -> CallToolResult
                      {
                        return CallToolResult::runAsTask(
                          [](ToolTaskContext &task) -> CallToolResult
                          {
                            static_cast<void>(task.waitForCancellation(kFailingJobDelay));
                            return CallToolResult::errorText("failing_job: the job ran and reported an error");
                          });
                      });

  server.registerTool(toolDefinition("protocol_error_job", "Fails with a JSON-RPC internal error (the task moves to failed)", objectSchema()),
                      [](const ToolCallContext &) -> CallToolResult
                      {
                        return CallToolResult::runAsTask(
                          [](ToolTaskContext &task) -> CallToolResult
                          {
                            static_cast<void>(task.waitForCancellation(kProtocolErrorDelay));
                            throw mcp::server::ToolCallError(mcp::jsonrpc::makeInternalError(std::nullopt, "protocol_error_job: internal failure"),
                                                             std::string("protocol_error_job failed with a protocol error"));
                          },
                          taskOptions());
                      });
}

auto registerInputTools(mcp::server::Server &server) -> void
{
  // A plain multi round-trip handler under the static "optional" policy: in a
  // task, the SDK surfaces its inputRequests on tasks/get and resumes it with
  // the tasks/update answers; without a task it is an ordinary MRTR exchange.
  server.registerTool(toolDefinition("confirm_delete",
                                     "Asks for one confirmation, then reports whether the file was deleted",
                                     objectSchema(R"({"type":"object","properties":{"filename":{"type":"string"}},"required":["filename"]})"),
                                     "optional"),
                      [](const ToolCallContext &context) -> CallToolResult
                      {
                        const std::string filename = stringArgument(context.arguments, "filename", "unnamed");
                        const JsonValue *answer = findResponse(context, "confirm");
                        if (answer == nullptr)
                        {
                          CallToolResult result;
                          result.inputRequired = mcp::mrtr::InputRequiredResult {
                            mcp::mrtr::InputRequests {{"confirm", elicitationRequest("Delete " + filename + "?", "confirm", "boolean")}}, std::nullopt};
                          return result;
                        }

                        const std::optional<JsonValue> confirmed = acceptedContent(*answer, "confirm");
                        const bool deleted = confirmed.has_value() && confirmed->is_bool() && confirmed->as<bool>();
                        return CallToolResult::text(deleted ? "Deleted " + filename : "Kept " + filename);
                      });

  // Two input requests in one round, so both keys are pending at once.
  server.registerTool(
    toolDefinition("multi_input", "Asks for a name and a confirmation at the same time", objectSchema()),
    [](const ToolCallContext &) -> CallToolResult
    {
      return CallToolResult::runAsTask(
        [](ToolTaskContext &task) -> CallToolResult
        {
          const std::optional<mcp::mrtr::InputResponses> answers = task.requestInput(
            mcp::mrtr::InputRequests {{"name", elicitationRequest("Your name?", "name", "string")}, {"confirm", elicitationRequest("Proceed?", "confirm", "boolean")}},
            std::string("Waiting for two answers"));
          if (!answers.has_value())
          {
            return CallToolResult::errorText("multi_input ended before both inputs arrived");
          }

          const std::optional<JsonValue> name = acceptedContent(answers->at("name"), "name");
          const std::optional<JsonValue> confirm = acceptedContent(answers->at("confirm"), "confirm");
          const std::string nameText = name.has_value() && name->is_string() ? name->as<std::string>() : std::string("unknown");
          const bool confirmed = confirm.has_value() && confirm->is_bool() && confirm->as<bool>();
          return CallToolResult::text("multi_input: " + nameText + (confirmed ? " confirmed" : " not confirmed"));
        },
        taskOptions());
    });

  // Task support "required" whose input is gathered by multi round-trip on
  // tools/call before the task exists. The SDK's static policy would create
  // the task on the first round, so the handler decides: -32021 without a
  // task declaration, input_required first, the task on the retry.
  server.registerTool(toolDefinition("test_tool_with_task", "Asks for user_name, then finishes as a task", objectSchema()),
                      [](const ToolCallContext &context) -> CallToolResult
                      {
                        if (!context.taskCreationAllowed)
                        {
                          throw mcp::server::ToolCallError(mcp::ext::makeMissingExtensionError(mcp::util::kTasksExtensionId));
                        }

                        const JsonValue *answer = findResponse(context, "user_name");
                        if (answer == nullptr)
                        {
                          CallToolResult result;
                          result.inputRequired =
                            mcp::mrtr::InputRequiredResult {mcp::mrtr::InputRequests {{"user_name", elicitationRequest("What is your name?", "name", "string")}}, std::nullopt};
                          return result;
                        }

                        const std::optional<JsonValue> name = acceptedContent(*answer, "name");
                        const std::string userName = name.has_value() && name->is_string() ? name->as<std::string>() : std::string("unknown");
                        return CallToolResult::runAsTask(
                          [userName](ToolTaskContext &) -> CallToolResult { return CallToolResult::text("Hello, " + userName + "! The task is done."); }, taskOptions());
                      });
}

auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-conformance-tasks-server", "1.0.0");
  configuration.defaultTaskTtl = kTaskTtlMs;
  configuration.defaultTaskPollInterval = kPollIntervalMs;

  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));
  registerSyncTools(*server);
  registerComputeTools(*server);
  registerInputTools(*server);
  return server;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = options.bindAddress;
    runnerOptions.transportOptions.http.endpoint.bindLocalhostOnly = true;
    runnerOptions.transportOptions.http.endpoint.port = options.port;
    runnerOptions.transportOptions.http.endpoint.path = options.path;

    mcp::server::StreamableHttpServerRunner runner([]() -> std::shared_ptr<mcp::server::Server> { return makeServer(); }, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp conformance tasks server listening on http://" << options.bindAddress << ':' << runner.localPort() << options.path << '\n';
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
    std::cerr << "cpp_conformance_tasks_server_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
