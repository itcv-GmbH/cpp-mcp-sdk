#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/jsonrpc/types.hpp>
#include <mcp/sdk/meta.hpp>

namespace mcp::mrtr
{

/**
 * Capability prefixes inside `io.modelcontextprotocol/clientCapabilities`
 * (the `_meta` key itself is `mcp::sdk::kMetaClientCapabilitiesKey`).
 */
inline constexpr std::string_view kElicitationCapability = "elicitation";
inline constexpr std::string_view kSamplingCapability = "sampling";
inline constexpr std::string_view kRootsCapability = "roots";

/**
 * Methods the server may embed in `inputRequests` (InputRequests values).
 */
inline constexpr std::string_view kElicitationCreateMethod = "elicitation/create";
inline constexpr std::string_view kSamplingCreateMessageMethod = "sampling/createMessage";
inline constexpr std::string_view kRootsListMethod = "roots/list";

/**
 * Client request methods on which a server MAY respond with an
 * `input_required` result (per the 2026-07-28 specification).
 */
inline constexpr std::string_view kCallToolMethod = "tools/call";
inline constexpr std::string_view kReadResourceMethod = "resources/read";
inline constexpr std::string_view kGetPromptMethod = "prompts/get";

/**
 * Field names of the MRTR result/parameter surfaces. The `resultType` field
 * name and its core values live in `mcp::sdk` (`kResultTypeKey`,
 * `kResultTypeComplete`, `kResultTypeInputRequired`).
 */
inline constexpr std::string_view kInputRequestsField = "inputRequests";
inline constexpr std::string_view kInputResponsesField = "inputResponses";
inline constexpr std::string_view kRequestStateField = "requestState";

/**
 * Recommended cap on the number of wire attempts (initial request plus
 * retries) a client performs for one logical MRTR request. The spec allows
 * servers to return `input_required` repeatedly, so clients should bound
 * the loop; 5 attempts admits several input rounds while staying safe.
 */
inline constexpr std::size_t kMrtrMaxRoundTrips = 5;

/**
 * Classification of a result's `resultType` value. Values outside the core
 * set are preserved as extension strings (`kOther`); the schema allows
 * extension-defined values such as the tasks extension's `"task"`.
 */
enum class ResultKind : std::uint8_t
{
  kComplete,
  kInputRequired,
  kOther,
};

/**
 * The user action of an elicitation response (`ElicitResult.action`).
 */
enum class ElicitationAction : std::uint8_t
{
  kAccept,
  kDecline,
  kCancel,
};

/**
 * The mode of an elicitation request (`ElicitRequest.params.mode`).
 */
enum class ElicitationMode : std::uint8_t
{
  kForm,
  kUrl,
};

/**
 * Server-assigned identifier of one entry in `inputRequests`/
 * `inputResponses` maps. Opaque to the client.
 */
using InputKey = std::string;

/**
 * `InputRequests`: map of server-assigned keys to request objects
 * (one of `elicitation/create`, `sampling/createMessage`, `roots/list`).
 */
using InputRequests = std::map<InputKey, jsonrpc::JsonValue>;

/**
 * `InputResponses`: map of client responses for the server's input requests.
 * Keys correspond to the keys in the `InputRequests` map; values are the
 * client's result objects (ElicitResult, CreateMessageResult, ListRootsResult).
 */
using InputResponses = std::map<InputKey, jsonrpc::JsonValue>;

/**
 * Server-owned opaque request state. Clients MUST NOT inspect, parse,
 * modify, or make assumptions about its contents; they echo the exact value
 * back on the retry of the same request.
 */
using RequestState = std::string;

}  // namespace mcp::mrtr
