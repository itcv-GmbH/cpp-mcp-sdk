#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "mcp/server/combined_runner.hpp"

#include "mcp/detail/async_scope.hpp"
#include "mcp/server/combined_server_runner_options.hpp"
#include "mcp/server/server_factory.hpp"
#include "mcp/server/stdio_runner.hpp"
#include "mcp/server/streamable_http_runner.hpp"

namespace
{

constexpr std::string_view kName = "CombinedServerRunner";  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

/// Bound on ~CombinedServerRunner and move-assign waiting for a start() that is still
/// running on another thread (G-72: no destruction under a running loop). The stdio wake
/// ends the read promptly; this bound only caps the pathological case.
constexpr std::chrono::milliseconds kStartJoinLimit {1500};

namespace detail
{

// No-op helper for suppressing exceptions in destructors
inline auto suppressException() noexcept -> void {}  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

}  // namespace detail

}  // namespace

namespace mcp::server
{

struct CombinedServerRunner::Impl
{
  /// G-72 (ruling 4, owner-approved 2026-12-11): both halves build through ONE user
  /// factory; SimpleServer::build is not thread-safe (D.4: concurrent factory calls
  /// confirmed under TSan), so the factory invocation is serialized through the gate.
  ///
  /// Lock discipline at this site:
  /// - the gate mutex is a dedicated serialization lock: taken only around the factory
  ///   invocation, and no other code path takes it;
  /// - lock order: factory lock -> the locks SimpleServer::build takes internally. Only
  ///   the build path takes the factory lock, so the reverse order cannot occur; a
  ///   future path taking the factory lock must keep this order;
  /// - a user factory must not call back into the CombinedServerRunner API: the lock is
  ///   not recursive and such a callback would self-deadlock;
  /// - a blocking user factory stalls the other half's start for its duration - inherent
  ///   to serializing the two halves' builds; documented, not guarded.
  struct FactoryGate
  {
    explicit FactoryGate(ServerFactory factoryIn)
      : factory(std::move(factoryIn))
    {
    }

    std::mutex mutex;
    ServerFactory factory;
  };

  explicit Impl(ServerFactory serverFactoryIn, CombinedServerRunnerOptions optionsIn)
    : options(std::move(optionsIn))
    , factoryGate(std::make_shared<FactoryGate>(std::move(serverFactoryIn)))
  {
    if (options.enableStdio)
    {
      stdioRunner = std::make_unique<StdioServerRunner>(serializedFactory(), options.stdioOptions);
    }
    if (options.enableHttp)
    {
      httpRunner = std::make_unique<StreamableHttpServerRunner>(serializedFactory(), options.httpOptions);
    }
  }

  /// The factory wrapper both halves receive: every invocation goes through the gate.
  auto serializedFactory() const -> ServerFactory
  {
    const std::shared_ptr<FactoryGate> gate = factoryGate;
    return [gate]() -> std::shared_ptr<Server>
    {
      const std::scoped_lock lock(gate->mutex);
      return gate->factory();
    };
  }

  CombinedServerRunnerOptions options;

  std::shared_ptr<FactoryGate> factoryGate;

  /// G-72: start() liveness. start() enters one frame of this scope for its whole
  /// duration; the destructor and move-assign stop the stdio half first and then join
  /// the scope with a bound, so a start() running on another thread finishes before the
  /// core is destroyed or replaced (its trailing HTTP stop after the stdio EOF must not
  /// touch the core once the core is gone).
  ::mcp::detail::AsyncScope startScope;

  std::unique_ptr<StdioServerRunner> stdioRunner;
  std::unique_ptr<StreamableHttpServerRunner> httpRunner;
};

CombinedServerRunner::CombinedServerRunner(ServerFactory serverFactory, CombinedServerRunnerOptions options)
  : impl_(std::make_unique<Impl>(std::move(serverFactory), std::move(options)))
{
}

CombinedServerRunner::~CombinedServerRunner()
{
  if (impl_)
  {
    // G-72: stop the stdio half first - it may be running the read loop on another
    // thread. stop() is noexcept and interrupts the read; then wait (bounded) for a
    // start() that may still run on another thread, so its trailing HTTP stop after
    // the stdio EOF never touches the core once the core is gone.
    if (impl_->stdioRunner != nullptr)
    {
      impl_->stdioRunner->stop();
    }
    static_cast<void>(impl_->startScope.join(kStartJoinLimit));
    // Ensure HTTP is stopped if it was running - must be noexcept-safe
    if (impl_->httpRunner && impl_->httpRunner->isRunning())
    {
      try
      {
        impl_->httpRunner->stop();
      }
      catch (...)
      {
        // Suppress exceptions in destructor - must not throw
        ::detail::suppressException();
      }
    }
  }
}

CombinedServerRunner::CombinedServerRunner(CombinedServerRunner &&other) noexcept = default;

auto CombinedServerRunner::operator=(CombinedServerRunner &&other) noexcept -> CombinedServerRunner &
{
  if (this != &other)
  {
    // G-72: stop the stdio half before moving (noexcept), then wait (bounded) for a
    // start() that may still run on this runner, so its trailing work never touches
    // the core once the core is replaced.
    if (impl_ != nullptr && impl_->stdioRunner != nullptr)
    {
      impl_->stdioRunner->stop();
    }
    if (impl_)
    {
      static_cast<void>(impl_->startScope.join(kStartJoinLimit));
    }
    // Stop HTTP if running before moving - must be noexcept-safe
    if (impl_ && impl_->httpRunner && impl_->httpRunner->isRunning())
    {
      try
      {
        impl_->httpRunner->stop();
      }
      catch (...)
      {
        // Suppress exceptions - must not throw
        ::detail::suppressException();
      }
    }
    impl_ = std::move(other.impl_);
  }
  return *this;
}

auto CombinedServerRunner::start() -> void
{
  if (!impl_)
  {
    return;
  }

  // G-72: start() liveness - see Impl::startScope.
  const std::optional<::mcp::detail::AsyncScope::Invocation> startFrame = impl_->startScope.tryEnter();

  // Start HTTP in background if enabled
  if (impl_->options.enableHttp)
  {
    startHttp();
  }

  // Run STDIO in foreground if enabled
  if (impl_->options.enableStdio)
  {
    runStdio();
  }
}

auto CombinedServerRunner::stop() -> void
{
  if (!impl_)
  {
    return;
  }

  // G-28 combined: stop the stdio half so its read loop is interrupted - the wake
  // propagates to a read blocked on the stdin descriptor. stop() is noexcept.
  if (impl_->stdioRunner != nullptr)
  {
    impl_->stdioRunner->stop();
  }

  // Stop HTTP if running - derive from underlying runner state
  if (impl_->options.enableHttp && impl_->httpRunner && impl_->httpRunner->isRunning())
  {
    stopHttp();
  }
}

auto CombinedServerRunner::runStdio() -> void
{
  if (!impl_->options.enableStdio)
  {
    throw std::runtime_error("STDIO transport is not enabled");
  }

  if (impl_->stdioRunner == nullptr)
  {
    throw std::runtime_error("STDIO runner is not initialized");
  }

  // Run STDIO - this blocks until EOF. Use custom streams if provided in options.
  // Ruling 1 (all-or-nothing start): if the stdio half throws, roll back the HTTP
  // half before propagating, so a failed start() never leaves HTTP running.
  try
  {
    if (impl_->options.stdioInput != nullptr && impl_->options.stdioOutput != nullptr && impl_->options.stdioError != nullptr)
    {
      impl_->stdioRunner->run(*impl_->options.stdioInput, *impl_->options.stdioOutput, *impl_->options.stdioError);
    }
    else
    {
      impl_->stdioRunner->run();
    }
  }
  catch (...)
  {
    if (impl_->options.enableHttp && impl_->httpRunner && impl_->httpRunner->isRunning())
    {
      stopHttp();
    }
    throw;
  }

  // After STDIO exits (EOF), stop HTTP if it's running
  // This matches the documented behavior: "on STDIO EOF it must stop HTTP before returning"
  if (impl_->options.enableHttp && impl_->httpRunner && impl_->httpRunner->isRunning())
  {
    stopHttp();
  }
}

auto CombinedServerRunner::startHttp() -> void
{
  if (!impl_)
  {
    return;
  }

  if (!impl_->options.enableHttp)
  {
    throw std::runtime_error("HTTP transport is not enabled");
  }

  if (impl_->httpRunner == nullptr)
  {
    throw std::runtime_error("HTTP runner is not initialized");
  }

  impl_->httpRunner->start();
}

auto CombinedServerRunner::stopHttp() -> void
{
  if (!impl_)
  {
    return;
  }

  if (impl_->httpRunner == nullptr)
  {
    return;
  }

  // Derive running state from underlying runner
  if (impl_->httpRunner->isRunning())
  {
    impl_->httpRunner->stop();
  }
}

auto CombinedServerRunner::isHttpRunning() const noexcept -> bool
{
  return impl_ && impl_->httpRunner && impl_->httpRunner->isRunning();
}

auto CombinedServerRunner::localPort() const noexcept -> std::uint16_t
{
  if (!impl_ || impl_->httpRunner == nullptr || !impl_->httpRunner->isRunning())
  {
    return 0;
  }
  return impl_->httpRunner->localPort();
}

auto CombinedServerRunner::options() const -> const CombinedServerRunnerOptions &
{
  static const CombinedServerRunnerOptions defaultOptions;
  if (!impl_)
  {
    return defaultOptions;
  }
  return impl_->options;
}

auto CombinedServerRunner::stdioRunner() -> StdioServerRunner *
{
  if (!impl_)
  {
    return nullptr;
  }
  return impl_->stdioRunner.get();
}

auto CombinedServerRunner::httpRunner() -> StreamableHttpServerRunner *
{
  if (!impl_)
  {
    return nullptr;
  }
  return impl_->httpRunner.get();
}

}  // namespace mcp::server
