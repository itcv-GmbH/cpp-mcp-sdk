#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mcp/server/resource_content.hpp"

#include "mcp/jsonrpc/types.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/resource_content_kind.hpp"

namespace mcp::server
{

auto ResourceContent::text(std::string uri,
                           std::string text,
                           std::optional<std::string> mimeType,
                           std::optional<jsonrpc::JsonValue> annotations,
                           std::optional<jsonrpc::JsonValue> metadata) -> ResourceContent
{
  ResourceContent content;
  content.uri = std::move(uri);
  content.mimeType = std::move(mimeType);
  content.kind = ResourceContentKind::kText;
  content.value = std::move(text);
  content.annotations = std::move(annotations);
  content.metadata = std::move(metadata);
  return content;
}

auto ResourceContent::blobBase64(std::string uri,
                                 std::string blobBase64,
                                 std::optional<std::string> mimeType,
                                 std::optional<jsonrpc::JsonValue> annotations,
                                 std::optional<jsonrpc::JsonValue> metadata) -> ResourceContent
{
  ResourceContent content;
  content.uri = std::move(uri);
  content.mimeType = std::move(mimeType);
  content.kind = ResourceContentKind::kBlobBase64;
  content.value = std::move(blobBase64);
  content.annotations = std::move(annotations);
  content.metadata = std::move(metadata);
  return content;
}

auto ResourceContent::blobBytes(std::string uri,
                                const std::vector<std::uint8_t> &blobBytes,
                                std::optional<std::string> mimeType,
                                std::optional<jsonrpc::JsonValue> annotations,
                                std::optional<jsonrpc::JsonValue> metadata) -> ResourceContent
{
  const std::string byteView(blobBytes.begin(), blobBytes.end());
  return blobBase64(std::move(uri), server::detail::encodeStandardBase64(byteView), std::move(mimeType), std::move(annotations), std::move(metadata));
}

}  // namespace mcp::server
