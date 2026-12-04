#pragma once

#include <string>
#include <string_view>
#include <utility>

#include <jsoncons/json.hpp>
#include <mcp/jsonrpc/error_factories.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/response_factories.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/sdk/errors.hpp>

namespace mcp::ext
{

/**
 * @brief F1-03: `-32021` (MissingRequiredClientCapability) for a request the
 * server only serves when the client declares @p extensionId:
 * `data.requiredCapabilities.extensions[extensionId] = requiredSettings`.
 */
[[nodiscard]] inline auto makeMissingExtensionError(std::string_view extensionId,
                                                    jsoncons::json requiredSettings = jsoncons::json::object(),
                                                    std::string message = "Missing required client capability") -> sdk::JsonRpcError
{
  jsoncons::json extensions = jsoncons::json::object();
  extensions[extensionId] = std::move(requiredSettings);
  jsoncons::json requiredCapabilities = jsoncons::json::object();
  requiredCapabilities["extensions"] = std::move(extensions);
  jsoncons::json data = jsoncons::json::object();
  data["requiredCapabilities"] = std::move(requiredCapabilities);
  return jsonrpc::makeMissingRequiredClientCapabilityError(std::move(data), std::move(message));
}

/// Response form of makeMissingExtensionError for @p requestId.
[[nodiscard]] inline auto makeMissingExtensionResponse(const jsonrpc::RequestId &requestId,
                                                       std::string_view extensionId,
                                                       jsoncons::json requiredSettings = jsoncons::json::object()) -> jsonrpc::Response
{
  return jsonrpc::Response {jsonrpc::makeErrorResponse(makeMissingExtensionError(extensionId, std::move(requiredSettings)), requestId)};
}

}  // namespace mcp::ext
