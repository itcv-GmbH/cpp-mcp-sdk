#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/ext/server_card/server_card.hpp>
#include <mcp/ext/server_card/server_card_publisher_options.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/server_factory.hpp>
#include <mcp/server/streamable_http_server_runner_options.hpp>
#include <mcp/transport/http/http_route.hpp>

namespace mcp::ext::server_card
{

/**
 * @brief Serves a ServerCard next to a Streamable HTTP endpoint.
 *
 * `GET <endpoint>/server-card` is answered before origin checks and
 * authorization with `application/mcp-server-card+json`, the four CORS
 * headers, `Cache-Control` and a strong `ETag`; a request whose
 * `If-None-Match` matches gets `304 Not Modified`. `OPTIONS` (CORS
 * preflight) answers 204 with the CORS headers. The routes are only handed
 * out after the card was checked against the server's `server/discover`
 * identity, so a runner never starts with a contradicting card.
 */
class MCP_SDK_EXPORT ServerCardPublisher
{
public:
  /// Throws ServerCardError: kDisclosure when the card carries credentials
  /// or internal addresses, kInvalidArgument for incomplete catalog options.
  explicit ServerCardPublisher(ServerCard card, ServerCardPublisherOptions options = {});

  [[nodiscard]] auto card() const noexcept -> const ServerCard &;

  /// Strong entity tag of the served card, quoted (`"..."`).
  [[nodiscard]] auto etag() const noexcept -> const std::string &;

  /// Throws ServerCardError (kContradiction) naming every field of the card
  /// that contradicts what @p server reports in `server/discover`
  /// (ServerCard::contradictions).
  auto verifyConsistency(const server::Server &server) const -> void;

  /// Verifies consistency with @p server, then returns the card route
  /// (`<endpointPath>/server-card`) and, when enabled, the AI Catalog route.
  [[nodiscard]] auto routes(const server::Server &server, std::string_view endpointPath) const -> std::vector<transport::http::HttpRoute>;

  /// Builds one Server with @p factory (the factory the runner will use),
  /// verifies the card against it and appends routes() for
  /// `options.transportOptions.http.endpoint.path` to `options.routes`.
  /// Throws before changing @p options when the card contradicts the server.
  auto attach(server::StreamableHttpServerRunnerOptions &options, const server::ServerFactory &factory) const -> void;

private:
  struct State;
  std::shared_ptr<const State> state_;
};

}  // namespace mcp::ext::server_card
