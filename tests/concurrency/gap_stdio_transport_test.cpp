// Regressions for the stdio transport rows the T0 audits added to the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): G-58, G-59, G-61, G-62,
// G-63, G-64, G-65, G-67, G-68, G-72, G-73.
//
// Every case asserts the behaviour the plan wants after its fix. A case tagged
// [cm-prefix] does not pass on today's code.
//
// The subprocess cases script their child with /bin/sh (a child that stops
// reading stdin, leaves a grandchild behind, closes its stdin, exits before
// initialize, writes an oversize line or floods stderr). They are POSIX only
// and skip on Windows. A scripted child that must outlive a blocked call loops
// on `kill -0 <test pid>`, so it ends by itself once an abandoned case exits.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifndef _WIN32
#  include <fcntl.h>
#  include <signal.h>  // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) - kill(2)
#  include <sys/ioctl.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#ifdef __APPLE__
#  include <mach/mach.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/server/all.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/http_client_options.hpp>

#include "cm_support.hpp"

#ifndef MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH
#  error "MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH must be defined by CMake."
#endif
#ifndef MCP_TEST_SOURCE_ROOT
#  error "MCP_TEST_SOURCE_ROOT must be defined by CMake."
#endif

namespace
{

using namespace std::chrono_literals;

/// Bound for something that must happen.
constexpr std::chrono::milliseconds kMustHappen = 5000ms;
/// Bound for Client::stop(): its subprocess shutdown alone may take 3.5 s
/// (1.5 s for the exit, 1.5 s after SIGTERM, 0.5 s after SIGKILL).
constexpr std::chrono::milliseconds kStopBound = 10000ms;
/// Bound for a call whose own timeout is 1 s.
constexpr std::chrono::milliseconds kCallBound = 3000ms;
/// Bound for a runner to return once it was told to stop.
constexpr std::chrono::milliseconds kRunnerStopBound = 2000ms;
/// How long a second writer gets to write while the first one is held (G-63).
constexpr std::chrono::milliseconds kOverlapWindow = 1000ms;

/// Larger than any pipe buffer (64 KiB on Linux and macOS): a write of it
/// returns only once the peer has read most of it.
constexpr std::size_t kLargerThanAnyPipe = std::size_t {4} * 1024U * 1024U;
/// Inbound size limit of the G-65 client; the child's reply is twice as large.
constexpr std::size_t kSmallMessageLimit = 4096U;
/// What the G-68 child writes to stderr, and how much of it may stay resident. A plain build
/// grows by about 4 MiB whatever the volume (thread stacks, allocator arenas); a sanitizer adds
/// 14 to 19 MiB of its own for the same run, so the size is asserted without one.
constexpr std::size_t kStderrVolume = std::size_t {16} * 1024U * 1024U;
constexpr std::size_t kResidentAllowance = std::size_t {8} * 1024U * 1024U;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kResidentSizeIsMeaningful = false;
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kResidentSizeIsMeaningful = false;
#  else
constexpr bool kResidentSizeIsMeaningful = true;
#  endif
#else
constexpr bool kResidentSizeIsMeaningful = true;
#endif

template<typename Condition>
auto waitUntil(std::chrono::milliseconds limit, Condition condition) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!condition())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return condition();
    }
    std::this_thread::yield();
  }
  return true;
}

/// Set once; waited for with a bound.
class Flag final
{
public:
  auto set() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      set_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return set_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool set_ = false;
};

auto setOnNotification(const std::shared_ptr<Flag> &flag) -> mcp::jsonrpc::NotificationHandler
{
  return [flag](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { flag->set(); };
}

auto answerPing(const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = mcp::jsonrpc::JsonValue::object();
  std::promise<mcp::jsonrpc::Response> promise;
  promise.set_value(mcp::jsonrpc::Response {std::move(response)});
  return promise.get_future();
}

auto makeNotification(std::string method) -> mcp::jsonrpc::Notification
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::move(method);
  notification.params = mcp::jsonrpc::JsonValue::object();
  return notification;
}

auto largeParams() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["pad"] = std::string(kLargerThanAnyPipe, 'x');
  return params;
}

auto splitLines(const std::string &text) -> std::vector<std::string>
{
  std::vector<std::string> lines;
  std::istringstream stream(text);
  std::string line;
  while (std::getline(stream, line))
  {
    lines.push_back(line);
  }
  return lines;
}

auto isWholeMessage(const std::string &line) -> bool
{
  try
  {
    static_cast<void>(mcp::jsonrpc::parseMessage(line));
    return true;
  }
  catch (const std::exception &)
  {
    return false;
  }
}

auto answersRequest(const std::string &line, std::int64_t requestId) -> bool
{
  if (!isWholeMessage(line))
  {
    return false;
  }

  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(line);
  const mcp::jsonrpc::RequestId expected {requestId};
  if (const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&message); success != nullptr)
  {
    return success->id == expected;
  }
  if (const auto *failure = std::get_if<mcp::jsonrpc::ErrorResponse>(&message); failure != nullptr)
  {
    return failure->id.has_value() && *failure->id == expected;
  }
  return false;
}

auto readRepositoryFile(std::string_view relativePath) -> std::string
{
  std::ifstream file(std::string(MCP_TEST_SOURCE_ROOT) + "/" + std::string(relativePath), std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

auto makeMinimalServer() -> std::shared_ptr<mcp::server::Server>
{
  const mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
  return mcp::server::Server::create(std::move(configuration));
}

auto quickShutdown() -> mcp::transport::StdioSubprocessShutdownOptions
{
  mcp::transport::StdioSubprocessShutdownOptions options;
  options.waitForExitTimeout = 1000ms;
  options.waitAfterTerminateTimeout = 2000ms;
  return options;
}

auto initializeOverHttp(const std::string &endpointUrl) -> bool
{
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = endpointUrl;
  client->connectHttp(options);
  client->start();

  mcp::lifecycle::session::RequestOptions requestOptions;
  // Long enough for a runner that serialises its factory calls behind the
  // held stdio build of GAP-P-013.
  requestOptions.timeout = kStopBound;
  const mcp::jsonrpc::Response response = client->initialize(requestOptions).get();
  client->stop();
  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response);
}

// ---------------------------------------------------------------------------
// In-process streams
// ---------------------------------------------------------------------------

/// Input read line by line; blocks until the test pushes a line or closes it.
class LineSource final : public std::streambuf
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
    cv_.wait(lock, [this]() -> bool { return !lines_.empty() || closed_; });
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

/// Output that keeps everything written to it; the test waits for a text.
class TextSink final : public std::streambuf
{
public:
  [[nodiscard]] auto waitFor(std::string_view text, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this, text]() -> bool { return data_.find(text) != std::string::npos; });
  }

  [[nodiscard]] auto contents() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return data_;
  }

protected:
  auto overflow(int_type character) -> int_type override
  {
    if (traits_type::eq_int_type(character, traits_type::eof()))
    {
      return traits_type::not_eof(character);
    }
    {
      const std::scoped_lock lock(mutex_);
      data_.push_back(traits_type::to_char_type(character));
    }
    cv_.notify_all();
    return character;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::string data_;
};

/// Output whose very first character holds its writer until release(). It
/// counts the characters other writers put in while that writer is held, in
/// the middle of its frame.
class GatedSink final : public std::streambuf
{
public:
  [[nodiscard]] auto waitUntilHeld(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return entered_; });
  }

  [[nodiscard]] auto waitForOverlap(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return writtenWhileHeld_ > 0U; });
  }

  auto release() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto contents() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return data_;
  }

protected:
  auto overflow(int_type character) -> int_type override
  {
    if (traits_type::eq_int_type(character, traits_type::eof()))
    {
      return traits_type::not_eof(character);
    }

    std::unique_lock lock(mutex_);
    data_.push_back(traits_type::to_char_type(character));
    if (!entered_)
    {
      entered_ = true;
      holding_ = true;
      cv_.notify_all();
      cv_.wait(lock, [this]() -> bool { return released_; });
      holding_ = false;
      return character;
    }

    if (holding_)
    {
      ++writtenWhileHeld_;
      cv_.notify_all();
    }
    return character;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::string data_;
  bool entered_ = false;
  bool holding_ = false;
  bool released_ = false;
  std::size_t writtenWhileHeld_ = 0U;
};

/// Input that hands out one line, then holds EOF until release(): the transport
/// call reading it cannot end while the test still writes, so a concurrent sender
/// cannot race the channel close that attach() performs when it ends at EOF.
class GatedSource final : public std::streambuf
{
public:
  explicit GatedSource(std::string line)
    : line_(std::move(line))
  {
  }

  auto release() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }

protected:
  auto underflow() -> int_type override
  {
    if (fed_)
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this]() -> bool { return released_; });
      return traits_type::eof();
    }

    fed_ = true;
    setg(line_.data(), line_.data(), line_.data() + line_.size());
    return traits_type::to_int_type(*gptr());
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::string line_;
  bool fed_ = false;
  bool released_ = false;
};

// ---------------------------------------------------------------------------
// Scripted subprocesses (POSIX)
// ---------------------------------------------------------------------------

#ifndef _WIN32
constexpr std::string_view kShell = "/bin/sh";

/// Script tail: stay alive without reading stdin, and without holding stdout
/// or stderr in a grandchild, until the test process is gone.
constexpr std::string_view kLiveWhileTestRuns = R"(T=$PPID; while kill -0 "$T" 2>/dev/null; do sleep 1 </dev/null >/dev/null 2>&1; done)";

/// Script that starts a grandchild which inherits stdout and stderr and lives
/// as long as the test process.
constexpr std::string_view kStartGrandchild = R"(T=$PPID; ( while kill -0 "$T" 2>/dev/null; do sleep 1; done ) & )";

auto shellClient(std::string script) -> mcp::transport::StdioClientOptions
{
  mcp::transport::StdioClientOptions options;
  options.executablePath = std::string(kShell);
  options.arguments = {"-c", std::move(script)};
  return options;
}

auto shellSpawn(std::string script, mcp::transport::StdioClientStderrMode stderrMode) -> mcp::transport::StdioSubprocessSpawnOptions
{
  mcp::transport::StdioSubprocessSpawnOptions options;
  options.argv = {std::string(kShell), "-c", std::move(script)};
  options.stderrMode = stderrMode;
  return options;
}

auto requirePingRoundTrip(mcp::transport::StdioSubprocess &subprocess, std::int64_t requestId) -> void
{
  subprocess.writeLine(std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(requestId) + R"(,"method":"ping"})");

  std::string responseLine;
  REQUIRE(subprocess.readLine(responseLine));
  REQUIRE(answersRequest(responseLine, requestId));
}

auto readChildPid(mcp::transport::StdioSubprocess &subprocess) -> pid_t
{
  std::string pidLine;
  REQUIRE(subprocess.readLine(pidLine));
  return static_cast<pid_t>(std::stol(pidLine));
}

auto residentBytes() -> std::size_t
{
#  ifdef __APPLE__
  mach_task_basic_info_data_t info {};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - task_info(3) API
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
  {
    return 0U;
  }
  return static_cast<std::size_t>(info.resident_size);
#  else
  std::ifstream statm("/proc/self/statm");
  std::size_t totalPages = 0U;
  std::size_t residentPages = 0U;
  statm >> totalPages >> residentPages;
  return residentPages * static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
#  endif
}

/// Puts the read end of a pipe on descriptor 0 and /dev/null on descriptor 1
/// for the life of the object, so a stdio runner reads a peer that keeps its
/// end open. Restores both descriptors on destruction.
class StdinPipe final
{
public:
  StdinPipe()
  {
    int descriptors[2] = {-1, -1};  // NOLINT(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays) - pipe(2) API
    if (::pipe(descriptors) != 0)
    {
      throw std::runtime_error("pipe() failed");
    }
    readFd_ = descriptors[0];
    writeFd_ = descriptors[1];

    std::cout.flush();
    static_cast<void>(std::fflush(stdout));
    savedStdin_ = ::dup(STDIN_FILENO);
    savedStdout_ = ::dup(STDOUT_FILENO);
    const int devNull = ::open("/dev/null", O_WRONLY);  // NOLINT(cppcoreguidelines-pro-type-vararg) - open(2) API
    static_cast<void>(::dup2(readFd_, STDIN_FILENO));
    static_cast<void>(::dup2(devNull, STDOUT_FILENO));
    static_cast<void>(::close(devNull));
  }

  ~StdinPipe()
  {
    closeWriter();
    std::cout.flush();
    static_cast<void>(std::fflush(stdout));
    static_cast<void>(::dup2(savedStdout_, STDOUT_FILENO));
    static_cast<void>(::dup2(savedStdin_, STDIN_FILENO));
    static_cast<void>(::close(savedStdout_));
    static_cast<void>(::close(savedStdin_));
    static_cast<void>(::close(readFd_));
    std::clearerr(stdin);
    std::cin.clear();
  }

  StdinPipe(const StdinPipe &) = delete;
  auto operator=(const StdinPipe &) -> StdinPipe & = delete;
  StdinPipe(StdinPipe &&) = delete;
  auto operator=(StdinPipe &&) -> StdinPipe & = delete;

  /// Writes the first bytes of a frame and no newline: a reader that consumed
  /// them is inside its line read and waits for more.
  [[nodiscard]] auto writePartialFrame() const -> bool
  {
    constexpr std::string_view kPartialFrame = R"({"jsonrpc":"2.0",)";
    return ::write(writeFd_, kPartialFrame.data(), kPartialFrame.size()) == static_cast<ssize_t>(kPartialFrame.size());
  }

  /// True once the reader took every byte out of the pipe.
  [[nodiscard]] auto waitUntilConsumed(std::chrono::milliseconds limit) const -> bool
  {
    return waitUntil(limit,
                     [this]() -> bool
                     {
                       int pending = 0;
                       return ::ioctl(readFd_, FIONREAD, &pending) == 0 && pending == 0;  // NOLINT(cppcoreguidelines-pro-type-vararg) - ioctl(2) API
                     });
  }

  auto closeWriter() noexcept -> void
  {
    if (writeFd_ >= 0)
    {
      static_cast<void>(::close(writeFd_));
      writeFd_ = -1;
    }
  }

private:
  int readFd_ = -1;
  int writeFd_ = -1;
  int savedStdin_ = -1;
  int savedStdout_ = -1;
};
#endif

}  // namespace

// ===========================================================================
// G-58: a send blocked on a full stdin pipe holds the write lock that stop()
// and the reader thread need
// ===========================================================================

TEST_CASE("stdio client: stop() returns while a send is blocked on a child that stopped reading stdin", "[concurrency][gap][GAP-P-001]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const auto readingStopped = std::make_shared<Flag>();
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  client->registerNotificationHandler("test/reading_stopped", setOnNotification(readingStopped));
  // The child takes one byte of the first frame, says so, and never reads again.
  client->connectStdio(
    shellClient(std::string(R"(dd bs=1 count=1 >/dev/null 2>&1; printf '%s\n' '{"jsonrpc":"2.0","method":"test/reading_stopped"}'; )") + std::string(kLiveWhileTestRuns)));
  client->start();

  std::future<void> sent = std::async(std::launch::async, [client]() -> void { client->sendNotification("test/large", largeParams()); });
  if (!readingStopped->waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the child did not report the first byte of the large frame");
  }

  // The send is inside its write: the frame is far larger than the pipe and the child reads no more.
  const bool stopReturned = cm_support::completesWithin(kStopBound, [client]() -> void { client->stop(); });
  if (!stopReturned)
  {
    cm_support::failAndAbandon("G-58: Client::stop() did not return within 10 s while a send waits on a full stdin pipe");
  }
  const bool sendReturned = sent.wait_for(kMustHappen) == std::future_status::ready;
  if (!sendReturned)
  {
    cm_support::failAndAbandon("G-58: the blocked send did not return after Client::stop()");
  }

  REQUIRE(stopReturned);
  REQUIRE(sendReturned);
#endif
}

TEST_CASE("stdio client: a large send completes while the child waits for the answer to its own request", "[concurrency][gap][GAP-P-002]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  // The child takes one byte of the client's frame, sends the client a ping,
  // then writes 512 KiB of notifications before it reads stdin again: a server
  // whose input loop is blocked on its own output.
  client->connectStdio(shellClient(R"(dd bs=1 count=1 >/dev/null 2>&1
printf '%s\n' '{"jsonrpc":"2.0","id":"child-1","method":"ping"}'
l=x; i=0; while [ $i -lt 10 ]; do l=$l$l; i=$((i+1)); done
i=0; while [ $i -lt 512 ]; do printf '{"jsonrpc":"2.0","method":"test/filler","params":{"pad":"%s"}}\n' "$l"; i=$((i+1)); done
cat >/dev/null)"));
  client->start();

  std::future<void> sent = std::async(std::launch::async, [client]() -> void { client->sendNotification("test/large", largeParams()); });
  const bool sendReturned = sent.wait_for(kStopBound) == std::future_status::ready;
  if (!sendReturned)
  {
    cm_support::failAndAbandon(
      "G-58: the large send did not complete within 10 s: the reader thread answers the child's ping inline and waits for the write lock the send holds, "
      "so nobody drains the child's stdout and the child never reads stdin again");
  }
  REQUIRE_NOTHROW(sent.get());

  const bool stopReturned = cm_support::completesWithin(kStopBound, [client]() -> void { client->stop(); });
  if (!stopReturned)
  {
    cm_support::failAndAbandon("Client::stop() did not return after the large send completed");
  }
  REQUIRE(stopReturned);
#endif
}

// ===========================================================================
// G-59: end of file on the child's pipes is withheld by other processes
// ===========================================================================

TEST_CASE("stdio subprocess: closing stdin ends the child while a sibling spawned later is alive", "[concurrency][gap][GAP-P-003]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors");
#else
  mcp::transport::StdioSubprocessSpawnOptions catOptions;
  catOptions.argv = {"/bin/cat"};
  catOptions.stderrMode = mcp::transport::StdioClientStderrMode::kIgnore;
  mcp::transport::StdioSubprocess first = mcp::transport::StdioTransport::spawnSubprocess(catOptions);
  // Spawned afterwards; it never touches the first child's pipes.
  mcp::transport::StdioSubprocess second = mcp::transport::StdioTransport::spawnSubprocess(shellSpawn("exec sleep 30", mcp::transport::StdioClientStderrMode::kIgnore));
  REQUIRE(first.valid());
  REQUIRE(second.valid());

  // cat exits at end of file on its stdin.
  first.closeStdin();
  const bool firstExited = first.waitForExit(kMustHappen);

  // Once the sibling is gone, end of file reaches the first child.
  CHECK(second.shutdown(quickShutdown()));
  CHECK(first.waitForExit(kMustHappen));
  CHECK(first.shutdown(quickShutdown()));
  REQUIRE(firstExited);
#endif
}

TEST_CASE("stdio subprocess: waitForExit() returns within its timeout while a grandchild holds the stderr pipe", "[concurrency][gap][GAP-P-004]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  // The child starts a grandchild that inherits stdout and stderr, then exits.
  mcp::transport::StdioSubprocess subprocess =
    mcp::transport::StdioTransport::spawnSubprocess(shellSpawn(std::string(kStartGrandchild) + "exit 0", mcp::transport::StdioClientStderrMode::kCapture));
  REQUIRE(subprocess.valid());

  bool exited = false;
  const bool returned = cm_support::completesWithin(kCallBound, [&subprocess, &exited]() -> void { exited = subprocess.waitForExit(1000ms); });
  if (!returned)
  {
    cm_support::failAndAbandon(
      "G-59: waitForExit(1000 ms) of an exited child did not return within 3 s: it joins the stderr capture thread, which waits for end of file the "
      "grandchild withholds");
  }
  REQUIRE(exited);
#endif
}

TEST_CASE("stdio client: stop() returns while a grandchild of the child keeps stdout and stderr open", "[concurrency][gap][GAP-P-005]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  // The child leaves a grandchild behind and exits at end of file on stdin.
  client->connectStdio(shellClient(std::string(kStartGrandchild) + "cat >/dev/null"));
  client->start();

  const bool stopReturned = cm_support::completesWithin(kStopBound, [client]() -> void { client->stop(); });
  if (!stopReturned)
  {
    cm_support::failAndAbandon(
      "G-59: Client::stop() did not return within 10 s: the child exited, but stop() waits for end of file on stdout and stderr, which the "
      "grandchild holds");
  }
  REQUIRE(stopReturned);
#endif
}

// ===========================================================================
// G-61: a write to a child without a reader raises SIGPIPE
// ===========================================================================

TEST_CASE("stdio client: a send to a child that closed its stdin fails with an error instead of ending the process", "[concurrency][gap][GAP-P-006]")
{
#ifdef _WIN32
  SKIP("POSIX signals");
#else
  const auto stdinClosed = std::make_shared<Flag>();
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  client->registerNotificationHandler("test/stdin_closed", setOnNotification(stdinClosed));
  // The child closes its stdin, so the pipe has no reader, but keeps stdout
  // open: the transport still counts it as running, as in the window before
  // the reader sees a child's exit.
  client->connectStdio(shellClient(std::string(R"(exec 0<&-; printf '%s\n' '{"jsonrpc":"2.0","method":"test/stdin_closed"}'; )") + std::string(kLiveWhileTestRuns)));
  client->start();

  const bool closedSeen = stdinClosed->waitFor(kMustHappen);
  bool sendFailed = false;
  if (closedSeen)
  {
    try
    {
      client->sendNotification("test/after_close", mcp::jsonrpc::JsonValue::object());
    }
    catch (const std::exception &)
    {
      sendFailed = true;
    }
  }
  client->stop();

  REQUIRE(closedSeen);
  REQUIRE(sendFailed);
#endif
}

// ===========================================================================
// G-62: StdioSubprocess::Impl destroyed with a joinable stderr thread
// ===========================================================================

TEST_CASE("stdio subprocess: move-assigning over a running capture-mode subprocess ends the replaced child", "[concurrency][gap][GAP-P-007]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  mcp::transport::StdioSubprocess subprocess = mcp::transport::StdioTransport::spawnSubprocess(shellSpawn("echo $$; exec cat", mcp::transport::StdioClientStderrMode::kCapture));
  REQUIRE(subprocess.valid());
  const pid_t replacedPid = readChildPid(subprocess);

  // The replaced subprocess was never polled: its stderr capture thread is still joinable.
  mcp::transport::StdioSubprocessSpawnOptions helperOptions;
  helperOptions.argv = {MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH};
  helperOptions.stderrMode = mcp::transport::StdioClientStderrMode::kCapture;
  subprocess = mcp::transport::StdioTransport::spawnSubprocess(helperOptions);

  REQUIRE(subprocess.valid());
  requirePingRoundTrip(subprocess, 17);
  REQUIRE(waitUntil(kMustHappen, [replacedPid]() -> bool { return ::kill(replacedPid, 0) != 0 && errno == ESRCH; }));
  REQUIRE(subprocess.shutdown(quickShutdown()));
#endif
}

TEST_CASE("stdio client: start() again after the child exited before initialize leaves the process running", "[concurrency][gap][GAP-N-001]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  // The child reads the server/discover probe and exits. The probe ends when
  // the transport reports the disconnect; the client falls back to legacy mode
  // and the session stays in the created state.
  client->connectStdio(shellClient("IFS= read -r line; exit 0"));
  REQUIRE_NOTHROW(client->start());

  // start() is allowed again (the session is still created) and the transport
  // is not running, so it spawns a new child over the old subprocess.
  bool processKeptRunning = false;
  try
  {
    client->start();
    processKeptRunning = true;
  }
  catch (const std::exception &)
  {
    processKeptRunning = true;
  }
  client->stop();

  REQUIRE(processKeptRunning);
#endif
}

TEST_CASE("stdio subprocess: shutdown() succeeds after the host reaped the child itself", "[concurrency][gap][GAP-P-008]")
{
#ifdef _WIN32
  SUCCEED("POSIX only: the host reaps the child with waitpid(2)");
#else
  mcp::transport::StdioSubprocess subprocess = mcp::transport::StdioTransport::spawnSubprocess(shellSpawn("echo $$", mcp::transport::StdioClientStderrMode::kCapture));
  REQUIRE(subprocess.valid());
  const pid_t childPid = readChildPid(subprocess);

  // The host reaps the child, as a SIGCHLD handler or waitpid(-1) would; the
  // subprocess then sees ECHILD.
  int status = 0;
  REQUIRE(::waitpid(childPid, &status, 0) == childPid);

  REQUIRE(subprocess.shutdown(quickShutdown()));
#endif
}

// ===========================================================================
// G-63, G-64, G-73: StdioTransport::attach()
// ===========================================================================

TEST_CASE("stdio attach: a frame sent through the router does not interleave with a response being written", "[concurrency][gap][GAP-N-002]")
{
  mcp::jsonrpc::Router router;
  router.registerRequestHandler("ping", answerPing);
  GatedSink sink;
  std::ostream output(&sink);
  GatedSource source(std::string(R"({"jsonrpc":"2.0","id":1,"method":"ping"})") + "\n");
  std::istream input(&source);
  mcp::transport::StdioAttachOptions options;
  options.allowStderrLogs = false;

  std::exception_ptr attachError;
  std::thread reader(
    [&router, &input, &output, &options, &attachError]() -> void
    {
      try
      {
        mcp::transport::StdioTransport::attach(router, input, output, options);
      }
      catch (...)
      {
        attachError = std::current_exception();
      }
    });

  // The reader has written the first character of its response and is held.
  const bool held = sink.waitUntilHeld(kMustHappen);
  std::thread sender(
    [&router]() -> void
    {
      try
      {
        router.sendNotification(mcp::jsonrpc::RequestContext {}, makeNotification("test/notice"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - only the bytes on the stream matter
      {
      }
    });
  // A fixed transport makes the sender wait for the frame being written; this
  // window gives an unsynchronised sender time to write into it.
  const bool overlapped = sink.waitForOverlap(kOverlapWindow);
  sink.release();
  sender.join();
  // EOF only once the sender's write has landed: attach() ends at EOF and closes
  // the channel, so the concurrent sender must not race that close.
  source.release();
  reader.join();

  const std::vector<std::string> lines = splitLines(sink.contents());
  REQUIRE(held);
  REQUIRE_FALSE(attachError);
  CHECK_FALSE(overlapped);
  REQUIRE(lines.size() == 2U);
  CHECK(isWholeMessage(lines[0]));
  CHECK(isWholeMessage(lines[1]));
}

TEST_CASE("stdio attach: a send after attach() returned writes nothing to the attached stream", "[concurrency][gap][GAP-N-003]")
{
  std::ostringstream output;
  mcp::jsonrpc::Router router;
  std::istringstream input;
  mcp::transport::StdioAttachOptions options;
  options.allowStderrLogs = false;

  // End of file at once: attach() returns.
  mcp::transport::StdioTransport::attach(router, input, output, options);

  try
  {
    router.sendNotification(mcp::jsonrpc::RequestContext {}, makeNotification("test/late"));
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a refused send is fine; a written one is not
  {
  }

  REQUIRE(output.str().empty());
}

TEST_CASE("stdio attach: a response that fails framing validation still answers its request", "[concurrency][gap][GAP-P-014]")
{
  mcp::jsonrpc::Router router;
  router.registerRequestHandler("invalid_text",
                                [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                {
                                  mcp::jsonrpc::SuccessResponse response;
                                  response.id = request.id;
                                  response.result = mcp::jsonrpc::JsonValue::object();
                                  // Not UTF-8: the serialised frame fails the transport's validation.
                                  response.result["text"] = std::string("\xFF\xFE");
                                  std::promise<mcp::jsonrpc::Response> promise;
                                  promise.set_value(mcp::jsonrpc::Response {std::move(response)});
                                  return promise.get_future();
                                });
  std::istringstream input(std::string(R"({"jsonrpc":"2.0","id":7,"method":"invalid_text"})") + "\n");
  std::ostringstream output;
  mcp::transport::StdioAttachOptions options;
  options.allowStderrLogs = false;
  options.emitParseErrors = true;

  mcp::transport::StdioTransport::attach(router, input, output, options);

  bool answered = false;
  for (const std::string &line : splitLines(output.str()))
  {
    answered = answered || answersRequest(line, 7);
  }
  INFO("output: " << output.str());
  REQUIRE(answered);
}

TEST_CASE("stdio attach: concurrent loop and sender writes produce whole frames only", "[concurrency][gap][GAP-N-404]")
{
  // G-63 stress: the read loop's writes (answers from the completing threads,
  // parse errors from the loop) and the router's outbound sender (notification
  // frames from the sender threads) all write the same stream at the same time.
  // The serialized channel must keep every frame whole.
  mcp::jsonrpc::Router router;
  router.registerRequestHandler("ping", answerPing);

  LineSource source;
  std::istream input(&source);
  TextSink sink;
  std::ostream output(&sink);
  mcp::transport::StdioAttachOptions options;
  options.allowStderrLogs = false;
  options.emitParseErrors = true;

  std::thread reader([&router, &input, &output, &options]() -> void { mcp::transport::StdioTransport::attach(router, input, output, options); });

  // Confirm the transport is live and writing before the senders start.
  source.push(R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
  REQUIRE(sink.waitFor("\n", kMustHappen));

  // The sender path: hammer the router's outbound sender while the loop writes.
  std::atomic<bool> stopSenders {false};
  std::vector<std::thread> senders;
  for (int senderIndex = 0; senderIndex < 4; ++senderIndex)
  {
    senders.emplace_back(
      [&router, &stopSenders, senderIndex]() -> void
      {
        for (int i = 0; !stopSenders.load(); ++i)
        {
          router.sendNotification(mcp::jsonrpc::RequestContext {}, makeNotification("stress/" + std::to_string(senderIndex) + "/" + std::to_string(i)));
        }
      });
  }

  // The loop path: requests (answers) and rejected lines (parse errors).
  for (int id = 2; id <= 21; ++id)
  {
    source.push(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"ping"})");
  }
  for (int i = 0; i < 10; ++i)
  {
    source.push("not-json");
  }
  source.push(R"({"jsonrpc":"2.0","id":99,"method":"ping"})");

  // The last answer proves the loop has read every pushed line; the first
  // sender frame proves the sender path is writing too.
  REQUIRE(sink.waitFor("\"id\":99", kMustHappen));
  REQUIRE(sink.waitFor("stress/", kMustHappen));

  stopSenders.store(true);
  for (std::thread &sender : senders)
  {
    sender.join();
  }
  source.close();
  reader.join();

  // Every frame that reached the stream is whole - no interleaving.
  const std::vector<std::string> frames = splitLines(sink.contents());
  REQUIRE_FALSE(frames.empty());
  int successResponses = 0;
  int parseErrors = 0;
  int notifications = 0;
  for (const std::string &frame : frames)
  {
    INFO("frame: " << frame);
    REQUIRE(isWholeMessage(frame));
    const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(frame);
    if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message))
    {
      successResponses++;
    }
    else if (const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&message))
    {
      REQUIRE(error->error.code == -32700);
      parseErrors++;
    }
    else if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
    {
      notifications++;
    }
    else
    {
      FAIL("unexpected frame in the stress output");
    }
  }
  REQUIRE(successResponses == 22);  // id 1, ids 2..21, and id 99
  REQUIRE(parseErrors == 10);
  REQUIRE(notifications > 0);
}

// ===========================================================================
// G-65: an oversize inbound line is dropped without a report
// ===========================================================================

TEST_CASE("stdio client: a request whose reply exceeds the inbound size limit ends with an error", "[concurrency][gap][GAP-P-009]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  // The child answers the first request with a reply of 8 KiB, under the
  // request's id, and stays connected.
  mcp::transport::StdioClientOptions options = shellClient(R"(IFS= read -r line
rest=${line#*\"id\":}
id=${rest%%,*}
id=${id%%\}*}
p=x; i=0; while [ $i -lt 13 ]; do p=$p$p; i=$((i+1)); done
printf '{"jsonrpc":"2.0","id":%s,"result":{"pad":"%s"}}\n' "$id" "$p"
cat >/dev/null)");
  options.limits.maxMessageSizeBytes = kSmallMessageLimit;

  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  client->connectStdio(options);
  client->start();

  // No timeout: the request can only end through the transport.
  std::future<mcp::jsonrpc::Response> initialized = client->initialize();
  const bool ended = initialized.wait_for(kMustHappen) == std::future_status::ready;
  bool endedWithError = false;
  if (ended)
  {
    try
    {
      endedWithError = !std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get());
    }
    catch (const std::exception &)
    {
      endedWithError = true;
    }
  }
  client->stop();

  REQUIRE(ended);
  REQUIRE(endedWithError);
#endif
}

// ===========================================================================
// G-67: thread-safety statements of the stdio headers
// ===========================================================================

TEST_CASE("stdio subprocess header: isRunning() is not documented as a thread-safe query", "[concurrency][gap][GAP-N-004]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const std::string header = readRepositoryFile("include/mcp/transport/stdio_subprocess.hpp");
  REQUIRE_FALSE(header.empty());

  // The fact: isRunning() records the exit code that exitCode() returns, so it
  // writes state that a concurrent exitCode() reads.
  mcp::transport::StdioSubprocess subprocess = mcp::transport::StdioTransport::spawnSubprocess(shellSpawn("exit 7", mcp::transport::StdioClientStderrMode::kIgnore));
  REQUIRE(subprocess.valid());
  std::string line;
  CHECK_FALSE(subprocess.readLine(line));  // end of file: the child has exited
  CHECK_FALSE(subprocess.exitCode().has_value());
  CHECK(waitUntil(kMustHappen, [&subprocess]() -> bool { return !subprocess.isRunning(); }));
  CHECK(subprocess.exitCode() == std::optional<int> {7});

  REQUIRE(header.find("isRunning(), exitCode(), capturedStderr()) are thread-safe") == std::string::npos);
#endif
}

TEST_CASE("stdio transport header: run(), attach() and routeIncomingLine() are not documented as thread-safe", "[concurrency][gap][GAP-N-005]")
{
  const std::string header = readRepositoryFile("include/mcp/transport/stdio_transport.hpp");
  REQUIRE_FALSE(header.empty());

  // The fact: the attached stream has a writer besides the loop inside
  // attach(). While that loop waits for input, a notification sent through the
  // router reaches the stream; attach() does not serialise the two (G-63).
  mcp::jsonrpc::Router router;
  router.registerRequestHandler("ping", answerPing);
  LineSource source;
  std::istream input(&source);
  TextSink sink;
  std::ostream output(&sink);
  mcp::transport::StdioAttachOptions options;
  options.allowStderrLogs = false;
  std::thread reader([&router, &input, &output, &options]() -> void { mcp::transport::StdioTransport::attach(router, input, output, options); });

  source.push(R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
  const bool attached = sink.waitFor(R"("id":1)", kMustHappen);
  router.sendNotification(mcp::jsonrpc::RequestContext {}, makeNotification("test/notice"));
  const bool noticeWritten = sink.waitFor("test/notice", kMustHappen);
  source.close();
  reader.join();

  CHECK(attached);
  CHECK(noticeWritten);
  REQUIRE(header.find("Static methods (thread-safe):") == std::string::npos);
  REQUIRE(header.find("routeIncomingLine() - Thread-safe") == std::string::npos);
}

// ===========================================================================
// G-68: the client keeps the child's whole stderr in memory
// ===========================================================================

TEST_CASE("stdio client: the child's stderr output is not kept in memory", "[concurrency][gap][GAP-P-010]")
{
#ifdef _WIN32
  SKIP("POSIX shell child");
#else
  const auto stderrWritten = std::make_shared<Flag>();
  const std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create();
  REQUIRE(client != nullptr);
  client->registerNotificationHandler("test/stderr_written", setOnNotification(stderrWritten));
  // On a line on stdin the child writes 16 MiB to stderr, then says so.
  client->connectStdio(shellClient(std::string(R"(IFS= read -r go
l=x; i=0; while [ $i -lt 10 ]; do l=$l$l; i=$((i+1)); done
yes "$l" | head -c )") + std::to_string(kStderrVolume)
                                   + R"( >&2
printf '%s\n' '{"jsonrpc":"2.0","method":"test/stderr_written"}'
cat >/dev/null)"));
  client->start();

  const std::size_t before = residentBytes();
  client->sendNotification("test/go", mcp::jsonrpc::JsonValue::object());
  // The child's writes return only once the client read them: when the child
  // reports, at most one pipe buffer is still unread.
  const bool written = stderrWritten->waitFor(kStopBound);
  const std::size_t after = residentBytes();
  client->stop();

  REQUIRE(before > 0U);
  REQUIRE(written);
  INFO("resident before: " << before << " bytes, after: " << after << " bytes");
  if (kResidentSizeIsMeaningful)
  {
    REQUIRE(after < before + kResidentAllowance);
  }
#endif
}

// ===========================================================================
// G-72: CombinedServerRunner
// ===========================================================================

TEST_CASE("combined server: HTTP is stopped when the stdio part of start() throws", "[concurrency][gap][GAP-P-011]")
{
  // The HTTP runner builds its first server when it starts; the second call
  // comes from the stdio runner and fails.
  const auto factoryCalls = std::make_shared<std::atomic<int>>(0);
  const mcp::server::ServerFactory factory = [factoryCalls]() -> std::shared_ptr<mcp::server::Server>
  {
    if (factoryCalls->fetch_add(1) == 1)
    {
      throw std::runtime_error("stdio server unavailable");
    }
    return makeMinimalServer();
  };

  std::istringstream input;
  std::ostringstream output;
  std::ostringstream errorOutput;
  mcp::server::CombinedServerRunnerOptions options;
  options.enableStdio = true;
  options.enableHttp = true;
  options.httpOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.httpOptions.transportOptions.http.endpoint.port = 0;
  options.stdioInput = &input;
  options.stdioOutput = &output;
  options.stdioError = &errorOutput;
  mcp::server::CombinedServerRunner runner(factory, options);

  bool startThrew = false;
  try
  {
    runner.start();
  }
  catch (const std::runtime_error &)
  {
    startThrew = true;
  }
  const bool httpRunningAfterStart = runner.isHttpRunning();
  runner.stop();

  REQUIRE(startThrew);
  REQUIRE(factoryCalls->load() == 2);
  REQUIRE_FALSE(httpRunningAfterStart);
}

TEST_CASE("combined server: destroying the runner while start() waits in stdio makes start() return", "[concurrency][gap][GAP-P-012]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors; Windows follows DEV-1");
#else
  StdinPipe pipe;
  mcp::server::CombinedServerRunnerOptions options;
  options.enableStdio = true;
  auto runner = std::make_unique<mcp::server::CombinedServerRunner>(makeMinimalServer, options);
  mcp::server::CombinedServerRunner *const running = runner.get();

  std::promise<void> returnedPromise;
  std::future<void> returned = returnedPromise.get_future();
  std::thread starter(
    [running, &returnedPromise]() -> void
    {
      try
      {
        running->start();
      }
      catch (...)  // NOLINT(bugprone-empty-catch) - only the return matters here
      {
      }
      returnedPromise.set_value();
    });

  // Once the first bytes of a frame are consumed, the stdio loop is inside its read.
  const bool consumed = pipe.writePartialFrame() && pipe.waitUntilConsumed(kMustHappen);
  if (!consumed)
  {
    cm_support::failAndAbandon("the stdio loop did not start reading");
  }
  runner.reset();
  const bool returnedAfterDestruction = returned.wait_for(kRunnerStopBound) == std::future_status::ready;
  if (!returnedAfterDestruction)
  {
    cm_support::failAndAbandon("G-72: ~CombinedServerRunner returned while start() still runs the stdio loop of the destroyed runner");
  }
  starter.join();
  REQUIRE(returnedAfterDestruction);
#endif
}

TEST_CASE("combined server: one SimpleServer builds the servers of stdio and of two HTTP sessions", "[concurrency][gap][GAP-P-013]")
{
  // Holds the stdio runner's build inside SimpleServer::build() until the
  // second HTTP session's build is inside it too, so the two calls overlap.
  struct BuildOverlap
  {
    std::mutex mutex;
    std::condition_variable cv;
    int calls = 0;
    bool stdioBuildHeld = false;
    bool sessionBuildArrived = false;
  };
  const auto overlap = std::make_shared<BuildOverlap>();

  mcp::server::SimpleServer simple = mcp::server::SimpleServer::create("gap-combined", "1.0.0");
  mcp::jsonrpc::JsonValue inputSchema = mcp::jsonrpc::JsonValue::object();
  inputSchema["type"] = "object";
  simple.tool("echo", "Echo", std::move(inputSchema), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return {}; });
  simple.configure(
    [overlap](mcp::server::Server &) -> void
    {
      std::unique_lock lock(overlap->mutex);
      const int call = ++overlap->calls;
      if (call == 2)  // the stdio runner's build, on the thread inside start()
      {
        overlap->stdioBuildHeld = true;
        overlap->cv.notify_all();
        // Bounded, so a runner that serialises its factory calls still proceeds.
        static_cast<void>(overlap->cv.wait_for(lock, kCallBound, [&overlap]() -> bool { return overlap->sessionBuildArrived; }));
      }
      else if (call == 3)  // the second HTTP session's build, on an HTTP worker
      {
        overlap->sessionBuildArrived = true;
        overlap->cv.notify_all();
      }
    });
  mcp::server::SimpleServer *const simpleServer = &simple;

  LineSource source;
  std::istream input(&source);
  TextSink sink;
  std::ostream output(&sink);
  TextSink errors;
  std::ostream errorOutput(&errors);
  mcp::server::CombinedServerRunnerOptions options;
  options.enableStdio = true;
  options.enableHttp = true;
  options.httpOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.httpOptions.transportOptions.http.endpoint.port = 0;
  options.httpOptions.transportOptions.http.requireSessionId = true;
  options.stdioInput = &input;
  options.stdioOutput = &output;
  options.stdioError = &errorOutput;
  // One factory for both runners: the HTTP runner builds at start() and for
  // every session after the first, the stdio runner once in run().
  mcp::server::CombinedServerRunner runner([simpleServer]() -> std::shared_ptr<mcp::server::Server> { return simpleServer->build(); }, options);

  std::promise<void> returnedPromise;
  std::future<void> returned = returnedPromise.get_future();
  std::exception_ptr startError;
  std::thread starter(
    [&runner, &returnedPromise, &startError]() -> void
    {
      try
      {
        runner.start();
      }
      catch (...)
      {
        startError = std::current_exception();
      }
      returnedPromise.set_value();
    });

  // HTTP is listening once the stdio build is held.
  bool stdioBuildHeld = false;
  {
    std::unique_lock lock(overlap->mutex);
    stdioBuildHeld = overlap->cv.wait_for(lock, kMustHappen, [&overlap]() -> bool { return overlap->stdioBuildHeld; });
  }
  bool firstInitialized = false;
  bool secondInitialized = false;
  bool stdioAnswered = false;
  if (stdioBuildHeld)
  {
    const std::string endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    firstInitialized = initializeOverHttp(endpointUrl);  // served by the server built at start()
    secondInitialized = initializeOverHttp(endpointUrl);  // builds a new server
    source.push(R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
    stdioAnswered = sink.waitFor(R"("id":1)", kStopBound);
  }
  source.close();
  const bool startReturned = returned.wait_for(kStopBound) == std::future_status::ready;
  if (!startReturned)
  {
    cm_support::failAndAbandon("start() did not return at stdio end of file");
  }
  starter.join();

  int factoryBuilds = 0;
  bool buildsOverlapped = false;
  {
    const std::scoped_lock lock(overlap->mutex);
    factoryBuilds = overlap->calls;
    buildsOverlapped = overlap->sessionBuildArrived;
  }
  INFO("factory builds: " << factoryBuilds << ", overlapped: " << buildsOverlapped);
  INFO("stdio output: " << sink.contents() << " stdio errors: " << errors.contents());
  REQUIRE(stdioBuildHeld);
  REQUIRE(firstInitialized);
  REQUIRE(secondInitialized);
  REQUIRE(stdioAnswered);
  REQUIRE_FALSE(startError);
}
