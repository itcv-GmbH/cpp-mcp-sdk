#pragma once

#include <mcp/client/form_elicitation_handler.hpp>
#include <mcp/client/roots_provider.hpp>
#include <mcp/client/sampling.hpp>
#include <mcp/client/url_elicitation_handler.hpp>
#include <mcp/mrtr/round.hpp>
#include <mcp/mrtr/types.hpp>

namespace mcp::mrtr
{

/**
 * @brief Bundles the client handlers used to fulfill modern `inputRequests`.
 *
 * The handler types are the existing client handler surfaces (also used by
 * the legacy server-initiated RPC paths): form/URL elicitation handlers,
 * the sampling handler, and the roots provider. An absent handler makes the
 * fetcher decline that request kind, which rejects the round.
 */
struct InputHandlerSet
{
  mcp::client::FormElicitationHandler formElicitation;
  mcp::client::UrlElicitationHandler urlElicitation;
  mcp::client::SamplingCreateMessageHandler sampling;
  mcp::client::RootsProvider roots;
};

/**
 * @brief Builds an `MrtrRoundTrip::InputFetcher` translating modern
 * `inputRequests` (elicitation/create form+URL, sampling/createMessage,
 * roots/list) into `inputResponses` via the legacy handler surfaces.
 *
 * The fetcher returns `std::nullopt` (round rejection) when a request kind
 * has no registered handler, a handler throws, or a handler declines —
 * never a partial response map. Roots returned by the provider must be
 * `file://` URIs, mirroring the legacy roots/list validation.
 */
MCP_SDK_EXPORT auto makeInputFetcher(InputHandlerSet handlers, jsonrpc::RequestContext requestContext) -> MrtrRoundTrip::InputFetcher;

}  // namespace mcp::mrtr
