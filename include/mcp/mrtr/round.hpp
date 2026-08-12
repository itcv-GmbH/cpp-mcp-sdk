#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/mrtr/codec.hpp>
#include <mcp/mrtr/input_required_result.hpp>
#include <mcp/mrtr/types.hpp>

namespace mcp::mrtr
{

/**
 * @brief Drives one client request through the multi round-trip request
 * pattern (2026-07-28 and later peers).
 *
 * The wire semantics follow the specification:
 * - each retry is an independent JSON-RPC request with a fresh wire id;
 * - `inputResponses`/`requestState` from an `input_required` result are
 *   attached only to the retry of the same logical request;
 * - `requestState` is an opaque echo (the exact server value), never sent
 *   when the server omitted it;
 * - exactly one attempt is in flight at a time; responses for stale or
 *   already-advanced wire ids are rejected (duplicate/mixed responses).
 *
 * Wire ids are allocated exclusively through the injected `WireIdProvider`
 * (the owning client remains the sole allocator, so retries can never
 * collide with ids of parallel requests); the round additionally verifies
 * every id differs from all ids it used before. State transitions: build
 * attempt 1 -> accept (kRetry | kComplete | kRejected) -> build attempt 2
 * -> ... -> kComplete/kRejected/cancel.
 */
class MCP_SDK_EXPORT MrtrRoundTrip
{
public:
  /**
   * @brief Collects client responses for the server's `inputRequests`.
   *
   * Returning `std::nullopt` means the client declined or could not fulfill
   * the requests (the round is rejected; the caller decides how to surface
   * the failure to the user).
   */
  using InputFetcher = std::function<std::optional<InputResponses>(const InputRequiredResult &)>;

  /**
   * @brief Allocates the JSON-RPC id of the next wire attempt. Should come
   * from the owning client's global request-id counter; each call must yield
   * an id no other outstanding request uses.
   */
  using WireIdProvider = std::function<jsonrpc::RequestId()>;

  enum class Outcome : std::uint8_t
  {
    kRetry,  // result requested more input; call buildNextRequest() and send it
    kComplete,  // final response (successful complete result or JSON-RPC error)
    kRejected,  // protocol violation or unfillable input request; see problem
  };

  ~MrtrRoundTrip() = default;

  /**
   * @param method The original client request method (e.g. `tools/call`).
   * @param baseParams The original request params; every retry copies them
   *   and adds `inputResponses`/`requestState`.
   * @param initialWireId The JSON-RPC id of the first attempt, used when no
   *   `wireIdProvider` is given; with a provider, the first attempt id comes
   *   from the provider.
   * @param logicalId Client-side correlation id preserved across retries;
   *   `initialWireId` when omitted.
   * @param inputFetcher Callback that produces `inputResponses`; may be null
   *   only if no server round will carry `inputRequests`.
   * @param wireIdProvider Allocates ids for every attempt when set; invoked
   *   exactly once per attempt.
   */
  MrtrRoundTrip(std::string method,
                jsonrpc::JsonValue baseParams,
                const jsonrpc::RequestId &initialWireId,
                std::optional<jsonrpc::RequestId> logicalId = std::nullopt,
                InputFetcher inputFetcher = nullptr,
                WireIdProvider wireIdProvider = nullptr);

  MrtrRoundTrip(const MrtrRoundTrip &) = delete;
  auto operator=(const MrtrRoundTrip &) -> MrtrRoundTrip & = delete;
  MrtrRoundTrip(MrtrRoundTrip &&) noexcept = default;
  auto operator=(MrtrRoundTrip &&) noexcept -> MrtrRoundTrip & = default;

  /**
   * @brief Whether the next attempt may be built (initial state or after a
   * `kRetry` outcome).
   */
  [[nodiscard]] auto isAwaitingSend() const noexcept -> bool;

  /**
   * @brief Whether a wire attempt was built and is awaiting its response.
   */
  [[nodiscard]] auto isAwaitingResponse() const noexcept -> bool;

  /**
   * @brief Whether the round terminated (kComplete, kRejected, or cancel).
   */
  [[nodiscard]] auto isFinished() const noexcept -> bool;

  /**
   * @brief True once cancellation was requested.
   */
  [[nodiscard]] auto cancelled() const noexcept -> bool;

  /**
   * @brief The client-side correlation id preserved across all retries.
   */
  [[nodiscard]] auto logicalId() const noexcept -> const jsonrpc::RequestId &;

  /**
   * @brief The JSON-RPC id of the current (or last built) attempt.
   */
  [[nodiscard]] auto wireId() const noexcept -> const jsonrpc::RequestId &;

  /**
   * @brief Number of wire attempts built so far (>= 1 after the first send).
   */
  [[nodiscard]] auto attempts() const noexcept -> std::size_t;

  /**
   * @brief The request method of this round.
   */
  [[nodiscard]] auto method() const noexcept -> const std::string &;

  /**
   * @brief Builds the request for the next attempt with a fresh wire id.
   *
   * The first call builds the initial request; subsequent calls (after a
   * `kRetry` outcome) attach the collected `inputResponses` and the exact
   * `requestState` echo. Throws `std::logic_error` when no attempt may be
   * built (double send, cancelled, or the round already finished), or when
   * the wire id provider reuses an id this round already used.
   */
  auto buildNextRequest() -> jsonrpc::Request;

  /**
   * @brief Feeds the wire response for the current attempt.
   *
   * Returns:
   * - `kRetry`: the result was an `input_required` result; the input
   *   fetcher was consulted (when `inputRequests` were present) and the
   *   retry inputs are staged for `buildNextRequest()`.
   * - `kComplete`: the response terminates the round (`complete` or
   *   extension result type, or a JSON-RPC error response).
   * - `kRejected`: malformed input, duplicate/stale response ids, or the
   *   client cannot fulfill the `inputRequests`; `*problem` describes it.
   */
  auto accept(const jsonrpc::Response &response, std::string *problem = nullptr) -> Outcome;

  /**
   * @brief Cancels the round. `buildNextRequest()` throws and `accept()`
   * rejects afterwards.
   */
  auto cancel() -> void;

private:
  auto handleInputRequired(const jsonrpc::JsonValue &result, std::string *problem) -> Outcome;

  std::string method_;
  jsonrpc::JsonValue baseParams_;
  jsonrpc::RequestId initialWireId_;
  jsonrpc::RequestId logicalId_;
  InputFetcher inputFetcher_;
  WireIdProvider wireIdProvider_;
  std::optional<RequestState> requestState_;
  InputResponses pendingResponses_;
  jsonrpc::RequestId currentWireId_ {std::int64_t {0}};
  std::vector<jsonrpc::RequestId> usedWireIds_;
  std::size_t attempts_ = 0;
  bool sent_ = false;
  bool retryPending_ = false;
  bool cancelled_ = false;
  bool finished_ = false;
};

}  // namespace mcp::mrtr
