#include <exception>
#include <optional>
#include <string>
#include <utility>

#include "mcp/mrtr/input_fetcher.hpp"

#include "mcp/client/elicitation_context.hpp"
#include "mcp/client/form_elicitation_request.hpp"
#include "mcp/client/roots_list_context.hpp"
#include "mcp/client/sampling_create_message_context.hpp"
#include "mcp/client/url_elicitation_request.hpp"
#include "mcp/mrtr/codec.hpp"

namespace mcp::mrtr
{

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

static auto isFileUri(std::string_view uri) -> bool
{
  constexpr std::string_view kFilePrefix = "file://";
  return uri.size() >= kFilePrefix.size() && uri.compare(0, kFilePrefix.size(), kFilePrefix) == 0;
}

static auto serializeRoots(const std::vector<mcp::client::RootEntry> &roots, jsonrpc::JsonValue &out) -> bool
{
  jsonrpc::JsonValue rootsJson = jsonrpc::JsonValue::array();
  for (const auto &root : roots)
  {
    if (!isFileUri(root.uri))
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

static auto collectFormElicitation(const ElicitRequest &elicit, const InputHandlerSet &handlers, const jsonrpc::RequestContext &requestContext, ElicitResult &out) -> bool
{
  if (!handlers.formElicitation || !elicit.requestedSchema.has_value())
  {
    return false;
  }
  mcp::client::FormElicitationRequest request;
  request.message = elicit.message;
  request.requestedSchema = *elicit.requestedSchema;
  mcp::client::FormElicitationResult result;
  try
  {
    result = handlers.formElicitation(mcp::client::ElicitationCreateContext {requestContext}, request);
  }
  catch (const std::exception &)
  {
    return false;
  }
  out.action = toMrtrAction(result.action);
  out.content = result.content;
  return true;
}

static auto collectUrlElicitation(const ElicitRequest &elicit, const InputHandlerSet &handlers, const jsonrpc::RequestContext &requestContext, ElicitResult &out) -> bool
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
  mcp::client::UrlElicitationResult result;
  try
  {
    result = handlers.urlElicitation(mcp::client::ElicitationCreateContext {requestContext}, request);
  }
  catch (const std::exception &)
  {
    return false;
  }
  out.action = toMrtrAction(result.action);
  return true;
}

static auto collectElicitResponse(const jsonrpc::JsonValue &value, const InputHandlerSet &handlers, const jsonrpc::RequestContext &requestContext, jsonrpc::JsonValue &out) -> bool
{
  ElicitRequest elicit;
  std::string error;
  if (!parseElicitRequest(value, elicit, &error))
  {
    return false;
  }

  ElicitResult elicitResult;
  if (elicit.mode == ElicitationMode::kForm)
  {
    if (!collectFormElicitation(elicit, handlers, requestContext, elicitResult))
    {
      return false;
    }
  }
  else if (!collectUrlElicitation(elicit, handlers, requestContext, elicitResult))
  {
    return false;
  }

  serializeElicitResult(elicitResult, out);
  return true;
}

static auto collectSamplingResponse(const jsonrpc::JsonValue &value, const InputHandlerSet &handlers, const jsonrpc::RequestContext &requestContext, jsonrpc::JsonValue &out)
  -> bool
{
  if (!handlers.sampling || !value.contains("params") || !value.at("params").is_object())
  {
    return false;
  }
  std::optional<jsonrpc::JsonValue> result;
  try
  {
    result = handlers.sampling(mcp::client::SamplingCreateMessageContext {requestContext}, value.at("params"));
  }
  catch (const std::exception &)
  {
    return false;
  }
  if (!result.has_value())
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

auto makeInputFetcher(InputHandlerSet handlers, jsonrpc::RequestContext requestContext) -> MrtrRoundTrip::InputFetcher
{
  return [handlers = std::move(handlers), requestContext = std::move(requestContext)](const InputRequiredResult &inputRequired) -> std::optional<InputResponses>
  {
    if (!inputRequired.inputRequests.has_value())
    {
      // requestState-only round: nothing to collect; the round retries as-is.
      return InputResponses {};
    }

    InputResponses responses;
    for (const auto &[key, value] : *inputRequired.inputRequests)
    {
      InputRequestKind kind = InputRequestKind::kOther;
      std::string error;
      if (!classifyInputRequest(value, &kind, &error))
      {
        return std::nullopt;
      }

      jsonrpc::JsonValue collected;
      switch (kind)
      {
        case InputRequestKind::kElicit:
          if (!collectElicitResponse(value, handlers, requestContext, collected))
          {
            return std::nullopt;
          }
          break;
        case InputRequestKind::kSampling:
          if (!collectSamplingResponse(value, handlers, requestContext, collected))
          {
            return std::nullopt;
          }
          break;
        case InputRequestKind::kRoots:
          if (!collectRootsResponse(handlers, requestContext, collected))
          {
            return std::nullopt;
          }
          break;
        case InputRequestKind::kOther:
          return std::nullopt;
      }
      responses.emplace(key, std::move(collected));
    }
    return responses;
  };
}

}  // namespace mcp::mrtr
