#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mcp/auth/oauth_async_token_verifier.hpp"
#include "mcp/auth/oauth_authorization_request_context.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_server_authorization_options.hpp"
#include "mcp/auth/oauth_token_verification_request.hpp"
#include "mcp/auth/oauth_token_verification_result.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/transport/http/deferrable_request_handler.hpp"
#include "mcp/transport/http/http_route.hpp"
#include "mcp/transport/http/request_kind.hpp"
#include "mcp/transport/http/request_validation_result.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/session_lookup_state.hpp"
#include "mcp/transport/http/session_resolution.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "mcp/transport/http/streamable_http_server.hpp"
#include "mcp/transport/http/streamable_http_server_options.hpp"

// Private to the StreamableHttpServer sources (server.cpp and streamable_http_server_*.cpp):
// the state and helper types StreamableHttpServer::Impl is built from, and the
// declaration of Impl, whose member functions those sources define.

namespace mcp::transport::http
{
enum class StreamKind : std::uint8_t
{
  kGet,
  kPost,
};

inline constexpr std::uint16_t kStatusOk = 200;
inline constexpr std::uint16_t kStatusNoContent = 204;
inline constexpr std::uint16_t kStatusAccepted = 202;
inline constexpr std::uint16_t kStatusBadRequest = 400;
inline constexpr std::uint16_t kStatusUnauthorized = 401;
inline constexpr std::uint16_t kStatusForbidden = 403;
inline constexpr std::uint16_t kStatusNotFound = 404;
inline constexpr std::uint16_t kStatusMethodNotAllowed = 405;
inline constexpr std::uint16_t kStatusConflict = 409;
inline constexpr std::uint16_t kStatusInternalServerError = 500;
inline constexpr std::uint16_t kStatusServiceUnavailable = 503;
inline constexpr bool kTerminateStream = true;
inline constexpr bool kKeepStreamOpen = false;

inline constexpr std::string_view kWellKnownOAuthProtectedResourcePath = "/.well-known/oauth-protected-resource";
inline constexpr std::string_view kLegacyDefaultPostEndpointPath = "/rpc";
inline constexpr std::string_view kLegacyDefaultSseEndpointPath = "/events";

/// The verification a deferred request waited for: what was verified and the
/// result (std::nullopt: the verification failed, the token is refused).
struct DeferredVerification
{
  auth::OAuthTokenVerificationRequest request;
  std::optional<auth::OAuthTokenVerificationResult> result;
};

/// Runs a deferred request again once its verification is known.
using DeferredRequestPass = std::function<ServerResponse(const ServerRequest &, const DeferredVerification &)>;

/// How one pass over a request authorizes. A request is handled in one pass
/// unless its bearer token cannot be verified at once: the first pass then
/// stops at the authorization step without having changed anything, and a
/// second pass repeats the request with the verification result.
struct AuthorizationPass
{
  /// The channel that defers the request for a verification instead of waiting
  /// for it: set for the first pass of handleRequestDeferrable(), and for a
  /// second pass over a request that carries a settle record (the runtime's
  /// frame-holding path) and may repeat a verification that no longer matches
  /// the request. Null for handleRequest(), for any other second pass, which
  /// waits for the verifier instead, and for the pass after a repeated
  /// verification, which does not verify again.
  const std::shared_ptr<const ServerRequest> *request = nullptr;
  const HttpResumeFunction *resume = nullptr;
  const DeferredRequestPass *secondPass = nullptr;
  /// Second pass: the verification the previous pass started.
  const DeferredVerification *verified = nullptr;
  /// The pass after a repeated verification: a verification that still does not
  /// match the request refuses it as one that could not complete (401
  /// invalid_token) instead of being repeated again.
  bool verificationRepeated = false;
  /// Set by the authorization step when it deferred the request. The response
  /// it returned only unwinds the handlers and is discarded.
  bool deferred = false;
};

/// RFC 6750 section 3.1: a request without credentials gets no error code; a request whose
/// bearer token failed verification gets "invalid_token".
enum class UnauthorizedChallengeKind : std::uint8_t
{
  kMissingToken,
  kInvalidToken,
};

struct ModernRequestMetadata
{
  std::optional<std::string> protocolVersion;
  std::optional<jsoncons::json> clientCapabilities;
  std::optional<jsoncons::json> clientInfo;
  std::optional<std::string> logLevel;
};

struct StreamEventRecord
{
  std::uint64_t cursor = 0;
  mcp::http::sse::Event event;
};

struct StreamState
{
  std::string streamId;
  std::optional<std::string> sessionId;
  StreamKind kind = StreamKind::kGet;
  /// True for stateless-revision streams: no SSE event ids, no priming/resume
  /// events, no Last-Event-ID replay.
  bool modern = false;
  std::uint64_t nextCursor = 1;
  std::chrono::steady_clock::time_point openedAt = std::chrono::steady_clock::now();
  bool terminated = false;
  std::vector<StreamEventRecord> events;
  /// Live tail of an open stateless POST stream (subscriptions/listen seam):
  /// events pushed after the response was built go here instead of `events`.
  std::shared_ptr<SseStreamChannel> live;
};

/// Server messages a stateless request emits while it is handled, written
/// ahead of its response (handleModernPost).
struct PendingRequestStream
{
  std::vector<jsonrpc::Message> messages;
  /// Serialized size of `messages`.
  std::size_t bytes = 0;
};

struct LegacyCompatibilityConfiguration
{
  bool enabled = false;
  std::string postEndpointPath = std::string(kLegacyDefaultPostEndpointPath);
  std::string sseEndpointPath = std::string(kLegacyDefaultSseEndpointPath);
};

struct LegacySessionEventBuffer
{
  std::uint64_t nextCursor = 1;
  std::vector<StreamEventRecord> events;
};

namespace detail
{
// Helpers several of the sources use, each defined in one of them.
auto normalizeEndpointPath(std::string path) -> std::string;
auto sessionKey(const std::optional<std::string> &sessionId) -> std::string;
auto makeJsonRpcErrorBody(std::string message) -> std::string;
auto makeRetryGuidanceEvent(std::uint32_t retryMilliseconds) -> mcp::http::sse::Event;

// The built-in session directory of a transport used without a runner: it
// admits every request, which keeps the transport's own semantics
// (kActive-or-unknown from its own table, no eviction).
class DefaultSessionDirectory final : public SessionDirectory
{
public:
  auto admit(std::string_view /*sessionId*/) -> std::optional<SessionAdmission> override { return SessionAdmission {}; }
};
}  // namespace detail

struct StreamableHttpServer::Impl final : std::enable_shared_from_this<StreamableHttpServer::Impl>
{
  explicit Impl(StreamableHttpServerOptions options);
  Impl(const Impl &) = delete;
  Impl(Impl &&) = delete;
  auto operator=(const Impl &) -> Impl & = delete;
  auto operator=(Impl &&) -> Impl & = delete;
  ~Impl();

  /// The live tail a stateless stream's response hands to its reader (defined
  /// in streamable_http_server_post.cpp). It holds this transport weakly.
  class LiveTailReader;

  /// A live tail's reader closed it (LiveTailReader): frees the stream,
  /// unless the transport ended it already or its id now names another
  /// stream, and returns the stream-closed handler to run then.
  auto onLiveTailClosed(const std::string &streamId, const SseStreamChannel *channel) -> StreamClosedHandler;

  /// Unread bytes one stateless stream may hold, in its live tail or in what
  /// its request emits while it is handled: maxSseBufferedBytes, never less
  /// than one maximum-size message's event.
  [[nodiscard]] auto streamBufferBytes() const -> std::size_t;

  /// Unread events one stateless stream may hold: maxSseBufferedMessages,
  /// where zero sets no count limit (the byte limit still applies).
  [[nodiscard]] auto streamBufferEvents() const -> std::size_t;

  /// Tells whoever tracks the handler-chosen stream id @p chosenStreamId
  /// (StreamClosedHandler) that its stream could not be opened. Runs the
  /// handler outside the transport lock.
  auto reportStreamNotOpened(const std::optional<std::string> &chosenStreamId) const -> void;

  auto initializeLegacyCompatibilityConfiguration() -> void;
  auto initializeAuthorizationConfiguration() -> void;
  static auto makeAuthorizationRequestContext(const ServerRequest &request, const std::optional<std::string> &sessionId) -> auth::OAuthAuthorizationRequestContext;
  auto resolveRequiredScopes(const ServerRequest &request, const std::optional<std::string> &sessionId) const -> auth::OAuthScopeSet;
  auto unauthorizedResponse(const auth::OAuthScopeSet &requiredScopes, UnauthorizedChallengeKind kind) const -> ServerResponse;
  auto insufficientScopeResponse(const auth::OAuthScopeSet &requiredScopes) const -> ServerResponse;

  /// Verifies on the calling thread, or waits on it for the verification
  /// executor. std::nullopt when the verification failed.
  static auto verifyBlocking(const auth::OAuthServerAuthorizationOptions &authorization, const auth::OAuthTokenVerificationRequest &verificationRequest)
    -> std::optional<auth::OAuthTokenVerificationResult>;

  /// Outcome of the first pass's verification: decided (the inner optional is
  /// empty for a failed verification), or std::nullopt when the request was
  /// deferred and continues through `pass.resume`.
  using FirstPassVerification = std::optional<std::optional<auth::OAuthTokenVerificationResult>>;

  /// Verifies without holding this thread: on the verification executor when
  /// one is configured (an explicit choice, so it wins), otherwise through a
  /// verifier that can wait on its own. Runs with no transport lock held (row
  /// G-26).
  auto verifyWithoutWaiting(const auth::OAuthServerAuthorizationOptions &authorization,
                            const auth::OAuthTokenVerificationRequest &verificationRequest,
                            const AuthorizationPass &pass) const -> FirstPassVerification;

  auto authorizeRequest(const ServerRequest &request, RequestValidationResult &validation, AuthorizationPass &pass) const -> std::optional<ServerResponse>;
  auto handleProtectedResourceMetadataRequest(const ServerRequest &request) const -> std::optional<ServerResponse>;
  auto upsertSession(std::string sessionId, SessionLookupState state, std::optional<std::string> negotiatedProtocolVersion) -> void;
  auto sessionResolver(std::string_view sessionId) const -> SessionResolution;
  auto eraseStreamsForSession(const std::string &sessionId) -> void;
  auto removeSession(const std::string &sessionId) -> void;
  [[nodiscard]] auto isStreamExpired(const StreamState &stream) const -> bool;
  auto applySseBufferLimit(StreamState &stream) const -> void;
  auto appendPrimingEvent(StreamState &stream) const -> void;
  auto appendMessageEvent(StreamState &stream, const jsonrpc::Message &message) const -> bool;

  /// Marks a stream terminated; live readers see the end of the stream.
  static auto endStream(StreamState &stream) -> void;

  /// True while a stream can still carry events: not terminated and, for a
  /// live tail, not closed by its reader.
  static auto isStreamOpen(const StreamState &stream) -> bool;

  auto eraseStream(std::unordered_map<std::string, StreamState>::iterator streamIt) -> void;

  /// Writes a message to a stream's live tail. A stream whose reader closed
  /// the tail, whose tail overflowed (the reader fell behind by more than the
  /// configured SSE buffer) or that outlived maxSseStreamDuration is removed
  /// (false); a response message ends and removes the stream once its event
  /// is written. Live tails exist only on stateless streams, so no event id
  /// is emitted.
  auto deliverToLiveTail(std::unordered_map<std::string, StreamState>::iterator streamIt, const jsonrpc::Message &message) -> bool;

  auto applyLegacyBufferLimit(LegacySessionEventBuffer &buffer) const -> void;
  static auto legacySessionIdForRequest(const ServerRequest &request) -> std::optional<std::string>;
  auto appendLegacyMessage(const std::optional<std::string> &sessionId, const jsonrpc::Message &message) -> bool;
  auto appendLegacyMessagesFromResponse(const std::optional<std::string> &sessionId, const ServerResponse &response) -> bool;

  /// Creates a stream. When `streamIdOverride` is set, the stream is created
  /// under exactly that id (the stateless listen-stream seam: the request
  /// handler chooses an addressable id, e.g. the subscription id). Callers
  /// MUST ensure the id is not already registered (see handleModernPost).
  auto createStream(std::optional<std::string> sessionId, StreamKind kind, bool modern = false, const std::optional<std::string> &streamIdOverride = std::nullopt) -> StreamState &;

  static auto replayFromCursor(const StreamState &stream, std::uint64_t cursor) -> std::vector<mcp::http::sse::Event>;
  static auto replayLegacyFromCursor(const LegacySessionEventBuffer &buffer, std::uint64_t cursor) -> std::vector<mcp::http::sse::Event>;
  auto chooseTargetStream(const std::optional<std::string> &sessionId, const jsonrpc::Message &message) -> StreamState *;
  auto emitPendingMessages(StreamState &stream) -> void;
  auto validate(const ServerRequest &request, RequestKind requestKind, bool sessionRequiredOverride) const -> RequestValidationResult;
  static auto jsonResponse(std::uint16_t statusCode, std::string body) -> ServerResponse;
  static auto statusResponse(std::uint16_t statusCode) -> ServerResponse;

  /// `live` is the stream's live tail, set only for the response that opens
  /// a live stream (never for replays).
  static auto sseResponse(StreamState &stream, std::vector<mcp::http::sse::Event> events, bool terminateStream, std::shared_ptr<SseStreamSource> live = nullptr) -> ServerResponse;

  static auto legacySseResponse(const std::vector<mcp::http::sse::Event> &events) -> ServerResponse;
  static auto propagateSessionAndProtocolHeaders(const ServerResponse &source, ServerResponse &target) -> void;
  static auto rejectValidation(const RequestValidationResult &validation) -> ServerResponse;

  /// Builds an HTTP response carrying a JSON-RPC error, echoing the request id
  /// when known (modern-revision error semantics). The HTTP status is derived
  /// from the error code via @ref modernErrorStatus so MethodNotFound lands on
  /// 404 while protocol/validation failures stay on 400.
  static auto modernJsonRpcErrorResponse(const JsonRpcError &error, const std::optional<jsonrpc::RequestId> &id) -> ServerResponse;

  /// True when the request's `MCP-Protocol-Version` header declares a
  /// stateless revision (2026-07-28 or later). Used to reject modern-versioned
  /// GET/DELETE traffic: the modern revision has no GET stream and no sessions
  /// to delete, while the legacy GET/resume/DELETE semantics stay intact for
  /// pre-2026-07-28 peers.
  static auto requestDeclaresModernVersion(const ServerRequest &request) -> bool;

  /// Origin policy (mirrors the legacy validator's first phase): 403 when
  /// the configured policy refuses the request's Origin.
  auto rejectByOriginPolicy(const ServerRequest &request) const -> std::optional<ServerResponse>;

  auto handleModernPost(const ServerRequest &request,
                        const jsonrpc::Message &message,
                        const ModernRequestMetadata &metadata,
                        const std::optional<std::string> &headerVersion,
                        AuthorizationPass &pass,
                        const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>;

  /// Moves the server messages a stateless request emitted while it was handled
  /// (its pending request stream @p requestStreamId) into @p requestResult, ahead
  /// of its response, and erases the pending record.
  auto drainPendingRequestStream(const std::string &requestStreamId, StreamableRequestResult &requestResult) -> void;

  /// The response of a stateless request's result: the single construction a
  /// synchronous result and a deferred delivery both run through.
  auto buildModernPostResult(const std::string &requestStreamId, StreamableRequestResult requestResult) -> ServerResponse;

  /// The response of a session-era request's result: the single construction a
  /// synchronous result and a deferred delivery both run through. A successful
  /// initialize with @p generatedSessionId creates that session.
  auto buildPostResult(const std::optional<std::string> &generatedSessionId, const std::optional<std::string> &sessionIdForStream, StreamableRequestResult requestResult)
    -> ServerResponse;

  /// The legacy answer to a legacy POST: buffers the modern response @p modern
  /// into the legacy event buffer of @p legacySessionId (the legacy GET drains
  /// it) and answers 202 with the session and protocol headers. A modern error
  /// answer (400 and above) is the answer as it is.
  auto wrapLegacyPostAnswer(const std::optional<std::string> &legacySessionId, ServerResponse modern) -> ServerResponse;

  auto handlePost(const ServerRequest &request, AuthorizationPass &pass, const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>;
  auto handleLegacyPost(const ServerRequest &request, AuthorizationPass &pass, const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>;
  auto handleLegacyGet(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse;
  auto handleGet(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse;
  auto handleDelete(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse;

  /// Request target without its query string (extra routes ignore it).
  static auto pathWithoutQuery(std::string_view target) -> std::string_view;

  auto addRoute(HttpRoute route) -> void;
  auto handleRoute(const HttpRoute &route, const ServerRequest &request, AuthorizationPass &pass) const -> ServerResponse;
  auto handleRequest(const ServerRequest &request, AuthorizationPass &pass, const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>;

  /// Pushes a message to a specific stream. While a stateless request is
  /// still being handled its stream is pending: notifications are buffered
  /// and written ahead of the response (see handleModernPost). Otherwise this
  /// is the open-stream seam (subscriptions/listen), delivered through the
  /// stream's live tail when it has one. Returns false when the stream is
  /// unknown, terminated, closed by its live reader, or the message exceeds
  /// the configured limits. Response messages terminate the stream, matching
  /// enqueueServerMessage semantics. A stateless response stream never
  /// carries a JSON-RPC request (streamable-http.md: "The server MUST NOT
  /// send independent JSON-RPC requests on this stream"), and its pending
  /// part carries notifications only: the handler returns the response.
  auto enqueueServerMessageToStream(const std::string &streamId, const jsonrpc::Message &message) -> bool;

  auto terminateStream(const std::string &streamId) -> bool;
  auto enqueueServerMessage(const jsonrpc::Message &message, const std::optional<std::string> &sessionId) -> bool;

  std::string rootMetadataPath = std::string(kWellKnownOAuthProtectedResourcePath);
  std::string pathBasedMetadataPath = std::string(kWellKnownOAuthProtectedResourcePath);
  std::string protectedResourceMetadataBody;
  std::string challengeResourceMetadataUrl;
  /// The token verifier, when it can verify without holding the calling thread.
  std::shared_ptr<const auth::OAuthAsyncTokenVerifier> asyncTokenVerifier;
  LegacyCompatibilityConfiguration legacyCompatibility;

  StreamableHttpServerOptions options;
  StreamableRequestHandler requestHandler;
  /// The deferrable request-handler form (setDeferrableRequestHandler): wins
  /// over requestHandler when both are set. The runner's request path installs
  /// it so its session lookup and asyncHandleRequest kickoff never block.
  StreamableDeferrableRequestHandler deferrableRequestHandler;
  StreamableNotificationHandler notificationHandler;
  StreamableResponseHandler responseHandler;
  StreamOpenedHandler streamOpenedHandler;
  StreamClosedHandler streamClosedHandler;
  std::uint64_t nextStreamOrdinal = 0;

  /// The session directory request routing admits through (a runner attaches
  /// its registry); the built-in default admits every request.
  std::shared_ptr<SessionDirectory> sessionDirectory = std::make_shared<detail::DefaultSessionDirectory>();
  std::unordered_map<std::string, SessionResolution> sessions;
  std::unordered_map<std::string, StreamState> streams;
  std::vector<std::string> streamOrder;
  std::unordered_map<std::string, std::vector<jsonrpc::Message>> pendingMessagesBySession;
  std::unordered_map<std::string, LegacySessionEventBuffer> legacyEventsBySession;
  /// Stateless requests currently being handled: request-scoped stream id ->
  /// server messages emitted while handling (flushed ahead of the response).
  std::unordered_map<std::string, PendingRequestStream> pendingRequestStreams;
  /// Extra GET routes keyed by exact path (see HttpRoute).
  std::map<std::string, HttpRoute, std::less<>> routes;
  mutable std::mutex mutex;
};

}  // namespace mcp::transport::http
