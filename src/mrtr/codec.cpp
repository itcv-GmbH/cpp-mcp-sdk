#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "mcp/mrtr/codec.hpp"

namespace mcp::mrtr
{
namespace meta = mcp::sdk;

static auto setError(std::string *error, std::string message) -> void
{
  if (error != nullptr)
  {
    *error = std::move(message);
  }
}

static auto asString(const jsonrpc::JsonValue &value) -> std::string
{
  return value.as<std::string>();
}

auto classifyResultType(const jsonrpc::JsonValue &result, ResultKind *kind, std::string *error) -> bool
{
  if (!result.is_object())
  {
    setError(error, "result must be an object");
    return false;
  }

  if (!result.contains(std::string(meta::kResultTypeKey)))
  {
    // Backward compatibility: servers of earlier revisions do not emit
    // resultType; the client MUST treat the absent field as "complete".
    *kind = ResultKind::kComplete;
    return true;
  }

  const auto &resultType = result.at(std::string(meta::kResultTypeKey));
  if (!resultType.is_string())
  {
    setError(error, "result.resultType must be a string when present");
    return false;
  }

  const std::string value = asString(resultType);
  if (value == meta::kResultTypeComplete)
  {
    *kind = ResultKind::kComplete;
  }
  else if (value == meta::kResultTypeInputRequired)
  {
    *kind = ResultKind::kInputRequired;
  }
  else
  {
    // The schema allows extension-defined result types (e.g. the tasks
    // extension's "task"); callers treat them as opaque final results.
    *kind = ResultKind::kOther;
  }
  return true;
}

auto resultKindToString(ResultKind kind) -> std::string_view
{
  switch (kind)
  {
    case ResultKind::kComplete:
      return meta::kResultTypeComplete;
    case ResultKind::kInputRequired:
      return meta::kResultTypeInputRequired;
    case ResultKind::kOther:
      return {};
  }
  return {};
}

auto classifyInputRequest(const jsonrpc::JsonValue &requestValue, InputRequestKind *kind, std::string *error) -> bool
{
  if (!requestValue.is_object())
  {
    setError(error, "input request must be an object");
    return false;
  }

  if (!requestValue.contains("method") || !requestValue.at("method").is_string())
  {
    setError(error, "input request requires string 'method'");
    return false;
  }

  const std::string method = asString(requestValue.at("method"));
  if (requestValue.contains("params") && !requestValue.at("params").is_object())
  {
    setError(error, "input request 'params' must be an object when present");
    return false;
  }

  if (method == kElicitationCreateMethod)
  {
    *kind = InputRequestKind::kElicit;
  }
  else if (method == kSamplingCreateMessageMethod)
  {
    *kind = InputRequestKind::kSampling;
  }
  else if (method == kRootsListMethod)
  {
    *kind = InputRequestKind::kRoots;
  }
  else
  {
    *kind = InputRequestKind::kOther;
  }
  return true;
}

auto parseElicitRequest(const jsonrpc::JsonValue &requestValue, ElicitRequest &out, std::string *error) -> bool
{
  InputRequestKind kind = InputRequestKind::kOther;
  if (!classifyInputRequest(requestValue, &kind, error) || kind != InputRequestKind::kElicit)
  {
    setError(error, "elicitation/create request is malformed");
    return false;
  }

  // The schema requires `params` on elicitation/create.
  if (!requestValue.contains("params") || !requestValue.at("params").is_object())
  {
    setError(error, "elicitation/create requires object params");
    return false;
  }

  const auto &params = requestValue.at("params");
  ElicitRequest parsed;
  if (!params.contains("message") || !params.at("message").is_string())
  {
    setError(error, "elicitation/create requires string params.message");
    return false;
  }
  parsed.message = asString(params.at("message"));

  ElicitationMode mode = ElicitationMode::kForm;
  if (params.contains("mode"))
  {
    if (!params.at("mode").is_string())
    {
      setError(error, "elicitation/create params.mode must be a string when present");
      return false;
    }
    const std::string modeValue = asString(params.at("mode"));
    if (modeValue == "form")
    {
      mode = ElicitationMode::kForm;
    }
    else if (modeValue == "url")
    {
      mode = ElicitationMode::kUrl;
    }
    else
    {
      setError(error, "elicitation/create params.mode must be 'form' or 'url'");
      return false;
    }
  }
  parsed.mode = mode;

  if (mode == ElicitationMode::kUrl)
  {
    if (!params.contains("url") || !params.at("url").is_string())
    {
      setError(error, "elicitation/create url mode requires string params.url");
      return false;
    }
    parsed.url = asString(params.at("url"));
  }
  else if (!params.contains("requestedSchema") || !params.at("requestedSchema").is_object())
  {
    setError(error, "elicitation/create form mode requires object params.requestedSchema");
    return false;
  }
  else
  {
    parsed.requestedSchema = params.at("requestedSchema");
  }

  // The 2026-07-28 revision removed `elicitationId`; it is accepted (and
  // preserved for legacy peers) but never required.
  if (params.contains("elicitationId"))
  {
    if (!params.at("elicitationId").is_string())
    {
      setError(error, "elicitation/create params.elicitationId must be a string when present");
      return false;
    }
    parsed.elicitationId = asString(params.at("elicitationId"));
  }

  out = std::move(parsed);
  return true;
}

auto serializeElicitResult(const ElicitResult &result, jsonrpc::JsonValue &out) -> void
{
  jsonrpc::JsonValue serialized = jsonrpc::JsonValue::object();
  switch (result.action)
  {
    case ElicitationAction::kAccept:
      serialized["action"] = "accept";
      break;
    case ElicitationAction::kDecline:
      serialized["action"] = "decline";
      break;
    case ElicitationAction::kCancel:
      serialized["action"] = "cancel";
      break;
  }
  if (result.action == ElicitationAction::kAccept && result.content.has_value())
  {
    serialized["content"] = *result.content;
  }
  out = std::move(serialized);
}

auto parseListRootsRequest(const jsonrpc::JsonValue &requestValue, ListRootsRequest &out, std::string *error) -> bool
{
  InputRequestKind kind = InputRequestKind::kOther;
  if (!classifyInputRequest(requestValue, &kind, error) || kind != InputRequestKind::kRoots)
  {
    setError(error, "roots/list request is malformed");
    return false;
  }

  ListRootsRequest parsed;
  if (requestValue.contains("params"))
  {
    parsed.meta = requestValue.at("params");
  }
  out = std::move(parsed);
  return true;
}

auto parseCreateMessageRequest(const jsonrpc::JsonValue &requestValue, CreateMessageRequest &out, std::string *error) -> bool
{
  InputRequestKind kind = InputRequestKind::kOther;
  if (!classifyInputRequest(requestValue, &kind, error) || kind != InputRequestKind::kSampling)
  {
    setError(error, "sampling/createMessage request is malformed");
    return false;
  }

  // The schema requires `params` on sampling/createMessage.
  if (!requestValue.contains("params") || !requestValue.at("params").is_object())
  {
    setError(error, "sampling/createMessage requires object params");
    return false;
  }

  CreateMessageRequest parsed;
  parsed.params = requestValue.at("params");
  out = std::move(parsed);
  return true;
}

auto validateInputRequests(const InputRequests &requests, std::string *error) -> bool
{
  for (const auto &[key, value] : requests)
  {
    InputRequestKind kind = InputRequestKind::kOther;
    if (!classifyInputRequest(value, &kind, error))
    {
      setError(error, "inputRequests entry '" + key + "' is malformed");
      return false;
    }
    if (kind == InputRequestKind::kOther)
    {
      setError(error, "inputRequests entry '" + key + "' has unsupported method");
      return false;
    }
  }
  return true;
}

auto parseInputRequiredResult(const jsonrpc::JsonValue &result, InputRequiredResult &out, std::string *error) -> bool
{
  if (!result.is_object())
  {
    setError(error, "input_required result must be an object");
    return false;
  }

  if (result.contains(std::string(meta::kResultTypeKey)) && !result.at(std::string(meta::kResultTypeKey)).is_string())
  {
    setError(error, "input_required result.resultType must be a string when present");
    return false;
  }

  InputRequiredResult parsed;
  if (result.contains(std::string(kInputRequestsField)))
  {
    const auto &inputRequests = result.at(std::string(kInputRequestsField));
    if (!inputRequests.is_object())
    {
      setError(error, "inputRequests must be an object");
      return false;
    }
    InputRequests requests;
    for (const auto &member : inputRequests.object_range())
    {
      const auto &key = member.key();
      InputRequestKind kind = InputRequestKind::kOther;
      if (!classifyInputRequest(member.value(), &kind, error))
      {
        setError(error, "inputRequests entry '" + key + "' is malformed");
        return false;
      }
      if (kind == InputRequestKind::kOther)
      {
        setError(error, "inputRequests entry '" + key + "' has unsupported method");
        return false;
      }
      requests.emplace(key, member.value());
    }
    parsed.inputRequests = std::move(requests);
  }

  if (result.contains(std::string(kRequestStateField)))
  {
    const auto &requestState = result.at(std::string(kRequestStateField));
    if (!requestState.is_string())
    {
      setError(error, "requestState must be a string");
      return false;
    }
    parsed.requestState = asString(requestState);
  }

  if (!parsed.inputRequests.has_value() && !parsed.requestState.has_value())
  {
    setError(error, "input_required result must include at least one of inputRequests or requestState");
    return false;
  }

  out = std::move(parsed);
  return true;
}

auto serializeInputRequiredResult(const InputRequiredResult &inputRequired, jsonrpc::JsonValue &out) -> void
{
  if (!inputRequired.inputRequests.has_value() && !inputRequired.requestState.has_value())
  {
    throw std::invalid_argument("InputRequiredResult must include at least one of inputRequests or requestState");
  }

  jsonrpc::JsonValue serialized = jsonrpc::JsonValue::object();
  serialized[std::string(meta::kResultTypeKey)] = std::string(meta::kResultTypeInputRequired);
  if (inputRequired.inputRequests.has_value())
  {
    jsonrpc::JsonValue requests = jsonrpc::JsonValue::object();
    for (const auto &[key, value] : *inputRequired.inputRequests)
    {
      requests[key] = value;
    }
    serialized[std::string(kInputRequestsField)] = std::move(requests);
  }
  if (inputRequired.requestState.has_value())
  {
    serialized[std::string(kRequestStateField)] = *inputRequired.requestState;
  }
  out = std::move(serialized);
}

auto addRetryInputs(jsonrpc::JsonValue &params, const InputResponses &responses, std::optional<std::string_view> requestState, std::string *error) -> bool
{
  if (!params.is_object())
  {
    setError(error, "retry params must be an object");
    return false;
  }

  if (!responses.empty())
  {
    jsonrpc::JsonValue serialized = jsonrpc::JsonValue::object();
    for (const auto &[key, value] : responses)
    {
      serialized[key] = value;
    }
    params[std::string(kInputResponsesField)] = std::move(serialized);
  }

  if (requestState.has_value())
  {
    params[std::string(kRequestStateField)] = std::string(*requestState);
  }
  return true;
}

auto extractRetryInputs(const jsonrpc::JsonValue &params, InputResponses &responses, std::optional<RequestState> &requestState, std::string *error) -> bool
{
  if (!params.is_object())
  {
    setError(error, "request params must be an object");
    return false;
  }

  InputResponses parsedResponses;
  if (params.contains(std::string(kInputResponsesField)))
  {
    const auto &inputResponses = params.at(std::string(kInputResponsesField));
    if (!inputResponses.is_object())
    {
      setError(error, "inputResponses must be an object");
      return false;
    }
    for (const auto &member : inputResponses.object_range())
    {
      const auto &key = member.key();
      if (!member.value().is_object())
      {
        setError(error, "inputResponses entry '" + key + "' must be an object");
        return false;
      }
      parsedResponses.emplace(key, member.value());
    }
  }

  std::optional<RequestState> parsedRequestState;
  if (params.contains(std::string(kRequestStateField)))
  {
    const auto &state = params.at(std::string(kRequestStateField));
    if (!state.is_string())
    {
      setError(error, "requestState must be a string");
      return false;
    }
    parsedRequestState = asString(state);
  }

  responses = std::move(parsedResponses);
  requestState = std::move(parsedRequestState);
  return true;
}

auto checkInputResponseKeys(
  const InputResponses &responses, const InputRequests &expectedRequests, std::vector<std::string> &missing, std::vector<std::string> &unknown, std::string *error) -> bool
{
  missing.clear();
  unknown.clear();

  std::unordered_set<std::string> expectedKeys;
  expectedKeys.reserve(expectedRequests.size());
  for (const auto &[key, value] : expectedRequests)
  {
    expectedKeys.insert(key);
  }

  for (const auto &[key, value] : responses)
  {
    if (expectedKeys.find(key) == expectedKeys.end())
    {
      unknown.push_back(key);
    }
  }
  for (const auto &[key, value] : expectedRequests)
  {
    if (responses.find(key) == responses.end())
    {
      missing.push_back(key);
    }
  }

  if (!unknown.empty())
  {
    std::string detail;
    for (std::size_t i = 0; i < unknown.size(); ++i)
    {
      if (i > 0)
      {
        detail += ", ";
      }
      detail += "'" + unknown[i] + "'";
    }
    setError(error, "inputResponses contains keys not present in inputRequests: " + detail);
    return false;
  }
  return true;
}

enum class ScanResult : std::uint8_t
{
  kOk,
  kDuplicate,
  kMalformed,
};

static auto scanValue(std::string_view text, std::size_t &pos, std::string *duplicateKey) -> ScanResult;
static auto scanObject(std::string_view text, std::size_t &pos, std::string *duplicateKey) -> ScanResult;

static auto skipWhitespace(std::string_view text, std::size_t &pos) -> void
{
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r'))
  {
    ++pos;
  }
}

static auto parseString(std::string_view text, std::size_t &pos, std::string &out) -> ScanResult
{
  if (pos >= text.size() || text[pos] != '"')
  {
    return ScanResult::kMalformed;
  }
  ++pos;
  out.clear();
  while (pos < text.size())
  {
    const char current = text[pos];
    if (current == '"')
    {
      ++pos;
      return ScanResult::kOk;
    }
    if (current == '\\')
    {
      if (pos + 1 >= text.size())
      {
        return ScanResult::kMalformed;
      }
      out.push_back(text[pos + 1]);
      pos += 2;
    }
    else
    {
      out.push_back(current);
      ++pos;
    }
  }
  return ScanResult::kMalformed;
}

// NOLINTNEXTLINE(misc-no-recursion) - recursive descent JSON scanning is intentional.
static auto scanArray(std::string_view text, std::size_t &pos, std::string *duplicateKey) -> ScanResult
{
  if (pos >= text.size() || text[pos] != '[')
  {
    return ScanResult::kMalformed;
  }
  ++pos;
  skipWhitespace(text, pos);
  if (pos < text.size() && text[pos] == ']')
  {
    ++pos;
    return ScanResult::kOk;
  }
  for (;;)
  {
    skipWhitespace(text, pos);
    const ScanResult valueResult = scanValue(text, pos, duplicateKey);
    if (valueResult != ScanResult::kOk)
    {
      return valueResult;
    }
    skipWhitespace(text, pos);
    if (pos >= text.size())
    {
      return ScanResult::kMalformed;
    }
    if (text[pos] == ']')
    {
      ++pos;
      return ScanResult::kOk;
    }
    if (text[pos] != ',')
    {
      return ScanResult::kMalformed;
    }
    ++pos;
  }
}

static auto scanNumber(std::string_view text, std::size_t &pos) -> ScanResult
{
  if (pos >= text.size())
  {
    return ScanResult::kMalformed;
  }
  if (text[pos] == '-')
  {
    ++pos;
  }
  bool foundDigit = false;
  while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
  {
    foundDigit = true;
    ++pos;
  }
  if (!foundDigit)
  {
    return ScanResult::kMalformed;
  }
  if (pos < text.size() && text[pos] == '.')
  {
    ++pos;
    bool foundFraction = false;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
    {
      foundFraction = true;
      ++pos;
    }
    if (!foundFraction)
    {
      return ScanResult::kMalformed;
    }
  }
  if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E'))
  {
    ++pos;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-'))
    {
      ++pos;
    }
    bool foundExponent = false;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
    {
      foundExponent = true;
      ++pos;
    }
    if (!foundExponent)
    {
      return ScanResult::kMalformed;
    }
  }
  return ScanResult::kOk;
}

static auto scanLiteral(std::string_view text, std::size_t &pos, std::string_view literal) -> ScanResult
{
  if (text.substr(pos, literal.size()) != literal)
  {
    return ScanResult::kMalformed;
  }
  pos += literal.size();
  return ScanResult::kOk;
}

// NOLINTNEXTLINE(misc-no-recursion) - recursive descent JSON scanning is intentional.
static auto scanValue(std::string_view text, std::size_t &pos, std::string *duplicateKey) -> ScanResult
{
  skipWhitespace(text, pos);
  if (pos >= text.size())
  {
    return ScanResult::kMalformed;
  }
  switch (text[pos])
  {
    case '{':
      return scanObject(text, pos, duplicateKey);
    case '[':
      return scanArray(text, pos, duplicateKey);
    case '"':
    {
      std::string unused;
      return parseString(text, pos, unused);
    }
    case 't':
      return scanLiteral(text, pos, "true");
    case 'f':
      return scanLiteral(text, pos, "false");
    case 'n':
      return scanLiteral(text, pos, "null");
    default:
      return scanNumber(text, pos);
  }
}

// NOLINTNEXTLINE(misc-no-recursion) - recursive descent JSON scanning is intentional.
static auto scanObject(std::string_view text, std::size_t &pos, std::string *duplicateKey) -> ScanResult
{
  if (pos >= text.size() || text[pos] != '{')
  {
    return ScanResult::kMalformed;
  }
  ++pos;
  skipWhitespace(text, pos);
  if (pos < text.size() && text[pos] == '}')
  {
    ++pos;
    return ScanResult::kOk;
  }

  std::unordered_set<std::string> seenKeys;
  for (;;)
  {
    skipWhitespace(text, pos);
    std::string key;
    const ScanResult keyResult = parseString(text, pos, key);
    if (keyResult != ScanResult::kOk)
    {
      return keyResult;
    }
    if (!seenKeys.insert(key).second)
    {
      if (duplicateKey != nullptr)
      {
        *duplicateKey = key;
      }
      return ScanResult::kDuplicate;
    }
    skipWhitespace(text, pos);
    if (pos >= text.size() || text[pos] != ':')
    {
      return ScanResult::kMalformed;
    }
    ++pos;
    const ScanResult valueResult = scanValue(text, pos, duplicateKey);
    if (valueResult != ScanResult::kOk)
    {
      return valueResult;
    }
    skipWhitespace(text, pos);
    if (pos >= text.size())
    {
      return ScanResult::kMalformed;
    }
    if (text[pos] == '}')
    {
      ++pos;
      return ScanResult::kOk;
    }
    if (text[pos] != ',')
    {
      return ScanResult::kMalformed;
    }
    ++pos;
  }
}

auto hasDuplicateObjectKeys(std::string_view jsonText, std::string *duplicateKey) -> bool
{
  std::size_t pos = 0;
  const ScanResult result = scanValue(jsonText, pos, duplicateKey);
  return result == ScanResult::kDuplicate;
}

auto parseClientCapabilityKinds(const jsonrpc::JsonValue &clientCapabilities, ClientCapabilityKinds &kinds) -> void
{
  const auto isDeclared = [](const jsonrpc::JsonValue &value) -> bool
  {
    // Capability values are objects per the schema; a boolean is accepted
    // only when explicitly true — `false` must never read as declared.
    return value.is_object() || (value.is_bool() && value.as<bool>());
  };

  ClientCapabilityKinds parsed;
  if (clientCapabilities.is_object())
  {
    if (clientCapabilities.contains(std::string(kElicitationCapability)))
    {
      const auto &elicitation = clientCapabilities.at(std::string(kElicitationCapability));
      if (elicitation.is_object())
      {
        // Backward compatibility per the 2026-07-28 spec: an EMPTY
        // capabilities object declares form mode only. A non-empty object
        // declares exactly the modes it lists (e.g. `{ "url": {} }`
        // declares URL mode only, not form).
        const bool hasForm = elicitation.contains("form") && isDeclared(elicitation.at("form"));
        parsed.elicitationForm = elicitation.empty() || hasForm;
        if (elicitation.contains("url"))
        {
          parsed.elicitationUrl = isDeclared(elicitation.at("url"));
        }
      }
      else if (elicitation.is_bool())
      {
        parsed.elicitationForm = elicitation.as<bool>();
        parsed.elicitationUrl = parsed.elicitationForm;
      }
    }
    if (clientCapabilities.contains(std::string(kSamplingCapability)))
    {
      parsed.sampling = isDeclared(clientCapabilities.at(std::string(kSamplingCapability)));
    }
    if (clientCapabilities.contains(std::string(kRootsCapability)))
    {
      parsed.roots = isDeclared(clientCapabilities.at(std::string(kRootsCapability)));
    }
  }
  kinds = parsed;
}

auto supportsInputRequest(InputRequestKind kind, const ClientCapabilityKinds &kinds) -> bool
{
  switch (kind)
  {
    case InputRequestKind::kElicit:
      return kinds.elicitationForm || kinds.elicitationUrl;
    case InputRequestKind::kSampling:
      return kinds.sampling;
    case InputRequestKind::kRoots:
      return kinds.roots;
    case InputRequestKind::kOther:
      return false;
  }
  return false;
}

auto supportsElicitationMode(ElicitationMode mode, const ClientCapabilityKinds &kinds) -> bool
{
  switch (mode)
  {
    case ElicitationMode::kForm:
      return kinds.elicitationForm;
    case ElicitationMode::kUrl:
      return kinds.elicitationUrl;
  }
  return false;
}

auto isInputRequiredSupportedMethod(std::string_view method) noexcept -> bool
{
  return method == kCallToolMethod || method == kReadResourceMethod || method == kGetPromptMethod;
}

}  // namespace mcp::mrtr
