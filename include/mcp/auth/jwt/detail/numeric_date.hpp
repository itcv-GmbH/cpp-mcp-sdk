#pragma once

#include <chrono>
#include <cmath>
#include <limits>
#include <type_traits>

namespace mcp::auth::jwt::detail
{

/// Converts an RFC 7519 NumericDate (seconds since the Unix epoch, possibly fractional) into
/// @p Duration, clamping out-of-range values to [Duration::min(), Duration::max()] without
/// floating-point-to-integer overflow UB. NaN yields Duration::zero(); +/-infinity clamp to
/// Duration::max() / Duration::min().
template<typename Duration>
[[nodiscard]] auto numericDateToDuration(double seconds) noexcept -> Duration
{
  using Rep = typename Duration::rep;
  using Period = typename Duration::period;
  static_assert(std::is_integral_v<Rep> && std::is_signed_v<Rep>, "Duration::rep must be a signed integral type");

  if (std::isnan(seconds))
  {
    return Duration::zero();
  }
  // Parenthesized to prevent Windows <windows.h> min/max macro expansion without NOMINMAX.
  // NOLINTBEGIN(readability-redundant-parentheses)
  constexpr auto kMaxTicks = static_cast<double>((std::numeric_limits<Rep>::max)());
  constexpr auto kMinTicks = static_cast<double>((std::numeric_limits<Rep>::min)());
  constexpr auto kNum = static_cast<double>(Period::num);
  constexpr auto kDen = static_cast<double>(Period::den);
  constexpr double kCoarseRangeMultiplier = 2.0;
  constexpr double kMaxSecondsCoarse = (kMaxTicks / kDen) * kNum * kCoarseRangeMultiplier;
  constexpr double kMinSecondsCoarse = (kMinTicks / kDen) * kNum * kCoarseRangeMultiplier;

  if (seconds >= kMaxSecondsCoarse)
  {
    return (Duration::max)();
  }

  if (seconds <= kMinSecondsCoarse)
  {
    return (Duration::min)();
  }

  const double ticks = (seconds * kDen) / kNum;
  if (ticks >= kMaxTicks)
  {
    return (Duration::max)();
  }

  if (ticks <= kMinTicks)
  {
    return (Duration::min)();
  }
  // NOLINTEND(readability-redundant-parentheses)
  return Duration(static_cast<Rep>(ticks));
}

/// Converts an RFC 7519 NumericDate into a std::chrono::system_clock::time_point, clamping to
/// the clock's representable range on the current standard library.
[[nodiscard]] inline auto numericDateToTimePoint(double seconds) noexcept -> std::chrono::system_clock::time_point
{
  return std::chrono::system_clock::time_point(numericDateToDuration<std::chrono::system_clock::duration>(seconds));
}

}  // namespace mcp::auth::jwt::detail
