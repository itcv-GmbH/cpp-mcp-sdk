#pragma once

#include <string_view>

#include <mcp/jsonrpc/types.hpp>

namespace mcp::client::detail
{

/// Result-type marker for non-cacheable MRTR interim results
/// (spec revision 2026-07-28, basic/patterns/mrtr).
inline constexpr std::string_view kInputRequiredResultType {"input_required", sizeof("input_required") - 1};

/**
 * @brief Returns true when the request params carry MRTR retry state, in
 * which case the produced result MUST NOT be cached.
 */
inline auto requestCarriesMrtrState(const jsonrpc::JsonValue &params) -> bool
{
  if (!params.is_object())
  {
    return false;
  }
  return params.contains("inputResponses") || params.contains("requestState");
}

/**
 * @brief Returns true when the result is an MRTR interim result
 * (resultType "input_required"), which is never cacheable.
 */
inline auto isInputRequiredResult(const jsonrpc::JsonValue &result) -> bool
{
  if (!result.is_object() || !result.contains("resultType") || !result["resultType"].is_string())
  {
    return false;
  }
  return result["resultType"].as<std::string>() == kInputRequiredResultType;
}

}  // namespace mcp::client::detail
