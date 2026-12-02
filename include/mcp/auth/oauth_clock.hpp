#pragma once

#include <chrono>
#include <functional>

namespace mcp::auth
{

/// Injectable wall clock for token lifetimes and client assertions. An empty function means
/// std::chrono::system_clock::now.
using OAuthClock = std::function<std::chrono::system_clock::time_point()>;

}  // namespace mcp::auth
