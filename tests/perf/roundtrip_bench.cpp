// Round-trip benchmark (.mydocs/plans/plan-concurrency-model.md, lane L9).
//
// Measures request round trips through the public client API: one
// mcp::client::Client per transport, N caller threads, each issuing blocking
// requests (sendRequest, then wait for the response) against a stdio
// subprocess server and an in-process Streamable HTTP runner on 127.0.0.1.
// Reference for plan rows CM-17 (throughput and median latency at 64
// concurrent requests) and CM-15 (thread budget). It relies only on calls
// that every threading model keeps (create, connect*, start, initialize,
// sendRequest, stop) and never on the thread a callback runs on.
//
// Usage and record format: tests/perf/README.md.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(__APPLE__)
#  include <mach/mach.h>
#  include <sys/sysctl.h>
#endif
#if !defined(_WIN32)
#  include <sys/utsname.h>
#endif

#include <jsoncons/json.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/lifecycle/session/tools_capability.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/server/call_tool_result.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/server_configuration.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/server/tool_call_context.hpp>
#include <mcp/server/tool_definition.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/stdio_client_options.hpp>

#ifndef MCP_TEST_MATRIX_STDIO_SERVER_PATH
#  error "MCP_TEST_MATRIX_STDIO_SERVER_PATH must be defined by CMake."
#endif

namespace
{

constexpr std::size_t kHighConcurrency = 64U;
constexpr std::size_t kDefaultRequestsHighConcurrency = 20000U;
constexpr std::size_t kDefaultRequestsSerial = 5000U;
constexpr std::size_t kQuickRequests = 200U;
constexpr std::size_t kMaxWarmupRequests = 1000U;
constexpr std::chrono::seconds kRequestDeadline {30};
constexpr std::chrono::milliseconds kThreadSamplePeriod {10};
// An HTTP scenario that opened more connections than this waits out the
// loopback TIME_WAIT period before the next HTTP scenario starts.
constexpr std::size_t kTimeWaitPauseThreshold = 1000U;
constexpr std::string_view kTransportStdio = "stdio";
constexpr std::string_view kTransportHttp = "http";
constexpr std::string_view kEchoToolName = "echo";
constexpr std::string_view kHttpEchoText = "round-trip";
// tests/conformance/matrix_stdio_server.cpp answers every echo call with this text.
constexpr std::string_view kStdioEchoText = "echoed";

constexpr int kExitOk = 0;
constexpr int kExitScenarioFailed = 1;
constexpr int kExitUsage = 2;
constexpr int kExitHung = 3;

enum class Method
{
  kPing,
  kToolsCall,
};

[[nodiscard]] auto methodName(Method method) -> std::string_view
{
  return method == Method::kPing ? "ping" : "tools/call";
}

struct Options
{
  bool quick = false;
  std::optional<std::string> outPath;
  std::string commit = "unknown";
  std::optional<std::string> only;
  std::optional<std::size_t> requests;
};

struct Scenario
{
  std::string transport;
  Method method = Method::kPing;
  std::size_t concurrency = 1U;
  std::size_t requests = 0U;
  std::size_t warmup = 0U;
  std::string expectedEchoText;
};

struct RunResult
{
  Scenario scenario;
  double seconds = 0.0;
  double throughputRps = 0.0;
  double p50Ms = 0.0;
  double p95Ms = 0.0;
  double p99Ms = 0.0;
  double maxMs = 0.0;
  long peakProcessThreads = -1;
};

enum class Outcome
{
  kCompleted,
  kFailed,
  kHung,
};

struct ScenarioOutcome
{
  Outcome outcome = Outcome::kCompleted;
  std::optional<RunResult> result;
  std::string failure;
};

/// Thread counts at the measuring points of the thread budget (CM-15);
/// std::nullopt where the point was skipped (--only), -1 where the
/// platform cannot count threads.
struct ThreadBudget
{
  long processStart = -1;
  long idleClient = -1;
  long idleClientDestroyed = -1;
  std::optional<long> httpRunnerIdle;
  std::optional<long> httpClientInitialized;
  std::optional<long> stdioClientInitialized;
  long afterTeardown = -1;
};

/// Wall time of stop() plus destruction per object, std::nullopt where the
/// object was not built (--only).
struct TeardownSeconds
{
  std::optional<double> stdioClient;
  std::optional<double> httpClient;
  std::optional<double> httpRunner;
};

/// Counts background error reports of the SDK (shared with the reporter
/// closures, which may outlive any stack frame of this program).
struct BackgroundErrors
{
  std::atomic<std::size_t> count {0U};
  std::mutex mutex;
  std::vector<std::string> firstMessages;
};

[[nodiscard]] auto makeErrorReporter(const std::shared_ptr<BackgroundErrors> &errors) -> mcp::sdk::ErrorReporter
{
  return [errors](const mcp::sdk::ErrorEvent &event) -> void
  {
    errors->count.fetch_add(1U);
    const std::scoped_lock lock(errors->mutex);
    constexpr std::size_t kKeptMessages = 5U;
    if (errors->firstMessages.size() < kKeptMessages)
    {
      errors->firstMessages.push_back(std::string(event.component()) + ": " + std::string(event.message()));
    }
  };
}

/// Threads of this process: /proc/self/task on Linux, task_threads() on
/// macOS, -1 (not measured) elsewhere.
[[nodiscard]] auto processThreadCount() -> long
{
#if defined(__APPLE__)
  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
  {
    return -1;
  }
  for (mach_msg_type_number_t index = 0; index < count; ++index)
  {
    mach_port_deallocate(mach_task_self(), threads[index]);
  }
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), static_cast<vm_size_t>(count) * sizeof(thread_act_t));
  return static_cast<long>(count);
#elif defined(__linux__)
  std::error_code error;
  std::filesystem::directory_iterator iterator("/proc/self/task", error);
  if (error)
  {
    return -1;
  }
  long count = 0;
  for (const auto &entry : iterator)
  {
    static_cast<void>(entry);
    ++count;
  }
  return count;
#else
  return -1;
#endif
}

/// How long a closed loopback TCP connection keeps its ephemeral port.
/// Today's HTTP transport opens one connection per request (keep-alive is
/// off), and macOS reserves the port of every closed connection for
/// 2 x net.inet.tcp.msl without loopback reuse: a full run would exhaust its
/// 16384 ephemeral ports. Linux reuses TIME_WAIT ports on loopback by
/// default (net.ipv4.tcp_tw_reuse = 2): zero there and elsewhere.
[[nodiscard]] auto loopbackTimeWaitPeriod() -> std::chrono::milliseconds
{
#if defined(__APPLE__)
  int mslMilliseconds = 0;
  std::size_t size = sizeof(mslMilliseconds);
  constexpr std::chrono::milliseconds kMargin {1000};
  if (sysctlbyname("net.inet.tcp.msl", &mslMilliseconds, &size, nullptr, 0) == 0 && mslMilliseconds > 0)
  {
    return std::chrono::milliseconds {2 * static_cast<std::int64_t>(mslMilliseconds)} + kMargin;
  }
  return std::chrono::milliseconds {30000} + kMargin;
#else
  return std::chrono::milliseconds {0};
#endif
}

[[nodiscard]] auto difference(long later, long earlier) -> std::optional<long>
{
  if (later < 0 || earlier < 0)
  {
    return std::nullopt;
  }
  return later - earlier;
}

class Gate
{
public:
  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    condition_.notify_all();
  }

  auto wait() -> void
  {
    std::unique_lock lock(mutex_);
    condition_.wait(lock, [this]() -> bool { return open_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable condition_;
  bool open_ = false;
};

[[nodiscard]] auto makeRequestParams(const Scenario &scenario) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  if (scenario.method == Method::kToolsCall)
  {
    params["name"] = std::string(kEchoToolName);
    params["arguments"] = mcp::jsonrpc::JsonValue::object();
    params["arguments"]["text"] = std::string(kHttpEchoText);
  }
  return params;
}

/// Empty when the response is the expected success; otherwise why not.
[[nodiscard]] auto checkResponse(const Scenario &scenario, const mcp::jsonrpc::Response &response) -> std::optional<std::string>
{
  if (const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response))
  {
    std::string text = "JSON-RPC error " + std::to_string(error->error.code) + ": " + error->error.message;
    if (error->error.data.has_value())
    {
      text += " data: " + error->error.data->to_string();
    }
    return text;
  }
  const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
  if (!result.is_object())
  {
    return "result is not an object";
  }
  if (scenario.method == Method::kPing)
  {
    return std::nullopt;
  }
  if (result.contains("isError") && result["isError"].is_bool() && result["isError"].as<bool>())
  {
    return "tool result has isError=true";
  }
  if (!result.contains("content") || !result["content"].is_array() || result["content"].empty())
  {
    return "tool result has no content";
  }
  const auto &first = result["content"][0];
  if (!first.contains("text") || !first["text"].is_string() || first["text"].as<std::string>() != scenario.expectedEchoText)
  {
    return "tool result text is not \"" + scenario.expectedEchoText + "\"";
  }
  return std::nullopt;
}

struct RequestFailure
{
  Outcome outcome = Outcome::kFailed;
  std::string reason;
};

/// Issues one request and waits for its response (at most kRequestDeadline).
[[nodiscard]] auto issueRequest(mcp::client::Client &client, const Scenario &scenario, const mcp::jsonrpc::JsonValue &params) -> std::optional<RequestFailure>
{
  try
  {
    auto future = client.sendRequest(std::string(methodName(scenario.method)), params);
    if (future.wait_for(kRequestDeadline) != std::future_status::ready)
    {
      return RequestFailure {Outcome::kHung, "no response within " + std::to_string(kRequestDeadline.count()) + " s"};
    }
    const auto response = future.get();
    if (auto problem = checkResponse(scenario, response))
    {
      return RequestFailure {Outcome::kFailed, std::move(*problem)};
    }
    return std::nullopt;
  }
  catch (const std::exception &exception)
  {
    return RequestFailure {Outcome::kFailed, std::string("exception: ") + exception.what()};
  }
}

[[nodiscard]] auto shareOf(std::size_t total, std::size_t parts, std::size_t index) -> std::size_t
{
  return (total / parts) + (index < (total % parts) ? 1U : 0U);
}

/// Nearest-rank percentile of sorted samples.
[[nodiscard]] auto percentile(const std::vector<double> &sorted, double fraction) -> double
{
  if (sorted.empty())
  {
    return 0.0;
  }
  const auto rank = static_cast<std::size_t>(fraction * static_cast<double>(sorted.size()) + 0.999999);
  const std::size_t index = rank == 0U ? 0U : std::min(rank, sorted.size()) - 1U;
  return sorted[index];
}

auto runScenario(mcp::client::Client &client, const Scenario &scenario) -> ScenarioOutcome
{
  using Clock = std::chrono::steady_clock;

  const mcp::jsonrpc::JsonValue params = makeRequestParams(scenario);
  std::atomic<bool> abort {false};
  std::mutex progressMutex;
  std::condition_variable progress;
  std::size_t warmedUp = 0U;
  std::size_t finished = 0U;
  std::optional<RequestFailure> firstFailure;
  Gate measureGate;
  std::vector<std::vector<double>> samples(scenario.concurrency);
  std::vector<Clock::time_point> finishTimes(scenario.concurrency);

  const auto recordFailure = [&](RequestFailure failure) -> void
  {
    abort.store(true);
    const std::scoped_lock lock(progressMutex);
    if (!firstFailure.has_value() || (failure.outcome == Outcome::kHung && firstFailure->outcome != Outcome::kHung))
    {
      firstFailure = std::move(failure);
    }
  };

  std::vector<std::thread> callers;
  callers.reserve(scenario.concurrency);
  for (std::size_t index = 0U; index < scenario.concurrency; ++index)
  {
    callers.emplace_back(
      [&, index]() -> void
      {
        const std::size_t warmupShare = shareOf(scenario.warmup, scenario.concurrency, index);
        for (std::size_t request = 0U; request < warmupShare && !abort.load(); ++request)
        {
          if (auto failure = issueRequest(client, scenario, params))
          {
            recordFailure(std::move(*failure));
          }
        }
        {
          const std::scoped_lock lock(progressMutex);
          ++warmedUp;
        }
        progress.notify_all();

        measureGate.wait();
        const std::size_t measuredShare = shareOf(scenario.requests, scenario.concurrency, index);
        auto &mine = samples[index];
        mine.reserve(measuredShare);
        for (std::size_t request = 0U; request < measuredShare && !abort.load(); ++request)
        {
          const auto started = Clock::now();
          auto failure = issueRequest(client, scenario, params);
          const auto ended = Clock::now();
          if (failure)
          {
            recordFailure(std::move(*failure));
            break;
          }
          mine.push_back(std::chrono::duration<double, std::milli>(ended - started).count());
        }
        finishTimes[index] = Clock::now();
        {
          const std::scoped_lock lock(progressMutex);
          ++finished;
        }
        progress.notify_all();
      });
  }

  {
    std::unique_lock lock(progressMutex);
    progress.wait(lock, [&]() -> bool { return warmedUp == scenario.concurrency; });
  }

  long peakThreads = processThreadCount();
  const auto measureStart = Clock::now();
  measureGate.open();
  {
    std::unique_lock lock(progressMutex);
    while (!progress.wait_for(lock, kThreadSamplePeriod, [&]() -> bool { return finished == scenario.concurrency; }))
    {
      lock.unlock();
      peakThreads = std::max(peakThreads, processThreadCount());
      lock.lock();
    }
  }
  for (auto &caller : callers)
  {
    caller.join();
  }

  ScenarioOutcome outcome;
  if (firstFailure.has_value())
  {
    outcome.outcome = firstFailure->outcome;
    outcome.failure = firstFailure->reason;
    return outcome;
  }

  std::vector<double> all;
  all.reserve(scenario.requests);
  for (const auto &threadSamples : samples)
  {
    all.insert(all.end(), threadSamples.begin(), threadSamples.end());
  }
  std::sort(all.begin(), all.end());
  const auto measureEnd = *std::max_element(finishTimes.begin(), finishTimes.end());

  RunResult result;
  result.scenario = scenario;
  result.seconds = std::chrono::duration<double>(measureEnd - measureStart).count();
  result.throughputRps = result.seconds > 0.0 ? static_cast<double>(all.size()) / result.seconds : 0.0;
  result.p50Ms = percentile(all, 0.50);
  result.p95Ms = percentile(all, 0.95);
  result.p99Ms = percentile(all, 0.99);
  result.maxMs = all.empty() ? 0.0 : all.back();
  result.peakProcessThreads = peakThreads;
  outcome.result = result;
  return outcome;
}

auto makeEchoServer() -> std::shared_ptr<mcp::server::Server>
{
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
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = std::string(kEchoToolName);
  tool.description = "Returns its text argument";
  tool.inputSchema = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["type"] = "object";
  tool.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["properties"]["text"] = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["properties"]["text"]["type"] = "string";
  tool.inputSchema["required"] = mcp::jsonrpc::JsonValue::array();
  tool.inputSchema["required"].push_back("text");
  server->registerTool(std::move(tool),
                       [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         mcp::jsonrpc::JsonValue text = mcp::jsonrpc::JsonValue::object();
                         text["type"] = "text";
                         text["text"] = context.arguments["text"];
                         result.content.push_back(std::move(text));
                         return result;
                       });
  return server;
}

auto initializeClient(mcp::client::Client &client, std::string_view transport) -> void
{
  client.start();
  auto initialized = client.initialize();
  if (initialized.wait_for(kRequestDeadline) != std::future_status::ready)
  {
    throw std::runtime_error(std::string(transport) + " initialize: no response within " + std::to_string(kRequestDeadline.count()) + " s");
  }
  const auto response = initialized.get();
  if (const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response))
  {
    throw std::runtime_error(std::string(transport) + " initialize: JSON-RPC error " + std::to_string(error->error.code) + ": " + error->error.message);
  }
}

auto printUsage(std::ostream &stream) -> void
{
  stream << "Usage: mcp_sdk_bench_roundtrip [--quick] [--out FILE] [--commit SHA] [--only stdio|http] [--requests N]\n"
            "\n"
            "Request round trips through mcp::client::Client: transport {stdio, http} x method {ping, tools/call}\n"
            "x concurrency {1, 64} caller threads sharing one client. Exit 0 only when every scenario completed\n"
            "without a failed request.\n"
            "\n"
            "  --quick        "
         << kQuickRequests
         << " measured requests per scenario (CTest smoke)\n"
            "  --out FILE     write the JSON record to FILE (refuses to overwrite)\n"
            "  --commit SHA   commit recorded in the JSON record (default \"unknown\")\n"
            "  --only T       run only transport T (stdio or http)\n"
            "  --requests N   measured requests per scenario (default "
         << kDefaultRequestsSerial << " at concurrency 1, " << kDefaultRequestsHighConcurrency
         << " at 64)\n"
            "  --help         this text\n";
}

/// Parsed options, or the exit code when the program must stop.
[[nodiscard]] auto parseOptions(int argc, char **argv) -> std::variant<Options, int>
{
  Options options;
  for (int index = 1; index < argc; ++index)
  {
    const std::string_view argument(argv[index]);
    const auto value = [&]() -> std::optional<std::string>
    {
      if (index + 1 >= argc)
      {
        return std::nullopt;
      }
      ++index;
      return std::string(argv[index]);
    };

    if (argument == "--help" || argument == "-h")
    {
      printUsage(std::cout);
      return kExitOk;
    }
    if (argument == "--quick")
    {
      options.quick = true;
      continue;
    }
    std::optional<std::string> parameter;
    if (argument == "--out" || argument == "--commit" || argument == "--only" || argument == "--requests")
    {
      parameter = value();
      if (!parameter.has_value())
      {
        std::cerr << "error: " << argument << " needs a value\n";
        printUsage(std::cerr);
        return kExitUsage;
      }
    }
    if (argument == "--out")
    {
      options.outPath = *parameter;
    }
    else if (argument == "--commit")
    {
      options.commit = *parameter;
    }
    else if (argument == "--only")
    {
      if (*parameter != kTransportStdio && *parameter != kTransportHttp)
      {
        std::cerr << "error: --only takes stdio or http\n";
        return kExitUsage;
      }
      options.only = *parameter;
    }
    else if (argument == "--requests")
    {
      std::size_t parsed = 0U;
      std::istringstream stream(*parameter);
      if (!(stream >> parsed) || !stream.eof() || parsed == 0U)
      {
        std::cerr << "error: --requests takes a positive integer\n";
        return kExitUsage;
      }
      options.requests = parsed;
    }
    else
    {
      std::cerr << "error: unknown argument " << argument << '\n';
      printUsage(std::cerr);
      return kExitUsage;
    }
  }
  return options;
}

[[nodiscard]] auto measuredRequests(const Options &options, std::size_t concurrency) -> std::size_t
{
  if (options.requests.has_value())
  {
    return *options.requests;
  }
  if (options.quick)
  {
    return kQuickRequests;
  }
  return concurrency == 1U ? kDefaultRequestsSerial : kDefaultRequestsHighConcurrency;
}

[[nodiscard]] auto makeScenarios(const Options &options, std::string_view transport) -> std::vector<Scenario>
{
  std::vector<Scenario> scenarios;
  for (const Method method : {Method::kPing, Method::kToolsCall})
  {
    for (const std::size_t concurrency : {std::size_t {1U}, kHighConcurrency})
    {
      Scenario scenario;
      scenario.transport = std::string(transport);
      scenario.method = method;
      scenario.concurrency = concurrency;
      scenario.requests = measuredRequests(options, concurrency);
      scenario.warmup = std::min(kMaxWarmupRequests, std::max(concurrency, scenario.requests / 10U));
      scenario.expectedEchoText = std::string(transport == kTransportStdio ? kStdioEchoText : kHttpEchoText);
      scenarios.push_back(std::move(scenario));
    }
  }
  return scenarios;
}

[[nodiscard]] auto compilerVersion() -> std::string
{
#if defined(__VERSION__)
  return __VERSION__;
#elif defined(_MSC_FULL_VER)
  return "MSVC " + std::to_string(_MSC_FULL_VER);
#else
  return "unknown";
#endif
}

[[nodiscard]] auto buildType() -> std::string
{
#if defined(MCP_BENCH_BUILD_TYPE)
  std::string type = MCP_BENCH_BUILD_TYPE;
#elif defined(NDEBUG)
  std::string type = "NDEBUG";
#else
  std::string type = "assertions";
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  type += "+sanitizer";
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
  type += "+sanitizer";
#  endif
#endif
  return type;
}

[[nodiscard]] auto operatingSystem() -> std::string
{
#if defined(_WIN32)
  return "Windows";
#else
  utsname name {};
  if (uname(&name) != 0)
  {
    return "unknown";
  }
  return std::string(name.sysname) + " " + name.release + " " + name.machine;
#endif
}

[[nodiscard]] auto utcTimestamp() -> std::string
{
  const std::time_t now = std::time(nullptr);
  std::tm parts {};
#if defined(_WIN32)
  gmtime_s(&parts, &now);
#else
  gmtime_r(&now, &parts);
#endif
  std::ostringstream stream;
  stream << std::put_time(&parts, "%Y-%m-%dT%H:%M:%SZ");
  return stream.str();
}

auto printRun(const RunResult &run) -> void
{
  std::cout << std::left << std::setw(6) << run.scenario.transport << std::setw(11) << methodName(run.scenario.method) << std::right << std::setw(5) << run.scenario.concurrency
            << std::setw(9) << run.scenario.requests << std::fixed << std::setprecision(3) << std::setw(9) << run.seconds << std::setprecision(0) << std::setw(10)
            << run.throughputRps << std::setprecision(3) << std::setw(9) << run.p50Ms << std::setw(9) << run.p95Ms << std::setw(9) << run.p99Ms << std::setw(10) << run.maxMs
            << std::setw(9) << run.peakProcessThreads << '\n';
}

auto printTableHeader() -> void
{
  std::cout << std::left << std::setw(6) << "trans" << std::setw(11) << "method" << std::right << std::setw(5) << "conc" << std::setw(9) << "requests" << std::setw(9) << "seconds"
            << std::setw(10) << "req/s" << std::setw(9) << "p50 ms" << std::setw(9) << "p95 ms" << std::setw(9) << "p99 ms" << std::setw(10) << "max ms" << std::setw(9)
            << "threads" << '\n';
}

[[nodiscard]] auto optionalCount(const std::optional<long> &value) -> jsoncons::ojson
{
  return value.has_value() ? jsoncons::ojson(*value) : jsoncons::ojson::null();
}

auto printBudgetLine(std::string_view label, std::optional<long> count, std::optional<long> delta) -> void
{
  std::cout << "  " << std::left << std::setw(28) << label << std::right << std::setw(6) << (count.has_value() ? std::to_string(*count) : "-") << "   delta "
            << (delta.has_value() ? std::to_string(*delta) : "-") << '\n';
}

struct BudgetDeltas
{
  std::optional<long> idleClient;
  std::optional<long> idleClientDestroyed;
  std::optional<long> httpRunnerIdle;
  std::optional<long> httpClientInitialized;
  std::optional<long> stdioClientInitialized;
  std::optional<long> afterTeardown;
};

[[nodiscard]] auto budgetDeltas(const ThreadBudget &budget) -> BudgetDeltas
{
  BudgetDeltas deltas;
  deltas.idleClient = difference(budget.idleClient, budget.processStart);
  deltas.idleClientDestroyed = difference(budget.idleClientDestroyed, budget.processStart);
  long previous = budget.idleClientDestroyed;
  if (budget.httpRunnerIdle.has_value())
  {
    deltas.httpRunnerIdle = difference(*budget.httpRunnerIdle, previous);
    previous = *budget.httpRunnerIdle;
  }
  if (budget.httpClientInitialized.has_value())
  {
    deltas.httpClientInitialized = difference(*budget.httpClientInitialized, previous);
    previous = *budget.httpClientInitialized;
  }
  if (budget.stdioClientInitialized.has_value())
  {
    deltas.stdioClientInitialized = difference(*budget.stdioClientInitialized, previous);
  }
  deltas.afterTeardown = difference(budget.afterTeardown, budget.processStart);
  return deltas;
}

auto printBudget(const ThreadBudget &budget) -> void
{
  const auto deltas = budgetDeltas(budget);
  std::cout << "\nThread budget (process threads; -1 = not measured on this platform; delta vs the previous point):\n";
  printBudgetLine("process start", budget.processStart, std::nullopt);
  printBudgetLine("idle unconnected client", budget.idleClient, deltas.idleClient);
  printBudgetLine("idle client destroyed", budget.idleClientDestroyed, deltas.idleClientDestroyed);
  printBudgetLine("http runner started, idle", budget.httpRunnerIdle, deltas.httpRunnerIdle);
  printBudgetLine("http client initialized", budget.httpClientInitialized, deltas.httpClientInitialized);
  printBudgetLine("stdio client initialized", budget.stdioClientInitialized, deltas.stdioClientInitialized);
  printBudgetLine("all stopped and destroyed", budget.afterTeardown, deltas.afterTeardown);
  std::cout << "  (idle client, its destruction and the teardown are relative to process start)\n";
}

[[nodiscard]] auto optionalSeconds(const std::optional<double> &value) -> jsoncons::ojson
{
  return value.has_value() ? jsoncons::ojson(*value) : jsoncons::ojson::null();
}

[[nodiscard]] auto makeRecord(const Options &options,
                              const std::string &startedAt,
                              const std::vector<RunResult> &runs,
                              const ThreadBudget &budget,
                              const TeardownSeconds &teardown,
                              double httpPauseSeconds,
                              std::size_t backgroundErrors) -> jsoncons::ojson
{
  jsoncons::ojson record = jsoncons::ojson::object();
  record["tool"] = "mcp_sdk_bench_roundtrip";
  record["commit"] = options.commit;
  record["compiler"] = compilerVersion();
  record["build_type"] = buildType();
  record["os"] = operatingSystem();
  record["hardware_concurrency"] = static_cast<std::uint64_t>(std::thread::hardware_concurrency());
  record["started_at"] = startedAt;
  record["quick"] = options.quick;
  record["request_deadline_seconds"] = static_cast<std::int64_t>(kRequestDeadline.count());
  record["background_errors"] = static_cast<std::uint64_t>(backgroundErrors);
  record["http_time_wait_pause_seconds"] = httpPauseSeconds;

  jsoncons::ojson runArray = jsoncons::ojson::array();
  for (const auto &run : runs)
  {
    jsoncons::ojson entry = jsoncons::ojson::object();
    entry["transport"] = run.scenario.transport;
    entry["method"] = std::string(methodName(run.scenario.method));
    entry["concurrency"] = static_cast<std::uint64_t>(run.scenario.concurrency);
    entry["requests"] = static_cast<std::uint64_t>(run.scenario.requests);
    entry["warmup_requests"] = static_cast<std::uint64_t>(run.scenario.warmup);
    entry["seconds"] = run.seconds;
    entry["throughput_rps"] = run.throughputRps;
    jsoncons::ojson latency = jsoncons::ojson::object();
    latency["p50"] = run.p50Ms;
    latency["p95"] = run.p95Ms;
    latency["p99"] = run.p99Ms;
    latency["max"] = run.maxMs;
    entry["latency_ms"] = std::move(latency);
    entry["peak_process_threads"] = static_cast<std::int64_t>(run.peakProcessThreads);
    runArray.push_back(std::move(entry));
  }
  record["runs"] = std::move(runArray);

  const auto deltas = budgetDeltas(budget);
  jsoncons::ojson threads = jsoncons::ojson::object();
  threads["process_start"] = static_cast<std::int64_t>(budget.processStart);
  threads["idle_client"] = static_cast<std::int64_t>(budget.idleClient);
  threads["idle_client_destroyed"] = static_cast<std::int64_t>(budget.idleClientDestroyed);
  threads["http_runner_idle"] = optionalCount(budget.httpRunnerIdle);
  threads["http_client_initialized"] = optionalCount(budget.httpClientInitialized);
  threads["stdio_client_initialized"] = optionalCount(budget.stdioClientInitialized);
  threads["after_teardown"] = static_cast<std::int64_t>(budget.afterTeardown);
  jsoncons::ojson deltaObject = jsoncons::ojson::object();
  deltaObject["idle_client"] = optionalCount(deltas.idleClient);
  deltaObject["idle_client_destroyed"] = optionalCount(deltas.idleClientDestroyed);
  deltaObject["http_runner_idle"] = optionalCount(deltas.httpRunnerIdle);
  deltaObject["http_client_initialized"] = optionalCount(deltas.httpClientInitialized);
  deltaObject["stdio_client_initialized"] = optionalCount(deltas.stdioClientInitialized);
  deltaObject["after_teardown"] = optionalCount(deltas.afterTeardown);
  threads["deltas"] = std::move(deltaObject);
  record["thread_budget"] = std::move(threads);

  jsoncons::ojson teardownObject = jsoncons::ojson::object();
  teardownObject["stdio_client"] = optionalSeconds(teardown.stdioClient);
  teardownObject["http_client"] = optionalSeconds(teardown.httpClient);
  teardownObject["http_runner"] = optionalSeconds(teardown.httpRunner);
  record["teardown_seconds"] = std::move(teardownObject);
  return record;
}

auto writeRecord(const std::string &path, const jsoncons::ojson &record) -> bool
{
  const std::filesystem::path target(path);
  std::error_code error;
  if (std::filesystem::exists(target, error))
  {
    std::cerr << "error: " << path << " exists; not overwritten\n";
    return false;
  }
  if (target.has_parent_path())
  {
    std::filesystem::create_directories(target.parent_path(), error);
  }
  std::ofstream stream(target);
  stream << jsoncons::pretty_print(record) << '\n';
  stream.close();
  if (!stream)
  {
    std::cerr << "error: cannot write " << path << '\n';
    return false;
  }
  std::cout << "\nRecord written to " << path << '\n';
  return true;
}

auto runAll(const Options &options, long processStartThreads) -> int
{
  ThreadBudget budget;
  budget.processStart = processStartThreads;
  const std::string startedAt = utcTimestamp();
  const bool runStdio = !options.only.has_value() || *options.only == kTransportStdio;
  const bool runHttp = !options.only.has_value() || *options.only == kTransportHttp;
  const auto backgroundErrors = std::make_shared<BackgroundErrors>();

  {
    auto idleClient = mcp::client::Client::create();
    budget.idleClient = processThreadCount();
  }
  budget.idleClientDestroyed = processThreadCount();

  std::vector<RunResult> runs;
  TeardownSeconds teardown;
  double httpPauseSeconds = 0.0;
  bool failed = false;
  {
    std::unique_ptr<mcp::server::StreamableHttpServerRunner> runner;
    std::shared_ptr<mcp::client::Client> httpClient;
    std::shared_ptr<mcp::client::Client> stdioClient;
    try
    {
      if (runHttp)
      {
        mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
        auto &endpoint = runnerOptions.transportOptions.http.endpoint;
        endpoint.path = "/mcp";
        endpoint.bindAddress = "127.0.0.1";
        endpoint.bindLocalhostOnly = true;
        endpoint.port = 0;
        runnerOptions.transportOptions.http.errorReporter = makeErrorReporter(backgroundErrors);
        runner = std::make_unique<mcp::server::StreamableHttpServerRunner>([]() -> std::shared_ptr<mcp::server::Server> { return makeEchoServer(); }, std::move(runnerOptions));
        runner->start();
        budget.httpRunnerIdle = processThreadCount();

        httpClient = mcp::client::Client::create();
        mcp::transport::http::HttpClientOptions clientOptions;
        clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner->localPort()) + "/mcp";
        clientOptions.errorReporter = makeErrorReporter(backgroundErrors);
        httpClient->connectHttp(clientOptions);
        initializeClient(*httpClient, kTransportHttp);
        budget.httpClientInitialized = processThreadCount();
      }
      if (runStdio)
      {
        stdioClient = mcp::client::Client::create();
        mcp::transport::StdioClientOptions stdioOptions;
        stdioOptions.executablePath = MCP_TEST_MATRIX_STDIO_SERVER_PATH;
        stdioClient->connectStdio(stdioOptions);
        initializeClient(*stdioClient, kTransportStdio);
        budget.stdioClientInitialized = processThreadCount();
      }
    }
    catch (const std::exception &exception)
    {
      std::cerr << "error: setup failed: " << exception.what() << '\n';
      return kExitScenarioFailed;
    }

    std::cout << "mcp_sdk_bench_roundtrip: " << (options.quick ? "quick" : "full") << " run, request deadline " << kRequestDeadline.count() << " s\n\n";
    printTableHeader();
    std::vector<std::pair<mcp::client::Client *, std::vector<Scenario>>> plan;
    if (stdioClient)
    {
      plan.emplace_back(stdioClient.get(), makeScenarios(options, kTransportStdio));
    }
    if (httpClient)
    {
      plan.emplace_back(httpClient.get(), makeScenarios(options, kTransportHttp));
    }
    const auto timeWaitPeriod = loopbackTimeWaitPeriod();
    std::optional<std::chrono::steady_clock::time_point> previousHttpEnd;
    std::size_t previousHttpConnections = 0U;
    for (const auto &[client, scenarios] : plan)
    {
      for (const auto &scenario : scenarios)
      {
        if (scenario.transport == kTransportHttp && previousHttpEnd.has_value() && previousHttpConnections > kTimeWaitPauseThreshold)
        {
          const auto resumeAt = *previousHttpEnd + timeWaitPeriod;
          const auto now = std::chrono::steady_clock::now();
          if (now < resumeAt)
          {
            const double pause = std::chrono::duration<double>(resumeAt - now).count();
            std::cerr << "(waiting " << std::fixed << std::setprecision(1) << pause << " s for loopback TIME_WAIT ports to drain)\n";
            std::this_thread::sleep_until(resumeAt);
            httpPauseSeconds += pause;
          }
        }
        const auto outcome = runScenario(*client, scenario);
        if (scenario.transport == kTransportHttp)
        {
          previousHttpEnd = std::chrono::steady_clock::now();
          previousHttpConnections = scenario.warmup + scenario.requests;
        }
        if (outcome.result.has_value())
        {
          printRun(*outcome.result);
          runs.push_back(*outcome.result);
          continue;
        }
        failed = true;
        std::cout << std::left << std::setw(6) << scenario.transport << std::setw(11) << methodName(scenario.method) << std::right << std::setw(5) << scenario.concurrency
                  << "  FAILED: " << outcome.failure << '\n';
        if (outcome.outcome == Outcome::kHung)
        {
          // A request that never completes can leave the client unable to stop; skip teardown.
          std::cout << "aborting without teardown: a request hung" << std::endl;
          std::_Exit(kExitHung);
        }
      }
    }

    const auto timed = [](auto &&step) -> double
    {
      const auto started = std::chrono::steady_clock::now();
      step();
      return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    };
    try
    {
      if (stdioClient)
      {
        teardown.stdioClient = timed(
          [&stdioClient]() -> void
          {
            stdioClient->stop();
            stdioClient.reset();
          });
      }
      if (httpClient)
      {
        teardown.httpClient = timed(
          [&httpClient]() -> void
          {
            httpClient->stop();
            httpClient.reset();
          });
      }
      if (runner)
      {
        teardown.httpRunner = timed(
          [&runner]() -> void
          {
            runner->stop();
            runner.reset();
          });
      }
    }
    catch (const std::exception &exception)
    {
      std::cerr << "error: teardown failed: " << exception.what() << '\n';
      return kExitScenarioFailed;
    }
  }
  budget.afterTeardown = processThreadCount();
  printBudget(budget);
  const auto printTeardown = [](std::string_view label, const std::optional<double> &seconds) -> void
  {
    if (seconds.has_value())
    {
      std::cout << "  " << std::left << std::setw(28) << label << std::right << std::fixed << std::setprecision(3) << std::setw(9) << *seconds << " s\n";
    }
  };
  std::cout << "\nTeardown (stop() and destruction):\n";
  printTeardown("stdio client", teardown.stdioClient);
  printTeardown("http client", teardown.httpClient);
  printTeardown("http runner", teardown.httpRunner);

  const std::size_t errorCount = backgroundErrors->count.load();
  std::cout << "\nBackground error reports: " << errorCount << '\n';
  {
    const std::scoped_lock lock(backgroundErrors->mutex);
    for (const auto &message : backgroundErrors->firstMessages)
    {
      std::cout << "  " << message << '\n';
    }
  }

  if (failed)
  {
    std::cout << "\nFAILED: at least one scenario did not complete; no record written\n";
    return kExitScenarioFailed;
  }
  if (options.outPath.has_value() && !writeRecord(*options.outPath, makeRecord(options, startedAt, runs, budget, teardown, httpPauseSeconds, errorCount)))
  {
    return kExitUsage;
  }
  return kExitOk;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  const long processStartThreads = processThreadCount();
  const auto parsed = parseOptions(argc, argv);
  if (const auto *exitCode = std::get_if<int>(&parsed))
  {
    return *exitCode;
  }
  const auto &options = std::get<Options>(parsed);
  if (options.outPath.has_value())
  {
    std::error_code error;
    if (std::filesystem::exists(*options.outPath, error))
    {
      std::cerr << "error: " << *options.outPath << " exists; not overwritten\n";
      return kExitUsage;
    }
  }
  try
  {
    return runAll(options, processStartThreads);
  }
  catch (const std::exception &exception)
  {
    std::cerr << "error: " << exception.what() << '\n';
    return kExitScenarioFailed;
  }
}
