// Acceptance tests for package STD: the stdio transports
// (.mydocs/plans/plan-concurrency-model.md, sections 6.8 and 8.11;
// registry tests/extensions/registry/cm_planned.json, scenarios CM-P-230..CM-N-233).
//
// The cases script their child with /bin/sh, so they are POSIX only and skip on Windows.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/server/call_tool_result.hpp>
#include <mcp/transport/all.hpp>

#include "cm_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using mcp::client::Client;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::Response;

/// Bound for something that must happen; generous for a loaded machine.
constexpr std::chrono::seconds kBound {10};

#ifndef _WIN32

auto shellClient(std::string script) -> mcp::transport::StdioClientOptions
{
  mcp::transport::StdioClientOptions options;
  options.executablePath = "/bin/sh";
  options.arguments = {"-c", std::move(script)};
  return options;
}

auto shellSpawn(std::string script, mcp::transport::StdioClientStderrMode stderrMode) -> mcp::transport::StdioSubprocessSpawnOptions
{
  mcp::transport::StdioSubprocessSpawnOptions options;
  options.argv = {"/bin/sh", "-c", std::move(script)};
  options.stderrMode = stderrMode;
  return options;
}

/// A runtime with one thread per executor, and a client on it.
struct OneThreadRig
{
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  std::shared_ptr<Client> client;

  OneThreadRig()
  {
    mcp::runtime::RuntimeOptions runtimeOptions;
    runtimeOptions.ioThreads = 1;
    runtimeOptions.handlerThreads = 1;
    runtimeOptions.blockingThreads = 1;
    runtime = mcp::runtime::Runtime::create(runtimeOptions);

    mcp::lifecycle::session::SessionOptions sessionOptions;
    sessionOptions.runtime = runtime;
    client = Client::create(std::move(sessionOptions));
  }
};

auto threadOf(const boost::asio::any_io_executor &executor) -> std::thread::id
{
  std::promise<std::thread::id> id;
  boost::asio::post(executor, [&id]() -> void { id.set_value(std::this_thread::get_id()); });
  return id.get_future().get();
}

/// Set once, with the thread that set it.
struct Seen
{
  std::promise<std::thread::id> on;
  std::once_flag once;

  auto mark() -> void
  {
    std::call_once(once, [this]() -> void { on.set_value(std::this_thread::get_id()); });
  }
};

auto waitFor(const std::shared_ptr<Seen> &seen) -> std::optional<std::thread::id>
{
  std::future<std::thread::id> on = seen->on.get_future();
  if (on.wait_for(kBound) != std::future_status::ready)
  {
    return std::nullopt;
  }
  return on.get();
}

#endif

}  // namespace

TEST_CASE("stdio: the reader thread never runs a handler", "[concurrency][cm][CM-N-233]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const OneThreadRig rig;
  const std::thread::id handlerThread = threadOf(rig.runtime->handlerExecutor());

  const auto notified = std::make_shared<Seen>();
  const auto asked = std::make_shared<Seen>();
  const auto answered = std::make_shared<Seen>();
  rig.client->registerNotificationHandler("test/notice", [notified](const RequestContext &, const Notification &) -> void { notified->mark(); });
  rig.client->registerRequestHandler("test/ask",
                                     [asked](const RequestContext &, const Request &request) -> std::future<Response>
                                     {
                                       asked->mark();
                                       mcp::jsonrpc::SuccessResponse response;
                                       response.id = request.id;
                                       response.result = JsonValue::object();
                                       std::promise<Response> answer;
                                       answer.set_value(Response {std::move(response)});
                                       return answer.get_future();
                                     });

  // The child sends a notification and a request, then sends back every line it gets: the
  // client's own initialize comes back as a request it has no handler for, and the client's
  // refusal of that comes back as the answer to its initialize.
  rig.client->connectStdio(shellClient(R"(printf '%s\n' '{"jsonrpc":"2.0","method":"test/notice"}'
printf '%s\n' '{"jsonrpc":"2.0","id":"child-1","method":"test/ask"}'
exec cat)"));
  rig.client->start();
  rig.client->sendRequestAsync("initialize", JsonValue::object(), [answered](const Response &) -> void { answered->mark(); });

  const std::optional<std::thread::id> notifiedOn = waitFor(notified);
  const std::optional<std::thread::id> askedOn = waitFor(asked);
  const std::optional<std::thread::id> answeredOn = waitFor(answered);
  rig.client->stop();

  // One handler thread exists: what ran on it ran on no thread of the transport.
  REQUIRE(notifiedOn.has_value());
  REQUIRE(askedOn.has_value());
  REQUIRE(answeredOn.has_value());
  CHECK(*notifiedOn == handlerThread);
  CHECK(*askedOn == handlerThread);
  CHECK(*answeredOn == handlerThread);
#endif
}

TEST_CASE("stdio client: the error reporter runs on the handler executor and may stop the client", "[concurrency][cm]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  mcp::runtime::RuntimeOptions runtimeOptions;
  runtimeOptions.ioThreads = 1;
  runtimeOptions.handlerThreads = 1;
  runtimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeOptions);
  const std::thread::id handlerThread = threadOf(runtime->handlerExecutor());

  struct Reported
  {
    std::weak_ptr<Client> client;
    std::once_flag once;
    std::promise<std::thread::id> on;
    std::promise<void> stopReturned;
    std::atomic<bool> stopThrew {false};
  };
  const auto reported = std::make_shared<Reported>();
  std::future<std::thread::id> reportedOn = reported->on.get_future();
  std::future<void> stopReturned = reported->stopReturned.get_future();

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  sessionOptions.errorReporter = [reported](const mcp::sdk::ErrorEvent &) -> void
  {
    std::call_once(reported->once,
                   [&reported]() -> void
                   {
                     reported->on.set_value(std::this_thread::get_id());
                     if (const std::shared_ptr<Client> client = reported->client.lock())
                     {
                       try
                       {
                         client->stop();
                       }
                       catch (...)
                       {
                         reported->stopThrew.store(true);
                       }
                     }
                     reported->stopReturned.set_value();
                   });
  };
  const std::shared_ptr<Client> client = Client::create(std::move(sessionOptions));
  reported->client = client;

  // The child writes a line that is no message, which the transport reports, and stays.
  client->connectStdio(shellClient("printf '%s\\n' 'not-json'\nexec cat"));
  client->start();

  REQUIRE(reportedOn.wait_for(kBound) == std::future_status::ready);
  // The line was read by the reader thread and handed on by the I/O executor; neither runs the reporter.
  CHECK(reportedOn.get() == handlerThread);
  if (stopReturned.wait_for(kBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("Client::stop() called by the error reporter did not return");
  }
  CHECK_FALSE(reported->stopThrew.load());
  client->stop();
#endif
}

TEST_CASE("stdio client: messages several threads send at once arrive whole and in each thread's order", "[concurrency][cm]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  constexpr int kSenders = 4;
  constexpr int kPerSender = 6;
  // Larger than a pipe holds, so a write is cut short and the next ones wait behind it.
  constexpr std::size_t kPadBytes = std::size_t {96} * 1024U;

  struct Arrivals
  {
    std::mutex mutex;
    std::vector<std::vector<int> > bySender = std::vector<std::vector<int> >(kSenders);
    std::size_t total = 0;
    bool padsWhole = true;
    std::promise<void> all;
  };
  const auto arrivals = std::make_shared<Arrivals>();

  const std::shared_ptr<Client> client = Client::create();
  client->registerNotificationHandler("test/echoed",
                                      [arrivals](const RequestContext &, const Notification &notification) -> void
                                      {
                                        const JsonValue &params = *notification.params;
                                        const std::scoped_lock lock(arrivals->mutex);
                                        const auto sender = params["sender"].as<std::size_t>();
                                        arrivals->bySender[sender].push_back(params["sequence"].as<int>());
                                        arrivals->padsWhole = arrivals->padsWhole && params["pad"].as<std::string>().size() == kPadBytes;
                                        if (++arrivals->total == static_cast<std::size_t>(kSenders) * kPerSender)
                                        {
                                          arrivals->all.set_value();
                                        }
                                      });
  // The child starts to read late, then sends every line back.
  client->connectStdio(shellClient("sleep 0.3; exec cat"));
  client->start();

  std::atomic<int> failedSends {0};
  std::vector<std::thread> senders;
  senders.reserve(kSenders);
  for (int sender = 0; sender < kSenders; ++sender)
  {
    senders.emplace_back(
      [&client, &failedSends, sender]() -> void
      {
        for (int sequence = 0; sequence < kPerSender; ++sequence)
        {
          JsonValue params = JsonValue::object();
          params["sender"] = sender;
          params["sequence"] = sequence;
          params["pad"] = std::string(kPadBytes, static_cast<char>('a' + sender));
          try
          {
            client->sendNotification("test/echoed", std::move(params));
          }
          catch (...)
          {
            failedSends.fetch_add(1);
          }
        }
      });
  }
  for (std::thread &sender : senders)
  {
    sender.join();
  }

  const bool allArrived = arrivals->all.get_future().wait_for(kBound) == std::future_status::ready;
  client->stop();

  CHECK(failedSends.load() == 0);
  REQUIRE(allArrived);
  const std::scoped_lock lock(arrivals->mutex);
  CHECK(arrivals->padsWhole);
  for (const std::vector<int> &sequence : arrivals->bySender)
  {
    CHECK(sequence.size() == static_cast<std::size_t>(kPerSender));
    CHECK(std::is_sorted(sequence.begin(), sequence.end()));
  }
#endif
}

TEST_CASE("stdio subprocess: capturedStderr() keeps the end of what the child wrote", "[concurrency][cm]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  // 512 KiB of filler on stderr, then a last line, then the child exits.
  mcp::transport::StdioSubprocess subprocess = mcp::transport::StdioTransport::spawnSubprocess(shellSpawn(R"(l=x; i=0; while [ $i -lt 10 ]; do l=$l$l; i=$((i+1)); done
i=0; while [ $i -lt 512 ]; do printf '%s\n' "$l" >&2; i=$((i+1)); done
printf '%s\n' 'the-last-line' >&2)",
                                                                                                          mcp::transport::StdioClientStderrMode::kCapture));
  REQUIRE(subprocess.valid());

  // Nobody reads the child's stdout: waiting for its exit takes its stderr in.
  REQUIRE(cm_support::completesWithin(kBound, [&subprocess]() -> void { static_cast<void>(subprocess.waitForExit(std::chrono::seconds(8))); }));
  REQUIRE_FALSE(subprocess.isRunning());

  const std::string kept = subprocess.capturedStderr();
  CHECK(kept.size() <= std::size_t {64} * 1024U);
  CHECK(kept.size() >= std::size_t {32} * 1024U);
  const std::string_view lastLine = "the-last-line\n";
  REQUIRE(kept.size() >= lastLine.size());
  CHECK(std::string_view(kept).substr(kept.size() - lastLine.size()) == lastLine);
  CHECK(subprocess.shutdown());
#endif
}

TEST_CASE("stdio: a tool handler that awaits sampling gets the reply over a real subprocess", "[concurrency][cm]")
{
  // The child runs a real stdio server whose "ask" tool awaits the client's
  // sampling reply: the tool result arrives only when the child's reader read
  // the reply while the tool was still waiting for it (G-04/CM-10 over a real
  // subprocess - plan section 8.11). The registry id of this case is assigned
  // by the STD acceptance slice (the planned CM-P-230 entry names it).
  mcp::client::ClientInitializeConfiguration initializeConfiguration;
  mcp::lifecycle::session::SamplingCapability samplingCapability;
  samplingCapability.context = true;
  initializeConfiguration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, std::move(samplingCapability), std::nullopt, std::nullopt, std::nullopt);

  const auto client = mcp::client::Client::create();
  client->setInitializeConfiguration(std::move(initializeConfiguration));

  // The client answers the server's sampling request with the sampled text.
  client->registerRequestHandler("sampling/createMessage",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = mcp::jsonrpc::JsonValue::object();
                                   response.result["role"] = "assistant";
                                   mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
                                   content["type"] = "text";
                                   content["text"] = "sampled";
                                   mcp::jsonrpc::JsonValue contentArray = mcp::jsonrpc::JsonValue::array();
                                   contentArray.push_back(std::move(content));
                                   response.result["content"] = std::move(contentArray);
                                   response.result["model"] = "cm10-model";
                                   std::promise<mcp::jsonrpc::Response> promise;
                                   promise.set_value(mcp::jsonrpc::Response {std::move(response)});
                                   return promise.get_future();
                                 });

  mcp::transport::StdioClientOptions stdioOptions;
  stdioOptions.executablePath = MCP_TEST_STDIO_SAMPLING_SERVER_PATH;
  REQUIRE_NOTHROW(client->connectStdio(stdioOptions));

  struct StopOnExit
  {
    explicit StopOnExit(std::shared_ptr<mcp::client::Client> clientIn)
      : client(std::move(clientIn))
    {
    }
    StopOnExit(const StopOnExit &) = delete;
    auto operator=(const StopOnExit &) -> StopOnExit & = delete;
    ~StopOnExit() { client->stop(); }

    std::shared_ptr<mcp::client::Client> client;
  };
  const StopOnExit stopOnExit(client);

  REQUIRE_NOTHROW(client->start());

  // The legacy handshake: the client initializes before its first request (the
  // fixture server's session state machine refuses everything else first).
  auto initializeFuture = client->initialize();
  REQUIRE(initializeFuture.wait_for(kBound) == std::future_status::ready);
  REQUIRE_NOTHROW(initializeFuture.get());

  // tools/call "ask": the server's tool awaits the sampling handler above;
  // the result arrives only when the child read the reply while the tool
  // waited for it.
  mcp::lifecycle::session::RequestOptions requestOptions;
  requestOptions.timeout = kBound;
  const mcp::server::CallToolResult result = client->callTool("ask", mcp::jsonrpc::JsonValue::object(), std::move(requestOptions));
  CHECK_FALSE(result.isError);

  std::string text;
  if (result.content.is_array() && !result.content.empty() && result.content.at(0).is_object() && result.content.at(0).contains("text")
      && result.content.at(0).at("text").is_string())
  {
    text = result.content.at(0).at("text").as<std::string>();
  }
  CHECK(text == "sampled");
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
