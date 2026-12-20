// Regressions for the server core, session and stdio rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): G-04, G-11, G-15,
// G-22, G-23, G-28.
//
// Every case asserts the behaviour the plan wants after its fix. A case tagged
// [cm-prefix] does not pass on today's code.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifndef _WIN32
#  include <fcntl.h>
#  include <sys/ioctl.h>
#  include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/combined_runner.hpp>
#include <mcp/server/stdio_runner.hpp>
#include <mcp/transport/stdio_transport.hpp>
#include <mcp/transport/transport.hpp>
#include <mcp/util/in_memory_task_store.hpp>
#include <mcp/util/task_receiver.hpp>
#include <mcp/util/task_status.hpp>

#include "cm_support.hpp"

// Allocation failure injection for G-21. The executable replaces the global
// allocation functions (a standard replacement); a thread arms a countdown and
// the operator new call that brings it to zero throws std::bad_alloc. Not
// under AddressSanitizer, which owns the allocation functions.
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define MCP_GAP_NO_ALLOCATION_INJECTION 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(MCP_GAP_NO_ALLOCATION_INJECTION)
#  define MCP_GAP_NO_ALLOCATION_INJECTION 1
#endif
#if defined(_WIN32) && defined(MCP_SDK_SHARED) && !defined(MCP_GAP_NO_ALLOCATION_INJECTION)
#  define MCP_GAP_NO_ALLOCATION_INJECTION 1
#endif

#ifndef MCP_GAP_NO_ALLOCATION_INJECTION
#  include <cstdlib>
#  include <new>

namespace gap_allocation
{
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - per-thread injection switch
thread_local long failAfter = 0;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - consecutive failures once failAfter reaches zero
thread_local long failBurst = 1;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - per-thread allocation counter
thread_local long allocations = 0;
}  // namespace gap_allocation

auto operator new(std::size_t size) -> void *
{
  ++gap_allocation::allocations;
  long &failAfter = gap_allocation::failAfter;
  if (failAfter > 0)
  {
    --failAfter;
    if (failAfter == 0)
    {
      long &burst = gap_allocation::failBurst;
      if (burst > 1)
      {
        --burst;
        failAfter = 1;
      }
      throw std::bad_alloc();
    }
  }
  void *memory = std::malloc(size == 0 ? 1 : size);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
  if (memory == nullptr)
  {
    throw std::bad_alloc();
  }
  return memory;
}

auto operator new[](std::size_t size) -> void *
{
  return ::operator new(size);
}

auto operator delete(void *memory) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete[](void *memory) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete(void *memory, std::size_t /*size*/) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete[](void *memory, std::size_t /*size*/) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}
#endif

namespace
{

using namespace std::chrono_literals;

/// Bound for something that must happen.
constexpr std::chrono::milliseconds kMustHappen = 5000ms;
/// Timeout the handlers under test put on their request to the peer. On
/// today's code the request can only end this way, which lets the case fail
/// with a readable message instead of hanging. A fixed transport delivers the
/// reply in milliseconds.
constexpr std::chrono::milliseconds kPeerReplyBound = 3000ms;
/// Bound for stop() to make a blocked run() return.
constexpr std::chrono::milliseconds kStopBound = 2000ms;

constexpr std::string_view kSampledText = "sampled";
constexpr std::string_view kNoReplyText = "no reply";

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

// ---------------------------------------------------------------------------
// Scripted stdio peer
// ---------------------------------------------------------------------------

/// Input the code under test reads line by line; blocks until the test pushes
/// a line or closes it.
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

/// Output the code under test writes to; the test waits for messages in it.
class LineSink final : public std::streambuf
{
public:
  using Predicate = std::function<bool(const mcp::jsonrpc::Message &)>;

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit, const Predicate &predicate) -> std::optional<mcp::jsonrpc::Message>
  {
    std::unique_lock lock(mutex_);
    std::optional<mcp::jsonrpc::Message> found;
    static_cast<void>(cv_.wait_for(lock,
                                   limit,
                                   [&]() -> bool
                                   {
                                     found = findLocked(predicate);
                                     return found.has_value();
                                   }));
    return found;
  }

protected:
  auto overflow(int_type character) -> int_type override
  {
    if (!traits_type::eq_int_type(character, traits_type::eof()))
    {
      {
        const std::scoped_lock lock(mutex_);
        text_ += traits_type::to_char_type(character);
      }
      cv_.notify_all();
    }
    return traits_type::not_eof(character);
  }

  auto xsputn(const char_type *data, std::streamsize count) -> std::streamsize override
  {
    {
      const std::scoped_lock lock(mutex_);
      text_.append(data, static_cast<std::size_t>(count));
    }
    cv_.notify_all();
    return count;
  }

private:
  [[nodiscard]] auto findLocked(const Predicate &predicate) const -> std::optional<mcp::jsonrpc::Message>
  {
    std::size_t start = 0;
    while (true)
    {
      const std::size_t end = text_.find('\n', start);
      if (end == std::string::npos)
      {
        return std::nullopt;
      }
      const std::string line = text_.substr(start, end - start);
      start = end + 1;
      if (line.empty())
      {
        continue;
      }
      try
      {
        mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(line);
        if (predicate(message))
        {
          return message;
        }
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a line that is not a message matches nothing
      {
      }
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::string text_;
};

/// Closes the input and joins the thread that reads it, also when a REQUIRE throws.
class JoinOnExit final
{
public:
  JoinOnExit(LineSource &source, std::thread &thread)
    : source_(&source)
    , thread_(&thread)
  {
  }

  ~JoinOnExit()
  {
    source_->close();
    if (thread_->joinable())
    {
      thread_->join();
    }
  }

  JoinOnExit(const JoinOnExit &) = delete;
  auto operator=(const JoinOnExit &) -> JoinOnExit & = delete;
  JoinOnExit(JoinOnExit &&) = delete;
  auto operator=(JoinOnExit &&) -> JoinOnExit & = delete;

private:
  LineSource *source_;
  std::thread *thread_;
};

auto isResponseTo(mcp::jsonrpc::RequestId id) -> LineSink::Predicate
{
  return [id = std::move(id)](const mcp::jsonrpc::Message &message) -> bool
  {
    if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message))
    {
      return std::get<mcp::jsonrpc::SuccessResponse>(message).id == id;
    }
    if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message))
    {
      const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(message);
      return error.id.has_value() && *error.id == id;
    }
    return false;
  };
}

auto isRequestFor(std::string method) -> LineSink::Predicate
{
  return [method = std::move(method)](const mcp::jsonrpc::Message &message) -> bool
  { return std::holds_alternative<mcp::jsonrpc::Request>(message) && std::get<mcp::jsonrpc::Request>(message).method == method; };
}

/// `content[0].text` of a tool or sampling result, or "" when there is none.
auto firstText(const mcp::jsonrpc::JsonValue &result) -> std::string
{
  if (!result.is_object() || !result.contains("content"))
  {
    return {};
  }
  const mcp::jsonrpc::JsonValue &content = result.at("content");
  const mcp::jsonrpc::JsonValue *item = &content;
  if (content.is_array())
  {
    if (content.empty())
    {
      return {};
    }
    item = &content.at(0);
  }
  if (!item->is_object() || !item->contains("text") || !item->at("text").is_string())
  {
    return {};
  }
  return item->at("text").as<std::string>();
}

auto exceptionText(const std::exception_ptr &error) -> std::string
{
  if (!error)
  {
    return "none";
  }
  try
  {
    std::rethrow_exception(error);
  }
  catch (const std::exception &caught)
  {
    return caught.what();
  }
  catch (...)
  {
    return "non-standard exception";
  }
}

auto describe(const mcp::jsonrpc::Message &message) -> std::string
{
  return mcp::jsonrpc::serializeMessage(message);
}

auto makeTextContent(std::string_view text) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
  content["type"] = "text";
  content["text"] = std::string(text);
  return content;
}

/// A reply to sampling/createMessage whose text is kSampledText.
auto makeSamplingReplyLine(const mcp::jsonrpc::RequestId &id) -> std::string
{
  mcp::jsonrpc::SuccessResponse reply;
  reply.id = id;
  reply.result = mcp::jsonrpc::JsonValue::object();
  reply.result["role"] = "assistant";
  reply.result["content"] = makeTextContent(kSampledText);
  reply.result["model"] = "gap-model";
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(reply)});
}

auto makeSamplingParams() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue message = mcp::jsonrpc::JsonValue::object();
  message["role"] = "user";
  message["content"] = makeTextContent("question");

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["messages"] = mcp::jsonrpc::JsonValue::array();
  params["messages"].push_back(std::move(message));
  params["maxTokens"] = 16;
  return params;
}

auto makeLegacyInitializeLine() -> std::string
{
  return R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" + std::string(mcp::sdk::kProtocolVersion20251125)
    + R"(","capabilities":{"sampling":{}},"clientInfo":{"name":"gap-client","version":"1.0.0"}}})";
}

/// Tool body shared by the stdio cases: asks the client for a sample and waits
/// for the reply, the pattern of examples/bidirectional_sampling_elicitation.
auto askClientForSample(const std::weak_ptr<mcp::server::Server> &weakServer, const mcp::jsonrpc::RequestContext &context) -> mcp::server::CallToolResult
{
  mcp::server::CallToolResult result;
  const std::shared_ptr<mcp::server::Server> server = weakServer.lock();
  if (!server)
  {
    result.isError = true;
    result.content.push_back(makeTextContent("server gone"));
    return result;
  }

  mcp::jsonrpc::Request request;
  request.id = std::string("sampling-1");
  request.method = "sampling/createMessage";
  request.params = makeSamplingParams();
  mcp::jsonrpc::OutboundRequestOptions options;
  options.timeout = kPeerReplyBound;

  const mcp::jsonrpc::Response reply = server->sendRequest(context, std::move(request), std::move(options)).get();
  const std::string text = std::holds_alternative<mcp::jsonrpc::SuccessResponse>(reply) ? firstText(std::get<mcp::jsonrpc::SuccessResponse>(reply).result) : std::string();
  if (text.empty())
  {
    result.isError = true;
    result.content.push_back(makeTextContent(kNoReplyText));
    return result;
  }
  result.content.push_back(makeTextContent(text));
  return result;
}

/// Server with one tool, "ask", that waits for a sampling reply from the client.
/// With `taskTool` the server advertises legacy task-augmented tools/call and
/// the tool accepts a task.
auto makeSamplingServerFactory(bool taskTool) -> mcp::server::ServerFactory
{
  return [taskTool]() -> std::shared_ptr<mcp::server::Server>
  {
    const mcp::lifecycle::session::ToolsCapability toolsCapability;
    std::optional<mcp::lifecycle::session::TasksCapability> tasksCapability;
    if (taskTool)
    {
      mcp::lifecycle::session::TasksCapability tasks;
      tasks.toolsCall = true;
      tasksCapability = tasks;
    }

    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));

    mcp::server::ToolDefinition definition;
    definition.name = "ask";
    definition.description = "asks the client for a sample";
    definition.inputSchema = mcp::jsonrpc::JsonValue::object();
    definition.inputSchema["type"] = "object";
    definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
    if (taskTool)
    {
      definition.execution = mcp::jsonrpc::JsonValue::object();
      (*definition.execution)["taskSupport"] = "optional";
    }

    const std::weak_ptr<mcp::server::Server> weakServer = server;
    server->registerTool(std::move(definition),
                         [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                         { return askClientForSample(weakServer, context.requestContext); });
    return server;
  };
}

auto makeMinimalServer() -> std::shared_ptr<mcp::server::Server>
{
  const mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
  return mcp::server::Server::create(std::move(configuration));
}

/// Plays the client side of the legacy handshake against a stdio server.
auto completeLegacyHandshake(LineSource &source, LineSink &sink) -> void
{
  source.push(makeLegacyInitializeLine());
  const std::optional<mcp::jsonrpc::Message> initialized = sink.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::int64_t {1}}));
  REQUIRE(initialized.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*initialized));
  source.push(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
}

// ---------------------------------------------------------------------------
// Process stdin on a pipe (G-28)
// ---------------------------------------------------------------------------

#ifndef _WIN32
/// Puts the read end of a pipe on descriptor 0 and /dev/null on descriptor 1
/// for the life of the object, so StdioServerRunner::run() reads a peer that
/// keeps its end open. Restores both descriptors on destruction.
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

  /// Writes one framed line to the peer's end: the runner reads it as input.
  [[nodiscard]] auto writeLine(std::string_view line) const -> bool
  {
    std::string framed(line);
    framed.push_back('\n');
    return ::write(writeFd_, framed.data(), framed.size()) == static_cast<ssize_t>(framed.size());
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

  /// Ends the peer's side: the reader sees end of file.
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

// ---------------------------------------------------------------------------
// Client on a recording transport (G-15, G-23)
// ---------------------------------------------------------------------------

class RecordingTransport final : public mcp::transport::Transport
{
public:
  auto attach(std::weak_ptr<mcp::lifecycle::Session> session) -> void override { static_cast<void>(session); }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    running_ = true;
  }

  auto stop() -> void override
  {
    const std::scoped_lock lock(mutex_);
    running_ = false;
  }

  auto isRunning() const noexcept -> bool override
  {
    const std::scoped_lock lock(mutex_);
    return running_;
  }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    const std::scoped_lock lock(mutex_);
    sent_.push_back(std::move(message));
  }

  [[nodiscard]] auto requestsFor(std::string_view method) const -> std::vector<mcp::jsonrpc::Request>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<mcp::jsonrpc::Request> requests;
    for (const mcp::jsonrpc::Message &message : sent_)
    {
      if (std::holds_alternative<mcp::jsonrpc::Request>(message) && std::get<mcp::jsonrpc::Request>(message).method == method)
      {
        requests.push_back(std::get<mcp::jsonrpc::Request>(message));
      }
    }
    return requests;
  }

private:
  mutable std::mutex mutex_;
  bool running_ = false;
  std::vector<mcp::jsonrpc::Message> sent_;
};

auto makeInitializeSuccess(const mcp::jsonrpc::RequestId &id) -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = mcp::jsonrpc::JsonValue::object();
  response.result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  response.result["capabilities"] = mcp::jsonrpc::JsonValue::object();
  response.result["serverInfo"] = mcp::jsonrpc::JsonValue::object();
  response.result["serverInfo"]["name"] = "gap-server";
  response.result["serverInfo"]["version"] = "1.0.0";
  return mcp::jsonrpc::Response {std::move(response)};
}

auto makeInitializeRequest() -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "initialize";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  (*request.params)["capabilities"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"]["name"] = "gap-client";
  (*request.params)["clientInfo"]["version"] = "1.0.0";
  return request;
}

/// Client transport with one reader thread that hands every inbound message to
/// Client::handleMessage, as the SDK's stdio client transport does. The test
/// plays the server: it delivers inbound messages and waits for sent ones.
class SingleReaderTransport final : public mcp::transport::Transport
{
public:
  ~SingleReaderTransport() override { stop(); }

  SingleReaderTransport() = default;
  SingleReaderTransport(const SingleReaderTransport &) = delete;
  auto operator=(const SingleReaderTransport &) -> SingleReaderTransport & = delete;
  SingleReaderTransport(SingleReaderTransport &&) = delete;
  auto operator=(SingleReaderTransport &&) -> SingleReaderTransport & = delete;

  auto bindClient(const std::shared_ptr<mcp::client::Client> &client) -> void
  {
    const std::scoped_lock lock(mutex_);
    client_ = client;
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> session) -> void override { static_cast<void>(session); }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    if (running_)
    {
      return;
    }
    running_ = true;
    reader_ = std::thread([this]() -> void { readLoop(); });
  }

  auto stop() -> void override
  {
    std::thread reader;
    {
      const std::scoped_lock lock(mutex_);
      running_ = false;
      reader = std::move(reader_);
    }
    inboxCv_.notify_all();
    if (reader.joinable() && reader.get_id() != std::this_thread::get_id())
    {
      reader.join();
    }
    else if (reader.joinable())
    {
      reader.detach();
    }
  }

  auto isRunning() const noexcept -> bool override
  {
    const std::scoped_lock lock(mutex_);
    return running_;
  }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    {
      const std::scoped_lock lock(mutex_);
      sent_.push_back(std::move(message));
    }
    sentCv_.notify_all();
  }

  /// Queues a message from the server for the reader thread.
  auto deliver(mcp::jsonrpc::Message message) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      inbox_.push_back(std::move(message));
    }
    inboxCv_.notify_all();
  }

  [[nodiscard]] auto waitForSent(std::chrono::milliseconds limit, const LineSink::Predicate &predicate) -> std::optional<mcp::jsonrpc::Message>
  {
    std::unique_lock lock(mutex_);
    std::optional<mcp::jsonrpc::Message> found;
    static_cast<void>(sentCv_.wait_for(lock,
                                       limit,
                                       [&]() -> bool
                                       {
                                         for (const mcp::jsonrpc::Message &message : sent_)
                                         {
                                           if (predicate(message))
                                           {
                                             found = message;
                                             return true;
                                           }
                                         }
                                         return false;
                                       }));
    return found;
  }

private:
  auto readLoop() -> void
  {
    while (true)
    {
      mcp::jsonrpc::Message message;
      std::shared_ptr<mcp::client::Client> client;
      {
        std::unique_lock lock(mutex_);
        inboxCv_.wait(lock, [this]() -> bool { return !inbox_.empty() || !running_; });
        if (!running_)
        {
          return;
        }
        message = std::move(inbox_.front());
        inbox_.pop_front();
        client = client_.lock();
      }
      if (!client)
      {
        continue;
      }
      try
      {
        client->handleMessage(mcp::jsonrpc::RequestContext {}, message);
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a refused message is not what the case checks
      {
      }
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable inboxCv_;
  std::condition_variable sentCv_;
  bool running_ = false;
  std::weak_ptr<mcp::client::Client> client_;
  std::deque<mcp::jsonrpc::Message> inbox_;
  std::vector<mcp::jsonrpc::Message> sent_;
  std::thread reader_;
};

}  // namespace

// ===========================================================================
// G-04: a handler that awaits a reply from the peer on a single-reader transport
// ===========================================================================

TEST_CASE("stdio server: a tool that waits for the client's sampling reply gets it and its result reaches the client", "[concurrency][gap][GAP-P-401]")
{
  LineSource source;
  LineSink sink;
  std::istream input(&source);
  std::ostream output(&sink);
  std::ostringstream errors;

  mcp::server::StdioServerRunner runner(makeSamplingServerFactory(false));
  std::thread reader([&runner, &input, &output, &errors]() -> void { runner.run(input, output, errors); });
  const JoinOnExit joinOnExit(source, reader);

  completeLegacyHandshake(source, sink);
  source.push(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ask","arguments":{}}})");

  const std::optional<mcp::jsonrpc::Message> samplingRequest = sink.waitFor(kMustHappen, isRequestFor("sampling/createMessage"));
  REQUIRE(samplingRequest.has_value());
  source.push(makeSamplingReplyLine(std::get<mcp::jsonrpc::Request>(*samplingRequest).id));

  // The tool result reaches the client and carries the sampled text: the reply
  // was read while the tool was still waiting for it.
  const std::optional<mcp::jsonrpc::Message> toolResult = sink.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::int64_t {2}}));
  REQUIRE(toolResult.has_value());
  INFO("tools/call response: " << describe(*toolResult));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*toolResult));
  REQUIRE(firstText(std::get<mcp::jsonrpc::SuccessResponse>(*toolResult).result) == kSampledText);
}

TEST_CASE("stdio server: tasks/result for a task whose worker waits for a client reply returns the task result", "[concurrency][gap][GAP-P-402]")
{
  LineSource source;
  LineSink sink;
  std::istream input(&source);
  std::ostream output(&sink);
  std::ostringstream errors;

  mcp::server::StdioServerRunner runner(makeSamplingServerFactory(true));
  std::thread reader([&runner, &input, &output, &errors]() -> void { runner.run(input, output, errors); });
  const JoinOnExit joinOnExit(source, reader);

  completeLegacyHandshake(source, sink);
  source.push(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ask","arguments":{},"task":{"ttl":60000}}})");

  const std::optional<mcp::jsonrpc::Message> created = sink.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::int64_t {2}}));
  REQUIRE(created.has_value());
  INFO("tools/call response: " << describe(*created));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*created));
  const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(*created).result.at("task").at("taskId").as<std::string>();

  // The worker is now waiting for the sampling reply.
  const std::optional<mcp::jsonrpc::Message> samplingRequest = sink.waitFor(kMustHappen, isRequestFor("sampling/createMessage"));
  REQUIRE(samplingRequest.has_value());

  // The client asks for the result first, then answers the worker.
  source.push(R"({"jsonrpc":"2.0","id":3,"method":"tasks/result","params":{"taskId":")" + taskId + R"("}})");
  source.push(makeSamplingReplyLine(std::get<mcp::jsonrpc::Request>(*samplingRequest).id));

  const std::optional<mcp::jsonrpc::Message> taskResult = sink.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::int64_t {3}}));
  REQUIRE(taskResult.has_value());
  INFO("tasks/result response: " << describe(*taskResult));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*taskResult));
  REQUIRE(firstText(std::get<mcp::jsonrpc::SuccessResponse>(*taskResult).result) == kSampledText);
}

TEST_CASE("stdio client: a request handler that waits for the server's reply gets it and its response reaches the server", "[concurrency][gap][GAP-P-403]")
{
  LineSource serverStdout;
  LineSink serverStdin;
  std::istream input(&serverStdout);
  std::ostream output(&serverStdin);

  mcp::jsonrpc::Router router;
  router.registerRequestHandler("sampling/createMessage",
                                [&router](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                {
                                  // The client needs something from the server before it can answer.
                                  mcp::jsonrpc::Request lookup;
                                  lookup.id = std::string("client-1");
                                  lookup.method = "tools/call";
                                  lookup.params = mcp::jsonrpc::JsonValue::object();
                                  (*lookup.params)["name"] = "lookup";
                                  (*lookup.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
                                  mcp::jsonrpc::OutboundRequestOptions options;
                                  options.timeout = kPeerReplyBound;
                                  const mcp::jsonrpc::Response reply = router.sendRequest(context, std::move(lookup), std::move(options)).get();

                                  const std::string text = std::holds_alternative<mcp::jsonrpc::SuccessResponse>(reply)
                                    ? firstText(std::get<mcp::jsonrpc::SuccessResponse>(reply).result)
                                    : std::string(kNoReplyText);
                                  mcp::jsonrpc::SuccessResponse response;
                                  response.id = request.id;
                                  response.result = mcp::jsonrpc::JsonValue::object();
                                  response.result["role"] = "assistant";
                                  response.result["content"] = makeTextContent(text.empty() ? kNoReplyText : text);
                                  response.result["model"] = "gap-model";
                                  std::promise<mcp::jsonrpc::Response> promise;
                                  promise.set_value(mcp::jsonrpc::Response {std::move(response)});
                                  return promise.get_future();
                                });

  std::thread reader(
    [&router, &input, &output]() -> void
    {
      mcp::transport::StdioAttachOptions options;
      options.allowStderrLogs = false;
      mcp::transport::StdioTransport::attach(router, input, output, options);
    });
  const JoinOnExit joinOnExit(serverStdout, reader);

  serverStdout.push(
    R"({"jsonrpc":"2.0","id":"s-1","method":"sampling/createMessage","params":{"messages":[{"role":"user","content":{"type":"text","text":"question"}}],"maxTokens":16}})");

  const std::optional<mcp::jsonrpc::Message> lookup = serverStdin.waitFor(kMustHappen, isRequestFor("tools/call"));
  REQUIRE(lookup.has_value());
  serverStdout.push(R"({"jsonrpc":"2.0","id":"client-1","result":{"content":[{"type":"text","text":"from-server"}]}})");

  // The sampling response reaches the server and carries what the server
  // answered: the reply was read while the handler was still waiting for it.
  const std::optional<mcp::jsonrpc::Message> samplingResponse = serverStdin.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::string("s-1")}));
  REQUIRE(samplingResponse.has_value());
  INFO("sampling/createMessage response: " << describe(*samplingResponse));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*samplingResponse));
  REQUIRE(firstText(std::get<mcp::jsonrpc::SuccessResponse>(*samplingResponse).result) == "from-server");
}

TEST_CASE("client: a request handler that waits for the server's reply over a single-reader transport gets it", "[concurrency][gap][GAP-P-411]")
{
  const auto transport = std::make_shared<SingleReaderTransport>();
  const auto client = mcp::client::Client::create();
  transport->bindClient(client);
  client->attachTransport(transport);

  struct StopOnExit
  {
    explicit StopOnExit(std::shared_ptr<mcp::client::Client> clientIn)
      : client(std::move(clientIn))
    {
    }
    StopOnExit(const StopOnExit &) = delete;
    auto operator=(const StopOnExit &) -> StopOnExit & = delete;
    StopOnExit(StopOnExit &&) = delete;
    auto operator=(StopOnExit &&) -> StopOnExit & = delete;
    ~StopOnExit() { client->stop(); }

    std::shared_ptr<mcp::client::Client> client;
  };
  const StopOnExit stopOnExit(client);

  const std::weak_ptr<mcp::client::Client> weakClient = client;
  client->registerRequestHandler("sampling/createMessage",
                                 [weakClient](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   // The client checks something with the server before it answers.
                                   std::string text(kNoReplyText);
                                   if (const std::shared_ptr<mcp::client::Client> self = weakClient.lock())
                                   {
                                     mcp::lifecycle::session::RequestOptions options;
                                     options.timeout = kPeerReplyBound;
                                     const mcp::jsonrpc::Response reply = self->sendRequest("ping", mcp::jsonrpc::JsonValue::object(), options).get();
                                     if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(reply))
                                     {
                                       text = "server answered";
                                     }
                                   }
                                   mcp::jsonrpc::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = mcp::jsonrpc::JsonValue::object();
                                   response.result["role"] = "assistant";
                                   response.result["content"] = makeTextContent(text);
                                   response.result["model"] = "gap-model";
                                   std::promise<mcp::jsonrpc::Response> promise;
                                   promise.set_value(mcp::jsonrpc::Response {std::move(response)});
                                   return promise.get_future();
                                 });
  client->start();

  std::future<mcp::jsonrpc::Response> initialized = client->initialize();
  const std::optional<mcp::jsonrpc::Message> initializeRequest = transport->waitForSent(kMustHappen, isRequestFor("initialize"));
  REQUIRE(initializeRequest.has_value());
  transport->deliver(std::visit([](const auto &typed) -> mcp::jsonrpc::Message { return mcp::jsonrpc::Message {typed}; },
                                makeInitializeSuccess(std::get<mcp::jsonrpc::Request>(*initializeRequest).id)));
  REQUIRE(initialized.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));

  mcp::jsonrpc::Request sampling;
  sampling.id = std::string("s-1");
  sampling.method = "sampling/createMessage";
  sampling.params = makeSamplingParams();
  transport->deliver(mcp::jsonrpc::Message {std::move(sampling)});

  const std::optional<mcp::jsonrpc::Message> ping = transport->waitForSent(kMustHappen, isRequestFor("ping"));
  REQUIRE(ping.has_value());
  mcp::jsonrpc::SuccessResponse pong;
  pong.id = std::get<mcp::jsonrpc::Request>(*ping).id;
  pong.result = mcp::jsonrpc::JsonValue::object();
  transport->deliver(mcp::jsonrpc::Message {std::move(pong)});

  // The sampling response carries the server's answer: the reader delivered
  // the ping reply while the handler was still waiting for it.
  const std::optional<mcp::jsonrpc::Message> samplingResponse = transport->waitForSent(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::string("s-1")}));
  REQUIRE(samplingResponse.has_value());
  INFO("sampling/createMessage response: " << describe(*samplingResponse));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*samplingResponse));
  REQUIRE(firstText(std::get<mcp::jsonrpc::SuccessResponse>(*samplingResponse).result) == "server answered");
}

// ===========================================================================
// D5: handlers run concurrently by default on stdio, serial by option
// ===========================================================================

TEST_CASE("stdio server: request handlers run concurrently by default and one at a time with HandlerConcurrency::kSerial", "[concurrency][gap][GAP-P-414]")
{
  // "cm/block" enters, asks the peer for a reply and waits for it; "cm/probe"
  // enters and records whether the blocking handler has already finished. The
  // modes differ in whether the probe can run while the block still waits:
  // concurrently the probe runs beside the block - its reply is pushed only
  // after the probe entered, so the block cannot have finished; serially the
  // probe waits in the ordered callback queue until the block finished, so it
  // records the finished state.
  struct Witness
  {
    std::atomic<bool> blockFinished {false};
    std::atomic<bool> probeSawFinished {false};
    std::promise<void> blockEntered;
    std::promise<void> probeEntered;
    std::once_flag blockEnteredOnce;
    std::once_flag probeEnteredOnce;
  };

  const auto runMode = [](bool serial) -> void
  {
    const auto witness = std::make_shared<Witness>();

    const auto factory = [witness, serial]() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::server::ServerConfiguration configuration;
      if (serial)
      {
        configuration.sessionOptions.handlerConcurrency = mcp::jsonrpc::HandlerConcurrency::kSerial;
      }
      auto server = mcp::server::Server::create(std::move(configuration));
      const std::weak_ptr<mcp::server::Server> weakServer = server;

      server->registerRequestHandler("cm/block",
                                     [witness, weakServer](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                     {
                                       std::call_once(witness->blockEnteredOnce, [witness]() -> void { witness->blockEntered.set_value(); });

                                       mcp::jsonrpc::SuccessResponse response;
                                       response.id = request.id;
                                       response.result = mcp::jsonrpc::JsonValue::object();
                                       response.result["reply"] = false;

                                       if (const std::shared_ptr<mcp::server::Server> owner = weakServer.lock())
                                       {
                                         mcp::jsonrpc::Request ping;
                                         ping.id = std::string("cm-ping");
                                         ping.method = "cm/ping";
                                         ping.params = mcp::jsonrpc::JsonValue::object();
                                         mcp::jsonrpc::OutboundRequestOptions options;
                                         options.timeout = kPeerReplyBound;
                                         const mcp::jsonrpc::Response reply = owner->sendRequest(context, std::move(ping), std::move(options)).get();
                                         response.result["reply"] = std::holds_alternative<mcp::jsonrpc::SuccessResponse>(reply);
                                       }
                                       witness->blockFinished.store(true);

                                       std::promise<mcp::jsonrpc::Response> answer;
                                       answer.set_value(mcp::jsonrpc::Response {std::move(response)});
                                       return answer.get_future();
                                     });

      server->registerRequestHandler("cm/probe",
                                     [witness](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                     {
                                       witness->probeSawFinished.store(witness->blockFinished.load());
                                       std::call_once(witness->probeEnteredOnce, [witness]() -> void { witness->probeEntered.set_value(); });

                                       mcp::jsonrpc::SuccessResponse response;
                                       response.id = request.id;
                                       response.result = mcp::jsonrpc::JsonValue::object();
                                       std::promise<mcp::jsonrpc::Response> answer;
                                       answer.set_value(mcp::jsonrpc::Response {std::move(response)});
                                       return answer.get_future();
                                     });
      return server;
    };

    LineSource source;
    LineSink sink;
    std::istream input(&source);
    std::ostream output(&sink);
    std::ostringstream errors;

    mcp::server::StdioServerRunner runner(factory);
    std::thread reader([&runner, &input, &output, &errors]() -> void { runner.run(input, output, errors); });
    const JoinOnExit joinOnExit(source, reader);

    completeLegacyHandshake(source, sink);

    source.push(R"({"jsonrpc":"2.0","id":10,"method":"cm/block","params":{}})");
    REQUIRE(witness->blockEntered.get_future().wait_for(kMustHappen) == std::future_status::ready);
    REQUIRE(sink.waitFor(kMustHappen, isRequestFor("cm/ping")).has_value());

    source.push(R"({"jsonrpc":"2.0","id":11,"method":"cm/probe","params":{}})");
    if (!serial)
    {
      // Concurrent: the probe runs beside the still-waiting block.
      REQUIRE(witness->probeEntered.get_future().wait_for(kMustHappen) == std::future_status::ready);
      CHECK_FALSE(witness->probeSawFinished.load());
    }

    // Release the block: the peer answers the request it asked for.
    mcp::jsonrpc::SuccessResponse pingReply;
    pingReply.id = mcp::jsonrpc::RequestId {std::string("cm-ping")};
    pingReply.result = mcp::jsonrpc::JsonValue::object();
    source.push(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(pingReply)}));

    if (serial)
    {
      // Serial: the probe waited in the ordered queue until the block finished.
      REQUIRE(witness->probeEntered.get_future().wait_for(kMustHappen) == std::future_status::ready);
      CHECK(witness->probeSawFinished.load());
    }

    REQUIRE(sink.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::int64_t {10}})).has_value());
    REQUIRE(sink.waitFor(kMustHappen, isResponseTo(mcp::jsonrpc::RequestId {std::int64_t {11}})).has_value());
  };

  runMode(false);
  runMode(true);
}

// ===========================================================================
// G-28: StdioServerRunner::stop() and CombinedServerRunner::stop()
// ===========================================================================

TEST_CASE("stdio server: stop() makes a run() that waits for input on stdin return", "[concurrency][gap][GAP-P-404]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors; Windows follows DEV-1");
#else
  bool consumed = false;
  bool returnedAfterStop = false;
  std::exception_ptr runError;
  {
    StdinPipe pipe;
    mcp::server::StdioServerRunner runner(makeMinimalServer);
    std::promise<void> returnedPromise;
    std::future<void> returned = returnedPromise.get_future();
    std::thread reader(
      [&runner, &returnedPromise, &runError]() -> void
      {
        try
        {
          runner.run();
        }
        catch (...)
        {
          runError = std::current_exception();
        }
        returnedPromise.set_value();
      });

    // The peer keeps its end open and sends nothing after the first bytes of a
    // frame; once they are consumed the runner is inside its read.
    consumed = pipe.writePartialFrame() && pipe.waitUntilConsumed(kMustHappen);
    runner.stop();
    returnedAfterStop = returned.wait_for(kStopBound) == std::future_status::ready;

    // The stop wake ended the read; closing the peer's end is cleanup for the join.
    pipe.closeWriter();
    reader.join();
  }

  REQUIRE(consumed);
  REQUIRE_FALSE(runError);
  REQUIRE(returnedAfterStop);
#endif
}

TEST_CASE("combined server: stop() stops HTTP and makes the stdio run waiting for input return", "[concurrency][gap][GAP-P-405]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors; Windows follows DEV-1");
#else
  bool httpStarted = false;
  bool consumed = false;
  bool httpStoppedAfterStop = false;
  bool returnedAfterStop = false;
  std::exception_ptr startError;
  {
    StdinPipe pipe;
    mcp::server::CombinedServerRunnerOptions options;
    options.enableStdio = true;
    options.enableHttp = true;
    options.httpOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.httpOptions.transportOptions.http.endpoint.port = 0;
    mcp::server::CombinedServerRunner runner(makeMinimalServer, options);

    std::promise<void> returnedPromise;
    std::future<void> returned = returnedPromise.get_future();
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

    httpStarted = waitUntil(kMustHappen, [&runner]() -> bool { return runner.isHttpRunning(); });
    consumed = pipe.writePartialFrame() && pipe.waitUntilConsumed(kMustHappen);
    runner.stop();
    returnedAfterStop = returned.wait_for(kStopBound) == std::future_status::ready;
    httpStoppedAfterStop = !runner.isHttpRunning();

    pipe.closeWriter();
    starter.join();
  }

  REQUIRE(httpStarted);
  REQUIRE(consumed);
  REQUIRE_FALSE(startError);
  REQUIRE(httpStoppedAfterStop);
  REQUIRE(returnedAfterStop);
#endif
}

TEST_CASE("stdio server: stop() returns while the peer keeps its end open and sends nothing", "[concurrency][gap][GAP-P-412]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors; Windows follows DEV-1");
#else
  // The acceptance witness of the G-28 fix: the peer never sends a byte and never
  // closes its end, yet stop() ends the run. The variant with the reader provably
  // inside its read (a consumed partial frame) is GAP-P-404 above.
  bool runStarted = false;
  bool returnedAfterStop = false;
  std::exception_ptr runError;
  {
    StdinPipe pipe;  // The peer keeps its end open and sends nothing at all.
    std::promise<void> started;
    mcp::server::StdioServerRunner runner(
      [&started]() -> std::shared_ptr<mcp::server::Server>
      {
        started.set_value();
        return makeMinimalServer();
      });
    std::promise<void> returnedPromise;
    std::future<void> returned = returnedPromise.get_future();
    std::thread reader(
      [&runner, &returnedPromise, &runError]() -> void
      {
        try
        {
          runner.run();
        }
        catch (...)
        {
          runError = std::current_exception();
        }
        returnedPromise.set_value();
      });

    runStarted = started.get_future().wait_for(kMustHappen) == std::future_status::ready;
    runner.stop();
    returnedAfterStop = returned.wait_for(kStopBound) == std::future_status::ready;

    pipe.closeWriter();
    reader.join();
  }

  REQUIRE(runStarted);
  REQUIRE_FALSE(runError);
  REQUIRE(returnedAfterStop);
#endif
}

TEST_CASE("stdio server: dropping the last runner handle from a handler on the read thread ends run cleanly", "[concurrency][gap][GAP-P-413]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors; Windows follows DEV-1");
#else
  // G-77 self-drop shape: the handler runs on the read thread and holds the
  // last runner handle. Dropping it there must not join the running read
  // (that would deadlock the read thread), must not touch freed state
  // (AddressSanitizer pins the lifetimes), and run() must end cleanly.
  //
  // The drop travels as a NOTIFICATION: notification handlers run inline on
  // the read thread (which keeps the self-drop shape), and notifications are
  // not gated by the session lifecycle - so the case does not depend on the
  // initialize/initialized ordering, which the runner's concurrent dispatch
  // (D5) no longer serializes. A request trigger would race the async
  // initialize handler for the session state and could be lifecycle-refused.
  std::shared_ptr<mcp::server::StdioServerRunner> handle;
  std::promise<void> factoryDone;
  std::promise<void> dropped;
  /// The holder the handler's capture shares: the handler drops the last handle through it.
  struct RunnerHolder
  {
    std::shared_ptr<mcp::server::StdioServerRunner> runner;
  };
  auto factory = [&handle, &factoryDone, &dropped]() -> std::shared_ptr<mcp::server::Server>
  {
    std::shared_ptr<mcp::server::Server> server = makeMinimalServer();
    const auto holder = std::make_shared<RunnerHolder>();
    holder->runner = handle;  // the copy the handler holds
    server->registerNotificationHandler("drop/self",
                                        [holder, &dropped](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                        {
                                          // The last handle, dropped on the read thread itself.
                                          holder->runner.reset();
                                          dropped.set_value();
                                        });
    factoryDone.set_value();
    return server;
  };

  bool factoryCompleted = false;
  bool dropWritten = false;
  bool dropHappened = false;
  bool runReturned = false;
  std::exception_ptr runError;
  std::weak_ptr<mcp::server::StdioServerRunner> handleWatch;
  {
    StdinPipe pipe;
    handle = std::make_shared<mcp::server::StdioServerRunner>(factory);
    handleWatch = handle;

    std::promise<void> returnedPromise;
    std::future<void> returned = returnedPromise.get_future();
    std::thread reader(
      [&handle, &returnedPromise, &runError]() -> void
      {
        try
        {
          handle->run();
        }
        catch (...)
        {
          runError = std::current_exception();
        }
        returnedPromise.set_value();
      });

    // The factory copied the handle on the read thread; the test's own reference is
    // released, so the handler's copy becomes the last handle.
    factoryCompleted = factoryDone.get_future().wait_for(kMustHappen) == std::future_status::ready;
    handle.reset();

    // The handshake, then the notification that drops the last handle on the
    // read thread. The notification runs inline whatever the session state
    // is, so the handshake ordering does not decide this case.
    dropWritten = pipe.writeLine(makeLegacyInitializeLine()) && pipe.writeLine(R"({"jsonrpc":"2.0","method":"notifications/initialized"})")
      && pipe.writeLine(R"({"jsonrpc":"2.0","method":"drop/self"})");
    dropHappened = dropped.get_future().wait_for(kMustHappen) == std::future_status::ready;
    runReturned = returned.wait_for(kStopBound) == std::future_status::ready;

    pipe.closeWriter();
    reader.join();
  }

  REQUIRE(factoryCompleted);
  REQUIRE(dropWritten);
  REQUIRE(dropHappened);
  REQUIRE_FALSE(runError);
  REQUIRE(runReturned);
  REQUIRE(handleWatch.expired());
#endif
}

TEST_CASE("stdio server: move assignment over a runner whose run() waits for input on stdin stops that runner first", "[concurrency][gap][GAP-P-415]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors: on Windows a read of stdin cannot be interrupted, so the replaced run() would not end before the next line (DEV-1)");
#else
  // The assigned-to runner reads stdin on another thread and holds the server it started.
  // Assigning another runner over it must shut it down as its destructor would: when the
  // assignment returns, that server is stopped and the run ends; nothing of the replaced
  // runner keeps running out of every handle's reach.
  bool serverBuilt = false;
  bool serverStoppedByAssignment = false;
  bool returnedAfterAssignment = false;
  std::exception_ptr runError;
  {
    StdinPipe pipe;  // The peer keeps its end open and sends nothing.
    std::promise<std::shared_ptr<mcp::server::Server>> built;
    std::future<std::shared_ptr<mcp::server::Server>> builtServer = built.get_future();
    mcp::server::StdioServerRunner runner(
      [&built]() -> std::shared_ptr<mcp::server::Server>
      {
        std::shared_ptr<mcp::server::Server> server = makeMinimalServer();
        built.set_value(server);
        return server;
      });
    std::promise<void> returnedPromise;
    std::future<void> returned = returnedPromise.get_future();
    std::thread reader(
      [&runner, &returnedPromise, &runError]() -> void
      {
        try
        {
          runner.run();
        }
        catch (...)
        {
          runError = std::current_exception();
        }
        returnedPromise.set_value();
      });

    // The factory runs inside run(), after run() took its hold of the runner's state.
    serverBuilt = builtServer.wait_for(kMustHappen) == std::future_status::ready;
    if (serverBuilt)
    {
      const std::shared_ptr<mcp::server::Server> server = builtServer.get();
      runner = mcp::server::StdioServerRunner(makeMinimalServer);
      serverStoppedByAssignment = server->session()->state() == mcp::lifecycle::session::SessionState::kStopped;
      returnedAfterAssignment = returned.wait_for(kStopBound) == std::future_status::ready;
    }

    // Cleanup for the join when the assignment left the replaced run reading.
    pipe.closeWriter();
    reader.join();
  }

  REQUIRE(serverBuilt);
  REQUIRE_FALSE(runError);
  REQUIRE(serverStoppedByAssignment);
  REQUIRE(returnedAfterAssignment);
#endif
}

#ifndef _WIN32
namespace
{

/// The tool of the case that assigns over a runner from its own request handler.
constexpr std::string_view kAssignOverTool = "assign-over";

/// What that case shares with the runner's factory and the tool's handler.
struct AssignmentFromHandler
{
  mcp::server::StdioServerRunner *runner = nullptr;
  std::promise<std::shared_ptr<mcp::server::Server>> built;
  /// How long the assignment in the tool's handler took.
  std::promise<std::chrono::milliseconds> assigned;
};

}  // namespace
#endif

TEST_CASE("stdio server: move assignment over a runner from inside one of its request handlers returns within its bound instead of waiting for itself", "[concurrency][gap]")
{
#ifdef _WIN32
  SKIP("POSIX descriptors: on Windows a read of stdin cannot be interrupted, so the replaced run() would not end before the next line (DEV-1)");
#else
  // A request handler of the runner, on a handler thread, assigns another runner over the one
  // whose run() dispatched it. The assignment shuts the replaced runner down as its destructor
  // would: it stops it and waits for its run() at most one second. That run() waits for the
  // handler, so the assignment returns at that bound instead of waiting for itself, and the run
  // ends once the handler returned.
  const auto shared = std::make_shared<AssignmentFromHandler>();
  bool serverBuilt = false;
  bool operating = false;
  bool requestWritten = false;
  std::optional<std::chrono::milliseconds> assignmentTook;
  bool returnedAfterHandler = false;
  bool replacedServerStopped = false;
  std::exception_ptr runError;
  {
    StdinPipe pipe;  // The peer keeps its end open between its lines.
    mcp::server::StdioServerRunner runner(
      [shared]() -> std::shared_ptr<mcp::server::Server>
      {
        std::shared_ptr<mcp::server::Server> server = makeMinimalServer();
        mcp::server::ToolDefinition definition;
        definition.name = std::string(kAssignOverTool);
        definition.inputSchema = mcp::jsonrpc::JsonValue::object();
        definition.inputSchema["type"] = "object";
        definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
        server->registerTool(std::move(definition),
                             [shared](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                             {
                               const auto began = std::chrono::steady_clock::now();
                               *shared->runner = mcp::server::StdioServerRunner(makeMinimalServer);
                               shared->assigned.set_value(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began));
                               return mcp::server::CallToolResult::text("assigned");
                             });
        shared->built.set_value(server);
        return server;
      });
    shared->runner = &runner;
    std::promise<void> returnedPromise;
    std::future<void> returned = returnedPromise.get_future();
    std::thread reader(
      [&runner, &returnedPromise, &runError]() -> void
      {
        try
        {
          runner.run();
        }
        catch (...)
        {
          runError = std::current_exception();
        }
        returnedPromise.set_value();
      });

    std::future<std::shared_ptr<mcp::server::Server>> builtServer = shared->built.get_future();
    serverBuilt = builtServer.wait_for(kMustHappen) == std::future_status::ready;
    if (serverBuilt)
    {
      const std::shared_ptr<mcp::server::Server> server = builtServer.get();
      // The handshake as a client makes it: notifications/initialized once initialize is answered.
      // The runner hands the request to a handler thread and handles the notification on its read
      // thread, and the session drops a notifications/initialized that comes before it answered
      // initialize; the answer goes to /dev/null, the session's state shows it. The request is
      // written once the handshake is done, so the session does not refuse it.
      const auto sessionReached = [&server](mcp::lifecycle::session::SessionState state) -> bool
      { return waitUntil(kMustHappen, [&server, state]() -> bool { return server->session()->state() == state; }); };
      operating = pipe.writeLine(makeLegacyInitializeLine()) && sessionReached(mcp::lifecycle::session::SessionState::kInitialized)
        && pipe.writeLine(R"({"jsonrpc":"2.0","method":"notifications/initialized"})") && sessionReached(mcp::lifecycle::session::SessionState::kOperating);
      requestWritten = operating && pipe.writeLine(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":")" + std::string(kAssignOverTool) + R"(","arguments":{}}})");
      std::future<std::chrono::milliseconds> assigned = shared->assigned.get_future();
      if (requestWritten && assigned.wait_for(kMustHappen + kStopBound) == std::future_status::ready)
      {
        assignmentTook = assigned.get();
      }
      returnedAfterHandler = assignmentTook.has_value() && returned.wait_for(kStopBound) == std::future_status::ready;
      replacedServerStopped = server->session()->state() == mcp::lifecycle::session::SessionState::kStopped;
    }
    if (requestWritten && !assignmentTook.has_value())
    {
      cm_support::failAndAbandon("the assignment from inside the request handler did not return: it waits for the run that waits for the handler");
    }

    // Cleanup for the join when the assignment left the replaced run reading.
    pipe.closeWriter();
    reader.join();
  }

  REQUIRE(serverBuilt);
  REQUIRE(operating);
  REQUIRE(requestWritten);
  REQUIRE_FALSE(runError);
  REQUIRE(assignmentTook.has_value());
  CHECK(*assignmentTook < kStopBound);
  CHECK(returnedAfterHandler);
  CHECK(replacedServerStopped);
#endif
}

// ===========================================================================
// G-15: negotiated state read while initialize is handled
// ===========================================================================

TEST_CASE("client: negotiatedParameters() read while the initialize response is handled does not race", "[concurrency][gap][GAP-N-402]")
{
  const auto client = mcp::client::Client::create();
  const auto transport = std::make_shared<RecordingTransport>();
  client->attachTransport(transport);
  client->start();

  std::future<mcp::jsonrpc::Response> initializeFuture = client->initialize();
  const std::vector<mcp::jsonrpc::Request> initializeRequests = transport->requestsFor("initialize");
  REQUIRE(initializeRequests.size() == 1);

  // Relaxed on purpose: like two transport threads, the reader and the
  // initialize handling are not ordered by the test.
  std::atomic<bool> readerStarted {false};
  std::optional<mcp::lifecycle::session::NegotiatedParameters> seen;
  std::thread reader(
    [&client, &readerStarted, &seen]() -> void
    {
      const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
      while (std::chrono::steady_clock::now() < deadline)
      {
        std::optional<mcp::lifecycle::session::NegotiatedParameters> current = client->negotiatedParameters();
        readerStarted.store(true, std::memory_order_relaxed);
        if (current.has_value())
        {
          seen = std::move(current);
          return;
        }
      }
    });
  REQUIRE(waitUntil(kMustHappen, [&readerStarted]() -> bool { return readerStarted.load(std::memory_order_relaxed); }));

  const bool dispatched = client->handleResponse(mcp::jsonrpc::RequestContext {}, makeInitializeSuccess(initializeRequests.front().id));
  reader.join();

  REQUIRE(dispatched);
  REQUIRE(initializeFuture.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(seen.has_value());
  REQUIRE(seen->protocolVersion() == mcp::sdk::kProtocolVersion20251125);
  client->stop();
}

TEST_CASE("server: notifications handled while initialize is handled read the negotiated state without a race", "[concurrency][gap][GAP-N-403]")
{
  const std::shared_ptr<mcp::server::Server> server = makeMinimalServer();
  server->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  server->start();

  // Relaxed on purpose: like two HTTP workers, the notification and the
  // initialize request are not ordered by the test.
  std::atomic<bool> notifierStarted {false};
  std::atomic<bool> initializeDone {false};
  std::thread notifier(
    [&server, &notifierStarted, &initializeDone]() -> void
    {
      mcp::jsonrpc::Notification notification;
      notification.method = "notifications/roots/list_changed";
      const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
      while (!initializeDone.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline)
      {
        server->handleNotification(mcp::jsonrpc::RequestContext {}, notification);
        notifierStarted.store(true, std::memory_order_relaxed);
      }
    });
  REQUIRE(waitUntil(kMustHappen, [&notifierStarted]() -> bool { return notifierStarted.load(std::memory_order_relaxed); }));

  const mcp::jsonrpc::Response response = server->handleRequest(mcp::jsonrpc::RequestContext {}, makeInitializeRequest()).get();
  initializeDone.store(true, std::memory_order_relaxed);
  notifier.join();

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  server->stop();
}

// ===========================================================================
// G-22: task status observer runs under the notification lock
// ===========================================================================

TEST_CASE("tasks: cancelling task B completes while the status observer is still delivering task A", "[concurrency][gap][GAP-P-408]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext context;
  context.authContext = "auth-a";
  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult taskA = receiver.createTask(context, augmentation);
  const mcp::util::CreateTaskResult taskB = receiver.createTask(context, augmentation);

  struct ObserverGate
  {
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released;
    std::atomic<bool> armed {false};
  };
  const auto gate = std::make_shared<ObserverGate>();
  gate->released = gate->release.get_future().share();
  std::future<void> entered = gate->entered.get_future();

  const std::string blockedTaskId = taskA.task.taskId;
  receiver.setStatusObserver(
    [gate, blockedTaskId](const mcp::jsonrpc::RequestContext &, const mcp::util::Task &task) -> void
    {
      // The sink for task A is stuck, e.g. a write to a peer that does not read.
      if (task.taskId == blockedTaskId && task.status == mcp::util::TaskStatus::kCompleted && !gate->armed.exchange(true))
      {
        gate->entered.set_value();
        gate->released.wait();
      }
    });

  std::thread completer(
    [&receiver, &context, blockedTaskId]() -> void
    {
      mcp::jsonrpc::SuccessResponse done;
      done.id = std::int64_t {0};
      done.result = mcp::jsonrpc::JsonValue::object();
      done.result["content"] = mcp::jsonrpc::JsonValue::array();
      static_cast<void>(receiver.completeTaskWithResponse(context, blockedTaskId, mcp::jsonrpc::Response {std::move(done)}));
    });

  const bool observerEntered = entered.wait_for(kMustHappen) == std::future_status::ready;

  std::promise<mcp::util::TaskRecordResult> cancelPromise;
  std::future<mcp::util::TaskRecordResult> cancelled = cancelPromise.get_future();
  const std::string otherTaskId = taskB.task.taskId;
  std::thread canceller(
    [&receiver, &context, &cancelPromise, otherTaskId]() -> void
    {
      try
      {
        cancelPromise.set_value(receiver.cancelTask(context, otherTaskId));
      }
      catch (...)
      {
        cancelPromise.set_exception(std::current_exception());
      }
    });

  // Cancelling B returns while A's delivery is still stuck.
  const bool cancelReturnedWhileBlocked = cancelled.wait_for(kStopBound) == std::future_status::ready;

  // No REQUIRE between the thread starts and here: release, then join.
  gate->release.set_value();
  completer.join();
  canceller.join();

  REQUIRE(observerEntered);
  REQUIRE(cancelReturnedWhileBlocked);
  const mcp::util::TaskRecordResult cancelResult = cancelled.get();
  REQUIRE(cancelResult.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(cancelResult.task.status == mcp::util::TaskStatus::kCancelled);
}

// ===========================================================================
// G-21: TaskWorkerState::spawn unwinds with reaped, joinable threads
// ===========================================================================

TEST_CASE("server: a task tools/call whose worker cannot be started is answered instead of terminating the process", "[concurrency][gap][GAP-P-410]")
{
#ifdef MCP_GAP_NO_ALLOCATION_INJECTION
  SUCCEED("not under AddressSanitizer: the case needs the replaced global operator new, which AddressSanitizer owns");
#else
  constexpr long kAllocationSweep = 400;

  // The application's task store creates the task on the thread that handles
  // tools/call, just before the server starts the task's worker: it arms the
  // countdown there.
  struct ArmingTaskStore final : public mcp::util::TaskStore
  {
    explicit ArmingTaskStore(std::shared_ptr<mcp::util::InMemoryTaskStore> innerIn)
      : inner(std::move(innerIn))
    {
    }

    auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override
    {
      mcp::util::TaskRecordResult created = inner->createTask(std::move(options));
      if (std::this_thread::get_id() == armedThread)
      {
        gap_allocation::allocations = 0;
        gap_allocation::failBurst = armBurst.load();
        gap_allocation::failAfter = armWith.load();
      }
      return created;
    }
    auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner->getTask(taskId, authContext); }
    auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner->listTasks(authContext); }
    auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
    }
    auto setTaskResult(std::string_view taskId,
                       mcp::util::TaskStatus terminalStatus,
                       std::optional<std::string> statusMessage,
                       mcp::jsonrpc::JsonValue result,
                       const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return inner->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
    }
    auto setTaskError(std::string_view taskId,
                      mcp::util::TaskStatus terminalStatus,
                      std::optional<std::string> statusMessage,
                      mcp::JsonRpcError error,
                      const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return inner->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext);
    }
    auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext);
    }
    auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
    {
      return inner->waitForTaskTerminal(taskId, authContext);
    }

    std::shared_ptr<mcp::util::InMemoryTaskStore> inner;
    std::thread::id armedThread = std::this_thread::get_id();
    std::atomic<long> armWith {0};
    std::atomic<long> armBurst {1};
  };

  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.maxActiveTasksPerAuthContext = 100000;
  const auto store = std::make_shared<ArmingTaskStore>(std::make_shared<mcp::util::InMemoryTaskStore>(storeOptions));
  const mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.toolsCall = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  configuration.taskStore = store;
  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));

  // Every copy of the tool handler holds `probe`: the count is back at its
  // baseline once no worker holds the handler any more.
  const auto probe = std::make_shared<int>(0);
  mcp::server::ToolDefinition definition;
  definition.name = "quick";
  definition.inputSchema = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["x"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["x"]["type"] = "string";
  definition.execution = mcp::jsonrpc::JsonValue::object();
  (*definition.execution)["taskSupport"] = "optional";
  server->registerTool(std::move(definition),
                       [probe](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content.push_back(makeTextContent("done"));
                         return result;
                       });
  const long baseline = probe.use_count();
  const auto workersIdle = [&probe, baseline]() -> bool { return probe.use_count() == baseline; };

  server->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  server->start();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(server->handleRequest(mcp::jsonrpc::RequestContext {}, makeInitializeRequest()).get()));
  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server->handleNotification(mcp::jsonrpc::RequestContext {}, initialized);

  const auto callTaskTool = [&server, &store](std::int64_t id) -> mcp::jsonrpc::Response
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "tools/call";
    request.params = mcp::jsonrpc::JsonValue::object();
    (*request.params)["name"] = "quick";
    (*request.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*request.params)["task"] = mcp::jsonrpc::JsonValue::object();
    (*request.params)["task"]["ttl"] = 60000;
    std::future<mcp::jsonrpc::Response> responseFuture = server->handleRequest(mcp::jsonrpc::RequestContext {}, request);
    // The countdown ends with the answer: it must not reach the allocations of
    // this function's own cleanup (destroying `request` allocates).
    store->armWith.store(0);
    store->armBurst.store(1);
    gap_allocation::failAfter = 0;
    gap_allocation::failBurst = 1;
    try
    {
      return responseFuture.get();
    }
    catch (const std::bad_alloc &)
    {
      return mcp::jsonrpc::makeErrorResponse(mcp::jsonrpc::makeInternalError(std::nullopt, "bad_alloc"), id);
    }
  };

  // Row G-83: whatever the answer was, no task may stay "working" once no
  // worker holds the handler any more.
  const auto noTaskStillWorking = [&store]() -> bool
  {
    const std::vector<mcp::util::Task> tasks = store->inner->listTasks(std::nullopt);
    return std::none_of(tasks.begin(), tasks.end(), [](const mcp::util::Task &task) -> bool { return task.status == mcp::util::TaskStatus::kWorking; });
  };

  // A worker that has finished and has not been joined: the next tools/call
  // reaps it before it starts its own worker.
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(callTaskTool(2)));
  REQUIRE(waitUntil(kMustHappen, workersIdle));

  // One allocation after another fails on the tools/call thread, from the
  // task's creation on: every call is answered, with a task or an error.
  std::int64_t nextId = 3;
  for (long failAt = 1; failAt <= kAllocationSweep; ++failAt)
  {
    store->armWith.store(failAt);
    const mcp::jsonrpc::Response response = callTaskTool(nextId++);
    store->armWith.store(0);
    gap_allocation::failAfter = 0;
    INFO("allocation " << failAt << " failed; tools/call answered "
                       << describe(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response) ? mcp::jsonrpc::Message {std::get<mcp::jsonrpc::SuccessResponse>(response)}
                                                                                                   : mcp::jsonrpc::Message {std::get<mcp::jsonrpc::ErrorResponse>(response)}));
    REQUIRE(waitUntil(kMustHappen, workersIdle));
    REQUIRE(waitUntil(kMustHappen, noTaskStillWorking));
  }

  // Sustained OOM across cleanup paths on the legacy route: neither
  // endUnstartedTask nor Router::dispatchRequest may terminate or leave a task working.
  for (long failAt = 1; failAt <= 8; ++failAt)
  {
    store->armBurst.store(5);
    store->armWith.store(failAt);
    const mcp::jsonrpc::Response response = callTaskTool(nextId++);
    store->armWith.store(0);
    store->armBurst.store(1);
    gap_allocation::failAfter = 0;
    gap_allocation::failBurst = 1;
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
    REQUIRE(waitUntil(kMustHappen, workersIdle));
    REQUIRE(waitUntil(kMustHappen, noTaskStillWorking));
  }

  // The server still runs task tools.
  const mcp::jsonrpc::Response created = callTaskTool(nextId++);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(created));
  mcp::jsonrpc::Request resultRequest;
  resultRequest.id = nextId++;
  resultRequest.method = "tasks/result";
  resultRequest.params = mcp::jsonrpc::JsonValue::object();
  (*resultRequest.params)["taskId"] = std::get<mcp::jsonrpc::SuccessResponse>(created).result.at("task").at("taskId").as<std::string>();
  const mcp::jsonrpc::Response result = server->handleRequest(mcp::jsonrpc::RequestContext {}, resultRequest).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(result));
  REQUIRE(firstText(std::get<mcp::jsonrpc::SuccessResponse>(result).result) == "done");
  server->stop();

  // Modern 2026-07-28 CallToolResult::runAsTask path with nested _meta JSON
  // (exercises Server::launchToolTask and TaskWorkerState::reapFinishedLocked).
  const auto modernStore = std::make_shared<ArmingTaskStore>(std::make_shared<mcp::util::InMemoryTaskStore>(storeOptions));
  mcp::server::ServerConfiguration modernConfig;
  mcp::lifecycle::session::ServerCapabilities modernCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
  modernCapabilities.setExtension(std::string(mcp::sdk::kExtensionTasksId), mcp::jsonrpc::JsonValue::object());
  modernConfig.capabilities = std::move(modernCapabilities);
  modernConfig.taskStore = modernStore;
  const std::shared_ptr<mcp::server::Server> modernServer = mcp::server::Server::create(std::move(modernConfig));

  const auto modernProbe = std::make_shared<int>(0);
  mcp::server::ToolDefinition modernDef;
  modernDef.name = "modern-quick";
  modernDef.inputSchema = mcp::jsonrpc::JsonValue::object();
  modernDef.inputSchema["type"] = "object";
  modernDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  modernDef.inputSchema["properties"]["x"] = mcp::jsonrpc::JsonValue::object();
  modernDef.inputSchema["properties"]["x"]["type"] = "string";
  modernServer->registerTool(std::move(modernDef),
                             [modernProbe](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                             {
                               return mcp::server::CallToolResult::runAsTask(
                                 [modernProbe](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                                 {
                                   mcp::server::CallToolResult taskResult;
                                   taskResult.content.push_back(makeTextContent("modern-done"));
                                   return taskResult;
                                 });
                             });

  mcp::server::ToolDefinition modernStaticDef;
  modernStaticDef.name = "modern-static";
  modernStaticDef.inputSchema = mcp::jsonrpc::JsonValue::object();
  modernStaticDef.inputSchema["type"] = "object";
  modernStaticDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  modernStaticDef.inputSchema["properties"]["x"] = mcp::jsonrpc::JsonValue::object();
  modernStaticDef.inputSchema["properties"]["x"]["type"] = "string";
  modernStaticDef.execution = mcp::jsonrpc::JsonValue::object();
  (*modernStaticDef.execution)["taskSupport"] = "optional";
  modernServer->registerTool(std::move(modernStaticDef),
                             [modernProbe](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                             {
                               mcp::server::CallToolResult taskResult;
                               taskResult.content.push_back(makeTextContent("modern-static-done"));
                               return taskResult;
                             });
  const long modernBaseline = modernProbe.use_count();
  const auto modernWorkersIdle = [&modernProbe, modernBaseline]() -> bool { return modernProbe.use_count() == modernBaseline; };
  const auto noModernTaskStillWorking = [&modernStore]() -> bool
  {
    const std::vector<mcp::util::Task> tasks = modernStore->inner->listTasks(std::nullopt);
    return std::none_of(tasks.begin(), tasks.end(), [](const mcp::util::Task &task) -> bool { return task.status == mcp::util::TaskStatus::kWorking; });
  };

  modernServer->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  modernServer->start();

  const auto makeModernMeta = []() -> mcp::jsonrpc::JsonValue
  {
    mcp::jsonrpc::JsonValue capabilitiesValue = mcp::jsonrpc::JsonValue::object();
    capabilitiesValue["extensions"] = mcp::jsonrpc::JsonValue::object();
    capabilitiesValue["extensions"][std::string(mcp::sdk::kExtensionTasksId)] = mcp::jsonrpc::JsonValue::object();
    mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
    meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
    meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(capabilitiesValue);
    return meta;
  };

  long lastCallAllocations = 0;
  const auto callModernTaskTool = [&modernServer, &modernStore, &makeModernMeta, &lastCallAllocations](std::int64_t id) -> mcp::jsonrpc::Response
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "tools/call";
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "modern-quick";
    params["arguments"] = mcp::jsonrpc::JsonValue::object();
    params["_meta"] = makeModernMeta();
    request.params = std::move(params);
    std::future<mcp::jsonrpc::Response> responseFuture = modernServer->handleRequest(mcp::jsonrpc::RequestContext {}, request);
    lastCallAllocations = gap_allocation::allocations;
    modernStore->armWith.store(0);
    modernStore->armBurst.store(1);
    gap_allocation::failAfter = 0;
    gap_allocation::failBurst = 1;
    try
    {
      return responseFuture.get();
    }
    catch (const std::bad_alloc &)
    {
      return mcp::jsonrpc::makeErrorResponse(mcp::jsonrpc::makeInternalError(std::nullopt, "bad_alloc"), id);
    }
  };

  // Seed a finished, unjoined modern worker so reapFinishedLocked runs on the sweep below.
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(callModernTaskTool(nextId++)));
  REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));

  // Measure the unarmed allocation span from createTask to handleRequest return,
  // minus third-party jsoncons::~sorted_json_object() noexcept flatten_and_destroy()
  // allocations when Server::handleRequest destroys its local modernContext and meta.
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(callModernTaskTool(nextId++)));
  REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
  const long totalModernAllocations = lastCallAllocations;

  long tailJsonDestructorAllocations = 0;
  {
    mcp::jsonrpc::JsonValue metaForTail = makeModernMeta();
    std::optional<mcp::jsonrpc::JsonValue> metaCapabilities = metaForTail[std::string(mcp::sdk::kMetaClientCapabilitiesKey)];
    mcp::jsonrpc::RequestContext contextForTail;
    contextForTail.clientCapabilities = metaCapabilities;
    contextForTail.requestMeta = metaForTail;
    const long beforeTailDestroy = gap_allocation::allocations;
    contextForTail = mcp::jsonrpc::RequestContext {};
    metaCapabilities.reset();
    tailJsonDestructorAllocations = gap_allocation::allocations - beforeTailDestroy;
  }
  const long modernSweepLimit = std::max<long>(1, totalModernAllocations - tailJsonDestructorAllocations);

  for (long failAt = 1; failAt <= modernSweepLimit; ++failAt)
  {
    modernStore->armBurst.store(1);
    modernStore->armWith.store(failAt);
    const mcp::jsonrpc::Response response = callModernTaskTool(nextId++);
    INFO("modern allocation " << failAt << " of " << modernSweepLimit);
    static_cast<void>(response);
    REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
    REQUIRE(waitUntil(kMustHappen, noModernTaskStillWorking));
  }

  for (long failAt = 1; failAt <= 4; ++failAt)
  {
    modernStore->armBurst.store(5);
    modernStore->armWith.store(failAt);
    const mcp::jsonrpc::Response response = callModernTaskTool(nextId++);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
    REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
    REQUIRE(waitUntil(kMustHappen, noModernTaskStillWorking));
  }

  const auto callModernStaticTaskTool = [&modernServer, &modernStore, &makeModernMeta, &lastCallAllocations](std::int64_t id) -> mcp::jsonrpc::Response
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "tools/call";
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "modern-static";
    params["arguments"] = mcp::jsonrpc::JsonValue::object();
    params["_meta"] = makeModernMeta();
    request.params = std::move(params);
    std::future<mcp::jsonrpc::Response> responseFuture = modernServer->handleRequest(mcp::jsonrpc::RequestContext {}, request);
    lastCallAllocations = gap_allocation::allocations;
    modernStore->armWith.store(0);
    modernStore->armBurst.store(1);
    gap_allocation::failAfter = 0;
    gap_allocation::failBurst = 1;
    try
    {
      return responseFuture.get();
    }
    catch (const std::bad_alloc &)
    {
      return mcp::jsonrpc::makeErrorResponse(mcp::jsonrpc::makeInternalError(std::nullopt, "bad_alloc"), id);
    }
  };
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(callModernStaticTaskTool(nextId++)));
  REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
  const long modernStaticSweepLimit = std::max<long>(1, lastCallAllocations - tailJsonDestructorAllocations);
  for (long failAt = 1; failAt <= modernStaticSweepLimit; ++failAt)
  {
    modernStore->armBurst.store(1);
    modernStore->armWith.store(failAt);
    const mcp::jsonrpc::Response response = callModernStaticTaskTool(nextId++);
    INFO("modern-static allocation " << failAt << " of " << modernStaticSweepLimit);
    static_cast<void>(response);
    REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
    REQUIRE(waitUntil(kMustHappen, noModernTaskStillWorking));
  }
  const mcp::jsonrpc::Response modernCreated = callModernTaskTool(nextId++);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(modernCreated));
  REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
  const std::string modernTaskId = std::get<mcp::jsonrpc::SuccessResponse>(modernCreated).result.at("taskId").as<std::string>();
  const mcp::util::TaskRecordResult storedModern = modernStore->inner->getTask(modernTaskId, std::nullopt);
  REQUIRE(storedModern.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(storedModern.task.status == mcp::util::TaskStatus::kCompleted);
  REQUIRE(storedModern.task.result.has_value());
  REQUIRE(firstText(*storedModern.task.result) == "modern-done");

  // Round-3 regressions:
  // (a) Concurrent mid-call tool replacement preserves the (definition, handler) snapshot
  //     instead of validating v1's output against v2's outputSchema.
  {
    auto makeRequiredOutSchema = [](const std::string &prop) -> mcp::jsonrpc::JsonValue
    {
      mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
      schema["type"] = "object";
      schema["properties"] = mcp::jsonrpc::JsonValue::object();
      schema["properties"][prop] = mcp::jsonrpc::JsonValue::object();
      schema["properties"][prop]["type"] = "string";
      mcp::jsonrpc::JsonValue req = mcp::jsonrpc::JsonValue::array();
      req.push_back(prop);
      schema["required"] = std::move(req);
      return schema;
    };

    std::promise<void> handlerEntered;
    std::promise<void> proceedAfterSwap;
    std::shared_future<void> proceedFuture = proceedAfterSwap.get_future().share();

    mcp::server::ToolDefinition v1Def;
    v1Def.name = "hot-swap";
    v1Def.inputSchema = mcp::jsonrpc::JsonValue::object();
    v1Def.inputSchema["type"] = "object";
    v1Def.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
    v1Def.outputSchema = makeRequiredOutSchema("v1");
    modernServer->registerTool(std::move(v1Def),
                               [&handlerEntered, proceedFuture](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                               {
                                 handlerEntered.set_value();
                                 proceedFuture.wait();
                                 return mcp::server::CallToolResult::runAsTask(
                                   [](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                                   {
                                     mcp::server::CallToolResult out;
                                     mcp::jsonrpc::JsonValue item = mcp::jsonrpc::JsonValue::object();
                                     item["type"] = "text";
                                     item["text"] = "v1-ok";
                                     out.content.push_back(std::move(item));
                                     mcp::jsonrpc::JsonValue structured = mcp::jsonrpc::JsonValue::object();
                                     structured["v1"] = "v1-ok";
                                     out.structuredContent = std::move(structured);
                                     return out;
                                   });
                               });

    std::thread swapper(
      [&]() -> void
      {
        handlerEntered.get_future().wait();
        REQUIRE(modernServer->unregisterTool("hot-swap"));
        mcp::server::ToolDefinition v2Def;
        v2Def.name = "hot-swap";
        v2Def.inputSchema = mcp::jsonrpc::JsonValue::object();
        v2Def.inputSchema["type"] = "object";
        v2Def.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
        v2Def.outputSchema = makeRequiredOutSchema("v2");
        modernServer->registerTool(std::move(v2Def), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult {}; });
        proceedAfterSwap.set_value();
      });

    mcp::jsonrpc::Request swapReq;
    swapReq.id = nextId++;
    swapReq.method = "tools/call";
    mcp::jsonrpc::JsonValue swapParams = mcp::jsonrpc::JsonValue::object();
    swapParams["name"] = "hot-swap";
    swapParams["arguments"] = mcp::jsonrpc::JsonValue::object();
    swapParams["_meta"] = makeModernMeta();
    swapReq.params = std::move(swapParams);
    const mcp::jsonrpc::Response swapCreated = modernServer->handleRequest(mcp::jsonrpc::RequestContext {}, swapReq).get();
    swapper.join();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(swapCreated));
    REQUIRE(waitUntil(kMustHappen, noModernTaskStillWorking));
    const std::string swapTaskId = std::get<mcp::jsonrpc::SuccessResponse>(swapCreated).result.at("taskId").as<std::string>();
    const mcp::util::TaskRecordResult storedSwap = modernStore->inner->getTask(swapTaskId, std::nullopt);
    REQUIRE(storedSwap.error == mcp::util::TaskStoreError::kNone);
    REQUIRE(storedSwap.task.status == mcp::util::TaskStatus::kCompleted);
    REQUIRE(storedSwap.task.result.has_value());
    REQUIRE_FALSE((storedSwap.task.result->contains("isError") && storedSwap.task.result->at("isError").as<bool>()));
    REQUIRE(firstText(*storedSwap.task.result) == "v1-ok");
    static_cast<void>(modernServer->unregisterTool("hot-swap"));
  }

  // (b) registerTool OOM strong guarantee + mid-call unregisterTool under single-shot OOM (burst=1).
  {
    auto makeDepth2Schema = []() -> mcp::jsonrpc::JsonValue
    {
      mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
      schema["type"] = "object";
      schema["properties"] = mcp::jsonrpc::JsonValue::object();
      schema["properties"]["x"] = mcp::jsonrpc::JsonValue::object();
      schema["properties"]["x"]["type"] = "string";
      return schema;
    };
    const std::size_t baselineTools = modernServer->toolDefinitions().size();
    for (long regFail = 1; regFail <= 60; ++regFail)
    {
      mcp::server::ToolDefinition candidate;
      candidate.name = "reg-oom-" + std::to_string(regFail);
      candidate.inputSchema = mcp::jsonrpc::JsonValue::object();
      candidate.inputSchema["type"] = "object";
      candidate.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
      bool threw = false;
      gap_allocation::failBurst = 1;
      gap_allocation::failAfter = regFail;
      try
      {
        modernServer->registerTool(std::move(candidate), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult {}; });
      }
      catch (const std::bad_alloc &)
      {
        threw = true;
      }
      gap_allocation::failAfter = 0;
      if (threw)
      {
        REQUIRE(modernServer->toolDefinitions().size() == baselineTools);
      }
      else
      {
        REQUIRE(modernServer->unregisterTool("reg-oom-" + std::to_string(regFail)));
        break;
      }
    }

    const auto registerAndCallSelfUnreg = [&](std::int64_t id, long armAt) -> void
    {
      static_cast<void>(modernServer->unregisterTool("self-unreg"));
      mcp::server::ToolDefinition selfUnreg;
      selfUnreg.name = "self-unreg";
      selfUnreg.inputSchema = makeDepth2Schema();
      modernServer->registerTool(
        std::move(selfUnreg),
        [srv = modernServer.get()](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
        {
          static_cast<void>(srv->unregisterTool("self-unreg"));
          return mcp::server::CallToolResult::runAsTask([](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult {}; });
        });

      mcp::jsonrpc::Request unregReq;
      unregReq.id = id;
      unregReq.method = "tools/call";
      mcp::jsonrpc::JsonValue unregParams = mcp::jsonrpc::JsonValue::object();
      unregParams["name"] = "self-unreg";
      unregParams["arguments"] = mcp::jsonrpc::JsonValue::object();
      unregParams["_meta"] = makeModernMeta();
      unregReq.params = std::move(unregParams);
      modernStore->armBurst.store(1);
      modernStore->armWith.store(armAt);
      std::future<mcp::jsonrpc::Response> fut = modernServer->handleRequest(mcp::jsonrpc::RequestContext {}, unregReq);
      lastCallAllocations = gap_allocation::allocations;
      modernStore->armWith.store(0);
      gap_allocation::failAfter = 0;
      try
      {
        static_cast<void>(fut.get());
      }
      catch (const std::bad_alloc &)
      {
      }
      REQUIRE(waitUntil(kMustHappen, modernWorkersIdle));
      REQUIRE(waitUntil(kMustHappen, noModernTaskStillWorking));
      static_cast<void>(modernServer->unregisterTool("self-unreg"));
    };

    registerAndCallSelfUnreg(nextId++, 0);
    const long unregSweepLimit = std::max<long>(1, lastCallAllocations - tailJsonDestructorAllocations);
    for (long failAt = 1; failAt <= unregSweepLimit; ++failAt)
    {
      registerAndCallSelfUnreg(nextId++, failAt);
    }
  }
  modernServer->stop();
#endif
}

// ===========================================================================
// A handler of a bare Server drops the last handle of its server
// ===========================================================================

namespace
{

/// The only handle of a bare server (no runner holds it). The handler under
/// test takes it and drops it while it runs.
using ServerSlot = std::shared_ptr<std::shared_ptr<mcp::server::Server>>;

auto dropLastHandle(const ServerSlot &slot) -> void
{
  std::shared_ptr<mcp::server::Server> last = std::move(*slot);
  last.reset();
}

/// Runs what the manual runtime holds until nothing is left.
auto drain(mcp::runtime::Runtime &runtime) -> void
{
  while (runtime.poll() > 0)
  {
  }
}

auto makeModernRequest(std::string method, mcp::jsonrpc::JsonValue params) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::JsonValue capabilities = mcp::jsonrpc::JsonValue::object();
  capabilities["extensions"] = mcp::jsonrpc::JsonValue::object();
  capabilities["extensions"][std::string(mcp::sdk::kExtensionTasksId)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = mcp::jsonrpc::JsonValue::object();
  params["_meta"][std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  params["_meta"][std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(capabilities);

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {2};
  request.method = std::move(method);
  request.params = std::move(params);
  return request;
}

auto makeLegacyRequest(std::string method, mcp::jsonrpc::JsonValue params) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {2};
  request.method = std::move(method);
  request.params = std::move(params);
  return request;
}

}  // namespace

TEST_CASE("server: a handler that drops the last handle of a bare server is answered and the server is destroyed when the handler returns", "[concurrency][gap]")
{
  // A manual runtime: the handler runs on the handler executor, here the test's
  // own thread inside runOne(), with no Server method on the stack.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  const auto slot = std::make_shared<std::shared_ptr<mcp::server::Server>>();

  // Every registration of the handlers under test holds `probe`: its deleter
  // runs once the server's state is gone and no handler frame holds a copy.
  const auto releasedOn = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> released = releasedOn->get_future();
  auto probe = std::shared_ptr<int>(new int(0),
                                    [releasedOn](const int *value) -> void
                                    {
                                      delete value;
                                      releasedOn->set_value(std::this_thread::get_id());
                                    });

  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt,
                                                           mcp::lifecycle::session::CompletionsCapability {},
                                                           mcp::lifecycle::session::PromptsCapability {},
                                                           mcp::lifecycle::session::ResourcesCapability {},
                                                           mcp::lifecycle::session::ToolsCapability {},
                                                           std::nullopt,
                                                           std::nullopt);
  capabilities.setExtension(std::string(mcp::sdk::kExtensionTasksId), mcp::jsonrpc::JsonValue::object());
  mcp::server::ServerConfiguration configuration;
  configuration.runtime = runtime;
  configuration.capabilities = std::move(capabilities);
  *slot = mcp::server::Server::create(std::move(configuration));
  mcp::server::Server &server = **slot;

  mcp::jsonrpc::JsonValue objectSchema = mcp::jsonrpc::JsonValue::object();
  objectSchema["type"] = "object";
  objectSchema["properties"] = mcp::jsonrpc::JsonValue::object();

  mcp::server::ToolDefinition tool;
  tool.name = "drop";
  tool.inputSchema = objectSchema;
  server.registerTool(std::move(tool),
                      [slot, probe](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                      {
                        dropLastHandle(slot);
                        return mcp::server::CallToolResult::text("dropped");
                      });

  mcp::server::ToolDefinition taskTool;
  taskTool.name = "drop-into-task";
  taskTool.inputSchema = objectSchema;
  server.registerTool(
    std::move(taskTool),
    [slot, probe](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
    {
      dropLastHandle(slot);
      return mcp::server::CallToolResult::runAsTask([](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("task ran"); });
    });

  mcp::server::ResourceDefinition resource;
  resource.uri = "gap://drop";
  resource.name = "drop";
  server.registerResource(std::move(resource),
                          [slot, probe](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                          {
                            dropLastHandle(slot);
                            return {mcp::server::ResourceContent::text("gap://drop", "dropped")};
                          });

  mcp::server::PromptDefinition prompt;
  prompt.name = "drop";
  server.registerPrompt(std::move(prompt),
                        [slot, probe](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                        {
                          dropLastHandle(slot);
                          mcp::server::PromptGetResult result;
                          result.messages.push_back(mcp::server::PromptMessage::userText("dropped"));
                          return result;
                        });

  server.setCompletionHandler(
    [slot, probe](const mcp::server::CompletionRequest &) -> mcp::server::CompletionResult
    {
      dropLastHandle(slot);
      mcp::server::CompletionResult result;
      result.values.emplace_back("dropped");
      return result;
    });
  probe.reset();

  server.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  server.start();
  drain(*runtime);

  const auto legacyHandshake = [&server, &runtime]() -> void
  {
    std::future<mcp::jsonrpc::Response> initialized = server.handleRequest(mcp::jsonrpc::RequestContext {}, makeInitializeRequest());
    drain(*runtime);
    REQUIRE(initialized.wait_for(0ms) == std::future_status::ready);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));
    mcp::jsonrpc::Notification notification;
    notification.method = "notifications/initialized";
    server.handleNotification(mcp::jsonrpc::RequestContext {}, notification);
    drain(*runtime);
  };

  mcp::jsonrpc::JsonValue toolCall = mcp::jsonrpc::JsonValue::object();
  toolCall["name"] = "drop";
  toolCall["arguments"] = mcp::jsonrpc::JsonValue::object();

  mcp::jsonrpc::Request request;
  // What the answer carries from the handler.
  std::function<std::string(const mcp::jsonrpc::JsonValue &)> handlerText;
  std::string expectedText = "dropped";

  SECTION("modern tools/call")
  {
    request = makeModernRequest("tools/call", toolCall);
    handlerText = [](const mcp::jsonrpc::JsonValue &result) -> std::string { return firstText(result); };
  }

  SECTION("modern tools/call that the handler answers with a task")
  {
    mcp::jsonrpc::JsonValue taskCall = toolCall;
    taskCall["name"] = "drop-into-task";
    request = makeModernRequest("tools/call", std::move(taskCall));
    handlerText = [](const mcp::jsonrpc::JsonValue &result) -> std::string { return result.contains("taskId") ? "task" : std::string(); };
    expectedText = "task";
  }

  SECTION("legacy tools/call")
  {
    legacyHandshake();
    request = makeLegacyRequest("tools/call", toolCall);
    handlerText = [](const mcp::jsonrpc::JsonValue &result) -> std::string { return firstText(result); };
  }

  SECTION("modern completion/complete")
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["ref"] = mcp::jsonrpc::JsonValue::object();
    params["ref"]["type"] = "ref/prompt";
    params["ref"]["name"] = "drop";
    params["argument"] = mcp::jsonrpc::JsonValue::object();
    params["argument"]["name"] = "topic";
    params["argument"]["value"] = "d";
    request = makeModernRequest("completion/complete", std::move(params));
    handlerText = [](const mcp::jsonrpc::JsonValue &result) -> std::string { return result.at("completion").at("values").at(0).as<std::string>(); };
  }

  SECTION("modern resources/read")
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["uri"] = "gap://drop";
    request = makeModernRequest("resources/read", std::move(params));
    handlerText = [](const mcp::jsonrpc::JsonValue &result) -> std::string { return result.at("contents").at(0).at("text").as<std::string>(); };
  }

  SECTION("modern prompts/get")
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "drop";
    request = makeModernRequest("prompts/get", std::move(params));
    handlerText = [](const mcp::jsonrpc::JsonValue &result) -> std::string { return result.at("messages").at(0).at("content").at("text").as<std::string>(); };
  }

  std::future<mcp::jsonrpc::Response> answer = server.handleRequest(mcp::jsonrpc::RequestContext {}, request);
  // The handler is queued; from here on only the slot holds the server.
  REQUIRE(runtime->runOne() == 1);
  REQUIRE(*slot == nullptr);

  // The server's state went when the handler's frame ended, on the handler's
  // own thread, and nothing was deferred to later runtime work.
  REQUIRE(released.wait_for(0ms) == std::future_status::ready);
  REQUIRE(released.get() == std::this_thread::get_id());

  drain(*runtime);
  REQUIRE(answer.wait_for(0ms) == std::future_status::ready);
  const mcp::jsonrpc::Response response = answer.get();
  INFO(describe(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response) ? mcp::jsonrpc::Message {std::get<mcp::jsonrpc::SuccessResponse>(response)}
                                                                                : mcp::jsonrpc::Message {std::get<mcp::jsonrpc::ErrorResponse>(response)}));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  CHECK(handlerText(std::get<mcp::jsonrpc::SuccessResponse>(response).result) == expectedText);
}

TEST_CASE("server: on a threaded runtime a handler that drops the last handle of a bare server inside handleRequest is answered with its own result", "[concurrency][gap]")
{
  // The default threaded runtime: handleRequest runs the handler on the calling
  // thread, inside the call, so the server stops while its handler is on this stack.
  const auto slot = std::make_shared<std::shared_ptr<mcp::server::Server>>();

  const auto releasedOn = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> released = releasedOn->get_future();
  auto probe = std::shared_ptr<int>(new int(0),
                                    [releasedOn](const int *value) -> void
                                    {
                                      delete value;
                                      releasedOn->set_value(std::this_thread::get_id());
                                    });

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  *slot = mcp::server::Server::create(std::move(configuration));
  mcp::server::Server &server = **slot;

  mcp::server::ToolDefinition tool;
  tool.name = "drop";
  tool.inputSchema = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["type"] = "object";
  tool.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  server.registerTool(std::move(tool),
                      [slot, probe](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                      {
                        dropLastHandle(slot);
                        return mcp::server::CallToolResult::text("dropped");
                      });
  probe.reset();
  server.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  server.start();

  mcp::jsonrpc::JsonValue toolCall = mcp::jsonrpc::JsonValue::object();
  toolCall["name"] = "drop";
  toolCall["arguments"] = mcp::jsonrpc::JsonValue::object();
  std::future<mcp::jsonrpc::Response> answer = server.handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest("tools/call", toolCall));
  REQUIRE(*slot == nullptr);

  // The server's state went on this thread, inside the call.
  REQUIRE(released.wait_for(0ms) == std::future_status::ready);
  CHECK(released.get() == std::this_thread::get_id());

  REQUIRE(answer.wait_for(0ms) == std::future_status::ready);
  const mcp::jsonrpc::Response response = answer.get();
  INFO(describe(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response) ? mcp::jsonrpc::Message {std::get<mcp::jsonrpc::SuccessResponse>(response)}
                                                                                : mcp::jsonrpc::Message {std::get<mcp::jsonrpc::ErrorResponse>(response)}));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  CHECK(firstText(std::get<mcp::jsonrpc::SuccessResponse>(response).result) == "dropped");
}

// ===========================================================================
// G-23: initialize that timed out (owner decision Q9: the client is then
// failed for good, because the server may still process that initialize)
// ===========================================================================

TEST_CASE("client: after an initialize request timed out later requests fail at once and stop() returns", "[concurrency][gap][GAP-P-409]")
{
  const auto client = mcp::client::Client::create();
  const auto transport = std::make_shared<RecordingTransport>();
  client->attachTransport(transport);
  client->start();

  mcp::lifecycle::session::RequestOptions options;
  options.timeout = 100ms;
  std::future<mcp::jsonrpc::Response> first = client->initialize(options);
  REQUIRE(first.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(first.get()));

  const auto refusalOf = [](const std::function<void()> &call) -> std::string
  {
    try
    {
      call();
    }
    catch (const mcp::lifecycle::session::LifecycleError &error)
    {
      return error.what();
    }
    return {};
  };

  // Neither a second initialize nor any other request goes out: each is refused at once, and
  // the refusal says why.
  const std::string secondInitialize = refusalOf([&client]() -> void { static_cast<void>(client->initialize().get()); });
  const std::string ping = refusalOf([&client]() -> void { static_cast<void>(client->sendRequest("ping", mcp::jsonrpc::JsonValue::object()).get()); });
  INFO("second initialize refused with: " << secondInitialize);
  INFO("ping refused with: " << ping);
  CHECK(secondInitialize.find("ended without an answer from the server") != std::string::npos);
  CHECK(secondInitialize.find("Request timed out.") != std::string::npos);
  CHECK(ping.find("ended without an answer from the server") != std::string::npos);

  const std::vector<mcp::jsonrpc::Request> initializeRequests = transport->requestsFor("initialize");
  REQUIRE(initializeRequests.size() == 1);
  CHECK(transport->requestsFor("ping").empty());

  // An answer of the server that arrives now no longer completes the handshake.
  CHECK_FALSE(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeInitializeSuccess(initializeRequests.front().id)));
  CHECK_FALSE(client->negotiatedParameters().has_value());

  REQUIRE(cm_support::completesWithin(kMustHappen, [client]() -> void { client->stop(); }));
}
