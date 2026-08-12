#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include <mcp/jsonrpc/all.hpp>

namespace mcp::transport::http
{

struct StreamableRequestResult
{
  std::vector<jsonrpc::Message> preResponseMessages;
  std::optional<jsonrpc::Response> response;
  bool useSse = false;
  bool terminateSseAfterResponse = true;
  bool closeSseConnection = false;
  std::optional<std::uint32_t> retryMilliseconds;

  /// Optional caller-chosen id for the request-scoped SSE response stream
  /// (stateless revisions only; used by subscriptions/listen so the stream is
  /// addressable via StreamableHttpServer::enqueueServerMessageToStream).
  /// When unset, the transport assigns an id. When set, the id must not
  /// already be registered.
  std::optional<std::string> streamId;
};

}  // namespace mcp::transport::http