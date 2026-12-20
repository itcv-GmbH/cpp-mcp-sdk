#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <cstdio>
#  include <cwchar>

#  include <windows.h>

#  include <process.h>
#else
#  include <poll.h>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/prefer.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/streambuf.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/client/client.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/error_response.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/request_context.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/server/streamable_http_server_runner_options.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>
#include <mcp/transport/http/http_server_options.hpp>
#include <mcp/transport/http/http_server_runtime.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

#if !defined(_WIN32)
extern char **environ;  // POSIX global; Darwin's <unistd.h> leaves it undeclared in C++ mode
#endif
namespace
{

#if !defined(_WIN32)
auto childEnvWithoutReportKeys() -> std::vector<char *>
{
  // ctest arms Catch2's Bazel JUnit writer through these keys; a child reports its
  // outcome as an exit code only, and the writer racing a child exit(0) from a handler
  // thread is the SIGSEGV every lane showed since pipeline 32686. Strip the keys from
  // the child's environment so the child never arms the writer.
  static const char *const drop[] = {"BAZEL_TEST", "XML_OUTPUT_FILE"};
  std::vector<char *> envp;
  for (char **entry = environ; *entry != nullptr; ++entry)
  {
    const std::string_view name {*entry};
    bool dropped = false;
    for (const char *key : drop)
    {
      const auto keyLength = std::char_traits<char>::length(key);
      if (name.size() > keyLength && name[keyLength] == '=' && name.compare(0, keyLength, key) == 0)
      {
        dropped = true;
        break;
      }
    }
    if (!dropped)
    {
      envp.push_back(*entry);
    }
  }
  envp.push_back(nullptr);
  return envp;
}
#else
/// The environment of this process without the keys of childEnvWithoutReportKeys, for _wspawnve. The
/// wide block is read because GetEnvironmentStringsA is declared only when UNICODE is not defined.
auto childEnvironmentWithoutReportKeys() -> std::vector<std::wstring>
{
  static const wchar_t *const drop[] = {L"BAZEL_TEST", L"XML_OUTPUT_FILE"};
  wchar_t *const block = ::GetEnvironmentStringsW();
  REQUIRE(block != nullptr);
  std::vector<std::wstring> entries;
  // The block is a sequence of NAME=VALUE strings, each ended by a null, and an empty string after the last.
  for (const wchar_t *entry = block; *entry != L'\0'; entry += std::wcslen(entry) + 1)
  {
    const std::wstring_view name {entry};
    bool dropped = false;
    for (const wchar_t *key : drop)
    {
      const std::size_t keyLength = std::wcslen(key);
      // Environment variable names are case-insensitive on Windows.
      if (name.size() > keyLength && name[keyLength] == L'=' && ::_wcsnicmp(entry, key, keyLength) == 0)
      {
        dropped = true;
        break;
      }
    }
    if (!dropped)
    {
      entries.emplace_back(name);
    }
  }
  static_cast<void>(::FreeEnvironmentStringsW(block));
  return entries;
}

/// The exit code TerminateProcess gives a child that ran past its limit.
constexpr UINT kKilledChildExitCode = 1;
/// How long a child may take to end once TerminateProcess has started its termination.
constexpr DWORD kKilledChildEndsMilliseconds = 30000;
#endif

/// How long a child process may run before it is killed.
constexpr std::chrono::seconds kChildLimit {120};

struct ChildOutcome
{
  /// False when the child was killed at its limit.
  bool finished = false;
  /// The child's exit status, or 128 plus the number of the signal that ended it.
  int code = -1;
  /// What the child wrote to its standard output and error; not captured on Windows.
  std::string output;
};

/// Runs this executable again with only the test cases that @p tagSelector selects. The child is
/// killed once @p limit has passed.
auto runChild(const char *tagSelector, std::chrono::seconds limit = kChildLimit) -> ChildOutcome
{
  ChildOutcome outcome;
#if defined(_WIN32)
  // _wspawnve with _P_NOWAIT returns the child's process handle, owned by this process until _cwait
  // closes it; the e variant gives the child the environment above instead of this process's
  // (https://learn.microsoft.com/cpp/c-runtime-library/spawn-wspawn-functions). The _spawn functions
  // join the arguments with spaces and do not quote them, so a path with a space would reach the child
  // as several arguments: the path is quoted (a Windows path holds no quote); a tag selector holds no
  // space. The same page requires every stream to be flushed before the call.
  const std::wstring program = L"" MCP_TEST_RUNTIME_SELF_PATH;
  const std::wstring quotedProgram = L"\"" + program + L"\"";
  const std::string_view selector {tagSelector};
  const std::wstring wideSelector(selector.begin(), selector.end());
  const wchar_t *const args[] = {quotedProgram.c_str(), wideSelector.c_str(), nullptr};
  const std::vector<std::wstring> environment = childEnvironmentWithoutReportKeys();
  std::vector<const wchar_t *> envp;
  envp.reserve(environment.size() + 1);
  for (const std::wstring &entry : environment)
  {
    envp.push_back(entry.c_str());
  }
  envp.push_back(nullptr);
  static_cast<void>(std::fflush(nullptr));
  const intptr_t process = ::_wspawnve(_P_NOWAIT, program.c_str(), args, envp.data());
  REQUIRE(process != -1);
  const auto handle = reinterpret_cast<HANDLE>(process);
  // WAIT_TIMEOUT and WAIT_FAILED both end the child below
  // (https://learn.microsoft.com/windows/win32/api/synchapi/nf-synchapi-waitforsingleobject).
  const auto limitMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(limit).count();
  outcome.finished = ::WaitForSingleObject(handle, static_cast<DWORD>(limitMilliseconds)) == WAIT_OBJECT_0;
  if (!outcome.finished)
  {
    // TerminateProcess only starts the termination, and a process with pending I/O ends once that I/O
    // is completed or cancelled; it has ended when its handle is signalled
    // (https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-terminateprocess).
    // It fails with ERROR_ACCESS_DENIED for a child that ended after the wait above: then the wait
    // below returns at once.
    static_cast<void>(::TerminateProcess(handle, kKilledChildExitCode));
    if (::WaitForSingleObject(handle, kKilledChildEndsMilliseconds) != WAIT_OBJECT_0)
    {
      static_cast<void>(::CloseHandle(handle));
      FAIL("the child did not end within " << kKilledChildEndsMilliseconds << " ms of TerminateProcess");
    }
  }
  // The child has ended: _cwait returns at once with its exit code (the value GetExitCodeProcess reports,
  // 3 after abort) and closes the handle (https://learn.microsoft.com/cpp/c-runtime-library/reference/cwait).
  int status = -1;
  const intptr_t waited = ::_cwait(&status, process, _WAIT_CHILD);
  if (outcome.finished)
  {
    REQUIRE(waited == process);
    outcome.code = status;
  }
  return outcome;
#else
  std::array<int, 2> pipeEnds {-1, -1};
  REQUIRE(::pipe(pipeEnds.data()) == 0);
  posix_spawn_file_actions_t actions;
  REQUIRE(posix_spawn_file_actions_init(&actions) == 0);
  static_cast<void>(posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDOUT_FILENO));
  static_cast<void>(posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDERR_FILENO));
  static_cast<void>(posix_spawn_file_actions_addclose(&actions, pipeEnds[0]));
  static_cast<void>(posix_spawn_file_actions_addclose(&actions, pipeEnds[1]));

  std::string program = MCP_TEST_RUNTIME_SELF_PATH;
  std::string argument = tagSelector;
  std::array<char *, 3> argv {program.data(), argument.data(), nullptr};
  auto envp = childEnvWithoutReportKeys();
  pid_t pid = -1;
  const int spawned = ::posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(), envp.data());
  static_cast<void>(posix_spawn_file_actions_destroy(&actions));
  static_cast<void>(::close(pipeEnds[1]));
  if (spawned != 0)
  {
    static_cast<void>(::close(pipeEnds[0]));
  }
  REQUIRE(spawned == 0);

  const auto deadline = std::chrono::steady_clock::now() + limit;
  std::array<char, 4096> buffer {};
  while (std::chrono::steady_clock::now() < deadline)
  {
    pollfd readable {pipeEnds[0], POLLIN, 0};
    if (::poll(&readable, 1, 100) <= 0)
    {
      continue;
    }
    const ssize_t count = ::read(pipeEnds[0], buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR)
    {
      // A signal interrupted the read; the pipe is still open.
      continue;
    }
    if (count <= 0)
    {
      break;
    }
    outcome.output.append(buffer.data(), static_cast<std::size_t>(count));
  }
  static_cast<void>(::close(pipeEnds[0]));

  int status = 0;
  pid_t waited = 0;
  if (std::chrono::steady_clock::now() >= deadline)
  {
    // A child that ended at its limit is reaped here, and its status is its outcome.
    waited = ::waitpid(pid, &status, WNOHANG);
    if (waited != pid)
    {
      static_cast<void>(::kill(pid, SIGKILL));
      static_cast<void>(::waitpid(pid, &status, 0));
      return outcome;
    }
  }
  else
  {
    // The pipe closed: the child has exited or is exiting.
    waited = ::waitpid(pid, &status, 0);
    while (waited == -1 && errno == EINTR)
    {
      waited = ::waitpid(pid, &status, 0);
    }
    if (waited != pid)
    {
      return outcome;
    }
  }
  outcome.finished = true;
  outcome.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  return outcome;
#endif
}

/// Runs the child that @p tagSelector selects and requires it to end with status 0 within @p limit.
auto requireChildSucceeds(const char *tagSelector, std::chrono::seconds limit = kChildLimit) -> void
{
  const ChildOutcome child = runChild(tagSelector, limit);
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  REQUIRE(child.code == 0);
}

/// The exit status of the child that ends at once.
constexpr int kPromptChildStatus = 42;
/// How long the child that outlives its limit would run on its own.
constexpr std::chrono::seconds kSleepingChildRuns {120};
/// The limit that child outlives.
constexpr std::chrono::seconds kSleepingChildLimit {1};

/// How long a child whose call a shut-down runtime must end at once may run.
constexpr std::chrono::seconds kRefusalChildLimit {60};
/// How long an HTTP exchange may take to end once its runtime has shut down.
constexpr std::chrono::seconds kShutdownEndsExchange {10};
/// How long a peer may take to receive a request head.
constexpr std::chrono::seconds kRequestArrives {10};
/// Rounds of the race between the start of an exchange and the shutdown of its runtime.
constexpr int kShutdownRaceRounds = 100;

/// A runtime that is shut down, as the shared runtime is once the process exits.
auto shutDownRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  runtime->shutdown();
  return runtime;
}

/// A private runtime with one thread in each pool.
auto smallRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  options.handlerThreads = 1;
  options.blockingThreads = 1;
  return mcp::runtime::Runtime::create(options);
}

/// A peer on the loopback interface that accepts every connection, reads its request head and
/// never answers. The connections stay open until the peer is destroyed.
class SilentPeer
{
public:
  SilentPeer()
  {
    accept();
    thread_ = std::thread([this]() -> void { static_cast<void>(context_.run()); });
  }

  SilentPeer(const SilentPeer &) = delete;
  SilentPeer(SilentPeer &&) = delete;
  auto operator=(const SilentPeer &) -> SilentPeer & = delete;
  auto operator=(SilentPeer &&) -> SilentPeer & = delete;

  ~SilentPeer()
  {
    context_.stop();
    thread_.join();
  }

  [[nodiscard]] auto endpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }

  /// Waits at most kRequestArrives until @p count request heads have arrived.
  [[nodiscard]] auto waitForRequests(std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, kRequestArrives, [this, count]() -> bool { return requests_ >= count; });
  }

private:
  struct Connection
  {
    explicit Connection(boost::asio::ip::tcp::socket accepted)
      : socket(std::move(accepted))
    {
    }

    boost::asio::ip::tcp::socket socket;
    boost::asio::streambuf head;
  };

  /// On the peer's thread.
  auto accept() -> void
  {
    acceptor_.async_accept(
      [this](const boost::system::error_code &error, boost::asio::ip::tcp::socket socket) -> void
      {
        if (error)
        {
          return;
        }
        const auto connection = std::make_shared<Connection>(std::move(socket));
        connections_.push_back(connection);
        boost::asio::async_read_until(connection->socket,
                                      connection->head,
                                      "\r\n\r\n",
                                      [this, connection](const boost::system::error_code &readError, std::size_t /*bytes*/) -> void
                                      {
                                        if (readError)
                                        {
                                          return;
                                        }
                                        {
                                          const std::scoped_lock lock(mutex_);
                                          ++requests_;
                                        }
                                        arrived_.notify_all();
                                      });
        accept();
      });
  }

  boost::asio::io_context context_;
  boost::asio::ip::tcp::acceptor acceptor_ {context_, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0)};
  std::uint16_t port_ = acceptor_.local_endpoint().port();
  /// The peer's thread alone.
  std::vector<std::shared_ptr<Connection>> connections_;
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::size_t requests_ = 0;
  std::thread thread_;
};

/// A client of @p peer whose exchanges run on @p runtime.
auto clientOf(const SilentPeer &peer, std::shared_ptr<mcp::runtime::Runtime> runtime) -> std::shared_ptr<const mcp::transport::http::HttpClientRuntime>
{
  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.runtime = std::move(runtime);
  return std::make_shared<const mcp::transport::http::HttpClientRuntime>(std::move(options));
}

/// execute() of a response that stays open, made on a thread of its own once @p go is ready
/// (at once when it has no state).
class StreamedCall
{
public:
  StreamedCall(std::shared_ptr<const mcp::transport::http::HttpClientRuntime> client, std::shared_future<void> go)
  {
    const auto ended = std::make_shared<std::promise<std::string>>();
    outcome_ = ended->get_future();
    thread_ = std::thread(
      [client = std::move(client), go = std::move(go), ended]() -> void
      {
        if (go.valid())
        {
          go.wait();
        }
        mcp::transport::http::ServerRequest request;
        request.method = mcp::transport::http::ServerRequestMethod::kGet;
        request.streamResponse = true;
        try
        {
          static_cast<void>(client->execute(request));
          ended->set_value("returned");
        }
        catch (const std::exception &error)
        {
          ended->set_value(error.what());
        }
      });
  }

  StreamedCall(const StreamedCall &) = delete;
  StreamedCall(StreamedCall &&) = delete;
  auto operator=(const StreamedCall &) -> StreamedCall & = delete;
  auto operator=(StreamedCall &&) -> StreamedCall & = delete;

  /// A call that has not ended is left to the process: its case has failed.
  ~StreamedCall()
  {
    if (thread_.joinable())
    {
      thread_.detach();
    }
  }

  /// What the call threw ("returned" when it returned), once it has ended within @p bound.
  [[nodiscard]] auto endWithin(std::chrono::seconds bound) -> std::optional<std::string>
  {
    if (outcome_.wait_for(bound) != std::future_status::ready)
    {
      return std::nullopt;
    }
    thread_.join();
    return outcome_.get();
  }

private:
  std::future<std::string> outcome_;
  std::thread thread_;
};

auto runScriptedManualSequence() -> std::vector<int>
{
  auto runtime = mcp::runtime::Runtime::manual();
  auto strandA = boost::asio::make_strand(runtime->ioExecutor());
  auto strandB = boost::asio::make_strand(runtime->handlerExecutor());

  std::vector<int> trace;
  trace.reserve(6);

  boost::asio::post(strandA,
                    [&, strandB]() -> void
                    {
                      trace.push_back(1);
                      boost::asio::post(strandB, [&]() -> void { trace.push_back(4); });
                    });

  boost::asio::post(strandB,
                    [&, strandA]() -> void
                    {
                      trace.push_back(2);
                      boost::asio::post(strandA, [&]() -> void { trace.push_back(5); });
                    });

  boost::asio::post(runtime->blockingExecutor(),
                    [&]() -> void
                    {
                      trace.push_back(3);
                      boost::asio::post(runtime->ioExecutor(), [&]() -> void { trace.push_back(6); });
                    });

  while (runtime->runOne() > 0)
  {
  }
  return trace;
}

#if !defined(_WIN32)
/// Written by a child below once the SDK calls it made while the process exits ended as documented.
constexpr std::string_view kLateUseDone = "LATE-SDK-USE: done";
/// Written by the child of the join case once its witness found what it expects.
constexpr std::string_view kJoinedOnceDone = "JOINED-ONCE: done";
/// Written by the child of the runner case once its static object has destroyed its runner.
constexpr std::string_view kStaticRunnerStopped = "STATIC-RUNNER: stopped";
/// How long a call that the SDK makes on the shut-down shared runtime may take to end.
constexpr std::chrono::seconds kLateCallBound {5};
/// How long a child of the exit cases below may run in all.
constexpr std::chrono::seconds kExitChildLimit {60};
/// How long the parked task of the join case waits, once released, for the witness. A witness
/// that destroys before the exit handler has joined the task finds it still waiting.
constexpr std::chrono::seconds kWitnessWait {3};

auto writeStderr(std::string_view text) -> void
{
  // A failed write while the process exits cannot be reported anywhere.
  if (::write(STDERR_FILENO, text.data(), text.size()) < 0)
  {
    return;
  }
}

/// Ends the child at once with @p code: a destructor or an exit handler that runs while the
/// process exits cannot report through Catch2.
[[noreturn]] auto failDuringExit(std::string_view what, int code) -> void
{
  writeStderr("EXIT-CHILD: " + std::string(what) + "\n");
  std::_Exit(code);
}

/// The default runtime once its exit handler has run: it exists and is shut down.
auto sharedRuntimeAfterExit() -> std::shared_ptr<mcp::runtime::Runtime>
{
  std::shared_ptr<mcp::runtime::Runtime> shared = mcp::runtime::Runtime::shared();
  if (shared == nullptr)
  {
    failDuringExit("Runtime::shared() returned null", 3);
  }
  if (!shared->isShutdown())
  {
    failDuringExit("the shared runtime still runs", 4);
  }
  return shared;
}

/// Makes a Router and a Client on the default runtime once its exit handler has run, and sends a
/// request through each: each ends within kLateCallBound with an error (the Client may also
/// refuse the call), and each object is destroyed.
auto useSdkAfterSharedRuntimeExit() -> void
{
  static_cast<void>(sharedRuntimeAfterExit());
  {
    mcp::jsonrpc::Router router;
    router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
    mcp::jsonrpc::Request ping;
    ping.id = std::int64_t {1};
    ping.method = "ping";
    std::future<mcp::jsonrpc::Response> answer = router.sendRequest({}, std::move(ping));
    if (answer.wait_for(kLateCallBound) != std::future_status::ready)
    {
      failDuringExit("a request of a Router did not end", 5);
    }
    if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(answer.get()))
    {
      failDuringExit("a request of a Router was answered without a peer", 6);
    }
  }
  try
  {
    const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
    std::future<mcp::jsonrpc::Response> answer = client->initialize();
    if (answer.wait_for(kLateCallBound) != std::future_status::ready)
    {
      failDuringExit("initialize() of a Client did not end", 7);
    }
    if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(answer.get()))
    {
      failDuringExit("initialize() of a Client was answered without a peer", 8);
    }
  }
  catch (const std::exception &error)
  {
    // Refusing the call is a defined outcome as well; it is written down for the record.
    writeStderr("LATE-SDK-USE: the Client refused: " + std::string(error.what()) + "\n");
  }
  writeStderr(std::string(kLateUseDone) + "\n");
}

/// Posts to @p runtime's handler executor and waits for it to run: the runtime runs.
auto requireRunning(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> void
{
  auto ran = std::make_shared<std::promise<void>>();
  auto future = ran->get_future();
  boost::asio::post(runtime->handlerExecutor(), [ran]() -> void { ran->set_value(); });
  REQUIRE(future.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
}

/// Constructed before the first use of the SDK in its child process, and so destroyed after the
/// exit handler of the shared runtime has run ([basic.start.term]).
class LateSdkUser
{
public:
  LateSdkUser() = default;
  LateSdkUser(const LateSdkUser &) = delete;
  LateSdkUser(LateSdkUser &&) = delete;
  auto operator=(const LateSdkUser &) -> LateSdkUser & = delete;
  auto operator=(LateSdkUser &&) -> LateSdkUser & = delete;
  ~LateSdkUser() { useSdkAfterSharedRuntimeExit(); }
};

/// A task of the shared runtime that is parked on a handler thread when main returns. Never
/// destroyed: the exit cases read it after static destruction has begun.
struct ParkedTask
{
  std::mutex mutex;
  std::condition_variable condition;
  bool entered = false;
  bool released = false;
  /// Set by the witness alone, before it checks finished.
  bool witnessed = false;
  bool finished = false;
  /// The shared runtime while main ran.
  const mcp::runtime::Runtime *runtime = nullptr;
};

auto parkedTask() -> ParkedTask &
{
  static ParkedTask *const task = std::make_unique<ParkedTask>().release();
  return *task;
}

/// Registered after the shared runtime exists, so it runs before the runtime's exit handler.
auto releaseParkedTask() -> void
{
  ParkedTask &task = parkedTask();
  {
    const std::scoped_lock lock(task.mutex);
    task.released = true;
  }
  task.condition.notify_all();
}

/// Constructed before the first use of the SDK in its child process, and so destroyed after the
/// exit handler of the shared runtime has run.
class JoinWitness
{
public:
  JoinWitness() = default;
  JoinWitness(const JoinWitness &) = delete;
  JoinWitness(JoinWitness &&) = delete;
  auto operator=(const JoinWitness &) -> JoinWitness & = delete;
  auto operator=(JoinWitness &&) -> JoinWitness & = delete;

  ~JoinWitness()
  {
    ParkedTask &task = parkedTask();
    bool finished = false;
    {
      const std::scoped_lock lock(task.mutex);
      finished = task.finished;
      task.witnessed = true;
    }
    task.condition.notify_all();
    if (!finished)
    {
      failDuringExit("the parked task had not finished: the exit handler did not join the shared runtime's threads", 9);
    }
    const std::shared_ptr<mcp::runtime::Runtime> shared = sharedRuntimeAfterExit();
    if (shared.get() != task.runtime)
    {
      failDuringExit("Runtime::shared() returned another runtime than the one main used", 10);
    }
    // A shutdown after the exit handler's returns at once: there is nothing left to join.
    shared->shutdown();
    // Work posted to the shut-down runtime is destroyed unrun, inside the post.
    const auto posted = std::make_shared<int>(0);
    boost::asio::post(shared->ioExecutor(), [posted]() -> void { ++*posted; });
    boost::asio::post(shared->handlerExecutor(), [posted]() -> void { ++*posted; });
    boost::asio::post(shared->blockingExecutor(), [posted]() -> void { ++*posted; });
    if (posted.use_count() != 1 || *posted != 0)
    {
      failDuringExit("work posted to the shut-down shared runtime was kept or run", 11);
    }
    writeStderr(std::string(kJoinedOnceDone) + "\n");
  }
};

/// Constructed before the first use of the SDK in its child process, and so destroyed after the
/// exit handler of the shared runtime has run, with the runner it owns still started.
class RunnerOwner
{
public:
  RunnerOwner() = default;
  RunnerOwner(const RunnerOwner &) = delete;
  RunnerOwner(RunnerOwner &&) = delete;
  auto operator=(const RunnerOwner &) -> RunnerOwner & = delete;
  auto operator=(RunnerOwner &&) -> RunnerOwner & = delete;

  ~RunnerOwner()
  {
    static_cast<void>(sharedRuntimeAfterExit());
    runner.reset();
    writeStderr(std::string(kStaticRunnerStopped) + "\n");
  }

  std::unique_ptr<mcp::server::StreamableHttpServerRunner> runner;
};
#endif

}  // namespace

TEST_CASE("[cm-runtime-child-pending]", "[.][cm-runtime-child-pending]")
{
  auto runtime = mcp::runtime::Runtime::shared();
  auto timer = std::make_shared<boost::asio::steady_timer>(runtime->ioExecutor());
  timer->expires_after(std::chrono::seconds {60});
  timer->async_wait([timer](const boost::system::error_code &) -> void {});

  // Keep queued work pending in the runtime right through normal process exit.
  struct Reposter : std::enable_shared_from_this<Reposter>
  {
    std::shared_ptr<mcp::runtime::Runtime> rt;
    std::promise<void> started;
    bool notified = false;

    auto step() -> void
    {
      if (!notified)
      {
        notified = true;
        started.set_value();
      }
      if (!rt->isShutdown())
      {
        auto self = shared_from_this();
        boost::asio::post(rt->handlerExecutor(), [self]() -> void { self->step(); });
      }
    }
  };

  auto reposter = std::make_shared<Reposter>();
  reposter->rt = runtime;
  auto startedFuture = reposter->started.get_future();
  boost::asio::post(runtime->handlerExecutor(), [reposter]() -> void { reposter->step(); });
  REQUIRE(startedFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
}

TEST_CASE("[cm-runtime-child-exit]", "[.][cm-runtime-child-exit]")
{
  auto runtime = mcp::runtime::Runtime::shared();
  auto timer = std::make_shared<boost::asio::steady_timer>(runtime->ioExecutor());
  timer->expires_after(std::chrono::seconds {60});
  timer->async_wait([timer](const boost::system::error_code &) -> void {});

  // Exit ticket: the handler thread takes it to end the process with status 0. The promise
  // is never fulfilled: the wait only keeps the child inside the test case while exit(0)
  // is in flight. If the wait expires, the test case disarms the ticket, so a handler
  // thread starved past the wait cannot call exit(0) during static destruction (the
  // SIGSEGV loaded CI hosts showed in pipelines 32686 through 32699).
  auto exitTicket = std::make_shared<std::atomic<int>>(0);
  boost::asio::post(runtime->handlerExecutor(),
                    [exitTicket]() -> void
                    {
                      int armed = 0;
                      if (exitTicket->compare_exchange_strong(armed, 1))
                      {
                        std::exit(0);
                      }
                    });
  std::promise<void> done;
  auto future = done.get_future();
  static_cast<void>(future.wait_for(std::chrono::seconds {15}));
  int armed = 0;
  static_cast<void>(exitTicket->compare_exchange_strong(armed, 2));
}

#if !defined(_WIN32)
TEST_CASE("[cm-runtime-child-late-static]", "[.][cm-runtime-child-late-static]")
{
  // Before the first use of the SDK: destroyed after the exit handler of the shared runtime.
  static LateSdkUser lateUser;
  static_cast<void>(lateUser);
  requireRunning(mcp::runtime::Runtime::shared());
}

TEST_CASE("[cm-runtime-child-late-atexit]", "[.][cm-runtime-child-late-atexit]")
{
  // Before the first use of the SDK: runs after the exit handler of the shared runtime.
  REQUIRE(std::atexit(&useSdkAfterSharedRuntimeExit) == 0);
  requireRunning(mcp::runtime::Runtime::shared());
}

TEST_CASE("[cm-runtime-child-joined-once]", "[.][cm-runtime-child-joined-once]")
{
  // Before the first use of the SDK: destroyed after the exit handler of the shared runtime.
  static JoinWitness witness;
  static_cast<void>(witness);
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::shared();
  // After the shared runtime exists: runs before its exit handler.
  REQUIRE(std::atexit(&releaseParkedTask) == 0);
  ParkedTask &task = parkedTask();
  task.runtime = runtime.get();
  boost::asio::post(runtime->handlerExecutor(),
                    [&task]() -> void
                    {
                      std::unique_lock<std::mutex> lock(task.mutex);
                      task.entered = true;
                      task.condition.notify_all();
                      static_cast<void>(task.condition.wait_for(lock, kExitChildLimit / 2, [&task]() -> bool { return task.released; }));
                      // Only the witness's destructor ends this wait early, and a join at exit comes before it.
                      static_cast<void>(task.condition.wait_for(lock, kWitnessWait, [&task]() -> bool { return task.witnessed; }));
                      task.finished = true;
                    });
  std::unique_lock<std::mutex> lock(task.mutex);
  REQUIRE(task.condition.wait_for(lock, std::chrono::seconds {5}, [&task]() -> bool { return task.entered; }));
  // The case returns with the task parked; Catch2's main returns and the process exits.
}

TEST_CASE("[cm-runtime-child-static-runner]", "[.][cm-runtime-child-static-runner]")
{
  // Before the first use of the SDK: destroyed after the exit handler of the shared runtime.
  static RunnerOwner owner;
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.port = 0;
  // The runner's transport runs on the shared runtime.
  owner.runner =
    std::make_unique<mcp::server::StreamableHttpServerRunner>([]() -> std::shared_ptr<mcp::server::Server> { return mcp::server::Server::create(); }, std::move(options));
  owner.runner->start();
  REQUIRE(owner.runner->isRunning());
  // The case returns with the runner started and no request in flight; the process exits.
}
#endif

TEST_CASE("runtime: a static object constructed before the first use of the SDK uses the shut-down shared runtime in its destructor", "[concurrency][cm]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case reads the output of a child process of this executable");
#else
  const ChildOutcome child = runChild("[cm-runtime-child-late-static]", kExitChildLimit);
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  CHECK(child.code == 0);
  CHECK(child.output.find(kLateUseDone) != std::string::npos);
#endif
}

TEST_CASE("runtime: an exit handler registered before the first use of the SDK uses the shut-down shared runtime", "[concurrency][cm]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case reads the output of a child process of this executable");
#else
  const ChildOutcome child = runChild("[cm-runtime-child-late-atexit]", kExitChildLimit);
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  CHECK(child.code == 0);
  CHECK(child.output.find(kLateUseDone) != std::string::npos);
#endif
}

TEST_CASE("runtime: the shared runtime's threads are joined once at exit before the static objects constructed before it are destroyed", "[concurrency][cm]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case reads the output of a child process of this executable");
#else
  const ChildOutcome child = runChild("[cm-runtime-child-joined-once]", kExitChildLimit);
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  CHECK(child.code == 0);
  CHECK(child.output.find(kJoinedOnceDone) != std::string::npos);
#endif
}

TEST_CASE("runtime: a static object constructed before the first use of the SDK destroys its started HTTP runner on the shut-down shared runtime at exit",
          "[concurrency][cm][cm-runtime-exit-static-runner]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case reads the output of a child process of this executable");
#else
  const ChildOutcome child = runChild("[cm-runtime-child-static-runner]", kExitChildLimit);
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  CHECK(child.code == 0);
  CHECK(child.output.find(kStaticRunnerStopped) != std::string::npos);
#endif
}

TEST_CASE("[cm-runtime-child-http-exchange-shut-down]", "[.][cm-runtime-child-http-exchange-shut-down]")
{
  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  options.runtime = shutDownRuntime();
  const mcp::transport::http::HttpClientRuntime client(options);
  mcp::transport::http::ServerRequest request;
  request.method = mcp::transport::http::ServerRequestMethod::kGet;
  // A response that stays open is read on the runtime's I/O executor, which runs nothing any more.
  request.streamResponse = true;
  REQUIRE_THROWS_WITH(client.execute(request), Catch::Matchers::ContainsSubstring("shut down"));
}

TEST_CASE("[cm-runtime-child-http-server-shut-down]", "[.][cm-runtime-child-http-server-shut-down]")
{
  mcp::transport::http::HttpServerOptions options;
  options.runtime = shutDownRuntime();
  mcp::transport::http::HttpServerRuntime server(options);
  REQUIRE_THROWS_WITH(server.start(), Catch::Matchers::ContainsSubstring("shut down"));
  CHECK_FALSE(server.isRunning());
}

TEST_CASE("runtime: an HTTP exchange whose response stays open fails at once on a runtime that is shut down", "[concurrency][cm]")
{
  requireChildSucceeds("[cm-runtime-child-http-exchange-shut-down]", kRefusalChildLimit);
}

TEST_CASE("runtime: an HTTP server refuses to start on a runtime that is shut down", "[concurrency][cm]")
{
  requireChildSucceeds("[cm-runtime-child-http-server-shut-down]", kRefusalChildLimit);
}

TEST_CASE("[cm-runtime-child-http-exchange-in-flight-shutdown]", "[.][cm-runtime-child-http-exchange-in-flight-shutdown]")
{
  SilentPeer peer;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  StreamedCall call(clientOf(peer, runtime), {});
  // The request is out: the exchange waits on the runtime's I/O thread for the head of the response.
  REQUIRE(peer.waitForRequests(1));
  runtime->shutdown();
  const std::optional<std::string> outcome = call.endWithin(kShutdownEndsExchange);
  REQUIRE(outcome.has_value());
  CHECK_THAT(*outcome, Catch::Matchers::ContainsSubstring("shut down"));
}

TEST_CASE("[cm-runtime-child-http-exchange-shutdown-race]", "[.][cm-runtime-child-http-exchange-shutdown-race]")
{
  SilentPeer peer;
  for (int round = 0; round < kShutdownRaceRounds; ++round)
  {
    INFO("round " << round);
    const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
    std::promise<void> go;
    const std::shared_future<void> started = go.get_future().share();
    StreamedCall call(clientOf(peer, runtime), started);
    std::thread shutter(
      [runtime, started]() -> void
      {
        started.wait();
        runtime->shutdown();
      });
    go.set_value();
    shutter.join();
    const std::optional<std::string> outcome = call.endWithin(kShutdownEndsExchange);
    REQUIRE(outcome.has_value());
    CHECK_THAT(*outcome, Catch::Matchers::ContainsSubstring("shut down"));
  }
}

TEST_CASE("runtime: an HTTP exchange whose response stays open fails at once when its runtime shuts down while it waits for the response", "[concurrency][cm]")
{
  requireChildSucceeds("[cm-runtime-child-http-exchange-in-flight-shutdown]", kRefusalChildLimit);
}

TEST_CASE("runtime: an HTTP exchange whose response stays open ends when its runtime shuts down while the exchange starts", "[concurrency][cm]")
{
  requireChildSucceeds("[cm-runtime-child-http-exchange-shutdown-race]", kRefusalChildLimit);
}

TEST_CASE("runtime: an asynchronous HTTP exchange in flight when its runtime shuts down completes as dropped once the runtime is destroyed", "[concurrency][cm]")
{
  struct Delivery
  {
    std::mutex mutex;
    int calls = 0;
    bool dropped = false;
    std::thread::id thread;
  };
  const auto delivery = std::make_shared<Delivery>();
  using ResponseCompletion = mcp::detail::Completion<mcp::transport::http::ServerResponse>;

  SilentPeer peer;
  std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  std::shared_ptr<const mcp::transport::http::HttpClientRuntime> client = clientOf(peer, runtime);
  mcp::transport::http::ServerRequest request;
  request.method = mcp::transport::http::ServerRequestMethod::kGet;
  client->asyncExecute(std::move(request),
                       ResponseCompletion(boost::asio::any_io_executor {},
                                          [delivery](ResponseCompletion::Result result) -> void
                                          {
                                            const std::scoped_lock lock(delivery->mutex);
                                            ++delivery->calls;
                                            const auto *error = std::get_if<ResponseCompletion::Error>(&result);
                                            delivery->dropped = error != nullptr && error->isDropped();
                                            delivery->thread = std::this_thread::get_id();
                                          }));
  REQUIRE(peer.waitForRequests(1));

  runtime->shutdown();
  {
    // The shutdown has joined the runtime's threads, the only ones that could complete the exchange.
    const std::scoped_lock lock(delivery->mutex);
    CHECK(delivery->calls == 0);
  }

  // The exchange stays in the runtime's stopped I/O context, which ends with the runtime.
  client.reset();
  runtime.reset();
  const std::scoped_lock lock(delivery->mutex);
  CHECK(delivery->calls == 1);
  CHECK(delivery->dropped);
  CHECK(delivery->thread == std::this_thread::get_id());
}

namespace
{

/// How long a shutdown that ends what waits for it may take.
constexpr std::chrono::seconds kShutdownReturns {5};
/// How long the handler below waits for its reply: longer than kShutdownReturns, so a shutdown
/// that waits for the handler instead of ending its request misses that bound.
constexpr std::chrono::seconds kHandlerWaitsForReply {10};
constexpr std::string_view kRuntimeShutdownMessage = "Runtime shut down before response was received.";

auto messageOf(const mcp::jsonrpc::Response &response) -> std::string
{
  const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
  return error != nullptr ? error->error.message : std::string();
}

}  // namespace

// A request handler of a router waits for the answer to a request it sent through that router,
// and the peer never answers. The runtime's shutdown joins the handler thread: it returns only
// because it ends that request first, and the handler's own request is answered.
TEST_CASE("runtime: shutdown() returns while a handler waits for the answer to a request its router sent", "[concurrency][cm]")
{
  struct HandlerProbe
  {
    std::promise<void> waiting;
    std::once_flag waitingOnce;
    std::mutex mutex;
    bool replyEnded = false;
    std::string replyError;
    std::optional<mcp::jsonrpc::Response> answer;
  };
  const auto probe = std::make_shared<HandlerProbe>();
  std::future<void> handlerWaiting = probe->waiting.get_future();

  const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  mcp::jsonrpc::RouterOptions options;
  options.runtime = runtime;
  mcp::jsonrpc::Router router(options);
  // The peer never answers.
  router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  mcp::jsonrpc::Router *const routerPtr = &router;
  router.registerRequestHandler("test/ask",
                                [routerPtr, probe](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                {
                                  mcp::jsonrpc::Request question;
                                  question.id = std::int64_t {100};
                                  question.method = "test/silent";
                                  std::future<mcp::jsonrpc::Response> reply = routerPtr->sendRequest(context, std::move(question));
                                  std::call_once(probe->waitingOnce, [&probe]() -> void { probe->waiting.set_value(); });
                                  if (reply.wait_for(kHandlerWaitsForReply) == std::future_status::ready)
                                  {
                                    const mcp::jsonrpc::Response replied = reply.get();
                                    const std::scoped_lock lock(probe->mutex);
                                    probe->replyEnded = true;
                                    probe->replyError = messageOf(replied);
                                  }
                                  mcp::jsonrpc::SuccessResponse success;
                                  success.id = request.id;
                                  success.result = mcp::jsonrpc::JsonValue::object();
                                  std::promise<mcp::jsonrpc::Response> answer;
                                  answer.set_value(mcp::jsonrpc::Response {std::move(success)});
                                  return answer.get_future();
                                });

  mcp::jsonrpc::Request ask;
  ask.id = std::int64_t {1};
  ask.method = "test/ask";
  router.dispatchInbound(mcp::jsonrpc::RequestContext {},
                         ask,
                         mcp::detail::Completion<mcp::jsonrpc::Response>(
                           [probe](mcp::detail::Completion<mcp::jsonrpc::Response>::Result result) -> void
                           {
                             const std::scoped_lock lock(probe->mutex);
                             if (auto *response = std::get_if<mcp::jsonrpc::Response>(&result); response != nullptr)
                             {
                               probe->answer = std::move(*response);
                             }
                           }));
  REQUIRE(handlerWaiting.wait_for(kRequestArrives) == std::future_status::ready);

  const auto shutdownReturned = std::make_shared<std::promise<void>>();
  std::future<void> returned = shutdownReturned->get_future();
  std::thread shutdown(
    [runtime, shutdownReturned]() -> void
    {
      runtime->shutdown();
      shutdownReturned->set_value();
    });
  const bool returnedInTime = returned.wait_for(kShutdownReturns) == std::future_status::ready;
  shutdown.join();

  CHECK(returnedInTime);
  router.stop();
  const std::scoped_lock lock(probe->mutex);
  CHECK(probe->replyEnded);
  CHECK(probe->replyError == kRuntimeShutdownMessage);
  // The handler returned, and its answer is the one its request got.
  REQUIRE(probe->answer.has_value());
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*probe->answer));
}

// A client over the loopback interface whose peer never answers: the initialize request is in
// flight, with its HTTP exchange, when the client's runtime shuts down. Its future is ready when
// shutdown() returns, and the client's stop() afterwards returns. The exchange stays in the
// runtime's stopped I/O context, which ends only with the runtime: it holds nothing that keeps
// the client or the runtime alive once the application has let go of both.
TEST_CASE("runtime: a client request over HTTP in flight when the client's runtime shuts down ends and stop() afterwards returns", "[concurrency][cm]")
{
  SilentPeer peer;
  std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create(sessionOptions);
  REQUIRE(client != nullptr);
  mcp::transport::http::HttpClientOptions httpOptions;
  httpOptions.endpointUrl = peer.endpointUrl();
  client->connectHttp(httpOptions);
  client->start();

  std::future<mcp::jsonrpc::Response> initialized = client->initialize();
  REQUIRE(peer.waitForRequests(1));
  REQUIRE(initialized.wait_for(std::chrono::milliseconds {0}) == std::future_status::timeout);

  runtime->shutdown();

  const bool ready = initialized.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready;
  const auto stopped = std::make_shared<std::promise<void>>();
  std::future<void> stopReturned = stopped->get_future();
  std::thread stopper(
    [client, stopped]() -> void
    {
      client->stop();
      stopped->set_value();
    });
  const bool stopInTime = stopReturned.wait_for(kShutdownReturns) == std::future_status::ready;
  if (!stopInTime)
  {
    stopper.detach();
    FAIL("Client::stop() did not return after the client's runtime shut down");
  }
  stopper.join();

  REQUIRE(ready);
  CHECK(messageOf(initialized.get()) == kRuntimeShutdownMessage);

  const std::weak_ptr<mcp::lifecycle::Session> sessionAlive = client->session();
  const std::weak_ptr<mcp::runtime::Runtime> runtimeAlive = runtime;
  client.reset();
  runtime.reset();
  sessionOptions.runtime.reset();
  const auto released = [&sessionAlive, &runtimeAlive]() -> bool { return sessionAlive.expired() && runtimeAlive.expired(); };
  const auto releaseBound = std::chrono::steady_clock::now() + kShutdownReturns;
  while (!released() && std::chrono::steady_clock::now() < releaseBound)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {1});
  }
  CHECK(sessionAlive.expired());
  CHECK(runtimeAlive.expired());
}

TEST_CASE("runtime: runOne on a manual runtime runs exactly one callable", "[concurrency][cm][CM-P-007]")
{
  auto runtime = mcp::runtime::Runtime::manual();
  REQUIRE(runtime->isManual());

  int counter = 0;
  boost::asio::post(runtime->ioExecutor(), [&]() -> void { counter += 1; });
  boost::asio::post(runtime->handlerExecutor(), [&]() -> void { counter += 10; });
  boost::asio::post(runtime->blockingExecutor(), [&]() -> void { counter += 100; });

  CHECK(counter == 0);
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 1);
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 11);
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 111);
  CHECK(runtime->runOne() == 0);

  boost::asio::steady_timer unexpiredTimer(runtime->ioExecutor(), std::chrono::seconds {60});
  unexpiredTimer.async_wait([&](const boost::system::error_code &) -> void { counter += 1000; });
  CHECK(runtime->runOne() == 0);
  unexpiredTimer.cancel();
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 1111);
}

TEST_CASE("runtime: a scripted sequence on a manual runtime is reproducible", "[concurrency][cm][CM-P-008]")
{
  const std::vector<int> baseline = runScriptedManualSequence();
  REQUIRE(baseline.size() == 6);

  for (int iteration = 0; iteration < 1000; ++iteration)
  {
    REQUIRE(runScriptedManualSequence() == baseline);
  }
}

TEST_CASE("runtime: the shared runtime is shut down at process exit with work pending", "[concurrency][cm][CM-P-009]")
{
  requireChildSucceeds("[cm-runtime-child-pending]");
}

TEST_CASE("runtime: exit from a handler thread ends the process with status 0", "[concurrency][cm][CM-P-010]")
{
  requireChildSucceeds("[cm-runtime-child-exit]");
}

TEST_CASE("[cm-runtime-child-prompt-status]", "[.][cm-runtime-child-prompt-status]")
{
  std::_Exit(kPromptChildStatus);
}

TEST_CASE("[cm-runtime-child-outlives-limit]", "[.][cm-runtime-child-outlives-limit]")
{
  std::this_thread::sleep_for(kSleepingChildRuns);
}

TEST_CASE("runtime test helper: a child is waited for up to its limit and ended once the limit has passed", "[concurrency][cm]")
{
  // Both branches of runChild on every platform, the end of a child at its limit included: the
  // Windows branch of that path ran nowhere else.
  const ChildOutcome prompt = runChild("[cm-runtime-child-prompt-status]");
  INFO("prompt child output:\n" << prompt.output);
  REQUIRE(prompt.finished);
  CHECK(prompt.code == kPromptChildStatus);

  const auto started = std::chrono::steady_clock::now();
  const ChildOutcome sleeping = runChild("[cm-runtime-child-outlives-limit]", kSleepingChildLimit);
  const auto returnedAfter = std::chrono::steady_clock::now() - started;
  INFO("sleeping child output:\n" << sleeping.output);
  CHECK_FALSE(sleeping.finished);
  CHECK(sleeping.code == -1);
  // runChild returns only once its child has ended; long before the child would have ended on its
  // own, so the helper ended it.
  CHECK(returnedAfter < kSleepingChildRuns / 2);
}

TEST_CASE("runtime: the last reference to a private runtime is dropped on one of its own threads", "[concurrency][cm][CM-P-011]")
{
  // The promise lives on the heap so a late set_value() from the handler thread can never
  // write into a destroyed stack object; the wait is a latency budget, not a hang guard.
  auto handlerCompleted = std::make_shared<std::promise<void>>();
  auto completedFuture = handlerCompleted->get_future();

  {
    auto runtime = mcp::runtime::Runtime::create();
    // Fetch the executor before the post: the lambda capture below moves `runtime`, and a
    // compiler that evaluates that capture first (MSVC and gcc on x86_64 do) would leave
    // handlerExecutor() reading a moved-from shared_ptr - the SIGSEGV every x86_64 lane
    // showed. Sequencing the read here removes the unsequenced operand pair.
    auto handlerExec = runtime->handlerExecutor();
    boost::asio::post(handlerExec,
                      [rt = std::move(runtime), handlerCompleted]() mutable -> void
                      {
                        // Release the sole external shared_ptr<Runtime> directly on a handler worker thread.
                        rt.reset();
                        handlerCompleted->set_value();
                      });
  }

  REQUIRE(completedFuture.wait_for(std::chrono::seconds {60}) == std::future_status::ready);

  // Creating another runtime afterward reaps the finished retired worker group cleanly.
  auto followUp = mcp::runtime::Runtime::create();
  followUp->shutdown();
}

TEST_CASE("runtime: a callable posted after shutdown is destroyed unrun and its completion reports dropped", "[concurrency][cm][CM-N-012]")
{
  std::atomic<bool> callableRan {false};
  std::atomic<int> completionCalls {0};
  std::atomic<bool> reportedDropped {false};
  std::atomic<bool> strandCallableRan {false};
  std::atomic<int> strandCompletionCalls {0};
  std::atomic<bool> strandReportedDropped {false};

  {
    auto runtime = mcp::runtime::Runtime::create();
    auto strand = boost::asio::make_strand(runtime->ioExecutor());

    runtime->shutdown();
    CHECK(runtime->isShutdown());

    {
      mcp::detail::Completion<int> completion(
        runtime->handlerExecutor(),
        [&](mcp::detail::Completion<int>::Result result) -> void
        {
          completionCalls.fetch_add(1, std::memory_order_acq_rel);
          if (std::holds_alternative<mcp::detail::Completion<int>::Error>(result) && std::get<mcp::detail::Completion<int>::Error>(result).isDropped())
          {
            reportedDropped.store(true, std::memory_order_release);
          }
        });

      boost::asio::post(runtime->ioExecutor(),
                        [comp = std::move(completion), &callableRan]() mutable -> void
                        {
                          callableRan.store(true, std::memory_order_release);
                          comp.complete(99);
                        });
    }

    CHECK_FALSE(callableRan.load(std::memory_order_acquire));
    CHECK(completionCalls.load(std::memory_order_acquire) == 1);
    CHECK(reportedDropped.load(std::memory_order_acquire));

    // Posting onto a strand created before shutdown must never run the callable, and its completion
    // reports dropped once the strand is released.
    {
      mcp::detail::Completion<void> strandCompletion(
        runtime->handlerExecutor(),
        [&](mcp::detail::Completion<void>::Result result) -> void
        {
          strandCompletionCalls.fetch_add(1, std::memory_order_acq_rel);
          if (std::holds_alternative<mcp::detail::Completion<void>::Error>(result) && std::get<mcp::detail::Completion<void>::Error>(result).isDropped())
          {
            strandReportedDropped.store(true, std::memory_order_release);
          }
        });

      boost::asio::post(strand,
                        [comp = std::move(strandCompletion), &strandCallableRan]() mutable -> void
                        {
                          strandCallableRan.store(true, std::memory_order_release);
                          comp.complete();
                        });
    }
  }

  CHECK_FALSE(strandCallableRan.load(std::memory_order_acquire));
  CHECK(strandCompletionCalls.load(std::memory_order_acquire) == 1);
  CHECK(strandReportedDropped.load(std::memory_order_acquire));
}

TEST_CASE("runtime: nothing runs on a manual runtime until the caller drives it", "[concurrency][cm][CM-N-015]")
{
  auto runtime = mcp::runtime::Runtime::manual();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  std::atomic<int> ran {0};
  boost::asio::post(runtime->ioExecutor(), [&]() -> void { ran.fetch_add(1, std::memory_order_acq_rel); });
  boost::asio::post(runtime->handlerExecutor(), [&]() -> void { ran.fetch_add(1, std::memory_order_acq_rel); });
  boost::asio::post(strand, [&]() -> void { ran.fetch_add(1, std::memory_order_acq_rel); });

  std::this_thread::yield();
  CHECK(ran.load(std::memory_order_acquire) == 0);

  CHECK(runtime->poll() == 3);
  CHECK(ran.load(std::memory_order_acquire) == 3);
}

TEST_CASE("runtime: concurrent external shutdown calls serialize cleanly and wait for worker exit", "[concurrency][cm]")
{
  for (int round = 0; round < 30; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 2;
    opts.blockingThreads = 2;
    auto rt = mcp::runtime::Runtime::create(opts);

    boost::asio::post(rt->handlerExecutor(), []() -> void {});

    std::mutex m;
    std::condition_variable cv;
    int arrived = 0;
    bool go = false;

    auto callShutdown = [&]() -> void
    {
      {
        std::unique_lock<std::mutex> lock(m);
        ++arrived;
        cv.notify_all();
        cv.wait(lock, [&]() -> bool { return go; });
      }
      rt->shutdown();
    };

    std::thread t1(callShutdown);
    std::thread t2(callShutdown);
    {
      std::unique_lock<std::mutex> lock(m);
      cv.wait(lock, [&]() -> bool { return arrived == 2; });
      go = true;
    }
    cv.notify_all();
    t1.join();
    t2.join();
    REQUIRE(rt->isShutdown());
  }

  // Owned-thread shutdown followed immediately by external shutdown joins the retired workers.
  auto rt = mcp::runtime::Runtime::create();
  std::promise<void> ownedShutdownReturned;
  auto ownedShutdownFuture = ownedShutdownReturned.get_future();
  boost::asio::post(rt->handlerExecutor(),
                    [rt, &ownedShutdownReturned]() -> void
                    {
                      rt->shutdown();
                      ownedShutdownReturned.set_value();
                    });
  REQUIRE(ownedShutdownFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  rt->shutdown();
  REQUIRE(rt->isShutdown());
}

TEST_CASE("runtime: shutdown racing concurrent Completion posts on executor and strand delivers each once without race", "[concurrency][cm]")
{
  for (int round = 0; round < 20; ++round)
  {
    constexpr int kThreads = 4;
    constexpr int kPerThread = 40;
    constexpr int kTotal = kThreads * kPerThread;
    auto counts = std::make_shared<std::vector<std::atomic<int>>>(kTotal);

    {
      mcp::runtime::RuntimeOptions opts;
      opts.ioThreads = 2;
      opts.handlerThreads = 2;
      opts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(opts);
      auto strand = boost::asio::make_strand(rt->ioExecutor());
      auto callbackStrand = boost::asio::make_strand(rt->handlerExecutor());

      std::mutex m;
      std::condition_variable cv;
      int arrived = 0;
      bool go = false;

      std::vector<std::thread> posters;
      for (int t = 0; t < kThreads; ++t)
      {
        posters.emplace_back(
          [&, t]() -> void
          {
            {
              std::unique_lock<std::mutex> lock(m);
              ++arrived;
              cv.notify_all();
              cv.wait(lock, [&]() -> bool { return go; });
            }
            for (int i = 0; i < kPerThread; ++i)
            {
              const int idx = (t * kPerThread) + i;
              mcp::detail::Completion<int> comp(
                callbackStrand, [counts, idx](mcp::detail::Completion<int>::Result) -> void { (*counts)[static_cast<std::size_t>(idx)].fetch_add(1, std::memory_order_acq_rel); });
              if ((i % 2) == 0)
              {
                boost::asio::post(rt->ioExecutor(), [c = std::move(comp)]() mutable -> void { c.complete(1); });
              }
              else
              {
                boost::asio::post(strand, [c = std::move(comp)]() mutable -> void { c.complete(2); });
              }
            }
          });
      }

      std::thread stopper(
        [&]() -> void
        {
          {
            std::unique_lock<std::mutex> lock(m);
            ++arrived;
            cv.notify_all();
            cv.wait(lock, [&]() -> bool { return go; });
          }
          std::this_thread::yield();
          rt->shutdown();
        });

      {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&]() -> bool { return arrived == kThreads + 1; });
        go = true;
      }
      cv.notify_all();

      for (auto &th : posters)
      {
        th.join();
      }
      stopper.join();
    }

    int zeroCount = 0;
    int multiCount = 0;
    for (int i = 0; i < kTotal; ++i)
    {
      const int v = (*counts)[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
      if (v == 0)
      {
        ++zeroCount;
      }
      else if (v > 1)
      {
        ++multiCount;
      }
    }
    REQUIRE(zeroCount == 0);
    REQUIRE(multiCount == 0);
  }
}

TEST_CASE("runtime: worker and external shutdown race with retired runtimes does not deadlock", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    // Populate RetiredRegistry with finished worker groups so reapFinished() has real work.
    for (int prev = 0; prev < 3; ++prev)
    {
      mcp::runtime::RuntimeOptions prevOpts;
      prevOpts.ioThreads = 1;
      prevOpts.handlerThreads = 1;
      prevOpts.blockingThreads = 1;
      auto prevRt = mcp::runtime::Runtime::create(prevOpts);
      std::promise<void> retired;
      auto retiredFuture = retired.get_future();
      boost::asio::post(prevRt->ioExecutor(),
                        [rt = prevRt, &retired]() mutable -> void
                        {
                          rt->shutdown();
                          rt.reset();
                          retired.set_value();
                        });
      REQUIRE(retiredFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    }

    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);

    std::atomic<bool> workerStarted {false};
    boost::asio::post(rt->ioExecutor(),
                      [rt, &workerStarted]() -> void
                      {
                        workerStarted.store(true, std::memory_order_release);
                        rt->shutdown();
                      });
    while (!workerStarted.load(std::memory_order_acquire))
    {
      std::this_thread::yield();
    }
    rt->shutdown();
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: holding prefer(fork) across shutdown and sharing const prefer(fork) across threads are safe", "[concurrency][cm]")
{
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    const auto forkedExec = boost::asio::prefer(rt->ioExecutor(), boost::asio::execution::relationship_t::fork);
    rt->shutdown();
    REQUIRE(rt->isShutdown());
    static_cast<void>(forkedExec);
  }

  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    const auto forkedExec = boost::asio::prefer(rt->ioExecutor(), boost::asio::execution::relationship_t::fork);
    std::atomic<bool> go {false};
    std::thread t1(
      [&forkedExec, &go]() -> void
      {
        while (!go.load(std::memory_order_acquire))
        {
          std::this_thread::yield();
        }
        forkedExec.execute([]() -> void {});
      });
    std::thread t2(
      [&forkedExec, &go]() -> void
      {
        while (!go.load(std::memory_order_acquire))
        {
          std::this_thread::yield();
        }
        forkedExec.execute([]() -> void {});
      });
    go.store(true, std::memory_order_release);
    t1.join();
    t2.join();
    rt->shutdown();
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: steady_timer on ioExecutor and strand racing shutdown has no UAF or data race", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    auto ioExec = rt->ioExecutor();
    auto strand = boost::asio::make_strand(rt->ioExecutor());

    std::atomic<bool> stopLoop {false};
    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 2; ++t)
    {
      workers.emplace_back(
        [&ioExec, &stopLoop]() -> void
        {
          while (!stopLoop.load(std::memory_order_acquire))
          {
            auto timer = std::make_shared<boost::asio::steady_timer>(ioExec, std::chrono::milliseconds {100});
            timer->async_wait([timer](const boost::system::error_code &) -> void {});
            timer->cancel();
          }
        });
      workers.emplace_back(
        [&strand, &stopLoop]() -> void
        {
          while (!stopLoop.load(std::memory_order_acquire))
          {
            auto timer = std::make_shared<boost::asio::steady_timer>(strand, std::chrono::milliseconds {100});
            timer->async_wait([timer](const boost::system::error_code &) -> void {});
            timer->cancel();
          }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds {3});
    rt->shutdown();
    stopLoop.store(true, std::memory_order_release);
    for (auto &w : workers)
    {
      w.join();
    }
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: concurrent strand post/dispatch/execute racing shutdown has no data race", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    auto strand = boost::asio::make_strand(rt->ioExecutor());

    std::atomic<bool> stopLoop {false};
    std::vector<std::thread> workers;
    workers.reserve(3);
    workers.emplace_back(
      [&strand, &stopLoop]() -> void
      {
        while (!stopLoop.load(std::memory_order_acquire))
        {
          boost::asio::post(strand, []() -> void {});
        }
      });
    workers.emplace_back(
      [&strand, &stopLoop]() -> void
      {
        while (!stopLoop.load(std::memory_order_acquire))
        {
          boost::asio::dispatch(strand, []() -> void {});
        }
      });
    workers.emplace_back(
      [&strand, &stopLoop]() -> void
      {
        while (!stopLoop.load(std::memory_order_acquire))
        {
          strand.execute([]() -> void {});
        }
      });

    std::this_thread::sleep_for(std::chrono::milliseconds {2});
    rt->shutdown();
    stopLoop.store(true, std::memory_order_release);
    for (auto &w : workers)
    {
      w.join();
    }
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: shutdown drains more than 16384 queued completions without leaking Runtime state", "[concurrency][cm]")
{
  constexpr int kCount = 17000;

  SECTION("manual runtime")
  {
    std::atomic<int> dropped {0};
    auto rt = mcp::runtime::Runtime::manual();
    const std::weak_ptr<mcp::runtime::Runtime> weakRt = rt;
    auto exec = rt->ioExecutor();
    for (int i = 0; i < kCount; ++i)
    {
      mcp::detail::Completion<int> comp(exec,
                                        [&dropped](mcp::detail::Completion<int>::Result res) -> void
                                        {
                                          if (std::holds_alternative<mcp::detail::Completion<int>::Error>(res) && std::get<mcp::detail::Completion<int>::Error>(res).isDropped())
                                          {
                                            dropped.fetch_add(1, std::memory_order_acq_rel);
                                          }
                                        });
      boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
    }
    exec = boost::asio::any_io_executor {};
    rt->shutdown();
    CHECK(dropped.load(std::memory_order_acquire) == kCount);
    rt.reset();
    CHECK(weakRt.expired());
  }

  SECTION("threaded runtime")
  {
    std::atomic<int> dropped {0};
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    const std::weak_ptr<mcp::runtime::Runtime> weakRt = rt;
    auto exec = rt->ioExecutor();

    std::promise<void> entered;
    std::promise<void> releaseBlocker;
    auto releaseFuture = releaseBlocker.get_future().share();
    boost::asio::post(exec,
                      [&entered, releaseFuture]() -> void
                      {
                        entered.set_value();
                        releaseFuture.wait();
                      });
    REQUIRE(entered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    for (int i = 0; i < kCount; ++i)
    {
      mcp::detail::Completion<int> comp(exec,
                                        [&dropped](mcp::detail::Completion<int>::Result res) -> void
                                        {
                                          if (std::holds_alternative<mcp::detail::Completion<int>::Error>(res) && std::get<mcp::detail::Completion<int>::Error>(res).isDropped())
                                          {
                                            dropped.fetch_add(1, std::memory_order_acq_rel);
                                          }
                                        });
      boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
    }
    exec = boost::asio::any_io_executor {};
    // The I/O thread is released only once shutdown has begun; released earlier, it runs the queue.
    std::thread stopper([&rt]() -> void { rt->shutdown(); });
    while (!rt->isShutdown())
    {
      std::this_thread::yield();
    }
    releaseBlocker.set_value();
    stopper.join();
    CHECK(dropped.load(std::memory_order_acquire) == kCount);
    rt.reset();
    CHECK(weakRt.expired());
  }
}

TEST_CASE("runtime: concurrent shutdown and concurrent execute drain all queued completions without leaking Runtime state", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    std::atomic<int> dropped {0};
    constexpr int kCount = 2000;
    std::weak_ptr<mcp::runtime::Runtime> weakRt;
    {
      mcp::runtime::RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(opts);
      weakRt = rt;
      auto exec = rt->ioExecutor();

      std::promise<void> entered;
      std::promise<void> releaseBlocker;
      auto releaseFuture = releaseBlocker.get_future().share();
      boost::asio::post(exec,
                        [&entered, releaseFuture]() -> void
                        {
                          entered.set_value();
                          releaseFuture.wait();
                        });
      REQUIRE(entered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

      for (int i = 0; i < kCount; ++i)
      {
        mcp::detail::Completion<int> comp(exec,
                                          [&dropped](mcp::detail::Completion<int>::Result res) -> void
                                          {
                                            if (std::holds_alternative<mcp::detail::Completion<int>::Error>(res) && std::get<mcp::detail::Completion<int>::Error>(res).isDropped())
                                            {
                                              dropped.fetch_add(1, std::memory_order_acq_rel);
                                            }
                                          });
        boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
      }

      std::atomic<bool> stopPosters {false};
      std::atomic<int> extraPosted {0};
      std::atomic<int> extraCompleted {0};
      std::thread poster(
        [&]() -> void
        {
          while (!stopPosters.load(std::memory_order_acquire))
          {
            extraPosted.fetch_add(1, std::memory_order_acq_rel);
            mcp::detail::Completion<int> comp(exec, [&extraCompleted](mcp::detail::Completion<int>::Result) -> void { extraCompleted.fetch_add(1, std::memory_order_acq_rel); });
            boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
          }
        });
      std::thread s1([&]() -> void { rt->shutdown(); });
      std::thread s2([&]() -> void { rt->shutdown(); });
      // The I/O thread is released only once shutdown has begun; released earlier, it runs the queue.
      while (!rt->isShutdown())
      {
        std::this_thread::yield();
      }
      releaseBlocker.set_value();
      s1.join();
      s2.join();
      stopPosters.store(true, std::memory_order_release);
      poster.join();
      exec = boost::asio::any_io_executor {};
      CHECK(dropped.load(std::memory_order_acquire) == kCount);
      CHECK(extraCompleted.load(std::memory_order_acquire) == extraPosted.load(std::memory_order_acquire));
    }
    CHECK(weakRt.expired());
  }
}

TEST_CASE("runtime: dropped post calling shutdown does not deadlock executeFence", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    auto exec = rt->ioExecutor();

    std::promise<void> workerEntered;
    std::promise<void> releaseWorker;
    auto releaseFuture = releaseWorker.get_future().share();
    boost::asio::post(exec,
                      [&workerEntered, releaseFuture]() -> void
                      {
                        workerEntered.set_value();
                        releaseFuture.wait();
                      });
    REQUIRE(workerEntered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    std::atomic<bool> stopPosters {false};
    std::atomic<int> posted {0};
    std::atomic<int> dropCalls {0};
    std::thread poster(
      [&]() -> void
      {
        while (!stopPosters.load(std::memory_order_acquire))
        {
          posted.fetch_add(1, std::memory_order_acq_rel);
          mcp::detail::Completion<int> comp(boost::asio::any_io_executor {},
                                            [rt, &dropCalls](mcp::detail::Completion<int>::Result) -> void
                                            {
                                              dropCalls.fetch_add(1, std::memory_order_acq_rel);
                                              rt->shutdown();
                                            });
          boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
        }
      });

    std::thread shutdownThread([&]() -> void { rt->shutdown(); });
    while (!rt->isShutdown())
    {
      std::this_thread::yield();
    }
    releaseWorker.set_value();
    shutdownThread.join();
    stopPosters.store(true, std::memory_order_release);
    poster.join();
    // Run or dropped, every completion is delivered once.
    CHECK(dropCalls.load(std::memory_order_acquire) == posted.load(std::memory_order_acquire));
  }
}
