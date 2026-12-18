// Checks for the stale-contract row of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A, G-31; registry
// tests/extensions/registry/gap_contracts.json).
//
// Every documented contract that disagrees with the code becomes a check that
// fails while the disagreement exists and passes once the documentation or the
// code is corrected:
// - behavioural checks observe the contract through the public API;
// - textual checks read the file below MCP_TEST_SOURCE_ROOT and fail only while
//   the stale statement is still there AND the fact that makes it stale still
//   holds. Both are captured in the failure message.
// A case tagged [cm-prefix] does not pass on the code it was written against.
// The cases without it characterise today's behaviour.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

#include "cm_support.hpp"

namespace
{

namespace mcp_http = mcp::transport::http;
using mcp::client::Client;
using mcp::jsonrpc::ErrorResponse;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::RequestId;
using mcp::jsonrpc::Response;
using mcp::jsonrpc::SuccessResponse;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {5000};
/// Safety bound for a parked completion: no pool worker of a case waits longer.
constexpr std::chrono::milliseconds kParkBound {20000};
constexpr std::string_view kWhereMethod = "test/where";
constexpr std::string_view kAfterMethod = "test/after";
constexpr std::string_view kParkMethod = "test/park";
constexpr std::int64_t kFirstParkedRequestId = 1000;

// ---------------------------------------------------------------------------
// Reading the repository's sources

auto readSourceFile(std::string_view relativePath) -> std::optional<std::string>
{
  const std::filesystem::path path = std::filesystem::path(MCP_TEST_SOURCE_ROOT) / std::filesystem::path(std::string(relativePath));
  std::ifstream stream(path, std::ios::binary);
  if (!stream)
  {
    return std::nullopt;
  }

  std::ostringstream contents;
  contents << stream.rdbuf();
  return contents.str();
}

auto requireSource(std::string_view relativePath) -> std::string
{
  std::optional<std::string> text = readSourceFile(relativePath);
  INFO("source file below MCP_TEST_SOURCE_ROOT: " << relativePath);
  REQUIRE(text.has_value());
  return std::move(*text);
}

auto isIdentifierChar(char character) -> bool
{
  return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_';
}

/// The text with every line's indentation and leading comment markers removed and every
/// whitespace run collapsed to one space, so a sentence that wraps across comment lines
/// is found as written.
auto normalizedProse(std::string_view text) -> std::string
{
  std::string prose;
  prose.reserve(text.size());
  const auto appendSpace = [&prose]() -> void
  {
    if (!prose.empty() && prose.back() != ' ')
    {
      prose.push_back(' ');
    }
  };

  std::size_t lineStart = 0;
  while (lineStart < text.size())
  {
    std::size_t lineEnd = text.find('\n', lineStart);
    if (lineEnd == std::string_view::npos)
    {
      lineEnd = text.size();
    }

    std::string_view line = text.substr(lineStart, lineEnd - lineStart);
    const std::size_t first = line.find_first_not_of(" \t\r/*");
    if (first != std::string_view::npos)
    {
      line.remove_prefix(first);
      for (const char character : line)
      {
        if (std::isspace(static_cast<unsigned char>(character)) != 0)
        {
          appendSpace();
        }
        else
        {
          prose.push_back(character);
        }
      }
      appendSpace();
    }

    lineStart = lineEnd + 1;
  }

  return prose;
}

/// The `///` comment lines directly above the first line that contains `declaration`, joined.
auto docCommentAbove(const std::string &text, std::string_view declaration) -> std::optional<std::string>
{
  const std::size_t at = text.find(declaration);
  if (at == std::string::npos)
  {
    return std::nullopt;
  }

  std::vector<std::string> lines;
  std::size_t lineBreak = text.rfind('\n', at);
  while (lineBreak != std::string::npos && lineBreak > 0)
  {
    const std::size_t previousBreak = text.rfind('\n', lineBreak - 1);
    const std::size_t from = previousBreak == std::string::npos ? 0 : previousBreak + 1;
    std::string line = text.substr(from, lineBreak - from);
    const std::size_t first = line.find_first_not_of(" \t");
    if (first == std::string::npos || line.compare(first, 3, "///") != 0)
    {
      break;
    }

    lines.insert(lines.begin(), line.substr(first + 3));
    if (previousBreak == std::string::npos)
    {
      break;
    }
    lineBreak = previousBreak;
  }

  if (lines.empty())
  {
    return std::nullopt;
  }

  std::string joined;
  for (const std::string &line : lines)
  {
    joined += line;
    joined += '\n';
  }
  return normalizedProse(joined);
}

/// C++ source with comments and the contents of string and character literals replaced by
/// spaces (line breaks kept), so code patterns and braces are matched in code only.
auto blankCommentsAndLiterals(std::string_view source) -> std::string
{
  enum class Mode : std::uint8_t
  {
    kCode,
    kLineComment,
    kBlockComment,
    kString,
    kCharacter,
    kRawString,
  };

  std::string code(source);
  Mode mode = Mode::kCode;
  std::string rawTerminator;
  const auto blank = [&code](std::size_t index) -> void
  {
    if (index < code.size() && code[index] != '\n')
    {
      code[index] = ' ';
    }
  };

  for (std::size_t index = 0; index < source.size(); ++index)
  {
    const char character = source[index];
    const char next = index + 1 < source.size() ? source[index + 1] : '\0';
    switch (mode)
    {
      case Mode::kCode:
        if (character == '/' && next == '/')
        {
          mode = Mode::kLineComment;
          blank(index);
          blank(++index);
        }
        else if (character == '/' && next == '*')
        {
          mode = Mode::kBlockComment;
          blank(index);
          blank(++index);
        }
        else if (character == 'R' && next == '"' && (index == 0 || !isIdentifierChar(source[index - 1])))
        {
          const std::size_t open = source.find('(', index + 2);
          if (open == std::string_view::npos)
          {
            return code;
          }
          rawTerminator = ")" + std::string(source.substr(index + 2, open - index - 2)) + "\"";
          mode = Mode::kRawString;
          index = open;
        }
        else if (character == '"')
        {
          mode = Mode::kString;
        }
        else if (character == '\'' && !(index > 0 && std::isalnum(static_cast<unsigned char>(source[index - 1])) != 0))
        {
          mode = Mode::kCharacter;
        }
        break;
      case Mode::kLineComment:
        if (character == '\n')
        {
          mode = Mode::kCode;
        }
        else
        {
          blank(index);
        }
        break;
      case Mode::kBlockComment:
        if (character == '*' && next == '/')
        {
          blank(index);
          blank(++index);
          mode = Mode::kCode;
        }
        else
        {
          blank(index);
        }
        break;
      case Mode::kString:
      case Mode::kCharacter:
        if (character == '\\')
        {
          blank(index);
          blank(++index);
        }
        else if ((mode == Mode::kString && character == '"') || (mode == Mode::kCharacter && character == '\''))
        {
          mode = Mode::kCode;
        }
        else
        {
          blank(index);
        }
        break;
      case Mode::kRawString:
        if (source.compare(index, rawTerminator.size(), rawTerminator) == 0)
        {
          index += rawTerminator.size() - 1;
          mode = Mode::kCode;
        }
        else
        {
          blank(index);
        }
        break;
    }
  }

  return code;
}

/// Index of the `}` that closes the block containing `from`, or the end of the text.
auto findBlockEnd(const std::string &code, std::size_t from) -> std::size_t
{
  std::size_t depth = 0;
  for (std::size_t index = from; index < code.size(); ++index)
  {
    if (code[index] == '{')
    {
      ++depth;
    }
    else if (code[index] == '}')
    {
      if (depth == 0)
      {
        return index;
      }
      --depth;
    }
  }
  return code.size();
}

// ---------------------------------------------------------------------------
// Where the router takes its two mutexes (claim 3)

enum class RouterLock : std::uint8_t
{
  kOutbound,  // Router::mutex_
  kInbound,  // InboundState::mutex
};

struct LockSite
{
  RouterLock lock = RouterLock::kOutbound;
  std::size_t position = 0;
};

struct FunctionBody
{
  std::string name;
  std::size_t begin = 0;
  std::size_t end = 0;
};

struct LockNestingReport
{
  std::size_t outboundSites = 0;
  std::size_t inboundSites = 0;
  std::size_t outboundThenInbound = 0;
  std::size_t inboundThenOutbound = 0;
  std::vector<std::string> nestings;
};

auto findLockSites(const std::string &code, std::size_t from, std::size_t to) -> std::vector<LockSite>
{
  static const std::regex outbound(R"([Ll]ock\s*[({]\s*mutex_\s*[,)}]|\bmutex_\s*\.\s*(?:try_)?lock\s*\()");
  static const std::regex inbound(R"([Ll]ock\s*[({][^;{}]*\binboundState_?->mutex\b|\binboundState_?->mutex\s*\.\s*(?:try_)?lock\s*\()");

  std::vector<LockSite> sites;
  const auto collect = [&](const std::regex &pattern, RouterLock lock) -> void
  {
    const auto begin = code.cbegin() + static_cast<std::ptrdiff_t>(from);
    const auto end = code.cbegin() + static_cast<std::ptrdiff_t>(to);
    for (std::sregex_iterator match(begin, end, pattern); match != std::sregex_iterator(); ++match)
    {
      sites.push_back(LockSite {lock, from + static_cast<std::size_t>(match->position(0))});
    }
  };
  collect(outbound, RouterLock::kOutbound);
  collect(inbound, RouterLock::kInbound);
  return sites;
}

auto findRouterFunctions(const std::string &code) -> std::vector<FunctionBody>
{
  static const std::regex definition(R"((?:^|\n)[ \t]*(?:auto[ \t]+)?Router::(~?[A-Za-z_]\w*)[ \t]*\()");

  std::vector<FunctionBody> functions;
  for (std::sregex_iterator match(code.cbegin(), code.cend(), definition); match != std::sregex_iterator(); ++match)
  {
    const std::size_t signatureEnd = static_cast<std::size_t>(match->position(0) + match->length(0));
    const std::size_t open = code.find('{', signatureEnd);
    if (open == std::string::npos)
    {
      continue;
    }
    functions.push_back(FunctionBody {(*match)[1].str(), open, findBlockEnd(code, open + 1)});
  }
  return functions;
}

auto lineOf(const std::string &text, std::size_t position) -> std::size_t
{
  return 1U + static_cast<std::size_t>(std::count(text.cbegin(), text.cbegin() + static_cast<std::ptrdiff_t>(position), '\n'));
}

/// Finds every place where a Router member function acquires one of the two mutexes while
/// the other one is held: directly inside the scope of the first lock, or through a call to a
/// Router member function that (transitively) acquires the other one.
auto analyseRouterLockNesting(std::string_view source) -> LockNestingReport
{
  const std::string code = blankCommentsAndLiterals(source);
  const std::vector<FunctionBody> functions = findRouterFunctions(code);

  std::vector<std::pair<std::string, std::regex>> callPatterns;
  for (const FunctionBody &function : functions)
  {
    const bool known = std::any_of(callPatterns.cbegin(), callPatterns.cend(), [&function](const auto &entry) -> bool { return entry.first == function.name; });
    if (!known && function.name.front() != '~' && function.name != "Router")
    {
      callPatterns.emplace_back(function.name, std::regex("\\b" + function.name + "\\s*\\("));
    }
  }

  std::map<std::string, std::set<RouterLock>> mayAcquire;
  std::map<std::string, std::set<std::string>> calls;
  for (const FunctionBody &function : functions)
  {
    for (const LockSite &site : findLockSites(code, function.begin, function.end))
    {
      mayAcquire[function.name].insert(site.lock);
    }

    const auto begin = code.cbegin() + static_cast<std::ptrdiff_t>(function.begin);
    const auto end = code.cbegin() + static_cast<std::ptrdiff_t>(function.end);
    for (const auto &[callee, pattern] : callPatterns)
    {
      if (callee != function.name && std::regex_search(begin, end, pattern))
      {
        calls[function.name].insert(callee);
      }
    }
  }

  bool grew = true;
  while (grew)
  {
    grew = false;
    for (const auto &[caller, callees] : calls)
    {
      for (const std::string &callee : callees)
      {
        for (const RouterLock lock : std::set<RouterLock>(mayAcquire[callee]))
        {
          grew = mayAcquire[caller].insert(lock).second || grew;
        }
      }
    }
  }

  LockNestingReport report;
  const auto lockName = [](RouterLock lock) -> std::string { return lock == RouterLock::kOutbound ? "Router::mutex_" : "InboundState::mutex"; };
  for (const FunctionBody &function : functions)
  {
    for (const LockSite &site : findLockSites(code, function.begin, function.end))
    {
      (site.lock == RouterLock::kOutbound ? report.outboundSites : report.inboundSites) += 1;
      const RouterLock other = site.lock == RouterLock::kOutbound ? RouterLock::kInbound : RouterLock::kOutbound;
      const std::size_t scopeEnd = findBlockEnd(code, site.position);
      const auto recordNesting = [&](const std::string &how) -> void
      {
        (site.lock == RouterLock::kOutbound ? report.outboundThenInbound : report.inboundThenOutbound) += 1;
        report.nestings.push_back("Router::" + function.name + " (line " + std::to_string(lineOf(code, site.position)) + ") holds " + lockName(site.lock) + " and " + how);
      };

      for (const LockSite &inner : findLockSites(code, site.position, scopeEnd))
      {
        if (inner.lock == other)
        {
          recordNesting("takes " + lockName(other) + " at line " + std::to_string(lineOf(code, inner.position)));
        }
      }

      const auto begin = code.cbegin() + static_cast<std::ptrdiff_t>(site.position);
      const auto end = code.cbegin() + static_cast<std::ptrdiff_t>(scopeEnd);
      for (const auto &[callee, pattern] : callPatterns)
      {
        if (mayAcquire[callee].count(other) != 0 && std::regex_search(begin, end, pattern))
        {
          recordNesting("calls " + callee + "(), which takes " + lockName(other));
        }
      }
    }
  }

  return report;
}

// Positive and negative controls for the nesting analysis.
constexpr std::string_view kNestedThroughCall = R"(
auto Router::outer() -> void
{
  const std::scoped_lock lock(mutex_);
  inner();
}

auto Router::inner() -> void
{
  const std::scoped_lock lock(inboundState_->mutex);
}
)";

constexpr std::string_view kNestedDirectly = R"(
auto Router::both() -> void
{
  const std::scoped_lock lock(inboundState_->mutex);
  {
    const std::scoped_lock outboundLock(mutex_);
  }
}
)";

constexpr std::string_view kSequential = R"(
auto Router::sequential() -> void
{
  {
    const std::scoped_lock lock(inboundState_->mutex);
  }
  {
    const std::scoped_lock lock(mutex_);
  }
  helper();
}

auto Router::helper() -> void
{
  const std::scoped_lock lock(inboundState_->mutex);
}
)";

// ---------------------------------------------------------------------------
// JSON-RPC helpers

auto makeRequest(std::int64_t id, std::string_view method) -> Request
{
  Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = JsonValue::object();
  return request;
}

auto makeSuccess(const RequestId &id) -> Response
{
  SuccessResponse success;
  success.id = id;
  success.result = JsonValue::object();
  return Response {std::move(success)};
}

auto makeReadyFuture(Response response) -> std::future<Response>
{
  std::promise<Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

auto errorCodeOf(const Response &response) -> std::optional<std::int32_t>
{
  if (!std::holds_alternative<ErrorResponse>(response))
  {
    return std::nullopt;
  }
  return std::get<ErrorResponse>(response).error.code;
}

/// Error reports, in arrival order.
class ReportLog
{
public:
  auto record(std::string component) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      components_.push_back(std::move(component));
    }
    changed_.notify_all();
  }

  [[nodiscard]] auto waitForComponent(std::string_view component, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, limit, [this, component]() -> bool { return std::find(components_.cbegin(), components_.cend(), component) != components_.cend(); });
  }

  [[nodiscard]] auto waitForAnyReport(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, limit, [this]() -> bool { return !components_.empty(); });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::string> components_;
};

// ---------------------------------------------------------------------------
// Server side of claim 2: a request whose completion parks a worker of the completion pool

struct ParkGate
{
  std::mutex mutex;
  std::condition_variable changed;
  std::size_t running = 0;
  bool released = false;
};

auto makeParkingServer(const std::shared_ptr<ParkGate> &gate) -> std::shared_ptr<mcp::server::Server>
{
  auto server = mcp::server::Server::create();

  // A tool keeps the tools capability, which the initialize handshake needs.
  mcp::server::ToolDefinition tool;
  tool.name = "noop";
  tool.description = "keeps the tools capability";
  tool.inputSchema = JsonValue::object();
  tool.inputSchema["type"] = "object";
  tool.inputSchema["properties"] = JsonValue::object();
  server->registerTool(std::move(tool), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return {}; });

  server->registerRequestHandler(std::string(kParkMethod),
                                 [gate](const RequestContext &, const Request &request) -> std::future<Response>
                                 {
                                   // A deferred future runs its body inside get(), which the router calls on a
                                   // worker of its completion pool: each parked body holds one worker.
                                   return std::async(std::launch::deferred,
                                                     [gate, id = request.id]() -> Response
                                                     {
                                                       std::unique_lock<std::mutex> lock(gate->mutex);
                                                       ++gate->running;
                                                       gate->changed.notify_all();
                                                       static_cast<void>(gate->changed.wait_for(lock, kParkBound, [&gate]() -> bool { return gate->released; }));
                                                       return makeSuccess(id);
                                                     });
                                 });
  return server;
}

auto completeInitialization(mcp::server::Server &server) -> void
{
  Request initialize;
  initialize.id = std::int64_t {1};
  initialize.method = "initialize";
  initialize.params = JsonValue::object();
  (*initialize.params)["protocolVersion"] = std::string(mcp::kLatestProtocolVersion);
  (*initialize.params)["capabilities"] = JsonValue::object();
  (*initialize.params)["clientInfo"] = JsonValue::object();
  (*initialize.params)["clientInfo"]["name"] = "gap-contracts";
  (*initialize.params)["clientInfo"]["version"] = "1.0.0";
  std::future<Response> answer = server.handleRequest(RequestContext {}, initialize);
  REQUIRE(answer.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(std::holds_alternative<SuccessResponse>(answer.get()));

  Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(RequestContext {}, initialized);
}

/// The default worker count the documentation of `sharedCompletionPool` promises.
auto documentedWorkerCount(const std::string &documentation) -> std::optional<std::size_t>
{
  if (documentation.find("hardware_concurrency") != std::string::npos)
  {
    const unsigned int hardware = std::thread::hardware_concurrency();
    return hardware == 0U ? std::nullopt : std::optional<std::size_t>(hardware);
  }

  static const std::regex count(R"((\d+)\s+(?:worker|thread))");
  std::smatch match;
  if (std::regex_search(documentation, match, count))
  {
    return static_cast<std::size_t>(std::stoul(match[1].str()));
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Token verification (claim 5)

class AcceptingVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest & /*request*/) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    result.authorizationContext.grantedScopes.values = {"mcp:read"};
    return result;
  }
};

// ---------------------------------------------------------------------------
// Client side of claims 6 and 7: where a client's request handler runs

struct HandlerObservations
{
  std::optional<std::thread::id> requestThread;
  std::optional<std::thread::id> notificationThread;
  bool requestReturned = false;
  bool notificationAfterRequest = false;
  bool stopAttempted = false;
  bool stopFinished = false;
  bool stopThrewLogicError = false;
  std::string stopFailure;
};

class HandlerProbe
{
public:
  template<typename Change>
  auto update(Change change) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      change(observations_);
    }
    changed_.notify_all();
  }

  [[nodiscard]] auto snapshot() -> HandlerObservations
  {
    const std::scoped_lock lock(mutex_);
    return observations_;
  }

  template<typename Predicate>
  [[nodiscard]] auto waitUntil(std::chrono::milliseconds limit, Predicate done) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, limit, [this, &done]() -> bool { return done(observations_); });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  HandlerObservations observations_;
};

enum class StopInHandler : std::uint8_t
{
  kNo,
  kYes,
};

auto attemptStop(const std::weak_ptr<Client> &self, HandlerProbe &probe) -> void
{
  const std::shared_ptr<Client> client = self.lock();
  if (!client)
  {
    return;
  }

  probe.update([](HandlerObservations &seen) -> void { seen.stopAttempted = true; });
  bool threwLogicError = false;
  std::string failure;
  try
  {
    client->stop();
  }
  catch (const std::logic_error &error)
  {
    threwLogicError = true;
    failure = error.what();
  }
  catch (const std::exception &error)
  {
    failure = std::string("not a logic_error: ") + error.what();
  }
  probe.update(
    [threwLogicError, &failure](HandlerObservations &seen) -> void
    {
      seen.stopFinished = true;
      seen.stopThrewLogicError = threwLogicError;
      seen.stopFailure = failure;
    });
}

/// The peer sends a request (kWhereMethod) and then a notification (kAfterMethod).
auto registerProbeHandlers(Client &client, const std::weak_ptr<Client> &self, const std::shared_ptr<HandlerProbe> &probe, StopInHandler stopInHandler) -> void
{
  client.registerRequestHandler(std::string(kWhereMethod),
                                [self, probe, stopInHandler](const RequestContext &, const Request &request) -> std::future<Response>
                                {
                                  const std::thread::id here = std::this_thread::get_id();
                                  probe->update([here](HandlerObservations &seen) -> void { seen.requestThread = here; });
                                  if (stopInHandler == StopInHandler::kYes)
                                  {
                                    attemptStop(self, *probe);
                                  }
                                  probe->update([](HandlerObservations &seen) -> void { seen.requestReturned = true; });
                                  return makeReadyFuture(makeSuccess(request.id));
                                });
  client.registerNotificationHandler(std::string(kAfterMethod),
                                     [probe](const RequestContext &, const Notification &) -> void
                                     {
                                       const std::thread::id here = std::this_thread::get_id();
                                       probe->update(
                                         [here](HandlerObservations &seen) -> void
                                         {
                                           seen.notificationThread = here;
                                           seen.notificationAfterRequest = seen.requestReturned;
                                         });
                                     });
}

auto peerRequestJson() -> JsonValue
{
  JsonValue request = JsonValue::object();
  request["jsonrpc"] = "2.0";
  request["id"] = "peer-1";
  request["method"] = std::string(kWhereMethod);
  request["params"] = JsonValue::object();
  return request;
}

auto peerNotificationJson() -> JsonValue
{
  JsonValue notification = JsonValue::object();
  notification["jsonrpc"] = "2.0";
  notification["method"] = std::string(kAfterMethod);
  notification["params"] = JsonValue::object();
  return notification;
}

#if !defined(_WIN32)
/// A scripted stdio peer: the shell writes the request and the notification, then reads and
/// discards what the client writes until the client closes its stdin.
auto scriptedStdioPeer() -> mcp::transport::StdioClientOptions
{
  mcp::transport::StdioClientOptions options;
  options.executablePath = "/bin/sh";
  options.arguments = {
    "-c",
    "printf '%s\\n' '" + peerRequestJson().to_string() + "' '" + peerNotificationJson().to_string() + "'; while read -r line; do :; done",
  };
  return options;
}
#endif

enum class PeerRequestRoute : std::uint8_t
{
  kPostResponse,  // in the SSE response to the client's POST of `ping`
  kListenStream,  // on the client's GET listen stream
};

struct ScriptedHttpPeer
{
  std::mutex mutex;
  bool listenServed = false;
  std::size_t answersReceived = 0;
};

auto sseEvent(const JsonValue &message) -> std::string
{
  return "data: " + message.to_string() + "\n\n";
}

auto legacyInitializeResponse(const JsonValue &id) -> mcp_http::ServerResponse
{
  JsonValue envelope = JsonValue::object();
  envelope["jsonrpc"] = "2.0";
  envelope["id"] = id;
  envelope["result"] = JsonValue::object();
  envelope["result"]["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  envelope["result"]["capabilities"] = JsonValue::object();
  envelope["result"]["serverInfo"] = JsonValue::object();
  envelope["result"]["serverInfo"]["name"] = "gap-contracts-peer";
  envelope["result"]["serverInfo"]["version"] = "1.0.0";

  mcp_http::ServerResponse response;
  response.statusCode = 200;
  mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(response.headers, mcp_http::kHeaderMcpSessionId, "gap-contracts-session");
  response.body = envelope.to_string();
  return response;
}

/// A scripted HTTP peer behind the client's request executor (no network).
auto scriptedHttpExecutor(const std::shared_ptr<ScriptedHttpPeer> &peer, PeerRequestRoute route) -> mcp_http::StreamableHttpClient::RequestExecutor
{
  return [peer, route](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    if (request.method == mcp_http::ServerRequestMethod::kDelete)
    {
      response.statusCode = 200;
      return response;
    }

    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      bool serveListen = false;
      {
        const std::scoped_lock lock(peer->mutex);
        serveListen = route == PeerRequestRoute::kListenStream && !peer->listenServed;
        peer->listenServed = peer->listenServed || serveListen;
      }
      if (!serveListen)
      {
        response.statusCode = 405;
        return response;
      }

      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      response.body = sseEvent(peerRequestJson()) + sseEvent(peerNotificationJson());
      return response;
    }

    const JsonValue body = JsonValue::parse(request.body);
    if (!body.contains("method"))
    {
      const std::scoped_lock lock(peer->mutex);
      ++peer->answersReceived;
      response.statusCode = 202;
      return response;
    }

    const std::string method = body["method"].as<std::string>();
    if (method == "initialize")
    {
      return legacyInitializeResponse(body["id"]);
    }

    if (method == "ping" && body.contains("id"))
    {
      JsonValue reply = JsonValue::object();
      reply["jsonrpc"] = "2.0";
      reply["id"] = body["id"];
      reply["result"] = JsonValue::object();
      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      const std::string carried = route == PeerRequestRoute::kPostResponse ? sseEvent(peerRequestJson()) + sseEvent(peerNotificationJson()) : std::string();
      response.body = carried + sseEvent(reply);
      return response;
    }

    response.statusCode = 202;
    return response;
  };
}

auto connectScriptedHttp(Client &client, const std::shared_ptr<ScriptedHttpPeer> &peer, PeerRequestRoute route) -> void
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = route == PeerRequestRoute::kListenStream;
  options.defaultRetryMilliseconds = 1;
  client.connectHttp(std::move(options), scriptedHttpExecutor(peer, route));
}

auto initializes(Client &client) -> bool
{
  std::future<Response> answer = client.initialize();
  return answer.wait_for(kMustHappen) == std::future_status::ready && std::holds_alternative<SuccessResponse>(answer.get());
}

struct PingOutcome
{
  std::mutex mutex;
  std::optional<std::thread::id> callerThread;
  std::string failure;
};

/// Sends `ping` on a thread of its own, the "application thread" of the case. Returns false
/// when the call did not return in time (the thread is then detached and still running).
auto pingFromApplicationThread(const std::shared_ptr<Client> &client, const std::shared_ptr<PingOutcome> &outcome) -> bool
{
  return cm_support::completesWithin(kMustHappen,
                                     [client, outcome]() -> void
                                     {
                                       {
                                         const std::scoped_lock lock(outcome->mutex);
                                         outcome->callerThread = std::this_thread::get_id();
                                       }
                                       try
                                       {
                                         std::future<Response> answer = client->sendRequest("ping", JsonValue::object());
                                         if (answer.wait_for(kMustHappen) != std::future_status::ready)
                                         {
                                           const std::scoped_lock lock(outcome->mutex);
                                           outcome->failure = "ping got no answer";
                                         }
                                       }
                                       catch (const std::exception &error)
                                       {
                                         const std::scoped_lock lock(outcome->mutex);
                                         outcome->failure = error.what();
                                       }
                                     });
}

auto callerThreadOf(const std::shared_ptr<PingOutcome> &outcome) -> std::optional<std::thread::id>
{
  const std::scoped_lock lock(outcome->mutex);
  return outcome->callerThread;
}

/// A runtime with a single handler thread, and that thread's id: a handler that sees this id ran
/// on the handler executor.
struct OneHandlerThreadRuntime
{
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  std::thread::id handlerThread;
};

auto oneHandlerThreadRuntime() -> OneHandlerThreadRuntime
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  options.handlerThreads = 1;
  options.blockingThreads = 1;

  OneHandlerThreadRuntime result;
  result.runtime = mcp::runtime::Runtime::create(options);
  std::promise<std::thread::id> handlerThread;
  boost::asio::post(result.runtime->handlerExecutor(), [&handlerThread]() -> void { handlerThread.set_value(std::this_thread::get_id()); });
  result.handlerThread = handlerThread.get_future().get();
  return result;
}

auto clientOn(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> std::shared_ptr<Client>
{
  mcp::lifecycle::session::SessionOptions options;
  options.runtime = runtime;
  return Client::create(std::move(options));
}

/// True once the scripted HTTP peer has received the client's answer to its request.
auto receivesAnswer(const std::shared_ptr<ScriptedHttpPeer> &peer) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
  for (;;)
  {
    {
      const std::scoped_lock lock(peer->mutex);
      if (peer->answersReceived == 1U)
      {
        return true;
      }
    }
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {1});
  }
}

// ---------------------------------------------------------------------------
// Compile-time probe for claim 1

template<typename T, typename = void>
struct HasThreadingMember : std::false_type
{
};

template<typename T>
struct HasThreadingMember<T, std::void_t<decltype(std::declval<T &>().threading)>> : std::true_type
{
};

struct ProbeWithThreading
{
  int threading = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// Claim 1: include/mcp/client/client.hpp names SessionOptions::threading.

TEST_CASE("contracts: client.hpp names no SessionOptions member that does not exist", "[concurrency][gap][GAP-N-601]")
{
  // The probe finds a member called `threading` where there is one.
  STATIC_REQUIRE(HasThreadingMember<ProbeWithThreading>::value);

  const bool memberExists = HasThreadingMember<mcp::lifecycle::session::SessionOptions>::value;
  const bool statementPresent = requireSource("include/mcp/client/client.hpp").find("SessionOptions::threading") != std::string::npos;
  CAPTURE(statementPresent, memberExists);
  CHECK_FALSE((statementPresent && !memberExists));
}

// ---------------------------------------------------------------------------
// Claim 2: the runner option documents hardware_concurrency default completion workers.

TEST_CASE("contracts: a runner without a shared completion pool runs as many request completions at once as its options document", "[concurrency][gap][GAP-P-601]")
{
  const std::optional<std::string> documentation = docCommentAbove(requireSource("include/mcp/server/streamable_http_server_runner_options.hpp"), "sharedCompletionPool;");
  REQUIRE(documentation.has_value());
  INFO("documentation of sharedCompletionPool: " << *documentation);
  const std::optional<std::size_t> documented = documentedWorkerCount(*documentation);
  REQUIRE(documented.has_value());
  const std::size_t documentedWorkers = *documented;

  const auto gate = std::make_shared<ParkGate>();
  const auto createdMutex = std::make_shared<std::mutex>();
  const auto created = std::make_shared<std::vector<std::shared_ptr<mcp::server::Server>>>();
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  mcp::server::StreamableHttpServerRunner runner(
    [gate, createdMutex, created]() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = makeParkingServer(gate);
      const std::scoped_lock lock(*createdMutex);
      created->push_back(server);
      return server;
    },
    std::move(options));

  // start() builds the first server through the factory and hands it the runner's pools.
  runner.start();
  std::shared_ptr<mcp::server::Server> server;
  {
    const std::scoped_lock lock(*createdMutex);
    REQUIRE(created->size() == 1U);
    server = created->front();
  }
  completeInitialization(*server);

  std::vector<std::future<Response>> answers;
  answers.reserve(documentedWorkers);
  for (std::size_t index = 0; index < documentedWorkers; ++index)
  {
    answers.push_back(server->handleRequest(RequestContext {}, makeRequest(kFirstParkedRequestId + static_cast<std::int64_t>(index), kParkMethod)));
  }

  bool allRunning = false;
  std::size_t runningAtOnce = 0;
  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    allRunning = gate->changed.wait_for(lock, kMustHappen, [&gate, documentedWorkers]() -> bool { return gate->running >= documentedWorkers; });
    runningAtOnce = gate->running;
    gate->released = true;
  }
  gate->changed.notify_all();

  bool allAnswered = true;
  for (std::future<Response> &answer : answers)
  {
    allAnswered = allAnswered && answer.wait_for(kMustHappen) == std::future_status::ready && std::holds_alternative<SuccessResponse>(answer.get());
  }
  runner.stop();

  CAPTURE(documentedWorkers, runningAtOnce);
  CHECK(allRunning);
  CHECK(allAnswered);
}

TEST_CASE("contracts: the runner options do not promise hardware_concurrency completion workers while the runner uses a fixed count", "[concurrency][gap][GAP-N-602]")
{
  const std::optional<std::string> documentation = docCommentAbove(requireSource("include/mcp/server/streamable_http_server_runner_options.hpp"), "sharedCompletionPool;");
  REQUIRE(documentation.has_value());
  const bool statementPresent = documentation->find("hardware_concurrency") != std::string::npos;

  const std::string runner = blankCommentsAndLiterals(requireSource("src/server/streamable_http_runner.cpp"));
  std::smatch constant;
  const bool constantDefined = std::regex_search(runner, constant, std::regex(R"(kDefaultSharedCompletionWorkerCount\s*=\s*(\d+))"));
  const bool poolFromConstant = std::regex_search(runner, std::regex(R"(make_shared\s*<\s*boost::asio::thread_pool\s*>\s*\(\s*kDefaultSharedCompletionWorkerCount\s*\))"));
  const bool runnerAsksHardware = runner.find("hardware_concurrency") != std::string::npos;
  const std::string fixedCount = constantDefined ? constant[1].str() : std::string("none");
  const bool factHolds = constantDefined && poolFromConstant && !runnerAsksHardware;

  INFO("documentation of sharedCompletionPool: " << *documentation);
  CAPTURE(statementPresent, fixedCount, poolFromConstant, runnerAsksHardware);
  CHECK_FALSE((statementPresent && factHolds));
}

// ---------------------------------------------------------------------------
// Claim 3: include/mcp/jsonrpc/router.hpp documents a lock order for the two router mutexes:
// "when both are needed: acquire outbound mutex first, then inbound state mutex". The rule is
// conditional and no router path breaks it, so it is not stale. This guard keeps it that way:
// while the rule is documented, no router path takes the outbound mutex inside the inbound one.

TEST_CASE("contracts: no router code path takes the outbound mutex while it holds the inbound state mutex", "[concurrency][gap][GAP-N-603]")
{
  // The analysis tells nested acquisitions from sequential ones.
  REQUIRE(analyseRouterLockNesting(kNestedThroughCall).outboundThenInbound == 1U);
  REQUIRE(analyseRouterLockNesting(kNestedDirectly).inboundThenOutbound == 1U);
  REQUIRE(analyseRouterLockNesting(kSequential).nestings.empty());

  const LockNestingReport router = analyseRouterLockNesting(requireSource("src/jsonrpc/router.cpp"));
  for (const std::string &nesting : router.nestings)
  {
    UNSCOPED_INFO(nesting);
  }

  const bool statementPresent =
    normalizedProse(requireSource("include/mcp/jsonrpc/router.hpp")).find("acquire outbound mutex first, then inbound state mutex") != std::string::npos;
  const std::size_t outboundSites = router.outboundSites;
  const std::size_t inboundSites = router.inboundSites;
  const std::size_t outboundThenInbound = router.outboundThenInbound;
  const std::size_t inboundThenOutbound = router.inboundThenOutbound;
  CAPTURE(statementPresent, outboundSites, inboundSites, outboundThenInbound, inboundThenOutbound);
  if (statementPresent)
  {
    // The scan sees both documented mutexes, so a pass is not the result of an empty scan.
    REQUIRE(outboundSites > 0U);
    REQUIRE(inboundSites > 0U);
  }
  // doc router.hpp:63-64: outbound first, then inbound state.
  CHECK_FALSE((statementPresent && inboundThenOutbound > 0U));
}

// ---------------------------------------------------------------------------
// Claim 4: router.hpp promises exception boundaries for work posted to its pools.

TEST_CASE("contracts: a request handler failure on the router completion pool becomes a -32603 response and an error report", "[concurrency][gap][GAP-P-602]")
{
  const auto reports = std::make_shared<ReportLog>();
  mcp::jsonrpc::RouterOptions options;
  options.errorReporter = [reports](const mcp::sdk::ErrorEvent &event) -> void { reports->record(std::string(event.component())); };
  mcp::jsonrpc::Router router(options);

  const auto failedOn = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> failedOnThread = failedOn->get_future();
  router.registerRequestHandler("test/fail",
                                [failedOn](const RequestContext &, const Request &) -> std::future<Response>
                                {
                                  // The deferred body runs inside get(), on a worker of the completion pool.
                                  return std::async(std::launch::deferred,
                                                    [failedOn]() -> Response
                                                    {
                                                      failedOn->set_value(std::this_thread::get_id());
                                                      throw std::runtime_error("handler failed on a completion worker");
                                                    });
                                });

  std::future<Response> answer = router.dispatchRequest(RequestContext {}, makeRequest(7, "test/fail"));
  REQUIRE(answer.wait_for(kMustHappen) == std::future_status::ready);
  const std::optional<std::int32_t> code = errorCodeOf(answer.get());
  REQUIRE(code.has_value());
  CHECK(*code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError));
  CHECK(reports->waitForComponent("Router::dispatchRequest", kMustHappen));
  REQUIRE(failedOnThread.wait_for(kMustHappen) == std::future_status::ready);
  CHECK(failedOnThread.get() != std::this_thread::get_id());
}

TEST_CASE("contracts: an exception on the router timeout pool is contained and the next timeout still fires", "[concurrency][gap][GAP-P-603]")
{
  const auto reports = std::make_shared<ReportLog>();
  mcp::jsonrpc::RouterOptions options;
  // The reporter fails as well: the boundary has to contain that exception too.
  options.errorReporter = [reports](const mcp::sdk::ErrorEvent &event) -> void
  {
    reports->record(std::string(event.component()));
    throw std::runtime_error("error reporter failed");
  };
  mcp::jsonrpc::Router router(options);

  // The request goes out; the cancellation the timeout sends cannot be written, so the timeout
  // handler calls the (throwing) reporter on the timeout worker.
  router.setOutboundMessageSender(
    [](const RequestContext &, Message message) -> void
    {
      if (std::holds_alternative<Notification>(message))
      {
        throw std::runtime_error("cancellation cannot be written");
      }
    });

  mcp::jsonrpc::OutboundRequestOptions timing;
  timing.timeout = std::chrono::milliseconds(20);
  std::future<Response> first = router.sendRequest(RequestContext {}, makeRequest(1, "test/unanswered"), timing);
  REQUIRE(first.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(errorCodeOf(first.get()).has_value());

  // The throwing reporter was reached on the timeout worker (doc router_options.hpp:19: background
  // failures are reported). Its exception must not escape the worker: the next timeout still fires.
  CHECK(reports->waitForAnyReport(kMustHappen));

  std::future<Response> second = router.sendRequest(RequestContext {}, makeRequest(2, "test/unanswered"), timing);
  REQUIRE(second.wait_for(kMustHappen) == std::future_status::ready);
  const Response secondResponse = second.get();
  REQUIRE(std::holds_alternative<ErrorResponse>(secondResponse));
  CHECK(std::get<ErrorResponse>(secondResponse).error.message == "Request timed out.");
}

// ---------------------------------------------------------------------------
// Claim 5: "A task the executor drops refuses the token" (oauth_server_authorization_options.hpp)
// and "dropped it, which throws through the packaged future" (streamable_http_server_authorization.cpp).

TEST_CASE("contracts: StreamableHttpServer::handleRequest refuses the token when the verification executor drops the task", "[concurrency][gap][GAP-N-604]")
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<AcceptingVerifier>();
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.protectedResourceMetadata.scopesSupported.values = {"mcp:read"};
  authorization.defaultRequiredScopes.values = {"mcp:read"};
  // The executor destroys every task without running it.
  authorization.tokenVerificationExecutor = [](std::function<void()> task) -> void { static_cast<void>(task); };

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = std::move(authorization);
  const auto server = std::make_shared<mcp_http::StreamableHttpServer>(options);
  server->setRequestHandler(
    [](const RequestContext &, const Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.response = makeSuccess(request.id);
      return result;
    });

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = mcp::jsonrpc::serializeMessage(Message {makeRequest(3, "ping")});
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer token-a");

  const auto status = std::make_shared<std::promise<int>>();
  std::future<int> answeredStatus = status->get_future();
  const bool returned = cm_support::completesWithin(kMustHappen, [server, request, status]() -> void { status->set_value(server->handleRequest(request).statusCode); });
  if (!returned)
  {
    cm_support::failAndAbandon("StreamableHttpServer::handleRequest still waits for a verification task its executor dropped");
  }
  CHECK(answeredStatus.get() == 401);
}

TEST_CASE("contracts: the verifyBlocking comment does not claim a dropped task throws through the packaged future", "[concurrency][gap][GAP-N-605]")
{
  const std::string source = requireSource("src/transport/http/streamable_http_server_authorization.cpp");
  const bool statementPresent = normalizedProse(source).find("which throws through the packaged future") != std::string::npos;
  // The executor's closure captures the packaged task by reference, so destroying the closure
  // leaves the task, and with it the promise, intact.
  const bool capturesTaskByReference = std::regex_search(blankCommentsAndLiterals(source), std::regex(R"(tokenVerificationExecutor\s*\(\s*\[\s*&task\s*\])"));
  CAPTURE(statementPresent, capturesTaskByReference);
  CHECK_FALSE((statementPresent && capturesTaskByReference));
}

// ---------------------------------------------------------------------------
// Claim 6: client.hpp: "stop() - Thread-safe, idempotent".

TEST_CASE("contracts: Client::stop() from a stdio client's request handler returns without throwing", "[concurrency][gap][GAP-N-606]")
{
#if defined(_WIN32)
  SKIP("the scripted stdio peer is a POSIX shell script");
#else
  const auto probe = std::make_shared<HandlerProbe>();
  const std::shared_ptr<Client> client = Client::create();
  registerProbeHandlers(*client, client, probe, StopInHandler::kYes);
  client->connectStdio(scriptedStdioPeer());
  client->start();

  const bool finished = probe->waitUntil(kMustHappen, [](const HandlerObservations &seen) -> bool { return seen.stopFinished; });
  const HandlerObservations seen = probe->snapshot();
  if (!finished && seen.stopAttempted)
  {
    cm_support::failAndAbandon("Client::stop() called in a stdio client's request handler did not return");
  }
  REQUIRE(seen.stopAttempted);

  INFO("Client::stop() in the handler: " << seen.stopFailure);
  CHECK_FALSE(seen.stopThrewLogicError);
  CHECK(seen.stopFailure.empty());
  client->stop();
#endif
}

TEST_CASE("contracts: Client::stop() from an HTTP client's request handler returns without throwing", "[concurrency][gap][GAP-N-607]")
{
  const auto probe = std::make_shared<HandlerProbe>();
  const auto peer = std::make_shared<ScriptedHttpPeer>();
  const std::shared_ptr<Client> client = Client::create();
  registerProbeHandlers(*client, client, probe, StopInHandler::kYes);
  connectScriptedHttp(*client, peer, PeerRequestRoute::kPostResponse);
  client->start();
  REQUIRE(initializes(*client));

  const auto ping = std::make_shared<PingOutcome>();
  if (!pingFromApplicationThread(client, ping))
  {
    cm_support::failAndAbandon("the ping whose response carried a request to a handler that calls Client::stop() did not return");
  }
  // The handler runs on the handler executor, so the ping may return before it does.
  const bool finished = probe->waitUntil(kMustHappen, [](const HandlerObservations &observed) -> bool { return observed.stopFinished; });
  const HandlerObservations seen = probe->snapshot();
  if (!finished && seen.stopAttempted)
  {
    cm_support::failAndAbandon("Client::stop() called in an HTTP client's request handler did not return");
  }
  REQUIRE(seen.stopAttempted);

  INFO("Client::stop() in the handler: " << seen.stopFailure);
  CHECK_FALSE(seen.stopThrewLogicError);
  CHECK(seen.stopFailure.empty());
  client->stop();
}

// ---------------------------------------------------------------------------
// Claim 7: where a client's handlers run (plan decision D4, row CM-03): on the handler executor of
// the client's runtime, whichever thread delivered the message.

TEST_CASE("contracts: a stdio client's request and notification handlers run on the handler executor", "[concurrency][gap][GAP-P-604]")
{
#if defined(_WIN32)
  SUCCEED("POSIX only: the scripted stdio peer is a shell script");
#else
  const OneHandlerThreadRuntime threads = oneHandlerThreadRuntime();
  const auto probe = std::make_shared<HandlerProbe>();
  const std::shared_ptr<Client> client = clientOn(threads.runtime);
  registerProbeHandlers(*client, client, probe, StopInHandler::kNo);
  client->connectStdio(scriptedStdioPeer());
  client->start();

  REQUIRE(probe->waitUntil(kMustHappen, [](const HandlerObservations &observed) -> bool { return observed.requestThread.has_value() && observed.notificationThread.has_value(); }));
  const HandlerObservations seen = probe->snapshot();
  REQUIRE(seen.requestThread.has_value());
  REQUIRE(seen.notificationThread.has_value());

  // The reader thread belongs to the transport, not to the runtime.
  CHECK(*seen.requestThread == threads.handlerThread);
  CHECK(*seen.notificationThread == threads.handlerThread);
  client->stop();
#endif
}

TEST_CASE("contracts: an HTTP client's handlers for messages in a POST response run on the handler executor, not on the caller's thread", "[concurrency][gap][GAP-P-605]")
{
  const OneHandlerThreadRuntime threads = oneHandlerThreadRuntime();
  const auto probe = std::make_shared<HandlerProbe>();
  const auto peer = std::make_shared<ScriptedHttpPeer>();
  const std::shared_ptr<Client> client = clientOn(threads.runtime);
  registerProbeHandlers(*client, client, probe, StopInHandler::kNo);
  connectScriptedHttp(*client, peer, PeerRequestRoute::kPostResponse);
  client->start();
  REQUIRE(initializes(*client));

  const auto ping = std::make_shared<PingOutcome>();
  REQUIRE(pingFromApplicationThread(client, ping));
  REQUIRE(probe->waitUntil(kMustHappen, [](const HandlerObservations &observed) -> bool { return observed.requestThread.has_value() && observed.notificationThread.has_value(); }));
  const std::optional<std::thread::id> callerThread = callerThreadOf(ping);
  const HandlerObservations seen = probe->snapshot();
  REQUIRE(callerThread.has_value());
  REQUIRE(seen.requestThread.has_value());
  REQUIRE(seen.notificationThread.has_value());

  // The application thread that sent `ping` read the response that carried both messages. It ran
  // neither handler, and the peer still gets the answer to its request.
  CHECK(*callerThread != threads.handlerThread);
  CHECK(*seen.requestThread == threads.handlerThread);
  CHECK(*seen.notificationThread == threads.handlerThread);
  CHECK(receivesAnswer(peer));
  client->stop();
}

TEST_CASE("contracts: an HTTP client's handlers for messages on the GET listen stream run on the handler executor", "[concurrency][gap][GAP-P-606]")
{
  const OneHandlerThreadRuntime threads = oneHandlerThreadRuntime();
  const auto probe = std::make_shared<HandlerProbe>();
  const auto peer = std::make_shared<ScriptedHttpPeer>();
  const std::shared_ptr<Client> client = clientOn(threads.runtime);
  registerProbeHandlers(*client, client, probe, StopInHandler::kNo);
  connectScriptedHttp(*client, peer, PeerRequestRoute::kListenStream);
  client->start();
  REQUIRE(initializes(*client));

  REQUIRE(probe->waitUntil(kMustHappen, [](const HandlerObservations &observed) -> bool { return observed.requestThread.has_value() && observed.notificationThread.has_value(); }));
  const HandlerObservations seen = probe->snapshot();
  REQUIRE(seen.requestThread.has_value());
  REQUIRE(seen.notificationThread.has_value());

  // The thread that reads the listen stream belongs to the transport, not to the runtime.
  CHECK(*seen.requestThread == threads.handlerThread);
  CHECK(*seen.notificationThread == threads.handlerThread);
  CHECK(receivesAnswer(peer));
  client->stop();
}

TEST_CASE("contracts: the handler contracts do not promise the router/I/O thread to a handler that runs on the caller's thread", "[concurrency][gap][GAP-N-608]")
{
  bool statementPresent = false;
  std::string whereStated;
  for (const std::string_view header : {"include/mcp/jsonrpc/handler_types.hpp", "include/mcp/jsonrpc/router.hpp", "include/mcp/client/client.hpp"})
  {
    if (requireSource(header).find("router/I/O thread") != std::string::npos)
    {
      statementPresent = true;
      whereStated += std::string(whereStated.empty() ? "" : ", ") + std::string(header);
    }
  }

  const auto probe = std::make_shared<HandlerProbe>();
  const auto peer = std::make_shared<ScriptedHttpPeer>();
  const std::shared_ptr<Client> client = Client::create();
  registerProbeHandlers(*client, client, probe, StopInHandler::kNo);
  connectScriptedHttp(*client, peer, PeerRequestRoute::kPostResponse);
  client->start();
  REQUIRE(initializes(*client));

  const auto ping = std::make_shared<PingOutcome>();
  REQUIRE(pingFromApplicationThread(client, ping));
  REQUIRE(probe->waitUntil(kMustHappen, [](const HandlerObservations &observed) -> bool { return observed.requestThread.has_value(); }));
  const std::optional<std::thread::id> callerThread = callerThreadOf(ping);
  const HandlerObservations seen = probe->snapshot();
  REQUIRE(callerThread.has_value());
  REQUIRE(seen.requestThread.has_value());
  client->stop();

  // An application thread inside Client::sendRequest is neither a router thread nor an I/O thread.
  const bool handlerRanOnCallerThread = *seen.requestThread == *callerThread;
  CAPTURE(statementPresent, whereStated, handlerRanOnCallerThread);
  CHECK_FALSE((statementPresent && handlerRanOnCallerThread));
}
