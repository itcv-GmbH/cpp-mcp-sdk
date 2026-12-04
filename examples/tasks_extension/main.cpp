// Tasks extension (io.modelcontextprotocol/tasks, protocol revision 2026-07-28).
//
// The server's `book_table` tool answers with a task instead of a result. The task
// asks the client for the party size while it runs (in-task input); the client polls
// the task with tasks/get, answers the question through its elicitation handler and
// prints the final result. Server and client run in this process and talk Streamable
// HTTP over 127.0.0.1.

#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <mcp/client/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/schema/schema_builder.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/util/all.hpp>

using mcp::jsonrpc::JsonValue;
using mcp::server::CallToolResult;

static constexpr std::int64_t kPollIntervalMs = 200;
static constexpr std::int64_t kGuests = 4;
static constexpr std::chrono::seconds kWaitTimeout {30};

/// The question the task asks while it runs: a form-mode `elicitation/create` request.
static auto guestsQuestion(const std::string &restaurant) -> JsonValue
{
  JsonValue request = JsonValue::parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "requestedSchema": {"type": "object", "properties": {"guests": {"type": "integer", "minimum": 1}}, "required": ["guests"]}
    }
  })");
  request["params"]["message"] = "How many guests for " + restaurant + "?";
  return request;
}

/// The task's work. It runs on a server worker thread after the client got the task id.
static auto bookTable(mcp::server::ToolTaskContext &task) -> CallToolResult
{
  const std::string restaurant = task.arguments()["restaurant"].as<std::string>();

  mcp::mrtr::InputRequests questions;
  questions.emplace("guests", guestsQuestion(restaurant));
  // Moves the task to input_required and blocks until tasks/update answers the key.
  const std::optional<mcp::mrtr::InputResponses> answers = task.requestInput(std::move(questions), "Waiting for the party size");
  if (!answers.has_value())
  {
    return CallToolResult::errorText("The booking was cancelled.");
  }

  const JsonValue &answer = answers->at("guests");
  if (answer["action"].as<std::string>() != "accept")
  {
    return CallToolResult::errorText("The client declined to give the party size.");
  }

  task.setStatusMessage("Confirming the reservation");
  const std::int64_t guests = answer["content"]["guests"].as<std::int64_t>();
  return CallToolResult::text("Booked a table for " + std::to_string(guests) + " at " + restaurant + ".");
}

static auto makeServerBuilder() -> std::shared_ptr<mcp::server::SimpleServer>
{
  auto builder = std::make_shared<mcp::server::SimpleServer>(mcp::server::SimpleServer::create("example-tasks-server", "1.0.0"));
  builder
    // Extensions are off unless enabled: this advertises the tasks extension.
    ->extension(std::string(mcp::util::kTasksExtensionId))
    .tool("book_table",
          "Book a table; runs as a task and asks for the party size",
          mcp::schema::object().requiredString("restaurant").build(),
          [](const mcp::server::ToolCallContext &) -> CallToolResult
          {
            mcp::server::ToolTaskOptions options;
            options.pollIntervalMs = kPollIntervalMs;
            options.statusMessage = "Looking for a free table";
            // Without a tasks declaration from the client the work runs inline instead.
            return CallToolResult::runAsTask(bookTable, options);
          });
  return builder;
}

static auto makeClient(const std::string &endpoint) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();

  // The task asks for form input, so the client declares form elicitation.
  mcp::lifecycle::session::ElicitationCapability elicitation;
  elicitation.form = true;
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, std::nullopt, elicitation, std::nullopt, std::nullopt);
  client->setInitializeConfiguration(std::move(configuration));
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  // Sent in every request's _meta; without it the server answers synchronously.
  client->declareExtension(std::string(mcp::util::kTasksExtensionId));

  client->setFormElicitationHandler(
    [](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &request) -> mcp::client::FormElicitationResult
    {
      std::cout << "[client] server asks: " << request.message << " -> " << kGuests << '\n';
      mcp::client::FormElicitationResult result;
      result.action = mcp::client::ElicitationAction::kAccept;
      result.content = JsonValue::object();
      (*result.content)["guests"] = kGuests;
      return result;
    });

  mcp::transport::http::HttpClientOptions http;
  http.endpointUrl = endpoint;
  client->connectHttp(http);
  client->start();
  return client;
}

auto main() -> int
{
  try
  {
    const std::shared_ptr<mcp::server::SimpleServer> builder = makeServerBuilder();
    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    runnerOptions.transportOptions.http.endpoint.path = "/mcp";
    runnerOptions.transportOptions.http.endpoint.port = 0;
    mcp::server::StreamableHttpServerRunner runner([builder]() -> std::shared_ptr<mcp::server::Server> { return builder->build(); }, runnerOptions);
    runner.start();

    const std::string endpoint = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    std::cout << "[server] listening at " << endpoint << '\n';
    const std::shared_ptr<mcp::client::Client> client = makeClient(endpoint);

    JsonValue arguments = JsonValue::object();
    arguments["restaurant"] = "Chez Nous";
    const mcp::client::ToolCallOutcome outcome = client->callToolOrTask("book_table", std::move(arguments));
    if (!outcome.task.has_value())
    {
      std::cerr << "The server answered without a task.\n";
      client->stop();
      runner.stop();
      return 1;
    }

    mcp::client::TaskHandle handle = *outcome.task;
    std::cout << "[client] created task " << handle.taskId() << '\n';

    mcp::client::TaskWaitOptions waitOptions;
    waitOptions.timeout = kWaitTimeout;
    waitOptions.onStatus = [](const mcp::util::Task &task) -> void
    { std::cout << "[client] task status: " << mcp::util::toString(task.status) << " (" << task.statusMessage.value_or("") << ")\n"; };
    // Polls tasks/get at the server's pollIntervalMs and answers inputRequests through the
    // elicitation handler above (tasks/update).
    const mcp::util::Task finished = client->waitForTask(handle, waitOptions);

    int exitCode = 1;
    if (finished.status == mcp::util::TaskStatus::kCompleted && finished.result.has_value())
    {
      std::cout << "[client] result: " << (*finished.result)["content"][0]["text"].as<std::string>() << '\n';
      exitCode = 0;
    }

    client->stop();
    runner.stop();
    return exitCode;
  }
  catch (const std::exception &error)
  {
    std::cerr << "tasks_extension failed: " << error.what() << '\n';
    return 1;
  }
}
