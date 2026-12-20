#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/stdio_runner.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/server/subscription_registry.hpp>

namespace
{

// Helper to create an initialize request JSON with the latest protocol version
static auto makeInitializeRequestJson() -> std::string
{
  return R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" + std::string(mcp::kLatestProtocolVersion)
    + R"(","capabilities":{},"clientInfo":{"name":"test-client","version":"1.0.0"}}})";
}

// Helper to create a notifications/initialized notification JSON
static auto makeInitializedNotificationJson() -> std::string
{
  return R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
}

// Minimal ServerFactory that creates a Server with at least one tool registered
// This is required for initialize to succeed (server needs to have capabilities)
static auto createMinimalServer() -> std::shared_ptr<mcp::server::Server>
{
  auto server = mcp::server::Server::create();

  // Register at least one tool so the server has tools capability
  mcp::server::ToolDefinition toolDef;
  toolDef.name = "ping";
  toolDef.description = "A simple ping tool for testing";
  toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
  toolDef.inputSchema["type"] = "object";
  toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();

  server->registerTool(std::move(toolDef),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         result.content.push_back(mcp::jsonrpc::JsonValue::object());
                         result.content[0]["type"] = "text";
                         result.content[0]["text"] = "pong";
                         return result;
                       });

  return server;
}

// Server advertising tools.listChanged so subscriptions/listen honors
// toolsListChanged (needed for modern subscription fan-out tests).
static auto createListChangedServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = true;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);

  mcp::server::ServerConfiguration config;
  config.capabilities = capabilities;
  return mcp::server::Server::create(std::move(config));
}

// Modern (2026-07-28) subscriptions/listen request opting into
// notifications/tools/list_changed.
static auto makeModernListenRequestJson() -> std::string
{
  return R"({"jsonrpc":"2.0","id":1,"method":"subscriptions/listen","params":{)"
         R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28",)"
         R"("io.modelcontextprotocol/clientCapabilities":{}},)"
         R"("notifications":{"toolsListChanged":true}}})";
}

/// Thread-safe line source: the stdio runner reads from it while the test
/// thread pushes lines, then closes it to end the input loop.
class BlockingLineSource final : public std::streambuf
{
public:
  auto push(std::string line) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      lines_.push_back(std::move(line));
    }
    cv_.notify_all();
  }

  auto close() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      closed_ = true;
    }
    cv_.notify_all();
  }

protected:
  auto underflow() -> int_type override
  {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return !lines_.empty() || closed_; });

    if (lines_.empty())
    {
      return traits_type::eof();
    }

    current_ = std::move(lines_.front());
    lines_.pop_front();
    current_ += '\n';

    char *data = current_.data();
    setg(data, data, data + current_.size());
    return traits_type::to_int_type(*data);
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::string> lines_;
  bool closed_ = false;
  std::string current_;
};

/// Output sink the runner thread writes to while the test thread reads what
/// has arrived so far. std::ostringstream is not safe for that.
class SharedOutput final : public std::streambuf
{
public:
  [[nodiscard]] auto str() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return text_;
  }

protected:
  auto overflow(int_type character) -> int_type override
  {
    if (!traits_type::eq_int_type(character, traits_type::eof()))
    {
      const std::scoped_lock lock(mutex_);
      text_ += traits_type::to_char_type(character);
    }
    return traits_type::not_eof(character);
  }

  auto xsputn(const char_type *data, std::streamsize count) -> std::streamsize override
  {
    const std::scoped_lock lock(mutex_);
    text_.append(data, static_cast<std::size_t>(count));
    return count;
  }

private:
  mutable std::mutex mutex_;
  std::string text_;
};

/// RAII: closes the input and joins the runner thread even when a REQUIRE
/// throws mid-test. Without it, a failed assertion between thread creation
/// and join() destroys a joinable std::thread -> std::terminate, which ctest
/// reports as "Subprocess aborted" instead of the actual assertion failure.
class RunnerShutdownGuard
{
public:
  RunnerShutdownGuard(BlockingLineSource &sourceIn, std::thread &runnerThreadIn)
    : source_(&sourceIn)
    , runnerThread_(&runnerThreadIn)
  {
  }
  RunnerShutdownGuard(const RunnerShutdownGuard &) = delete;
  auto operator=(const RunnerShutdownGuard &) -> RunnerShutdownGuard & = delete;

  ~RunnerShutdownGuard()
  {
    source_->close();
    if (runnerThread_->joinable())
    {
      runnerThread_->join();
    }
  }

private:
  BlockingLineSource *source_;
  std::thread *runnerThread_;
};

}  // namespace

TEST_CASE("StdioServerRunner handles valid initialize flow", "[server][stdio_runner]")
{
  // Create input: initialize request + notification + EOF
  std::ostringstream inputStream;
  inputStream << makeInitializeRequestJson() << '\n';
  inputStream << makeInitializedNotificationJson() << '\n';

  std::istringstream input(inputStream.str());
  std::ostringstream output;
  std::ostringstream stderrOutput;

  // Create runner with factory that produces minimal server
  mcp::server::StdioServerRunner runner(createMinimalServer);
  runner.run(input, output, stderrOutput);

  // Parse stdout - should contain exactly one JSON-RPC response (the initialize response)
  const std::string outputStr = output.str();
  REQUIRE_FALSE(outputStr.empty());

  const auto message = mcp::jsonrpc::parseMessage(outputStr);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message));

  const auto &response = std::get<mcp::jsonrpc::SuccessResponse>(message);
  // RequestId is a std::variant<std::int64_t, std::string>, extract the value for comparison
  REQUIRE(std::get<std::int64_t>(response.id) == std::int64_t {1});
  REQUIRE(response.result.is_object());
}

TEST_CASE("StdioServerRunner handles malformed JSON with parse error", "[server][stdio_runner]")
{
  // Create input: initialize request + notification + invalid JSON + EOF
  std::ostringstream inputStream;
  inputStream << makeInitializeRequestJson() << '\n';
  inputStream << makeInitializedNotificationJson() << '\n';
  inputStream << "not valid json" << '\n';

  std::istringstream input(inputStream.str());
  std::ostringstream output;
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(createMinimalServer);
  runner.run(input, output, stderrOutput);

  // Parse stdout - should contain exactly two JSON-RPC messages. Assert them
  // as a multiset, not by position: the initialize response is written by the
  // dispatch completion thread while the parse error is written inline by the
  // reader, so under concurrent dispatch (D5) their arrival order is not
  // guaranteed:
  // 1. initialize response (SuccessResponse)
  // 2. parse error response for invalid JSON (ErrorResponse, kParseError)
  const std::string outputStr = output.str();
  REQUIRE_FALSE(outputStr.empty());

  std::istringstream outputLines(outputStr);
  std::string line;
  std::size_t messageCount = 0;
  std::size_t successCount = 0;
  std::size_t parseErrorCount = 0;
  while (std::getline(outputLines, line))
  {
    if (line.empty())
    {
      continue;
    }
    ++messageCount;
    const auto message = mcp::jsonrpc::parseMessage(line);
    if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message))
    {
      ++successCount;
    }
    else if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message))
    {
      const auto &errorResponse = std::get<mcp::jsonrpc::ErrorResponse>(message);
      // Parse error should have hasUnknownId == true (id: null)
      REQUIRE(errorResponse.hasUnknownId);
      REQUIRE(errorResponse.error.code == static_cast<std::int64_t>(mcp::JsonRpcErrorCode::kParseError));
      ++parseErrorCount;
    }
  }
  REQUIRE(messageCount == 2);
  REQUIRE(successCount == 1);
  REQUIRE(parseErrorCount == 1);
}

TEST_CASE("StdioServerRunner never writes diagnostics to stdout", "[server][stdio_runner]")
{
  // Create input: initialize request + notification + invalid JSON + EOF
  std::ostringstream inputStream;
  inputStream << makeInitializeRequestJson() << '\n';
  inputStream << makeInitializedNotificationJson() << '\n';
  inputStream << "not valid json" << '\n';

  std::istringstream input(inputStream.str());
  std::ostringstream output;
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(createMinimalServer);
  runner.run(input, output, stderrOutput);

  // stdout should contain ONLY valid JSON-RPC messages (newline-delimited)
  const std::string outputStr = output.str();
  std::istringstream outputLines(outputStr);
  std::string line;

  while (std::getline(outputLines, line))
  {
    if (line.empty())
    {
      continue;
    }

    // Each line must be a valid JSON-RPC message (no diagnostic text)
    REQUIRE_NOTHROW(mcp::jsonrpc::parseMessage(line));
  }

  // Verify stderrOutput received diagnostics (for the malformed JSON case)
  // Note: stderrOutput may or may not contain logs depending on error handling path
}

TEST_CASE("StdioServerRunner writes diagnostics to stderrOutput when allowed", "[server][stdio_runner]")
{
  // Create input: initialize request + notification + invalid JSON + EOF
  std::ostringstream inputStream;
  inputStream << makeInitializeRequestJson() << '\n';
  inputStream << makeInitializedNotificationJson() << '\n';
  inputStream << "not valid json" << '\n';

  std::istringstream input(inputStream.str());
  std::ostringstream output;
  std::ostringstream stderrOutput;

  // Enable stderrOutput logging
  mcp::server::StdioServerRunnerOptions options;
  options.transportOptions.allowStderrLogs = true;

  mcp::server::StdioServerRunner runner(createMinimalServer, options);
  runner.run(input, output, stderrOutput);

  // With allowStderrLogs=true, stderrOutput should contain diagnostics
  const std::string stderrOutputStr = stderrOutput.str();
  // stderrOutput may contain parse error diagnostics - verify it's not empty
  // (exact content depends on error handling path)
  REQUIRE_FALSE(stderrOutputStr.empty());
}

TEST_CASE("StdioServerRunner opens subscriptions/listen and closes it gracefully", "[server][stdio_runner][subscriptions]")
{
  // A modern subscriptions/listen request, then EOF. The runner must keep the
  // input loop live (no blocking on the listen request), deliver the
  // acknowledgment first, and on shutdown (input EOF) close the stream
  // gracefully: notifications/cancelled followed by the final empty result.
  std::ostringstream inputStream;
  inputStream << makeModernListenRequestJson() << '\n';

  std::istringstream input(inputStream.str());
  std::ostringstream output;
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(createListChangedServer);
  runner.run(input, output, stderrOutput);

  std::istringstream outputLines(output.str());
  std::string line;

  // 1) Acknowledgment first, carrying the subscription id and honored filter
  REQUIRE(std::getline(outputLines, line));
  {
    const auto message = mcp::jsonrpc::parseMessage(line);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(message));
    const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
    REQUIRE(notification.method == "notifications/subscriptions/acknowledged");
    REQUIRE(notification.params.has_value());
    REQUIRE((*notification.params)["_meta"]["io.modelcontextprotocol/subscriptionId"].as<std::int64_t>() == 1);
    REQUIRE((*notification.params)["notifications"]["toolsListChanged"].as<bool>());
  }

  // 2) Graceful close: notifications/cancelled referencing the listen id
  REQUIRE(std::getline(outputLines, line));
  {
    const auto message = mcp::jsonrpc::parseMessage(line);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(message));
    const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
    REQUIRE(notification.method == "notifications/cancelled");
    REQUIRE((*notification.params)["requestId"].as<std::int64_t>() == 1);
  }

  // 3) Final empty result: the JSON-RPC response to the listen request
  REQUIRE(std::getline(outputLines, line));
  {
    const auto message = mcp::jsonrpc::parseMessage(line);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message));
    const auto &response = std::get<mcp::jsonrpc::SuccessResponse>(message);
    REQUIRE(std::get<std::int64_t>(response.id) == std::int64_t {1});
    REQUIRE(response.result["resultType"].as<std::string>() == "complete");
    REQUIRE(response.result["_meta"]["io.modelcontextprotocol/subscriptionId"].as<std::int64_t>() == 1);
  }

  // Nothing else on the channel
  REQUIRE_FALSE(std::getline(outputLines, line));
}

TEST_CASE("StdioServerRunner multiplexes opted-in notifications on the listen stream", "[server][stdio_runner][subscriptions]")
{
  // Threaded: keep the runner alive on a blocking line source, register a
  // tool (which fans out notifications/tools/list_changed), verify the
  // notification arrives after the ack with the subscription id, then close
  // the input and verify graceful shutdown.
  std::shared_ptr<mcp::server::Server> capturedServer;
  std::mutex serverMutex;

  auto factory = [&capturedServer, &serverMutex]() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = createListChangedServer();
    {
      const std::scoped_lock lock(serverMutex);
      capturedServer = server;
    }
    return server;
  };

  BlockingLineSource source;
  std::istream input(&source);
  SharedOutput outputBuffer;
  std::ostream output(&outputBuffer);
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(std::move(factory));
  std::thread runnerThread([&runner, &input, &output, &stderrOutput]() -> void { runner.run(input, output, stderrOutput); });
  RunnerShutdownGuard shutdownGuard {source, runnerThread};

  // Open the subscription
  source.push(makeModernListenRequestJson());

  // Wait for the acknowledgment
  bool ackSeen = false;
  for (int attempt = 0; attempt < 100 && !ackSeen; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    ackSeen = outputBuffer.str().find("notifications/subscriptions/acknowledged") != std::string::npos;
  }
  REQUIRE(ackSeen);

  // Trigger a tools-list-changed notification via the app-facing API
  {
    std::shared_ptr<mcp::server::Server> server;
    {
      const std::scoped_lock lock(serverMutex);
      server = capturedServer;
    }
    REQUIRE(server != nullptr);

    mcp::server::ToolDefinition toolDef;
    toolDef.name = "late-tool";
    toolDef.description = "registered after listen";
    toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
    toolDef.inputSchema["type"] = "object";
    toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
    server->registerTool(std::move(toolDef),
                         [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           mcp::server::CallToolResult result;
                           result.content = mcp::jsonrpc::JsonValue::array();
                           return result;
                         });
  }

  // The notification must arrive after the ack, stamped with subscriptionId
  bool notificationSeen = false;
  for (int attempt = 0; attempt < 100 && !notificationSeen; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    notificationSeen = outputBuffer.str().find("notifications/tools/list_changed") != std::string::npos;
  }
  REQUIRE(notificationSeen);

  const std::string outputWithNotification = outputBuffer.str();
  const std::size_t ackPos = outputWithNotification.find("notifications/subscriptions/acknowledged");
  const std::size_t notifyPos = outputWithNotification.find("notifications/tools/list_changed");
  REQUIRE(ackPos != std::string::npos);
  REQUIRE(notifyPos != std::string::npos);
  REQUIRE(ackPos < notifyPos);  // ack MUST precede any notification

  // End the stream: input EOF triggers the graceful-close sequence. The join
  // is explicit (rather than left to the guard) so the assertions below see
  // the runner's final output.
  source.close();
  runnerThread.join();

  REQUIRE(outputBuffer.str().find("notifications/cancelled") != std::string::npos);
  REQUIRE(outputBuffer.str().find("\"resultType\":\"complete\"") != std::string::npos);
}

TEST_CASE("StdioServerRunner honours spec-form notifications/cancelled and sends no final response", "[server][stdio_runner][subscriptions]")
{
  // The modern stdio cancellation form carries ONLY params.requestId (no
  // `_meta`). It must cancel the subscription: no further notifications are
  // delivered and NO response is written for the cancelled listen request.
  std::shared_ptr<mcp::server::Server> capturedServer;
  std::mutex serverMutex;

  auto factory = [&capturedServer, &serverMutex]() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = createListChangedServer();
    {
      const std::scoped_lock lock(serverMutex);
      capturedServer = server;
    }
    return server;
  };

  BlockingLineSource source;
  std::istream input(&source);
  SharedOutput outputBuffer;
  std::ostream output(&outputBuffer);
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(std::move(factory));
  std::thread runnerThread([&runner, &input, &output, &stderrOutput]() -> void { runner.run(input, output, stderrOutput); });
  RunnerShutdownGuard shutdownGuard {source, runnerThread};

  // Open the subscription and wait for the ack
  source.push(makeModernListenRequestJson());
  bool ackSeen = false;
  for (int attempt = 0; attempt < 100 && !ackSeen; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    ackSeen = outputBuffer.str().find("notifications/subscriptions/acknowledged") != std::string::npos;
  }
  REQUIRE(ackSeen);

  // Spec-form cancellation: no `_meta`, just requestId
  source.push(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})");

  // Wait until the runner has actually processed the cancellation: handling
  // notifications/cancelled drops the subscription from the registry. A fixed
  // sleep raced on loaded CI runners (Debug): the fan-out below then still
  // found the subscription live and delivered a list_changed notification,
  // tripping the size assertion.
  std::shared_ptr<mcp::server::Server> server;
  {
    const std::scoped_lock lock(serverMutex);
    server = capturedServer;
  }
  REQUIRE(server != nullptr);
  const auto registry = server->subscriptionRegistry();
  for (int attempt = 0; attempt < 500 && registry->activeCount() != 0; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
  }
  REQUIRE(registry->activeCount() == 0);
  const std::size_t outputAfterCancel = outputBuffer.str().size();

  // A subsequent tools-list change must NOT be delivered (subscription gone).
  {
    mcp::server::ToolDefinition toolDef;
    toolDef.name = "after-cancel-tool";
    toolDef.description = "registered after cancellation";
    toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
    toolDef.inputSchema["type"] = "object";
    toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
    server->registerTool(std::move(toolDef),
                         [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           mcp::server::CallToolResult result;
                           result.content = mcp::jsonrpc::JsonValue::array();
                           return result;
                         });
  }

  std::this_thread::sleep_for(std::chrono::milliseconds {50});
  REQUIRE(outputBuffer.str().size() == outputAfterCancel);

  // EOF: shutdown writes nothing for the cancelled request (no response, no
  // server-side cancelled notification), so output stays exactly one message.
  source.close();
  runnerThread.join();

  std::istringstream outputLines(outputBuffer.str());
  std::string line;
  REQUIRE(std::getline(outputLines, line));
  const auto message = mcp::jsonrpc::parseMessage(line);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(message));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(message).method == "notifications/subscriptions/acknowledged");
  REQUIRE_FALSE(std::getline(outputLines, line));
}

namespace
{

class RaceDetectingOutput final : public std::streambuf
{
public:
  auto armTrigger(std::string needle) -> void
  {
    const std::scoped_lock lock(mutex_);
    triggerNeedle_ = std::move(needle);
    triggered_ = false;
  }

  auto waitForTrigger() -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return triggered_; });
  }

  auto waitForSubstring(std::string_view needle, std::size_t minCount = 1) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock,
                        std::chrono::seconds {10},
                        [this, needle, minCount]() -> bool
                        {
                          std::size_t count = 0;
                          std::size_t pos = 0;
                          while ((pos = text_.find(needle, pos)) != std::string::npos)
                          {
                            ++count;
                            pos += needle.size();
                          }
                          return count >= minCount;
                        });
  }

  [[nodiscard]] auto overlapDetected() const -> bool { return overlapDetected_.load(); }

  [[nodiscard]] auto str() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return text_;
  }

protected:
  auto overflow(int_type character) -> int_type override
  {
    if (!traits_type::eq_int_type(character, traits_type::eof()))
    {
      const char ch = traits_type::to_char_type(character);
      xsputn(&ch, 1);
    }
    return traits_type::not_eof(character);
  }

  auto xsputn(const char_type *data, std::streamsize count) -> std::streamsize override
  {
    if (inFlight_.fetch_add(1) > 0)
    {
      overlapDetected_.store(true);
      cv_.notify_all();
    }

    bool shouldPause = false;
    {
      const std::scoped_lock lock(mutex_);
      text_.append(data, static_cast<std::size_t>(count));
      if (!triggerNeedle_.empty() && !triggered_ && std::string_view(data, static_cast<std::size_t>(count)).find(triggerNeedle_) != std::string_view::npos)
      {
        triggered_ = true;
        shouldPause = true;
      }
    }
    cv_.notify_all();

    if (shouldPause)
    {
      std::unique_lock pauseLock(pauseMutex_);
      cv_.wait_for(pauseLock, std::chrono::milliseconds {150}, [this]() -> bool { return overlapDetected_.load(); });
    }

    inFlight_.fetch_sub(1);
    cv_.notify_all();
    return count;
  }

private:
  std::atomic<int> inFlight_ {0};
  std::atomic<bool> overlapDetected_ {false};
  mutable std::mutex mutex_;
  std::mutex pauseMutex_;
  std::condition_variable cv_;
  std::string text_;
  std::string triggerNeedle_;
  bool triggered_ = false;
};

static auto makeDummyTool(std::string name) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition toolDef;
  toolDef.name = std::move(name);
  toolDef.description = "concurrent fan-out tool";
  toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
  toolDef.inputSchema["type"] = "object";
  toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  return toolDef;
}

}  // namespace

TEST_CASE("StdioServerRunner serializes outbound sender, catch-all error, and subscription writes through one lock", "[server][stdio_runner][F1-P-460]")
{
  struct SharedServer
  {
    std::mutex mutex;
    std::shared_ptr<mcp::server::Server> server;
  };
  const auto sharedServer = std::make_shared<SharedServer>();

  auto factory = [sharedServer]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::ToolsCapability toolsCapability;
    toolsCapability.listChanged = true;
    mcp::lifecycle::session::LoggingCapability loggingCapability;
    mcp::lifecycle::session::ServerCapabilities capabilities(loggingCapability, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);

    mcp::server::ServerConfiguration config;
    config.capabilities = capabilities;
    auto server = mcp::server::Server::create(std::move(config));

    server->registerRequestHandler("test/throw-int",
                                   [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     std::promise<mcp::jsonrpc::Response> promise;
                                     promise.set_exception(std::make_exception_ptr(42));
                                     return promise.get_future();
                                   });

    const std::scoped_lock lock(sharedServer->mutex);
    sharedServer->server = server;
    return server;
  };

  BlockingLineSource source;
  std::istream input(&source);
  RaceDetectingOutput outputBuffer;
  std::ostream output(&outputBuffer);
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(std::move(factory));
  std::thread runnerThread([&runner, &input, &output, &stderrOutput]() -> void { runner.run(input, output, stderrOutput); });
  RunnerShutdownGuard shutdownGuard {source, runnerThread};

  // The handshake is sequential, as a spec-compliant client sends it and as
  // every other peer in this repository does: the peer waits for the initialize
  // response before notifications/initialized. The runner's request handlers
  // run concurrently now (D5), so the initialize handler and the inline
  // notification handler are no longer serialized by the read loop; the session
  // state machine advances in handshake order either way.
  source.push(makeInitializeRequestJson());
  REQUIRE(outputBuffer.waitForSubstring("serverInfo"));
  source.push(makeInitializedNotificationJson());
  source.push(makeModernListenRequestJson());
  REQUIRE(outputBuffer.waitForSubstring("notifications/subscriptions/acknowledged"));

  std::shared_ptr<mcp::server::Server> server;
  {
    const std::scoped_lock lock(sharedServer->mutex);
    server = sharedServer->server;
  }
  REQUIRE(server != nullptr);

  // 1. Outbound sender (emitLogMessage) racing StdioSubscriptionSink (registerTool).
  outputBuffer.armTrigger("from-outbound-sender");
  std::thread outboundThread(
    [server]() -> void
    {
      mcp::jsonrpc::RequestContext modernContext;
      modernContext.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
      modernContext.logLevel = "debug";
      static_cast<void>(server->emitLogMessage(modernContext, mcp::server::LogLevel::kInfo, mcp::jsonrpc::JsonValue("from-outbound-sender")));
    });

  REQUIRE(outputBuffer.waitForTrigger());
  server->registerTool(makeDummyTool("concurrent-sub-1"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult {}; });
  outboundThread.join();
  REQUIRE(outputBuffer.waitForSubstring("notifications/tools/list_changed", 1));
  REQUIRE_FALSE(outputBuffer.overlapDetected());

  // 2. Request error-response write path racing StdioSubscriptionSink (registerTool).
  outputBuffer.armTrigger("Request handler threw an exception.");
  source.push(R"({"jsonrpc":"2.0","id":77,"method":"test/throw-int","params":{}})");
  REQUIRE(outputBuffer.waitForTrigger());
  server->registerTool(makeDummyTool("concurrent-sub-2"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult {}; });
  REQUIRE(outputBuffer.waitForSubstring("notifications/tools/list_changed", 2));
  REQUIRE_FALSE(outputBuffer.overlapDetected());

  source.close();
  runnerThread.join();

  // Every emitted line must parse cleanly without interleaving.
  std::istringstream lines(outputBuffer.str());
  std::string line;
  bool sawLog = false;
  bool sawInternalError = false;
  std::size_t subscriptionToolsChangedCount = 0;
  std::size_t legacyToolsChangedCount = 0;
  while (std::getline(lines, line))
  {
    REQUIRE_FALSE(line.empty());
    const auto parsed = mcp::jsonrpc::parseMessage(line);
    if (std::holds_alternative<mcp::jsonrpc::Notification>(parsed))
    {
      const auto &notif = std::get<mcp::jsonrpc::Notification>(parsed);
      if (notif.method == "notifications/message")
      {
        sawLog = true;
      }
      else if (notif.method == "notifications/tools/list_changed")
      {
        const bool hasSubId =
          notif.params.has_value() && notif.params->is_object() && notif.params->contains("_meta") && (*notif.params)["_meta"].contains("io.modelcontextprotocol/subscriptionId");
        if (hasSubId)
        {
          ++subscriptionToolsChangedCount;
        }
        else
        {
          ++legacyToolsChangedCount;
        }
      }
    }
    else if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(parsed))
    {
      const auto &err = std::get<mcp::jsonrpc::ErrorResponse>(parsed);
      if (err.id == mcp::jsonrpc::RequestId {std::int64_t {77}})
      {
        sawInternalError = true;
      }
    }
  }
  REQUIRE(sawLog);
  REQUIRE(sawInternalError);
  REQUIRE(subscriptionToolsChangedCount == 2);
  REQUIRE(legacyToolsChangedCount == 2);
}

TEST_CASE("StdioServerRunner writes nothing to closed output after run exits", "[server][stdio_runner][F1-N-460]")
{
  std::shared_ptr<mcp::server::Server> capturedServer;
  auto factory = [&capturedServer]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::LoggingCapability loggingCapability;
    mcp::lifecycle::session::ServerCapabilities capabilities(loggingCapability, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    mcp::server::ServerConfiguration config;
    config.capabilities = capabilities;
    capturedServer = mcp::server::Server::create(std::move(config));
    return capturedServer;
  };

  std::istringstream input(makeInitializeRequestJson() + "\n" + makeInitializedNotificationJson() + "\n");
  std::ostringstream output;
  std::ostringstream stderrOutput;

  mcp::server::StdioServerRunner runner(std::move(factory));
  runner.run(input, output, stderrOutput);

  REQUIRE(capturedServer != nullptr);
  const std::size_t sizeAfterRun = output.str().size();

  mcp::jsonrpc::RequestContext modernContext;
  modernContext.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
  modernContext.logLevel = "debug";
  static_cast<void>(capturedServer->emitLogMessage(modernContext, mcp::server::LogLevel::kError, mcp::jsonrpc::JsonValue("post-run-log")));

  REQUIRE(output.str().size() == sizeAfterRun);
}
TEST_CASE("StdioServerRunner answers overflowed pending subscription with an error response instead of silent drop", "[server][stdio_runner][F1-N-789]")
{
  class AckGatedOutput final : public std::streambuf
  {
  public:
    auto waitForAckWrite() -> bool
    {
      std::unique_lock<std::mutex> lock(mutex_);
      return cv_.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return ackPaused_; });
    }

    auto release() -> void
    {
      {
        const std::scoped_lock lock(mutex_);
        released_ = true;
      }
      cv_.notify_all();
    }

    [[nodiscard]] auto str() const -> std::string
    {
      const std::scoped_lock lock(mutex_);
      return text_;
    }

  protected:
    auto overflow(int_type character) -> int_type override
    {
      if (!traits_type::eq_int_type(character, traits_type::eof()))
      {
        const char ch = traits_type::to_char_type(character);
        xsputn(&ch, 1);
      }
      return traits_type::not_eof(character);
    }

    auto xsputn(const char_type *data, std::streamsize count) -> std::streamsize override
    {
      bool shouldPause = false;
      {
        const std::scoped_lock lock(mutex_);
        text_.append(data, static_cast<std::size_t>(count));
        if (!ackPaused_ && text_.find("notifications/subscriptions/acknowledged") != std::string::npos)
        {
          ackPaused_ = true;
          shouldPause = true;
        }
      }
      cv_.notify_all();

      if (shouldPause)
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return released_; });
      }
      return count;
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool ackPaused_ = false;
    bool released_ = false;
    std::string text_;
  };

  struct SharedServer
  {
    std::mutex mutex;
    std::shared_ptr<mcp::server::Server> server;
  };
  const auto sharedServer = std::make_shared<SharedServer>();

  auto factory = [sharedServer]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::ToolsCapability toolsCapability;
    toolsCapability.listChanged = true;
    mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
    mcp::server::ServerConfiguration config;
    config.capabilities = capabilities;
    auto server = mcp::server::Server::create(std::move(config));
    const std::scoped_lock lock(sharedServer->mutex);
    sharedServer->server = server;
    return server;
  };

  BlockingLineSource source;
  std::istream input(&source);
  AckGatedOutput outputBuffer;
  std::ostream output(&outputBuffer);
  std::ostringstream stderrOutput;

  struct OutputReleaseGuard
  {
    AckGatedOutput &buf;
    ~OutputReleaseGuard() { buf.release(); }
  } outputReleaseGuard {outputBuffer};

  mcp::server::StdioServerRunner runner(std::move(factory));
  std::thread runnerThread([&runner, &input, &output, &stderrOutput]() -> void { runner.run(input, output, stderrOutput); });
  RunnerShutdownGuard shutdownGuard {source, runnerThread};

  source.push(makeModernListenRequestJson());
  REQUIRE(outputBuffer.waitForAckWrite());

  std::shared_ptr<mcp::server::Server> server;
  {
    const std::scoped_lock lock(sharedServer->mutex);
    server = sharedServer->server;
  }
  REQUIRE(server != nullptr);

  // Overflow the pending subscription buffer while StdioServerRunner is paused
  // between openSubscriptionStream() and activate().
  for (std::size_t i = 0; i < 4097; ++i)
  {
    static_cast<void>(server->subscriptionRegistry()->notifyToolsListChanged());
  }

  outputBuffer.release();
  source.close();
  runnerThread.join();

  REQUIRE(server->subscriptionRegistry()->activeCount() == 0);

  std::istringstream lines(outputBuffer.str());
  std::string line;
  bool sawAck = false;
  bool sawErrorResponse = false;
  while (std::getline(lines, line))
  {
    if (line.empty())
    {
      continue;
    }
    const auto parsed = mcp::jsonrpc::parseMessage(line);
    if (std::holds_alternative<mcp::jsonrpc::Notification>(parsed))
    {
      if (std::get<mcp::jsonrpc::Notification>(parsed).method == "notifications/subscriptions/acknowledged")
      {
        sawAck = true;
      }
    }
    else if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(parsed))
    {
      const auto &err = std::get<mcp::jsonrpc::ErrorResponse>(parsed);
      if (err.id == mcp::jsonrpc::RequestId {std::int64_t {1}})
      {
        sawErrorResponse = true;
      }
    }
  }
  REQUIRE(sawAck);
  REQUIRE(sawErrorResponse);
}

TEST_CASE("StdioServerRunner: stop() of a moved-from runner does nothing and the moved-to runner serves", "[server][stdio_runner]")
{
  mcp::server::StdioServerRunner original(createMinimalServer);
  mcp::server::StdioServerRunner moved(std::move(original));

  original.stop();

  std::istringstream input(makeInitializeRequestJson() + '\n');
  std::ostringstream output;
  std::ostringstream errors;
  moved.run(input, output, errors);

  const std::string outputText = output.str();
  REQUIRE_FALSE(outputText.empty());
  const auto message = mcp::jsonrpc::parseMessage(outputText);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message));
  CHECK(std::get<mcp::jsonrpc::SuccessResponse>(message).id == mcp::jsonrpc::RequestId {std::int64_t {1}});
}

TEST_CASE("StdioServerRunner: move assignment to itself leaves the runner serving", "[server][stdio_runner]")
{
  mcp::server::StdioServerRunner runner(createMinimalServer);
  mcp::server::StdioServerRunner &sameRunner = runner;
  runner = std::move(sameRunner);

  std::istringstream input(makeInitializeRequestJson() + '\n');
  std::ostringstream output;
  std::ostringstream errors;
  runner.run(input, output, errors);

  const std::string outputText = output.str();
  REQUIRE_FALSE(outputText.empty());
  const auto message = mcp::jsonrpc::parseMessage(outputText);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message));
  CHECK(std::get<mcp::jsonrpc::SuccessResponse>(message).id == mcp::jsonrpc::RequestId {std::int64_t {1}});
}

TEST_CASE("StdioServerRunner: run() of a moved-from runner throws std::logic_error and reads nothing", "[server][stdio_runner]")
{
  std::atomic<int> serversBuilt {0};
  mcp::server::StdioServerRunner original(
    [&serversBuilt]() -> std::shared_ptr<mcp::server::Server>
    {
      ++serversBuilt;
      return createMinimalServer();
    });
  const mcp::server::StdioServerRunner moved(std::move(original));

  std::istringstream input(makeInitializeRequestJson() + '\n');
  std::ostringstream output;
  std::ostringstream errors;
  CHECK_THROWS_AS(original.run(input, output, errors), std::logic_error);
  CHECK_THROWS_AS(original.run(), std::logic_error);

  CHECK(serversBuilt.load() == 0);
  CHECK(output.str().empty());
  CHECK(input.tellg() == std::streampos {0});
}

TEST_CASE("StdioServerRunner: options() of a moved-from runner throws std::logic_error", "[server][stdio_runner]")
{
  mcp::server::StdioServerRunnerOptions options;
  options.transportOptions.allowStderrLogs = false;
  mcp::server::StdioServerRunner original(createMinimalServer, options);
  const mcp::server::StdioServerRunner moved(std::move(original));

  CHECK_THROWS_AS(original.options(), std::logic_error);
  CHECK_FALSE(moved.options().transportOptions.allowStderrLogs);
}
