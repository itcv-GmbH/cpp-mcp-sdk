// The bounded name resolution and HTTP exchange that the discovery, token and registration
// requests share, and the dynamic client registrations that wait for one in flight.
//
// No case touches the network: lookups are scripted or numeric, DNS hooks answer at once, and
// the only sockets are loopback ones the case owns.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/detail/cancel_source.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/transport/http/http_client_address_blocked_error.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

#include "auth/bounded_exchange.hpp"
#include "runtime/runtime_io_access.hpp"

#if !defined(_WIN32)
#  include <poll.h>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <mach-o/dyld.h>
#  endif
extern char **environ;  // NOLINT(readability-redundant-declaration) - POSIX: the environment passed to posix_spawn
#endif

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace auth = mcp::auth;
namespace bounded = mcp::auth::detail;
namespace http = mcp::transport::http;
using Clock = std::chrono::steady_clock;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {5000};
/// Margin allowed on top of a deadline or a stop before the call has returned.
constexpr std::chrono::milliseconds kBound {2000};
/// A deadline the cases wait out.
constexpr std::chrono::milliseconds kShortTimeout {300};
/// A deadline no case reaches: the call must end by something else.
constexpr std::chrono::milliseconds kLongTimeout {60000};
/// Safety net of every wait inside a scripted hook; the cases release them long before.
constexpr std::chrono::milliseconds kPeerSafety {30000};

constexpr std::string_view kIssuer = "https://auth.example.com";

/// One-shot latch with bounded waits.
class Latch
{
public:
  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return open_; });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  bool open_ = false;
};

/// A call on its own thread; the destructor waits a bounded time for it, then joins it.
class BackgroundCall
{
public:
  explicit BackgroundCall(std::function<void()> call)
    : done_(std::make_shared<Latch>())
  {
    thread_ = std::thread(
      [done = done_, call = std::move(call)]() -> void
      {
        call();
        done->open();
      });
  }

  ~BackgroundCall()
  {
    static_cast<void>(done_->waitFor(kPeerSafety));
    thread_.join();
  }

  BackgroundCall(const BackgroundCall &) = delete;
  BackgroundCall(BackgroundCall &&) = delete;
  auto operator=(const BackgroundCall &) -> BackgroundCall & = delete;
  auto operator=(BackgroundCall &&) -> BackgroundCall & = delete;

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool { return done_->waitFor(limit); }

private:
  std::shared_ptr<Latch> done_;
  std::thread thread_;
};

/// Counts what the callers of a case report, and lets a caller wait until all have.
class Tally
{
public:
  auto add(bool success, const std::string &note) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      ++count_;
      successes_ += success ? 1 : 0;
      if (!success)
      {
        notes_ += note + "; ";
      }
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto waitFor(int count, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this, count]() -> bool { return count_ >= count; });
  }

  [[nodiscard]] auto successes() -> int
  {
    const std::scoped_lock lock(mutex_);
    return successes_;
  }

  [[nodiscard]] auto notes() -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return notes_;
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int count_ = 0;
  int successes_ = 0;
  std::string notes_;
};

/// A system resolver that stalls: every lookup holds its thread until the stall is released (at
/// the latest after kPeerSafety), then answers 192.0.2.1.
struct Stall
{
  Tally started;
  Latch release;
};

auto stalledLookup(const std::shared_ptr<Stall> &stall) -> bounded::HostLookup
{
  return [stall](const std::string & /*host*/) -> std::vector<std::string>
  {
    stall->started.add(true, {});
    static_cast<void>(stall->release.waitFor(kPeerSafety));
    return {"192.0.2.1"};
  };
}

/// Opens the release of @p stall when it is destroyed: declared after the calls that wait for
/// the stall, it releases them before they are joined, also when a REQUIRE fails.
auto releaseOnExit(const std::shared_ptr<Stall> &stall) -> std::shared_ptr<void>
{
  return {nullptr, [stall](void *) -> void { stall->release.open(); }};
}

/// What a call of a bounded operation ended with.
struct Ending
{
  std::optional<bounded::BoundedFailure> failure;
  std::string error;
  Clock::duration took {};
};

template<typename Call>
auto endingOf(Call &&call) -> Ending
{
  Ending ending;
  const Clock::time_point began = Clock::now();
  try
  {
    static_cast<void>(call());
    ending.error = "<returned>";
  }
  catch (const bounded::BoundedOperationError &error)
  {
    ending.failure = error.failure();
    ending.error = error.what();
  }
  catch (const std::exception &error)
  {
    ending.error = error.what();
  }
  ending.took = Clock::now() - began;
  return ending;
}

auto milliseconds(Clock::duration duration) -> std::int64_t
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

/// Where the shutdown of a runtime is called from.
enum class ShutdownFrom : std::uint8_t
{
  /// A thread of the application: the shutdown joins the runtime's threads.
  kOutside,
  /// A thread of the runtime: the shutdown returns at once and leaves its threads to be reaped.
  kRuntimeThread,
};

/// How a lookup that a task on a runtime's blocking pool asked for, and the shutdown of that
/// runtime, ended (see lookUpAcrossShutdown()).
struct LookupAtShutdown
{
  /// The task's lookup started before the shutdown.
  bool lookupStarted = false;
  bool shutdownReturned = false;
  bool taskReturned = false;
  /// Set when the task returned.
  Ending task;
};

/// Stalls a lookup on every lookup thread of a new runtime. A task on its blocking pool then
/// looks a host up with @p taskTimeout, and its lookup stalls as well. The runtime is shut down
/// from @p from, the stalls are released once it is shut down, and the shutdown and the task are
/// each given kBound to return after that.
auto lookUpAcrossShutdown(std::chrono::milliseconds taskTimeout, ShutdownFrom from) -> LookupAtShutdown
{
  constexpr int kLookupThreads = static_cast<int>(mcp::runtime::RuntimeIoAccess::kLookupThreads);
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto stall = std::make_shared<Stall>();

  bounded::HostResolution stalled;
  stalled.timeout = kLongTimeout;
  stalled.runtime = runtime;
  stalled.lookup = stalledLookup(stall);
  std::vector<std::unique_ptr<BackgroundCall>> stalledCalls;
  std::optional<BackgroundCall> outsideShutdown;
  // Released before the calls are joined, also when a REQUIRE fails.
  const auto release = releaseOnExit(stall);
  for (int call = 0; call < kLookupThreads; ++call)
  {
    stalledCalls.push_back(std::make_unique<BackgroundCall>(
      [stalled]() -> void
      {
        static_cast<void>(endingOf([&stalled]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", stalled); }));
      }));
  }
  REQUIRE(stall->started.waitFor(kLookupThreads, kMustHappen));

  bounded::HostResolution own = stalled;
  own.timeout = taskTimeout;
  const auto task = std::make_shared<Ending>();
  const auto taskDone = std::make_shared<Latch>();
  boost::asio::post(runtime->blockingExecutor(),
                    [own, task, taskDone]() -> void
                    {
                      *task = endingOf([&own]() -> std::vector<std::string> { return bounded::resolveHost("task.example.com", own); });
                      taskDone->open();
                    });

  LookupAtShutdown outcome;
  // kBound only limits how long the case waits for the lookup to start.
  outcome.lookupStarted = stall->started.waitFor(kLookupThreads + 1, kBound);

  const auto shutdownDone = std::make_shared<Latch>();
  const auto shutDown = [runtime, shutdownDone]() -> void
  {
    runtime->shutdown();
    shutdownDone->open();
  };
  if (from == ShutdownFrom::kOutside)
  {
    outsideShutdown.emplace(shutDown);
  }
  else
  {
    boost::asio::post(runtime->handlerExecutor(), shutDown);
  }
  const Clock::time_point limit = Clock::now() + kMustHappen;
  while (!runtime->isShutdown() && Clock::now() < limit)
  {
    std::this_thread::yield();
  }
  REQUIRE(runtime->isShutdown());
  stall->release.open();

  outcome.shutdownReturned = shutdownDone->waitFor(kBound);
  outcome.taskReturned = taskDone->waitFor(kBound);
  if (outcome.taskReturned)
  {
    outcome.task = *task;
  }
  return outcome;
}

/// A loopback peer for one connection. It accepts it, and then answers @p reply once the request
/// header has arrived, or never when @p reply is empty; it records the accept and the client
/// closing the connection.
class LoopbackPeer
{
public:
  explicit LoopbackPeer(std::string reply = {})
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , socket_(io_)
    , reply_(std::move(reply))
    , url_("http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()) + "/document")
  {
    acceptor_.async_accept(socket_, [this](const boost::system::error_code &error) -> void { onAccepted(error); });
    thread_ = std::thread([this]() -> void { io_.run(); });
  }

  ~LoopbackPeer()
  {
    io_.stop();
    thread_.join();
  }

  LoopbackPeer(const LoopbackPeer &) = delete;
  LoopbackPeer(LoopbackPeer &&) = delete;
  auto operator=(const LoopbackPeer &) -> LoopbackPeer & = delete;
  auto operator=(LoopbackPeer &&) -> LoopbackPeer & = delete;

  [[nodiscard]] auto url() const -> std::string { return url_; }

  Latch accepted;
  Latch closedByClient;

private:
  auto onAccepted(const boost::system::error_code &error) -> void
  {
    if (error)
    {
      return;
    }
    accepted.open();
    boost::asio::async_read_until(socket_,
                                  request_,
                                  "\r\n\r\n",
                                  [this](const boost::system::error_code &readError, std::size_t /*bytes*/) -> void
                                  {
                                    if (readError)
                                    {
                                      closedByClient.open();
                                      return;
                                    }
                                    if (!reply_.empty())
                                    {
                                      boost::asio::async_write(socket_, boost::asio::buffer(reply_), [](const boost::system::error_code &, std::size_t) -> void {});
                                    }
                                    awaitClose();
                                  });
  }

  /// Reads until the client closes the connection (or resets it).
  auto awaitClose() -> void
  {
    socket_.async_read_some(boost::asio::buffer(scratch_),
                            [this](const boost::system::error_code &error, std::size_t /*bytes*/) -> void
                            {
                              if (error)
                              {
                                closedByClient.open();
                                return;
                              }
                              awaitClose();
                            });
  }

  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  boost::asio::ip::tcp::socket socket_;
  boost::asio::streambuf request_;
  std::array<char, 1024> scratch_ {};
  std::string reply_;
  std::string url_;
  std::thread thread_;
};

auto getRequest() -> http::ServerRequest
{
  http::ServerRequest request;
  request.method = http::ServerRequestMethod::kGet;
  request.path.clear();
  return request;
}

auto exchangeOptions(const std::string &url, std::chrono::milliseconds timeout, const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> http::HttpClientOptions
{
  http::HttpClientOptions options;
  options.endpointUrl = url;
  options.requestTimeout = timeout;
  options.runtime = runtime;
  return options;
}

auto registrationResponse(const std::string &clientId) -> auth::ClientRegistrationHttpResponse
{
  auth::ClientRegistrationHttpResponse response;
  response.statusCode = 201;
  response.headers.push_back({"Content-Type", "application/json"});
  response.body = R"({"client_id":")" + clientId + R"(","redirect_uris":["http://127.0.0.1:8721/callback"],"token_endpoint_auth_method":"none"})";
  return response;
}

/// A registration request for kIssuer through @p store whose registration endpoint is @p executor.
auto registrationRequest(const std::shared_ptr<auth::ClientCredentialsStore> &store, auth::ClientRegistrationHttpExecutor executor) -> auth::ResolveClientRegistrationRequest
{
  auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = std::string(kIssuer);
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Bounded Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
  request.credentialsStore = store;
  request.httpExecutor = std::move(executor);
  return request;
}

/// What one resolveClientRegistration() call ended with.
struct Registration
{
  std::mutex mutex;
  std::optional<std::string> clientId;
  std::string error;
  /// The callers of one failed registration are handed the same exception object. Kept here,
  /// it is released by the test's thread once both callers are joined; the reference count
  /// that would otherwise order its destruction after the other caller's read lives in the
  /// C++ runtime library, where ThreadSanitizer does not see it.
  std::exception_ptr failure;
};

auto registerInto(const auth::ResolveClientRegistrationRequest &request, const std::shared_ptr<Registration> &result) -> std::function<void()>
{
  return [request, result]() -> void
  {
    try
    {
      const auth::ClientRegistrationResult registration = auth::resolveClientRegistration(request);
      const std::scoped_lock lock(result->mutex);
      result->clientId = registration.client.clientId;
    }
    catch (const std::exception &error)
    {
      const std::scoped_lock lock(result->mutex);
      result->error = error.what();
      result->failure = std::current_exception();
    }
  };
}

/// A registration endpoint whose first request is held until released; request @p failingCall
/// (none when 0) fails.
struct Registrar
{
  std::mutex mutex;
  int calls = 0;
  int failingCall = 0;
  Latch firstEntered;
  Latch releaseFirst;

  [[nodiscard]] auto callCount() -> int
  {
    const std::scoped_lock lock(mutex);
    return calls;
  }
};

auto registrarExecutor(const std::shared_ptr<Registrar> &registrar) -> auth::ClientRegistrationHttpExecutor
{
  return [registrar](const auth::ClientRegistrationHttpRequest &) -> auth::ClientRegistrationHttpResponse
  {
    int call = 0;
    int failingCall = 0;
    {
      const std::scoped_lock lock(registrar->mutex);
      call = ++registrar->calls;
      failingCall = registrar->failingCall;
    }
    if (call == 1)
    {
      registrar->firstEntered.open();
      static_cast<void>(registrar->releaseFirst.waitFor(kPeerSafety));
    }
    if (call == failingCall)
    {
      throw auth::ClientRegistrationError(auth::ClientRegistrationErrorCode::kNetworkFailure, "scripted registration failure");
    }
    return registrationResponse("bounded-client-" + std::to_string(call));
  };
}

/// A loopback peer that answers every connection with @p reply once its request header has
/// arrived, and counts the requests.
class AnsweringPeer
{
public:
  explicit AnsweringPeer(std::string reply)
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , reply_(std::make_shared<const std::string>(std::move(reply)))
    , base_("http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()))
  {
    accept();
    thread_ = std::thread([this]() -> void { io_.run(); });
  }

  ~AnsweringPeer()
  {
    io_.stop();
    thread_.join();
  }

  AnsweringPeer(const AnsweringPeer &) = delete;
  AnsweringPeer(AnsweringPeer &&) = delete;
  auto operator=(const AnsweringPeer &) -> AnsweringPeer & = delete;
  auto operator=(AnsweringPeer &&) -> AnsweringPeer & = delete;

  [[nodiscard]] auto base() const -> std::string { return base_; }
  [[nodiscard]] auto requests() const -> int { return requests_->load(); }

private:
  struct Connection
  {
    explicit Connection(boost::asio::io_context &io)
      : socket(io)
    {
    }

    boost::asio::ip::tcp::socket socket;
    boost::asio::streambuf request;
    std::array<char, 1024> scratch {};
  };

  auto accept() -> void
  {
    auto connection = std::make_shared<Connection>(io_);
    acceptor_.async_accept(connection->socket,
                           [this, connection](const boost::system::error_code &error) -> void
                           {
                             if (error)
                             {
                               return;
                             }
                             serve(connection);
                             accept();
                           });
  }

  auto serve(const std::shared_ptr<Connection> &connection) const -> void
  {
    boost::asio::async_read_until(connection->socket,
                                  connection->request,
                                  "\r\n\r\n",
                                  [connection, reply = reply_, requests = requests_](const boost::system::error_code &error, std::size_t /*bytes*/) -> void
                                  {
                                    if (error)
                                    {
                                      return;
                                    }
                                    requests->fetch_add(1);
                                    boost::asio::async_write(connection->socket,
                                                             boost::asio::buffer(*reply),
                                                             [connection, reply](const boost::system::error_code &, std::size_t) -> void { drain(connection); });
                                  });
  }

  /// Reads what is left of the request until the client closes the connection.
  static auto drain(const std::shared_ptr<Connection> &connection) -> void
  {
    connection->socket.async_read_some(boost::asio::buffer(connection->scratch),
                                       [connection](const boost::system::error_code &error, std::size_t /*bytes*/) -> void
                                       {
                                         if (!error)
                                         {
                                           drain(connection);
                                         }
                                       });
  }

  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  std::shared_ptr<const std::string> reply_;
  std::shared_ptr<std::atomic<int>> requests_ = std::make_shared<std::atomic<int>>(0);
  std::string base_;
  std::thread thread_;
};

auto jsonReply(const std::string &body) -> std::string
{
  return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

#if MCP_SDK_ENABLE_AUTH
/// A client credentials provider whose discovery documents are scripted and whose token endpoint
/// is @p issuer + "/token", reached through the SDK's built-in token request; bound to its
/// authorization server, it has not requested a token yet.
auto boundClientCredentialsProvider(const std::string &issuer, std::chrono::milliseconds tokenRequestTimeout) -> std::shared_ptr<auth::OAuthClientCredentialsProvider>
{
  const std::string resourceMetadataUrl = "http://localhost:8080/.well-known/oauth-protected-resource/mcp";
  auto documents = std::make_shared<std::map<std::string, std::string>>();
  (*documents)[resourceMetadataUrl] = R"({"resource":"http://localhost:8080/mcp","authorization_servers":[")" + issuer + R"("]})";
  (*documents)[issuer + "/.well-known/oauth-authorization-server"] = R"({"issuer":")" + issuer + R"(","token_endpoint":")" + issuer
    + R"(/token","grant_types_supported":["client_credentials"],"token_endpoint_auth_methods_supported":["client_secret_basic"]})";

  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = "http://localhost:8080/mcp";
  options.client.clientId = "bounded-client";
  options.client.clientSecret = "bounded-secret-7Fjfp0ZBr1KtDRbn";
  options.bindCredentialsOnFirstDiscovery = true;
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.tokenRequestTimeout = tokenRequestTimeout;
  options.discoveryHttpFetcher = [documents](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    auth::DiscoveryHttpResponse response;
    const auto found = documents->find(request.url);
    response.statusCode = found == documents->end() ? 404 : 200;
    if (found != documents->end())
    {
      response.headers.push_back({"Content-Type", "application/json"});
      response.body = found->second;
    }
    return response;
  };
  auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  auth::AccessTokenRejection rejection;
  rejection.wwwAuthenticate = {R"(Bearer resource_metadata=")" + resourceMetadataUrl + R"(")"};
  provider->handleUnauthorized(rejection);
  return provider;
}
#endif

/// A credentials store whose first load finds no client and whose later loads find the one
/// registered meanwhile: a caller that registers through it gets that client from its flight
/// without sending a registration request.
class LateClientStore final : public auth::ClientCredentialsStore
{
public:
  [[nodiscard]] auto load(std::string_view /*issuer*/) const -> std::optional<auth::ResolvedClientIdentity> override
  {
    if (loads_.fetch_add(1) == 0)
    {
      return std::nullopt;
    }
    auth::ResolvedClientIdentity identity;
    identity.clientId = "late-client";
    return identity;
  }

  auto save(std::string /*issuer*/, auth::ResolvedClientIdentity /*identity*/) -> void override {}

private:
  mutable std::atomic<int> loads_ {0};
};

#if !defined(_WIN32)
constexpr std::string_view kFlightsChildRegistered = "flights-child: registered late-client";

auto writeStderr(std::string_view text) -> void
{
  // A failed write at process exit cannot be reported anywhere.
  if (::write(STDERR_FILENO, text.data(), text.size()) < 0)
  {
    return;
  }
}

/// A dynamic registration whose flight finds the store's client (see LateClientStore).
auto lateRegistration() -> auth::ClientRegistrationResult
{
  auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = std::string(kIssuer);
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Bounded Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
  request.credentialsStore = std::make_shared<LateClientStore>();
  return auth::resolveClientRegistration(request);
}

/// atexit handler of the flights child: a registration that starts after static destruction.
auto registerAtExit() -> void
{
  try
  {
    const auth::ClientRegistrationResult result = lateRegistration();
    writeStderr("flights-child: registered " + result.client.clientId + "\n");
    std::_Exit(result.client.clientId == "late-client" ? 0 : 3);
  }
  catch (const std::exception &error)
  {
    writeStderr(std::string("flights-child: failed: ") + error.what() + "\n");
  }
  std::_Exit(3);
}

auto currentExecutablePath() -> std::string
{
#  if defined(__APPLE__)
  std::uint32_t size = 0;
  static_cast<void>(_NSGetExecutablePath(nullptr, &size));
  std::string path(size, '\0');
  REQUIRE(_NSGetExecutablePath(path.data(), &size) == 0);
  path.resize(std::strlen(path.c_str()));
  return path;
#  else
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", error);
  REQUIRE_FALSE(error);
  return path.string();
#  endif
}

struct ChildOutcome
{
  bool finished = false;
  int status = 0;
  std::string output;
};

/// Runs `executable filter` with stdout and stderr captured; kills it after @p limit.
auto runChild(const std::string &executable, const std::string &filter, std::chrono::seconds limit) -> ChildOutcome
{
  std::array<int, 2> pipeEnds {-1, -1};
  REQUIRE(::pipe(pipeEnds.data()) == 0);
  posix_spawn_file_actions_t actions;
  REQUIRE(posix_spawn_file_actions_init(&actions) == 0);
  static_cast<void>(posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDOUT_FILENO));
  static_cast<void>(posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDERR_FILENO));
  static_cast<void>(posix_spawn_file_actions_addclose(&actions, pipeEnds[0]));
  static_cast<void>(posix_spawn_file_actions_addclose(&actions, pipeEnds[1]));

  std::string program = executable;
  std::string argument = filter;
  std::array<char *, 3> argv {program.data(), argument.data(), nullptr};
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
  static_cast<void>(posix_spawn_file_actions_destroy(&actions));
  static_cast<void>(::close(pipeEnds[1]));
  if (spawned != 0)
  {
    static_cast<void>(::close(pipeEnds[0]));
  }
  REQUIRE(spawned == 0);

  ChildOutcome outcome;
  const auto deadline = Clock::now() + limit;
  std::array<char, 4096> buffer {};
  while (Clock::now() < deadline)
  {
    pollfd readable {pipeEnds[0], POLLIN, 0};
    if (::poll(&readable, 1, 100) <= 0)
    {
      continue;
    }
    const ssize_t count = ::read(pipeEnds[0], buffer.data(), buffer.size());
    if (count <= 0)
    {
      break;
    }
    outcome.output.append(buffer.data(), static_cast<std::size_t>(count));
  }
  static_cast<void>(::close(pipeEnds[0]));

  if (::waitpid(pid, &outcome.status, WNOHANG) == pid)
  {
    outcome.finished = true;
    return outcome;
  }
  if (Clock::now() >= deadline)
  {
    static_cast<void>(::kill(pid, SIGKILL));
  }
  // The pipe closed: the child has exited or is exiting; a killed one is reaped as well.
  outcome.finished = ::waitpid(pid, &outcome.status, 0) == pid && Clock::now() < deadline;
  return outcome;
}
#endif

}  // namespace

TEST_CASE("bounded resolution: a lookup that never answers ends with the timeout error at its deadline", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto stall = std::make_shared<Stall>();
  const auto release = releaseOnExit(stall);

  bounded::HostResolution resolution;
  resolution.timeout = kShortTimeout;
  resolution.runtime = runtime;
  resolution.lookup = stalledLookup(stall);
  const Ending ending = endingOf([&resolution]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", resolution); });

  INFO("ended with '" << ending.error << "' after " << milliseconds(ending.took) << " ms");
  REQUIRE(ending.failure == bounded::BoundedFailure::kTimedOut);
  CHECK(ending.took >= kShortTimeout);
  CHECK(ending.took < kShortTimeout + kBound);
  CHECK(stall->started.waitFor(1, kMustHappen));
}

TEST_CASE("bounded resolution: a stop ends a lookup that never answers at once", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto stall = std::make_shared<Stall>();
  mcp::detail::CancelSource stop;

  bounded::HostResolution resolution;
  resolution.timeout = kLongTimeout;
  resolution.runtime = runtime;
  resolution.stop = stop.token();
  resolution.lookup = stalledLookup(stall);

  const auto ending = std::make_shared<Ending>();
  std::optional<BackgroundCall> caller;
  const auto release = releaseOnExit(stall);
  caller.emplace(
    [ending, resolution]() -> void
    {
      *ending = endingOf([&resolution]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", resolution); });
    });
  REQUIRE(stall->started.waitFor(1, kMustHappen));
  const Clock::time_point stopped = Clock::now();
  stop.cancel();
  REQUIRE(caller->waitFor(kBound));
  const Clock::duration sinceStop = Clock::now() - stopped;
  caller.reset();

  INFO("ended with '" << ending->error << "' " << milliseconds(sinceStop) << " ms after the stop");
  CHECK(ending->failure == bounded::BoundedFailure::kStopped);
}

TEST_CASE("bounded resolution: a stop ends a lookup at once while the application holds every I/O thread of the runtime", "[auth][bounded_exchange]")
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(options);
  const auto ioEntered = std::make_shared<Latch>();
  const auto ioReleased = std::make_shared<Latch>();
  boost::asio::post(runtime->ioExecutor(),
                    [ioEntered, ioReleased]() -> void
                    {
                      ioEntered->open();
                      static_cast<void>(ioReleased->waitFor(kPeerSafety));
                    });
  REQUIRE(ioEntered->waitFor(kMustHappen));

  const auto stall = std::make_shared<Stall>();
  mcp::detail::CancelSource stop;
  bounded::HostResolution resolution;
  resolution.timeout = kLongTimeout;
  resolution.runtime = runtime;
  resolution.stop = stop.token();
  resolution.lookup = stalledLookup(stall);

  const auto ending = std::make_shared<Ending>();
  std::optional<BackgroundCall> caller;
  // Both released before the call is joined, also when a REQUIRE fails.
  const auto releaseStall = releaseOnExit(stall);
  const std::shared_ptr<void> releaseIo {nullptr, [ioReleased](void *) -> void { ioReleased->open(); }};
  caller.emplace(
    [ending, resolution]() -> void
    {
      *ending = endingOf([&resolution]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", resolution); });
    });
  REQUIRE(stall->started.waitFor(1, kMustHappen));
  const Clock::time_point stopped = Clock::now();
  stop.cancel();
  REQUIRE(caller->waitFor(kBound));
  const Clock::duration sinceStop = Clock::now() - stopped;
  caller.reset();

  INFO("ended with '" << ending->error << "' " << milliseconds(sinceStop) << " ms after the stop");
  CHECK(ending->failure == bounded::BoundedFailure::kStopped);
}

TEST_CASE("bounded resolution: on a runtime without lookup threads the calling thread looks the host up", "[auth][bounded_exchange]")
{
  // Nothing drives the manual runtime here.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  std::thread::id lookedUpOn;

  bounded::HostResolution resolution;
  resolution.timeout = kShortTimeout;
  resolution.runtime = runtime;
  resolution.lookup = [&lookedUpOn](const std::string & /*host*/) -> std::vector<std::string>
  {
    lookedUpOn = std::this_thread::get_id();
    return {"192.0.2.7", "192.0.2.1", "192.0.2.7"};
  };
  const std::vector<std::string> addresses = bounded::resolveHost("example.com", resolution);

  CHECK(lookedUpOn == std::this_thread::get_id());
  // In the resolver's order, without duplicates.
  CHECK(addresses == std::vector<std::string> {"192.0.2.7", "192.0.2.1"});
}

TEST_CASE("bounded resolution: the system resolver answers a numeric host with its address", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();

  bounded::HostResolution resolution;
  resolution.timeout = kLongTimeout;
  resolution.runtime = runtime;
  CHECK(bounded::resolveHost("127.0.0.1", resolution) == std::vector<std::string> {"127.0.0.1"});
}

TEST_CASE("bounded exchange: an exchange whose peer accepted and never answers ends at its deadline", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  LoopbackPeer peer;

  const Ending ending = endingOf([&peer, &runtime]() -> http::ServerResponse { return bounded::exchangeHttp(exchangeOptions(peer.url(), kShortTimeout, runtime), getRequest()); });

  INFO("ended with '" << ending.error << "' after " << milliseconds(ending.took) << " ms");
  CHECK(peer.accepted.waitFor(kMustHappen));
  CHECK(ending.error != "<returned>");
  CHECK(ending.took >= kShortTimeout);
  CHECK(ending.took < kShortTimeout + kBound);
  // The exchange is ended, not left behind: its connection closes.
  CHECK(peer.closedByClient.waitFor(kMustHappen));
}

TEST_CASE("bounded exchange: a stop ends an exchange whose peer accepted and never answers at once", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  LoopbackPeer peer;
  mcp::detail::CancelSource stop;

  const auto ending = std::make_shared<Ending>();
  std::optional<BackgroundCall> caller;
  caller.emplace(
    [ending, url = peer.url(), runtime, token = stop.token()]() -> void
    {
      *ending = endingOf([&url, &runtime, &token]() -> http::ServerResponse { return bounded::exchangeHttp(exchangeOptions(url, kLongTimeout, runtime), getRequest(), token); });
    });
  REQUIRE(peer.accepted.waitFor(kMustHappen));
  const Clock::time_point stopped = Clock::now();
  stop.cancel();
  REQUIRE(caller->waitFor(kBound));
  const Clock::duration sinceStop = Clock::now() - stopped;
  caller.reset();

  INFO("ended with '" << ending->error << "' " << milliseconds(sinceStop) << " ms after the stop");
  CHECK(ending->failure == bounded::BoundedFailure::kStopped);
  CHECK(peer.closedByClient.waitFor(kMustHappen));
}

TEST_CASE("bounded exchange: a stop that came before the call refuses the exchange", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  mcp::detail::CancelSource stop;
  stop.cancel();

  const Ending ending = endingOf([&runtime, &stop]() -> http::ServerResponse
                                 { return bounded::exchangeHttp(exchangeOptions("http://127.0.0.1:9/document", kLongTimeout, runtime), getRequest(), stop.token()); });
  CHECK(ending.failure == bounded::BoundedFailure::kStopped);
}

TEST_CASE("bounded exchange: a stop ends an exchange on a manual runtime that nobody drives at once", "[auth][bounded_exchange]")
{
  // Nothing drives the manual runtime: the stop needs none of its threads to reach the exchange.
  const std::shared_ptr<mcp::runtime::Runtime> manual = mcp::runtime::Runtime::manual();
  LoopbackPeer peer;
  mcp::detail::CancelSource stop;

  const auto ending = std::make_shared<Ending>();
  std::optional<BackgroundCall> caller;
  caller.emplace(
    [ending, url = peer.url(), manual, token = stop.token()]() -> void
    { *ending = endingOf([&url, &manual, &token]() -> http::ServerResponse { return bounded::exchangeHttp(exchangeOptions(url, kLongTimeout, manual), getRequest(), token); }); });
  REQUIRE(peer.accepted.waitFor(kMustHappen));
  const Clock::time_point stopped = Clock::now();
  stop.cancel();
  REQUIRE(caller->waitFor(kBound));
  const Clock::duration sinceStop = Clock::now() - stopped;
  caller.reset();

  INFO("ended with '" << ending->error << "' " << milliseconds(sinceStop) << " ms after the stop");
  CHECK(ending->failure == bounded::BoundedFailure::kStopped);
  CHECK(peer.closedByClient.waitFor(kMustHappen));
}

TEST_CASE("bounded exchange: a stop made on the exchanging thread inside the application's resolver ends the exchange on a manual runtime that nobody drives",
          "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> manual = mcp::runtime::Runtime::manual();
  LoopbackPeer peer;
  mcp::detail::CancelSource stop;
  std::string url = peer.url();
  url.replace(url.find("127.0.0.1"), std::string_view("127.0.0.1").size(), "silent.example.com");

  http::HttpClientOptions options = exchangeOptions(url, kLongTimeout, manual);
  // The application's resolver runs on the calling thread inside the exchange: the stop comes
  // while the exchange is in progress.
  options.dnsResolver = [&stop](std::string_view /*host*/) -> std::vector<std::string>
  {
    stop.cancel();
    return {"127.0.0.1"};
  };
  const Ending ending = endingOf([&options, &stop]() -> http::ServerResponse { return bounded::exchangeHttp(std::move(options), getRequest(), stop.token()); });

  INFO("ended with '" << ending.error << "' after " << milliseconds(ending.took) << " ms");
  CHECK(stop.isCancelled());
  CHECK(ending.failure == bounded::BoundedFailure::kStopped);
  CHECK(ending.took < kBound);
}

TEST_CASE("bounded exchange: the response of a peer that answers is returned whole", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  LoopbackPeer peer("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");

  const http::ServerResponse response = bounded::exchangeHttp(exchangeOptions(peer.url(), kLongTimeout, runtime), getRequest());
  CHECK(response.statusCode == 200);
  CHECK(response.body == "ok");
}

TEST_CASE("bounded exchange: an address the address policy refuses fails with HttpClientAddressBlockedError", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  http::HttpClientOptions options = exchangeOptions("http://127.0.0.1:9/document", kLongTimeout, runtime);
  options.addressFilter = [](std::string_view) -> bool { return false; };

  CHECK_THROWS_AS(bounded::exchangeHttp(std::move(options), getRequest()), http::HttpClientAddressBlockedError);
}

TEST_CASE("client registration: a caller that waits for a failing registration in flight gets its failure, and a later call registers", "[auth][bounded_exchange]")
{
  const auto registrar = std::make_shared<Registrar>();
  registrar->failingCall = 1;
  const auto store = std::make_shared<auth::InMemoryClientCredentialsStore>();
  const auth::ResolveClientRegistrationRequest request = registrationRequest(store, registrarExecutor(registrar));

  const auto leader = std::make_shared<Registration>();
  const auto follower = std::make_shared<Registration>();
  std::optional<BackgroundCall> first;
  std::optional<BackgroundCall> second;
  // Released before the calls are joined, also when a REQUIRE fails.
  const auto release = std::shared_ptr<void>(nullptr, [registrar](void *) -> void { registrar->releaseFirst.open(); });
  first.emplace(registerInto(request, leader));
  REQUIRE(registrar->firstEntered.waitFor(kMustHappen));
  second.emplace(registerInto(request, follower));
  // The second caller waits for the registration in flight; kBound is the window it is given.
  const bool followerReturnedWhileHeld = second->waitFor(kBound);
  registrar->releaseFirst.open();
  REQUIRE(first->waitFor(kMustHappen));
  REQUIRE(second->waitFor(kMustHappen));
  first.reset();
  second.reset();

  INFO("the follower returned while the registration was held: " << followerReturnedWhileHeld << "; leader: " << leader->error << "; follower: " << follower->error);
  CHECK_FALSE(followerReturnedWhileHeld);
  CHECK_FALSE(leader->clientId.has_value());
  CHECK_FALSE(follower->clientId.has_value());
  CHECK(leader->error == "scripted registration failure");
  CHECK(follower->error == "scripted registration failure");
  CHECK(registrar->callCount() == 1);

  // The failed registration left nothing behind: the next call registers a client.
  const auth::ClientRegistrationResult registered = auth::resolveClientRegistration(request);
  CHECK(registered.client.clientId == "bounded-client-2");
  REQUIRE(store->load(kIssuer).has_value());
  CHECK(store->load(kIssuer)->clientId == "bounded-client-2");
}

TEST_CASE("client registration: a caller that waits for a registration in flight gives up at its requestTimeout", "[auth][bounded_exchange]")
{
  const auto registrar = std::make_shared<Registrar>();
  const auto store = std::make_shared<auth::InMemoryClientCredentialsStore>();
  const auth::ResolveClientRegistrationRequest request = registrationRequest(store, registrarExecutor(registrar));
  auth::ResolveClientRegistrationRequest impatient = request;
  impatient.requestTimeout = kShortTimeout;

  const auto leader = std::make_shared<Registration>();
  std::optional<BackgroundCall> first;
  // Released before the call is joined, also when a REQUIRE fails.
  const auto release = std::shared_ptr<void>(nullptr, [registrar](void *) -> void { registrar->releaseFirst.open(); });
  first.emplace(registerInto(request, leader));
  REQUIRE(registrar->firstEntered.waitFor(kMustHappen));

  // The first registration is held until this call has ended, so this call finds it in flight.
  Ending ending;
  std::optional<auth::ClientRegistrationErrorCode> code;
  const Clock::time_point began = Clock::now();
  try
  {
    static_cast<void>(auth::resolveClientRegistration(impatient));
    ending.error = "<returned>";
  }
  catch (const auth::ClientRegistrationError &error)
  {
    code = error.code();
    ending.error = error.what();
  }
  ending.took = Clock::now() - began;
  registrar->releaseFirst.open();
  REQUIRE(first->waitFor(kMustHappen));
  first.reset();

  INFO("the waiting call ended with '" << ending.error << "' after " << milliseconds(ending.took) << " ms; leader: " << leader->clientId.value_or(leader->error));
  CHECK(code == auth::ClientRegistrationErrorCode::kNetworkFailure);
  CHECK(ending.took >= kShortTimeout);
  CHECK(ending.took < kShortTimeout + kBound);
  CHECK(leader->clientId == std::optional<std::string>("bounded-client-1"));
  CHECK(registrar->callCount() == 1);
}

#if MCP_SDK_ENABLE_AUTH
TEST_CASE("bounded exchange: callers that hold every thread of the shared blocking pool all get the token of one request", "[auth][bounded_exchange]")
{
  // The HTTP client calls an access token provider on the blocking executor of the shared
  // runtime. Here every one of its threads is a caller: one of them requests the token, the
  // others wait for that request.
  const std::shared_ptr<mcp::runtime::Runtime> shared = mcp::runtime::Runtime::shared();
  REQUIRE(shared != nullptr);
  static constexpr int kCallers = static_cast<int>(mcp::runtime::RuntimeOptions::kDefaultBlockingThreads);
  AnsweringPeer tokenEndpoint(jsonReply(R"({"access_token":"bounded-token","token_type":"Bearer","expires_in":3600})"));
  const std::shared_ptr<auth::OAuthClientCredentialsProvider> provider = boundClientCredentialsProvider(tokenEndpoint.base(), kBound);

  const auto arrivals = std::make_shared<Tally>();
  const auto tokens = std::make_shared<Tally>();
  for (int caller = 0; caller < kCallers; ++caller)
  {
    boost::asio::post(shared->blockingExecutor(),
                      [provider, arrivals, tokens]() -> void
                      {
                        arrivals->add(true, {});
                        // No caller asks before every thread of the pool holds one.
                        if (!arrivals->waitFor(kCallers, kMustHappen))
                        {
                          tokens->add(false, "the callers did not all hold a blocking thread");
                          return;
                        }
                        try
                        {
                          const std::optional<std::string> token = provider->accessToken();
                          tokens->add(token == std::optional<std::string>("bounded-token"), token.value_or("<no token>"));
                        }
                        catch (const std::exception &error)
                        {
                          tokens->add(false, error.what());
                        }
                      });
  }
  REQUIRE(tokens->waitFor(kCallers, kPeerSafety));

  INFO("failures: " << tokens->notes());
  CHECK(tokens->successes() == kCallers);
  CHECK(tokenEndpoint.requests() == 1);
}
#endif

TEST_CASE("bounded exchange: the thread that drives a manual runtime exchanges from inside one of its handlers", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> manual = mcp::runtime::Runtime::manual();
  LoopbackPeer peer("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");

  std::optional<http::ServerResponse> response;
  Ending ending;
  boost::asio::post(manual->ioExecutor(),
                    [&peer, &manual, &response, &ending]() -> void
                    {
                      ending = endingOf(
                        [&peer, &manual, &response]() -> int
                        {
                          response = bounded::exchangeHttp(exchangeOptions(peer.url(), kBound, manual), getRequest());
                          return 0;
                        });
                    });
  // This thread runs the handler, and the exchange inside it.
  CHECK(manual->poll() >= 1);

  INFO("ended with '" << ending.error << "' after " << milliseconds(ending.took) << " ms");
  REQUIRE(response.has_value());
  CHECK(response->statusCode == 200);
  CHECK(response->body == "ok");
}

TEST_CASE("discovery: callers that hold every I/O thread of the shared runtime fetch a discovery document", "[auth][bounded_exchange]")
{
  // A custom token verifier runs on an I/O thread, and may fetch a document there.
  const std::shared_ptr<mcp::runtime::Runtime> shared = mcp::runtime::Runtime::shared();
  REQUIRE(shared != nullptr);
  static constexpr int kCallers = static_cast<int>(mcp::runtime::RuntimeOptions::kDefaultIoThreads);
  AnsweringPeer peer(jsonReply(R"({"issuer":"http://127.0.0.1"})"));
  auth::DiscoverySecurityPolicy policy;
  policy.allowLoopbackHttp = true;
  policy.requestTimeout = kBound;

  const auto arrivals = std::make_shared<Tally>();
  const auto documents = std::make_shared<Tally>();
  for (int caller = 0; caller < kCallers; ++caller)
  {
    boost::asio::post(shared->ioExecutor(),
                      [url = peer.base() + "/.well-known/oauth-authorization-server", policy, arrivals, documents]() -> void
                      {
                        arrivals->add(true, {});
                        // No caller fetches before every I/O thread holds one.
                        if (!arrivals->waitFor(kCallers, kMustHappen))
                        {
                          documents->add(false, "the callers did not all hold an I/O thread");
                          return;
                        }
                        try
                        {
                          const auth::DiscoveryHttpResponse response = auth::fetchDiscoveryResource(url, {}, {}, policy);
                          documents->add(response.statusCode == 200, "status " + std::to_string(response.statusCode));
                        }
                        catch (const std::exception &error)
                        {
                          documents->add(false, error.what());
                        }
                      });
  }
  REQUIRE(documents->waitFor(kCallers, kPeerSafety));

  INFO("failures: " << documents->notes());
  CHECK(documents->successes() == kCallers);
}

TEST_CASE("bounded resolution: a stalled lookup delays neither the name resolution of the runtime's transports nor another lookup", "[auth][bounded_exchange]")
{
  // One I/O thread: whatever a stalled lookup held of the I/O context, a transport would have no other.
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(options);
  const auto stall = std::make_shared<Stall>();

  bounded::HostResolution stalled;
  stalled.timeout = kLongTimeout;
  stalled.runtime = runtime;
  stalled.lookup = stalledLookup(stall);
  std::optional<BackgroundCall> stalledCall;
  const auto release = releaseOnExit(stall);
  stalledCall.emplace(
    [stalled]() -> void
    {
      static_cast<void>(endingOf([&stalled]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", stalled); }));
    });
  REQUIRE(stall->started.waitFor(1, kMustHappen));

  // A transport resolves its endpoint's host on the runtime's I/O executor.
  const auto transportResolved = std::make_shared<Latch>();
  const auto resolver = std::make_shared<boost::asio::ip::tcp::resolver>(runtime->ioExecutor());
  resolver->async_resolve("127.0.0.1",
                          "80",
                          [resolver, transportResolved](const boost::system::error_code &, const boost::asio::ip::tcp::resolver::results_type &) -> void
                          { transportResolved->open(); });
  const bool transportNotDelayed = transportResolved->waitFor(kBound);

  bounded::HostResolution other;
  other.timeout = kBound;
  other.runtime = runtime;
  const Ending otherEnding = endingOf([&other]() -> std::vector<std::string> { return bounded::resolveHost("127.0.0.1", other); });

  stall->release.open();
  REQUIRE(stalledCall->waitFor(kMustHappen));
  stalledCall.reset();

  INFO("the other lookup ended with '" << otherEnding.error << "' after " << milliseconds(otherEnding.took) << " ms");
  CHECK(transportNotDelayed);
  CHECK(otherEnding.error == "<returned>");
  CHECK(otherEnding.took < kBound);
}

TEST_CASE("bounded resolution: a call without a deadline returns when its stalled lookup ends after the runtime has shut down", "[auth][bounded_exchange]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto stall = std::make_shared<Stall>();

  // No deadline; the call holds the runtime as well.
  bounded::HostResolution resolution;
  resolution.runtime = runtime;
  resolution.lookup = stalledLookup(stall);

  std::optional<BackgroundCall> caller;
  std::optional<BackgroundCall> shutdown;
  const auto release = releaseOnExit(stall);
  caller.emplace(
    [resolution]() -> void
    {
      static_cast<void>(endingOf([&resolution]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", resolution); }));
    });
  REQUIRE(stall->started.waitFor(1, kMustHappen));

  // The system resolver returns only after the shutdown began; the shutdown waits for it.
  shutdown.emplace([runtime]() -> void { runtime->shutdown(); });
  const Clock::time_point limit = Clock::now() + kMustHappen;
  while (!runtime->isShutdown() && Clock::now() < limit)
  {
    std::this_thread::yield();
  }
  REQUIRE(runtime->isShutdown());
  stall->release.open();

  CHECK(caller->waitFor(kBound));
  CHECK(shutdown->waitFor(kBound));
}

TEST_CASE("bounded resolution: while stalled lookups hold every lookup thread, another lookup runs on its calling thread at once", "[auth][bounded_exchange]")
{
  constexpr int kLookupThreads = static_cast<int>(mcp::runtime::RuntimeIoAccess::kLookupThreads);
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto stall = std::make_shared<Stall>();
  const auto release = releaseOnExit(stall);

  {
    // Their callers give up at the deadline; the lookups keep their threads.
    bounded::HostResolution stalled;
    stalled.timeout = kShortTimeout;
    stalled.runtime = runtime;
    stalled.lookup = stalledLookup(stall);
    std::vector<std::unique_ptr<BackgroundCall>> callers;
    for (int call = 0; call < kLookupThreads; ++call)
    {
      callers.push_back(std::make_unique<BackgroundCall>(
        [stalled]() -> void
        {
          static_cast<void>(endingOf([&stalled]() -> std::vector<std::string> { return bounded::resolveHost("stalled.example.com", stalled); }));
        }));
    }
    REQUIRE(stall->started.waitFor(kLookupThreads, kMustHappen));
  }

  const auto lookedUpOn = std::make_shared<std::thread::id>();
  bounded::HostResolution other;
  other.timeout = kBound;
  other.runtime = runtime;
  other.lookup = [lookedUpOn](const std::string & /*host*/) -> std::vector<std::string>
  {
    *lookedUpOn = std::this_thread::get_id();
    return {"192.0.2.9"};
  };
  const Ending ending = endingOf([&other]() -> std::vector<std::string> { return bounded::resolveHost("other.example.com", other); });

  INFO("the other lookup ended with '" << ending.error << "' after " << milliseconds(ending.took) << " ms");
  CHECK(ending.error == "<returned>");
  CHECK(ending.took < kBound);
  CHECK(*lookedUpOn == std::this_thread::get_id());
}

TEST_CASE("bounded resolution: a shutdown answers a lookup that a thread of the runtime asked for while stalled lookups held every lookup thread", "[auth][bounded_exchange]")
{
  // A deadline the case does not reach: the shutdown must return long before it.
  constexpr std::chrono::milliseconds kTaskTimeout {10000};
  const LookupAtShutdown outcome = lookUpAcrossShutdown(kTaskTimeout, ShutdownFrom::kOutside);

  INFO("the task's lookup ended with '" << outcome.task.error << "'");
  CHECK(outcome.lookupStarted);
  CHECK(outcome.shutdownReturned);
  REQUIRE(outcome.taskReturned);
  CHECK(outcome.task.error == "<returned>");
}

#if !defined(_WIN32)
// Child process of the case below; hidden, it runs only when that case selects it.
TEST_CASE("client registration: exit registration child process", "[.][bounded-exchange-exit-registration-child]")
{
  // A registration that finds its client in the store: what the handler's registration uses
  // besides the flight table exists before the handler is registered, so it outlives the handler.
  const auto store = std::make_shared<auth::InMemoryClientCredentialsStore>();
  auth::ResolvedClientIdentity saved;
  saved.clientId = "saved-client";
  store->save(std::string(kIssuer), saved);
  REQUIRE(auth::resolveClientRegistration(registrationRequest(store, {})).client.clientId == "saved-client");
  // Registered before the flight table exists: the handler runs after it is destroyed.
  REQUIRE(std::atexit(&registerAtExit) == 0);
  REQUIRE(lateRegistration().client.clientId == "late-client");
  // The case returns; Catch2's main returns and the process exits.
}

// Child process of the case below; hidden, it runs only when that case selects it.
TEST_CASE("bounded resolution: shutdown child process", "[.][bounded-exchange-shutdown-child]")
{
  const ShutdownFrom from = GENERATE(ShutdownFrom::kOutside, ShutdownFrom::kRuntimeThread);
  // Without a deadline the task waits for its lookup as long as it takes.
  const LookupAtShutdown outcome = lookUpAcrossShutdown(std::chrono::milliseconds {0}, from);

  INFO("shut down from " << (from == ShutdownFrom::kOutside ? "outside" : "a thread of the runtime") << "; the task's lookup ended with '" << outcome.task.error << "'");
  CHECK(outcome.lookupStarted);
  CHECK(outcome.shutdownReturned);
  REQUIRE(outcome.taskReturned);
  CHECK(outcome.task.error == "<returned>");
  // The case returns, and the process exits: it joins the threads that a shutdown from a
  // thread of the runtime left to be reaped.
}
#endif

TEST_CASE("client registration: a registration that starts while the process exits still registers", "[auth][bounded_exchange]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  const ChildOutcome child = runChild(currentExecutablePath(), "[bounded-exchange-exit-registration-child]", std::chrono::seconds {60});
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  INFO("child " << (WIFSIGNALED(child.status) ? "killed by signal " + std::to_string(WTERMSIG(child.status)) : "exited with " + std::to_string(WEXITSTATUS(child.status))));
  CHECK((WIFEXITED(child.status) && WEXITSTATUS(child.status) == 0));
  CHECK(child.output.find(kFlightsChildRegistered) != std::string::npos);
#endif
}

TEST_CASE("bounded resolution: a shutdown answers a lookup without a deadline that a thread of the runtime asked for, and the process exits", "[auth][bounded_exchange]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  // In a child process: a lookup that the shutdown leaves unanswered would keep the shutdown,
  // or the exit of the process, waiting for good.
  const ChildOutcome child = runChild(currentExecutablePath(), "[bounded-exchange-shutdown-child]", std::chrono::seconds {30});
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  INFO("child " << (WIFSIGNALED(child.status) ? "killed by signal " + std::to_string(WTERMSIG(child.status)) : "exited with " + std::to_string(WEXITSTATUS(child.status))));
  CHECK((WIFEXITED(child.status) && WEXITSTATUS(child.status) == 0));
#endif
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
