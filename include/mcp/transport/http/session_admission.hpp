#pragma once

#include <functional>
#include <utility>

#include <mcp/detail/async_scope.hpp>
#include <mcp/export.hpp>

namespace mcp::transport::http
{

/// The token one admitted request holds across its dispatch
/// (SessionDirectory::admit()).
///
/// While the token lives, the request counts as in flight for its session:
/// the session registry keeps the session out of eviction and idle expiry,
/// and removes the session once its scope empties. The token is move-only
/// and its completion runs exactly once: moving it moves the in-flight mark
/// (the moved-from token holds nothing), and destroying it ends the mark
/// (the request completed) before the scope lease is released.
/// @p onComplete must not throw.
class MCP_SDK_EXPORT SessionAdmission
{
public:
  /// An admission that holds nothing.
  SessionAdmission() = default;

  /// Takes over the in-flight mark of one request: @p lease keeps the
  /// session's scope occupied until the admission ends, and @p onComplete
  /// runs once when the admission ends, before the lease is released.
  SessionAdmission(::mcp::detail::AsyncScope::Lease lease, std::function<void()> onComplete)
    : lease_(std::move(lease))
    , onComplete_(std::move(onComplete))
  {
  }

  SessionAdmission(const SessionAdmission &) = delete;
  auto operator=(const SessionAdmission &) -> SessionAdmission & = delete;

  SessionAdmission(SessionAdmission &&other) noexcept
    : lease_(std::move(other.lease_))
    , onComplete_(std::move(other.onComplete_))
  {
    // A moved-from std::function stays valid with its target (libc++), so
    // the source is cleared here: the completion runs exactly once.
    other.onComplete_ = nullptr;
  }

  auto operator=(SessionAdmission &&other) noexcept -> SessionAdmission &
  {
    if (this != &other)
    {
      finish();
      lease_ = std::move(other.lease_);
      onComplete_ = std::move(other.onComplete_);
      other.onComplete_ = nullptr;
    }
    return *this;
  }

  ~SessionAdmission() { finish(); }

private:
  auto finish() -> void
  {
    if (onComplete_)
    {
      const std::function<void()> onComplete = std::move(onComplete_);
      onComplete_ = nullptr;
      onComplete();
    }
  }

  ::mcp::detail::AsyncScope::Lease lease_;
  std::function<void()> onComplete_;
};

}  // namespace mcp::transport::http