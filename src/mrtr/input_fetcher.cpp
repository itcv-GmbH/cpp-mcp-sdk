#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mcp/mrtr/input_fetcher.hpp"

#include "mcp/client/elicitation_context.hpp"
#include "mcp/client/form_elicitation_request.hpp"
#include "mcp/client/roots_list_context.hpp"
#include "mcp/client/sampling_create_message_context.hpp"
#include "mcp/client/url_elicitation_request.hpp"
#include "mcp/detail/input_request_validation.hpp"
#include "mcp/mrtr/codec.hpp"

namespace mcp::mrtr
{

namespace
{

struct ValidatedInputRequest
{
  std::string key;
  InputRequestKind kind = InputRequestKind::kOther;
  std::optional<ElicitRequest> elicit;
  const jsonrpc::JsonValue *rawRequest = nullptr;
};

}  // namespace

static auto toMrtrAction(mcp::client::ElicitationAction action) -> ElicitationAction
{
  switch (action)
  {
    case mcp::client::ElicitationAction::kAccept:
      return ElicitationAction::kAccept;
    case mcp::client::ElicitationAction::kDecline:
      return ElicitationAction::kDecline;
    case mcp::client::ElicitationAction::kCancel:
      return ElicitationAction::kCancel;
  }
  return ElicitationAction::kCancel;
}

static auto serializeRoots(const std::vector<mcp::client::RootEntry> &roots, jsonrpc::JsonValue &out) -> bool
{
  jsonrpc::JsonValue rootsJson = jsonrpc::JsonValue::array();
  for (const auto &root : roots)
  {
    if (!::mcp::detail::isFileUri(root.uri))
    {
      return false;
    }
    jsonrpc::JsonValue rootJson = jsonrpc::JsonValue::object();
    rootJson["uri"] = root.uri;
    if (root.name.has_value())
    {
      rootJson["name"] = *root.name;
    }
    if (root.metadata.has_value())
    {
      rootJson["_meta"] = *root.metadata;
    }
    rootsJson.push_back(std::move(rootJson));
  }
  jsonrpc::JsonValue listRootsResult = jsonrpc::JsonValue::object();
  listRootsResult["roots"] = std::move(rootsJson);
  out = std::move(listRootsResult);
  return true;
}

static auto validateElicitInputRequest(const jsonrpc::JsonValue &value, const InputHandlerSet &handlers, const ClientCapabilityKinds &declaredCapabilities, ElicitRequest &out)
  -> bool
{
  ElicitRequest elicit;
  std::string error;
  if (!parseElicitRequest(value, elicit, &error))
  {
    return false;
  }

  if (!supportsElicitationMode(elicit.mode, declaredCapabilities))
  {
    return false;
  }

  if (elicit.mode == ElicitationMode::kForm)
  {
    if (!handlers.formElicitation || !elicit.requestedSchema.has_value())
    {
      return false;
    }
    if (::mcp::detail::validateFormRequestedSchemaObject(*elicit.requestedSchema).has_value())
    {
      return false;
    }
  }
  else
  {
    if (!handlers.urlElicitation || !elicit.url.has_value())
    {
      return false;
    }
    if (!::mcp::detail::isValidAbsoluteUrlForElicitation(*elicit.url))
    {
      return false;
    }
  }

  out = std::move(elicit);
  return true;
}

static auto validateSingleInputRequest(
  const std::string &key, const jsonrpc::JsonValue &value, const InputHandlerSet &handlers, const ClientCapabilityKinds &declaredCapabilities, ValidatedInputRequest &out) -> bool
{
  InputRequestKind kind = InputRequestKind::kOther;
  std::string error;
  if (!classifyInputRequest(value, &kind, &error))
  {
    return false;
  }

  ValidatedInputRequest validated;
  validated.key = key;
  validated.kind = kind;
  validated.rawRequest = &value;

  switch (kind)
  {
    case InputRequestKind::kElicit:
    {
      ElicitRequest elicit;
      if (!validateElicitInputRequest(value, handlers, declaredCapabilities, elicit))
      {
        return false;
      }
      validated.elicit = std::move(elicit);
      break;
    }
    case InputRequestKind::kSampling:
      if (!supportsInputRequest(InputRequestKind::kSampling, declaredCapabilities) || !handlers.sampling)
      {
        return false;
      }
      // The same shape check a top-level sampling/createMessage request gets
      // when it is parsed off the wire.
      if (::mcp::detail::validateModernCreateMessageRequestSchema(value).has_value())
      {
        return false;
      }
      if (::mcp::detail::validateSamplingRequestSemantics(declaredCapabilities.samplingTools, value.at("params")).has_value())
      {
        return false;
      }
      break;
    case InputRequestKind::kRoots:
      if (!supportsInputRequest(InputRequestKind::kRoots, declaredCapabilities) || !handlers.roots)
      {
        return false;
      }
      break;
    case InputRequestKind::kOther:
      return false;
  }

  out = std::move(validated);
  return true;
}

static auto collectFormElicitation(const ElicitRequest &elicit,
                                   const jsonrpc::JsonValue &rawRequest,
                                   const InputHandlerSet &handlers,
                                   const jsonrpc::RequestContext &requestContext,
                                   jsonrpc::JsonValue &out) -> bool
{
  if (!handlers.formElicitation || !elicit.requestedSchema.has_value())
  {
    return false;
  }

  mcp::client::FormElicitationRequest request;
  request.message = elicit.message;
  request.requestedSchema = *elicit.requestedSchema;
  if (rawRequest.contains("params") && rawRequest.at("params").is_object() && rawRequest.at("params").contains("_meta"))
  {
    request.metadata = rawRequest.at("params").at("_meta");
  }

  mcp::client::FormElicitationResult result;
  try
  {
    result = handlers.formElicitation(mcp::client::ElicitationCreateContext {requestContext}, request);
  }
  catch (const std::exception &)
  {
    return false;
  }

  ElicitResult elicitResult;
  elicitResult.action = toMrtrAction(result.action);
  if (result.action == mcp::client::ElicitationAction::kAccept)
  {
    if (!result.content.has_value() || !::mcp::detail::validateFormResultContent(*result.content))
    {
      return false;
    }
    if (::mcp::detail::validateFormResultContentAgainstSchema(*elicit.requestedSchema, *result.content).has_value())
    {
      return false;
    }
    elicitResult.content = std::move(result.content);
  }
  else if (result.content.has_value())
  {
    return false;
  }

  serializeElicitResult(elicitResult, out);
  return !::mcp::detail::validateModernElicitResultSchema(out).has_value();
}

static auto collectUrlElicitation(const ElicitRequest &elicit,
                                  const jsonrpc::JsonValue &rawRequest,
                                  const InputHandlerSet &handlers,
                                  const jsonrpc::RequestContext &requestContext,
                                  jsonrpc::JsonValue &out) -> bool
{
  if (!handlers.urlElicitation || !elicit.url.has_value())
  {
    return false;
  }

  // Modern (2026-07-28) URL elicitation carries no elicitationId; the legacy
  // handler surface keeps the field, so pass an empty id.
  mcp::client::UrlElicitationRequest request;
  request.elicitationId = elicit.elicitationId.value_or(std::string {});
  request.message = elicit.message;
  request.url = *elicit.url;
  if (rawRequest.contains("params") && rawRequest.at("params").is_object() && rawRequest.at("params").contains("_meta"))
  {
    request.metadata = rawRequest.at("params").at("_meta");
  }

  mcp::client::UrlElicitationResult result;
  try
  {
    result = handlers.urlElicitation(mcp::client::ElicitationCreateContext {requestContext}, request);
  }
  catch (const std::exception &)
  {
    return false;
  }

  ElicitResult elicitResult;
  elicitResult.action = toMrtrAction(result.action);
  serializeElicitResult(elicitResult, out);
  return !::mcp::detail::validateModernElicitResultSchema(out).has_value();
}

static auto collectSamplingResponse(const jsonrpc::JsonValue &rawRequest, const InputHandlerSet &handlers, const jsonrpc::RequestContext &requestContext, jsonrpc::JsonValue &out)
  -> bool
{
  if (!handlers.sampling || !rawRequest.contains("params") || !rawRequest.at("params").is_object())
  {
    return false;
  }

  std::optional<jsonrpc::JsonValue> result;
  try
  {
    result = handlers.sampling(mcp::client::SamplingCreateMessageContext {requestContext}, rawRequest.at("params"));
  }
  catch (const std::exception &)
  {
    return false;
  }

  if (!result.has_value() || ::mcp::detail::validateModernCreateMessageResultSchema(*result).has_value())
  {
    return false;
  }

  out = std::move(*result);
  return true;
}

static auto collectRootsResponse(const InputHandlerSet &handlers, const jsonrpc::RequestContext &requestContext, jsonrpc::JsonValue &out) -> bool
{
  if (!handlers.roots)
  {
    return false;
  }

  std::vector<mcp::client::RootEntry> roots;
  try
  {
    roots = handlers.roots(mcp::client::RootsListContext {requestContext});
  }
  catch (const std::exception &)
  {
    return false;
  }

  return serializeRoots(roots, out);
}

static auto collectValidatedInputResponse(const ValidatedInputRequest &entry,
                                          const InputHandlerSet &handlers,
                                          const jsonrpc::RequestContext &requestContext,
                                          jsonrpc::JsonValue &out) -> bool
{
  switch (entry.kind)
  {
    case InputRequestKind::kElicit:
      if (!entry.elicit.has_value() || entry.rawRequest == nullptr)
      {
        return false;
      }
      if (entry.elicit->mode == ElicitationMode::kForm)
      {
        return collectFormElicitation(*entry.elicit, *entry.rawRequest, handlers, requestContext, out);
      }
      return collectUrlElicitation(*entry.elicit, *entry.rawRequest, handlers, requestContext, out);
    case InputRequestKind::kSampling:
      return entry.rawRequest != nullptr && collectSamplingResponse(*entry.rawRequest, handlers, requestContext, out);
    case InputRequestKind::kRoots:
      return collectRootsResponse(handlers, requestContext, out);
    case InputRequestKind::kOther:
      return false;
  }
  return false;
}

auto makeInputFetcher(InputHandlerSet handlers, ClientCapabilityKinds declaredCapabilities, jsonrpc::RequestContext requestContext) -> MrtrRoundTrip::InputFetcher
{
  return
    [handlers = std::move(handlers), declaredCapabilities, requestContext = std::move(requestContext)](const InputRequiredResult &inputRequired) -> std::optional<InputResponses>
  {
    if (!inputRequired.inputRequests.has_value())
    {
      // requestState-only round: nothing to collect; the round retries as-is.
      return InputResponses {};
    }

    // Pass 1: validate every entry (capabilities, handlers, URLs, schemas,
    // sampling semantics) before invoking any user callback.
    std::vector<ValidatedInputRequest> validatedEntries;
    validatedEntries.reserve(inputRequired.inputRequests->size());
    for (const auto &[key, value] : *inputRequired.inputRequests)
    {
      ValidatedInputRequest entry;
      if (!validateSingleInputRequest(key, value, handlers, declaredCapabilities, entry))
      {
        return std::nullopt;
      }
      validatedEntries.push_back(std::move(entry));
    }

    // Pass 2: collect responses and validate every handler result.
    InputResponses responses;
    for (const auto &entry : validatedEntries)
    {
      jsonrpc::JsonValue collected;
      if (!collectValidatedInputResponse(entry, handlers, requestContext, collected))
      {
        return std::nullopt;
      }
      responses.emplace(entry.key, std::move(collected));
    }
    return responses;
  };
}

auto makeInputFetcher(InputHandlerSet handlers, jsonrpc::RequestContext requestContext) -> MrtrRoundTrip::InputFetcher
{
  ClientCapabilityKinds declaredCapabilities;
  declaredCapabilities.elicitationForm = static_cast<bool>(handlers.formElicitation);
  declaredCapabilities.elicitationUrl = static_cast<bool>(handlers.urlElicitation);
  declaredCapabilities.sampling = static_cast<bool>(handlers.sampling);
  declaredCapabilities.roots = static_cast<bool>(handlers.roots);
  declaredCapabilities.samplingTools = false;
  return makeInputFetcher(std::move(handlers), declaredCapabilities, std::move(requestContext));
}

}  // namespace mcp::mrtr
