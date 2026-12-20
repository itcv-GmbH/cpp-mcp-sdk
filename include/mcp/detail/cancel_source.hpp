#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/strand.hpp>
#include <mcp/export.hpp>

namespace mcp::detail
{

/**
 * @brief Cooperative cancellation tree whose callbacks execute on their registered strand.
 *
 * Internal SDK primitive (`mcp::detail`, no ABI or API stability promise).
 *
 * - `CancelSource::cancel()` marks this source (and any child sources) cancelled and posts every
 *   callback registered with `Token::subscribe()` onto its associated strand — never running user
 *   or operation callbacks inline on the thread that requested cancellation.
 * - Registering on an already-cancelled `CancelToken` likewise posts the callback onto the given
 *   strand rather than running it inline on the caller's stack.
 * - `Token::subscribeInline()` is the one exception, for leaf work of the SDK alone: its callback
 *   runs on the thread that cancels (see there), so it needs no thread of any executor.
 * - Releasing or destroying a `Registration` prevents its callback from running if it has not yet
 *   started. It does not wait for a callback that is running on another thread.
 */
class MCP_SDK_EXPORT CancelSource
{
private:
  struct State;
  struct SlotState;

public:
  using Strand = boost::asio::strand<boost::asio::any_io_executor>;
  using Callback = std::function<void()>;

  /// Move-only RAII handle for a registered cancellation callback.
  class MCP_SDK_EXPORT Registration
  {
  public:
    Registration() noexcept = default;
    ~Registration() noexcept;

    Registration(const Registration &) = delete;
    auto operator=(const Registration &) -> Registration & = delete;

    Registration(Registration &&other) noexcept;
    auto operator=(Registration &&other) noexcept -> Registration &;

    [[nodiscard]] explicit operator bool() const noexcept { return slot_ != nullptr; }

    /// Unregisters the callback so it will not be invoked. Idempotent.
    auto release() noexcept -> void;

  private:
    friend class CancelSource;
    Registration(std::weak_ptr<State> state, std::uint64_t slotId, std::shared_ptr<SlotState> slot) noexcept;

    std::weak_ptr<State> state_;
    std::uint64_t slotId_ = 0;
    std::shared_ptr<SlotState> slot_;
  };

  /// Read-only view of a `CancelSource` passed to cancellable operations.
  class MCP_SDK_EXPORT Token
  {
  public:
    Token() noexcept = default;

    /// True if associated with a `CancelSource` that can be cancelled.
    [[nodiscard]] auto canBeCancelled() const noexcept -> bool;

    /// True once cancellation has been requested on the source (or an ancestor).
    [[nodiscard]] auto isCancelled() const noexcept -> bool;

    /// Registers @p callback to be posted to @p strand upon cancellation.
    [[nodiscard]] auto subscribe(Strand strand, Callback callback) const -> Registration;

    /// SDK-internal: registers @p callback to run on the thread that cancels the source (or an
    /// ancestor), inside `cancel()`, once the source's lock is released. On a source that is
    /// cancelled already, it runs at once on the calling thread, inside this call.
    ///
    /// For leaf work of the SDK only (offering an answer to a waiting caller, aborting an
    /// exchange): the callback must not block, must not call application code, and must not take
    /// a lock that any thread holds while it calls `cancel()`. A callback that is running when
    /// the registration is released may still be running after `release()` returns, as a posted
    /// callback may be on its strand: it must own (share) everything it touches.
    ///
    /// Destroying objects the application owns is the one effect on application code a callback
    /// may have: the HTTP server's callback on the runtime's shutdown token destroys the
    /// continuations and responses of the application still queued for its connections, which
    /// no strand of the shut-down runtime runs any more. It never calls them. The runtime's own
    /// drain does the same with the work it never ran: a function still queued on its executors
    /// when it shuts down is destroyed, unrun, on the draining thread. A destructor of such an
    /// object therefore runs inside `cancel()` - for the runtime's token, inside
    /// `Runtime::shutdown()` - and must not block on the runtime: it must not wait for work on
    /// its executors, for its threads or for its shutdown.
    [[nodiscard]] auto subscribeInline(Callback callback) const -> Registration;

  private:
    friend class CancelSource;
    explicit Token(std::shared_ptr<State> state) noexcept;

    /// Registers @p slot, or delivers it at once when the source is cancelled already.
    [[nodiscard]] auto add(std::shared_ptr<SlotState> slot) const -> Registration;

    std::shared_ptr<State> state_;
  };

  /// Strand-bound bridge from a `CancelToken` to a Boost.Asio `cancellation_signal`.
  /// Must be destroyed on (or after quiescent completion on) @p strand.
  class MCP_SDK_EXPORT AsioSignalBridge
  {
  public:
    AsioSignalBridge(const Token &token, Strand strand, boost::asio::cancellation_type_t type = boost::asio::cancellation_type::all);
    ~AsioSignalBridge() noexcept;

    AsioSignalBridge(const AsioSignalBridge &) = delete;
    auto operator=(const AsioSignalBridge &) -> AsioSignalBridge & = delete;
    AsioSignalBridge(AsioSignalBridge &&) = delete;
    auto operator=(AsioSignalBridge &&) -> AsioSignalBridge & = delete;

    [[nodiscard]] auto slot() noexcept -> boost::asio::cancellation_slot { return signal_.slot(); }

    auto release() noexcept -> void;

  private:
    struct Guard;

    boost::asio::cancellation_signal signal_;
    std::shared_ptr<Guard> guard_;
    Registration registration_;
  };

  CancelSource();
  ~CancelSource() noexcept = default;

  CancelSource(const CancelSource &) = default;
  auto operator=(const CancelSource &) -> CancelSource & = default;
  CancelSource(CancelSource &&) noexcept = default;
  auto operator=(CancelSource &&) noexcept -> CancelSource & = default;

  /// Creates a child `CancelSource` cancelled when either this source or the child is cancelled.
  [[nodiscard]] auto createChild() const -> CancelSource;

  /// Returns a lightweight `Token` observing this source.
  [[nodiscard]] auto token() const noexcept -> Token;

  /// True once `cancel()` has been called on this source or an ancestor.
  [[nodiscard]] auto isCancelled() const noexcept -> bool;

  /// Requests cancellation: runs the inline callbacks on this thread and posts all other active
  /// callbacks onto their registered strands.
  auto cancel() noexcept -> void;

private:
  explicit CancelSource(std::shared_ptr<State> state) noexcept;

  std::shared_ptr<State> state_;
};

using CancelToken = CancelSource::Token;
using CancelRegistration = CancelSource::Registration;

}  // namespace mcp::detail
