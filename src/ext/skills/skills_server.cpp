#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/ext/skills/skills_server.hpp"

#include <jsoncons/json.hpp>

#include "mcp/ext/extension_descriptor.hpp"
#include "mcp/ext/skills/constants.hpp"
#include "mcp/ext/skills/detail/skill_uri.hpp"
#include "mcp/ext/skills/skill.hpp"
#include "mcp/ext/skills/skill_catalog.hpp"
#include "mcp/ext/skills/skill_directory_entry.hpp"
#include "mcp/ext/skills/skill_resource.hpp"
#include "mcp/ext/skills/skills_server_options.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/resources_capability.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/cache_control.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_definition.hpp"
#include "mcp/server/resource_read_context.hpp"
#include "mcp/server/resource_read_handler.hpp"
#include "mcp/server/resource_template_definition.hpp"
#include "mcp/server/server.hpp"
#include "mcp/server/simple_server.hpp"

namespace mcp::ext::skills
{

static constexpr std::string_view kSkillsTemplate = "skill://{+path}";

using ResponseFuture = std::future<jsonrpc::Response>;

static auto ready(jsonrpc::Response response) -> ResponseFuture
{
  std::promise<jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

static auto invalidParams(const jsonrpc::RequestId &requestId, std::string message) -> jsonrpc::Response
{
  return jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, std::move(message)), requestId)};
}

static auto success(const jsonrpc::RequestId &requestId, jsonrpc::JsonValue result) -> jsonrpc::Response
{
  return jsonrpc::Response {jsonrpc::makeSuccessResponse(requestId, std::move(result))};
}

static auto isModern(const jsonrpc::RequestContext &context) -> bool
{
  return context.protocolVersion == sdk::kProtocolVersion20260728;
}

/// 2026-07-28 results are cacheable results; legacy results keep the bare
/// TypeScript SDK 2.4.0 shape (no `ttlMs`, `cacheScope` or `resultType`).
static auto applyCacheFields(jsonrpc::JsonValue &result, const jsonrpc::RequestContext &context, const server::CacheControl &cacheControl) -> void
{
  if (!isModern(context))
  {
    return;
  }
  result["ttlMs"] = static_cast<std::int64_t>(cacheControl.ttl.count());
  result["cacheScope"] = std::string(server::cacheScopeToString(cacheControl.scope));
}

/// The request's params object, or an error message.
struct ParsedParams
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  std::optional<std::string> cursor;
  std::optional<std::string> error;
};

static auto parseParams(const jsonrpc::Request &request, std::string_view method) -> ParsedParams
{
  ParsedParams parsed;
  if (!request.params.has_value())
  {
    return parsed;
  }
  if (!request.params->is_object())
  {
    parsed.error = std::string(method) + " params must be an object";
    return parsed;
  }
  parsed.params = *request.params;
  if (parsed.params.contains("cursor"))
  {
    if (!parsed.params["cursor"].is_string())
    {
      parsed.error = "cursor must be a string";
      return parsed;
    }
    parsed.cursor = parsed.params["cursor"].as<std::string>();
  }
  return parsed;
}

static auto requiredUri(const ParsedParams &parsed) -> std::optional<std::string>
{
  if (!parsed.params.contains("uri") || !parsed.params["uri"].is_string())
  {
    return std::nullopt;
  }
  return parsed.params["uri"].as<std::string>();
}

/// The server state a handler needs beyond its catalog.
struct HandlerScope
{
  SkillsServerOptions options;
  /// Added to 2026-07-28 results by the server (`_meta`), so counted in pages.
  std::optional<lifecycle::session::Implementation> serverInfo;
};

/// The bytes of the response carrying @p result as the server sends it.
static auto responseSize(const HandlerScope &scope, const jsonrpc::RequestContext &context, const jsonrpc::RequestId &requestId, const jsonrpc::JsonValue &result) -> std::size_t
{
  jsonrpc::Response response = success(requestId, result);
  if (isModern(context))
  {
    server::detail::decorateModernResponse(response, scope.serverInfo);
  }
  return std::visit([](const auto &typed) -> std::size_t { return jsonrpc::serializeMessage(jsonrpc::Message {typed}).size(); }, response);
}

struct Page
{
  jsonrpc::JsonValue items = jsonrpc::JsonValue::array();
  std::optional<std::string> nextCursor;
};

/// One page of URI-sorted items after @p cursor: whole items only, so a
/// skill's manifest is never split, at most pageSize of them, and no more
/// than keep the response within @p budget bytes (the message limit less
/// the rest of the response); never fewer than one. std::nullopt for a
/// cursor not issued here.
template<typename Item, typename KeyOf, typename JsonOf>
static auto paginate(const std::vector<Item> &items, const std::optional<std::string> &cursor, std::size_t pageSize, std::size_t budget, KeyOf keyOf, JsonOf jsonOf)
  -> std::optional<Page>
{
  // `,"nextCursor":""` around the cursor itself.
  static constexpr std::size_t kCursorFieldBytes = 16;

  std::size_t begin = 0;
  if (cursor.has_value())
  {
    const std::optional<std::string> after = detail::decodeCursor(*cursor);
    if (!after.has_value())
    {
      return std::nullopt;
    }
    const auto first = std::find_if(items.begin(), items.end(), [&after, &keyOf](const Item &item) -> bool { return keyOf(item) > *after; });
    begin = static_cast<std::size_t>(std::distance(items.begin(), first));
  }

  Page page;
  std::size_t used = 0;
  std::size_t end = begin;
  for (; end < items.size() && end - begin < pageSize; ++end)
  {
    jsonrpc::JsonValue item = jsonOf(items[end]);
    std::string serialized;
    item.dump(serialized);
    // The item, its separator, and the cursor needed if the page ends here.
    const std::size_t cursorBytes = end + 1 < items.size() ? kCursorFieldBytes + detail::encodeCursor(keyOf(items[end])).size() : 0;
    if (end > begin && used + serialized.size() + 1 + cursorBytes > budget)
    {
      break;
    }
    used += serialized.size() + 1;
    page.items.push_back(std::move(item));
  }
  if (end < items.size() && end > begin)
  {
    page.nextCursor = detail::encodeCursor(keyOf(items[end - 1]));
  }
  return page;
}

/// What the message limit leaves for the items of @p emptyResult's page.
static auto pageBudget(const SkillCatalog &catalog,
                       const HandlerScope &scope,
                       const jsonrpc::RequestContext &context,
                       const jsonrpc::Request &request,
                       const jsonrpc::JsonValue &emptyResult) -> std::size_t
{
  const std::size_t limit = catalog.options().maxMessageSizeBytes;
  const std::size_t envelope = responseSize(scope, context, request.id, emptyResult);
  return limit > envelope ? limit - envelope : 0;
}

static auto handleList(const SkillCatalog &catalog, const HandlerScope &scope, const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  const SkillsServerOptions &options = scope.options;
  const ParsedParams parsed = parseParams(request, kSkillsListMethod);
  if (parsed.error.has_value())
  {
    return invalidParams(request.id, *parsed.error);
  }

  std::vector<Skill> skills = catalog.skills();
  // A partial listing: unlisted skills stay reachable through skills/get.
  skills.erase(std::remove_if(skills.begin(),
                              skills.end(),
                              [&options](const Skill &skill) -> bool
                              {
                                const std::string canonicalSkill = detail::canonicalizeUri(skill.uri).value_or(skill.uri);
                                return std::any_of(options.unlistedSkills.begin(),
                                                   options.unlistedSkills.end(),
                                                   [&canonicalSkill](const std::string &unlisted) -> bool
                                                   { return detail::canonicalizeUri(unlisted).value_or(unlisted) == canonicalSkill; });
                              }),
               skills.end());
  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["skills"] = jsonrpc::JsonValue::array();
  applyCacheFields(result, context, options.cacheControl);
  std::optional<Page> page = paginate(
    skills,
    parsed.cursor,
    options.pageSize,
    pageBudget(catalog, scope, context, request, result),
    [](const Skill &skill) -> const std::string & { return skill.uri; },
    [](const Skill &skill) -> jsonrpc::JsonValue { return skill.toJson(); });
  if (!page.has_value())
  {
    return invalidParams(request.id, "Invalid cursor");
  }

  result["skills"] = std::move(page->items);
  if (page->nextCursor.has_value())
  {
    result["nextCursor"] = *page->nextCursor;
  }
  return success(request.id, std::move(result));
}

static auto handleGet(const SkillCatalog &catalog, const SkillsServerOptions &options, const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  const ParsedParams parsed = parseParams(request, kSkillsGetMethod);
  if (parsed.error.has_value())
  {
    return invalidParams(request.id, *parsed.error);
  }
  const std::optional<std::string> uri = requiredUri(parsed);
  if (!uri.has_value())
  {
    return invalidParams(request.id, "skills/get requires string params.uri");
  }

  // Every served skill answers, listed or not; anything else is -32602.
  const std::optional<Skill> skill = catalog.findSkill(*uri);
  if (!skill.has_value())
  {
    return invalidParams(request.id, "No skill is served at " + *uri);
  }

  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["skill"] = skill->toJson();
  applyCacheFields(result, context, options.cacheControl);
  return success(request.id, std::move(result));
}

static auto handleDirectoryRead(const SkillCatalog &catalog, const HandlerScope &scope, const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response
{
  const ParsedParams parsed = parseParams(request, kResourcesDirectoryReadMethod);
  if (parsed.error.has_value())
  {
    return invalidParams(request.id, *parsed.error);
  }
  const std::optional<std::string> uri = requiredUri(parsed);
  if (!uri.has_value())
  {
    return invalidParams(request.id, "resources/directory/read requires string params.uri");
  }

  const std::optional<std::vector<SkillDirectoryEntry>> children = catalog.readDirectory(*uri);
  if (!children.has_value())
  {
    return invalidParams(request.id, *uri + " is not a directory resource");
  }

  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["resources"] = jsonrpc::JsonValue::array();
  applyCacheFields(result, context, scope.options.cacheControl);
  std::optional<Page> page = paginate(
    *children,
    parsed.cursor,
    scope.options.pageSize,
    pageBudget(catalog, scope, context, request, result),
    [](const SkillDirectoryEntry &entry) -> const std::string & { return entry.uri; },
    [](const SkillDirectoryEntry &entry) -> jsonrpc::JsonValue { return entry.toJson(); });
  if (!page.has_value())
  {
    return invalidParams(request.id, "Invalid cursor");
  }

  result["resources"] = std::move(page->items);
  if (page->nextCursor.has_value())
  {
    result["nextCursor"] = *page->nextCursor;
  }
  return success(request.id, std::move(result));
}

static auto makeReadHandler(const std::shared_ptr<const SkillCatalog> &catalog) -> server::ResourceReadHandler
{
  return [catalog](const server::ResourceReadContext &context) -> std::vector<server::ResourceContent>
  {
    std::optional<server::ResourceContent> content = catalog->readFile(context.uri);
    if (!content.has_value())
    {
      // Converted by the server to the code of the request's revision.
      throw server::ResourceReadError(jsonrpc::makeJsonRpcError(sdk::JsonRpcErrorCode::kResourceNotFound, "No skill file is served at " + context.uri));
    }
    return {std::move(*content)};
  };
}

static auto templateDefinition() -> server::ResourceTemplateDefinition
{
  server::ResourceTemplateDefinition definition;
  definition.uriTemplate = std::string(kSkillsTemplate);
  definition.name = std::string(kSkillsExtensionId);
  definition.description = "Files of the skills this server serves (io.modelcontextprotocol/skills)";
  return definition;
}

SkillsServer::SkillsServer(SkillCatalog catalog, SkillsServerOptions options)
  : catalog_(std::make_shared<const SkillCatalog>(std::move(catalog)))
  , options_(std::move(options))
{
  if (options_.pageSize == 0)
  {
    throw std::invalid_argument("SkillsServerOptions::pageSize must be greater than 0");
  }
}

auto SkillsServer::catalog() const noexcept -> const SkillCatalog &
{
  return *catalog_;
}

auto SkillsServer::options() const noexcept -> const SkillsServerOptions &
{
  return options_;
}

auto SkillsServer::settings() const -> jsoncons::json
{
  jsoncons::json value = jsoncons::json::object();
  if (options_.directoryRead)
  {
    value[kDirectoryReadSetting] = true;
  }
  return value;
}

auto SkillsServer::declare(lifecycle::session::ServerCapabilities &capabilities) const -> void
{
  if (!capabilities.resources().has_value())
  {
    capabilities = lifecycle::session::ServerCapabilities(capabilities.logging(),
                                                          capabilities.completions(),
                                                          capabilities.prompts(),
                                                          lifecycle::session::ResourcesCapability {},
                                                          capabilities.tools(),
                                                          capabilities.tasks(),
                                                          capabilities.experimental(),
                                                          capabilities.extensions());
  }
  capabilities.setExtension(std::string(kSkillsExtensionId), settings());
}

auto SkillsServer::serveOn(server::Server &server) const -> void
{
  // Each SKILL.md is also a listed resource carrying the skill's name and
  // description; the template serves every other file. Registered first and
  // rolled back on failure, so a failed attach leaves the server unchanged.
  std::vector<std::string> registered;
  try
  {
    for (const Skill &skill : catalog_->skills())
    {
      server::ResourceDefinition definition;
      definition.uri = skill.uri;
      definition.name = skill.frontmatter["name"].as<std::string>();
      definition.description = skill.frontmatter["description"].as<std::string>();
      definition.mimeType = std::string(kSkillMarkdownMimeType);
      if (const std::optional<SkillResource> manifest = skill.findResource(skill.uri))
      {
        definition.size = manifest->size;
      }
      server.registerResource(std::move(definition), makeReadHandler(catalog_));
      registered.push_back(skill.uri);
    }

    ExtensionDescriptor descriptor;
    descriptor.id = std::string(kSkillsExtensionId);
    descriptor.methods = {std::string(kSkillsListMethod), std::string(kSkillsGetMethod)};
    if (options_.directoryRead)
    {
      descriptor.methods.emplace_back(kResourcesDirectoryReadMethod);
    }
    server.extensionRegistry().registerExtension(descriptor);
  }
  catch (...)
  {
    for (const std::string &uri : registered)
    {
      static_cast<void>(server.unregisterResource(uri));
    }
    throw;
  }

  const std::shared_ptr<const SkillCatalog> catalog = catalog_;
  const auto scope = std::make_shared<const HandlerScope>(HandlerScope {options_, server.configuration().serverInfo});
  server.registerAsyncRequestHandler(std::string(kSkillsListMethod),
                                     [catalog, scope](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
                                     { static_cast<void>(responder.respond(handleList(*catalog, *scope, context, request))); });
  server.registerAsyncRequestHandler(std::string(kSkillsGetMethod),
                                     [catalog, scope](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
                                     { static_cast<void>(responder.respond(handleGet(*catalog, scope->options, context, request))); });
  // Without directoryRead the method stays unknown (-32601), as the base
  // protocol answers any unknown method.
  if (options_.directoryRead)
  {
    server.registerAsyncRequestHandler(std::string(kResourcesDirectoryReadMethod),
                                       [catalog, scope](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
                                       { static_cast<void>(responder.respond(handleDirectoryRead(*catalog, *scope, context, request))); });
  }
}

auto SkillsServer::attach(server::Server &server) const -> void
{
  const lifecycle::session::ServerCapabilities &capabilities = server.configuration().capabilities;
  const std::optional<jsoncons::json> advertised = capabilities.extensionSettings(kSkillsExtensionId);
  if (!advertised.has_value() || *advertised != settings() || !capabilities.resources().has_value())
  {
    throw std::invalid_argument(
      "the server must advertise io.modelcontextprotocol/skills with SkillsServer::settings() and the resources capability; call "
      "SkillsServer::declare() on its capabilities before Server::create");
  }
  if (server.extensionRegistry().find(kSkillsExtensionId).has_value())
  {
    throw std::logic_error("a skills extension is already attached to this server");
  }

  server.registerResourceTemplate(templateDefinition(), makeReadHandler(catalog_));
  try
  {
    serveOn(server);
  }
  catch (...)
  {
    static_cast<void>(server.unregisterResourceTemplate(kSkillsTemplate));
    throw;
  }
}

auto SkillsServer::attach(server::SimpleServer &builder) const -> void
{
  builder.extension(std::string(kSkillsExtensionId), settings());
  // Registering the template makes the built server declare `resources`.
  builder.resourceTemplate(templateDefinition(), makeReadHandler(catalog_));
  const SkillsServer self = *this;
  builder.configure([self](server::Server &server) -> void { self.serveOn(server); });
}

}  // namespace mcp::ext::skills
