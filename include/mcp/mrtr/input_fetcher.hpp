#pragma once

#include <mcp/client/form_elicitation_handler.hpp>
#include <mcp/client/roots_provider.hpp>
#include <mcp/client/sampling.hpp>
#include <mcp/client/url_elicitation_handler.hpp>
#include <mcp/mrtr/client_capability_kinds.hpp>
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
 * roots/list) into `inputResponses` via the legacy handler surfaces,
 * enforcing the client's declared capabilities and the same validation rules
 * as direct server-initiated requests.
 *
 * Every request in an `inputRequests` map is validated against
 * @p declaredCapabilities, handler presence, URL-mode elicitation URL rules,
 * form-mode schema restrictions, and sampling request semantics before any
 * user handler is invoked. Handler outputs are validated against form schema
 * and MCP result schemas (and `file://` root URI rules). The fetcher returns
 * `std::nullopt` (round rejection) on any failure — never a partial map.
 */
MCP_SDK_EXPORT auto makeInputFetcher(InputHandlerSet handlers, ClientCapabilityKinds declaredCapabilities, jsonrpc::RequestContext requestContext) -> MrtrRoundTrip::InputFetcher;

/**
 * @brief Convenience overload inferring declared capabilities from the
 * registered handlers in @p handlers (with `samplingTools` disabled).
 *
 * Enforces all request and response validation rules; callers that declare
 * capabilities separately from handler registration (such as `Client`) should
 * use the overload taking explicit `ClientCapabilityKinds`.
 */
MCP_SDK_EXPORT auto makeInputFetcher(InputHandlerSet handlers, jsonrpc::RequestContext requestContext) -> MrtrRoundTrip::InputFetcher;
}  // namespace mcp::mrtr
