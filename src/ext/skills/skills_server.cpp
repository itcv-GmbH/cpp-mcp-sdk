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
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/lifecycle/session/resources_capability.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/cache_control.hpp"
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

struct PageWindow
{
  std::size_t begin = 0;
  std::size_t end = 0;
  std::optional<std::string> nextCursor;
};

/// One page of URI-sorted items after @p cursor: whole items only, so a
/// skill's manifest is never split. std::nullopt for a cursor not issued here.
template<typename Item, typename KeyOf>
static auto paginate(const std::vector<Item> &items, const std::optional<std::string> &cursor, std::size_t pageSize, KeyOf keyOf) -> std::optional<PageWindow>
{
  PageWindow window;
  if (cursor.has_value())
  {
    const std::optional<std::string> after = detail::decodeCursor(*cursor);
    if (!after.has_value())
    {
      return std::nullopt;
    }
    const auto first = std::find_if(items.begin(), items.end(), [&after, &keyOf](const Item &item) -> bool { return keyOf(item) > *after; });
    window.begin = static_cast<std::size_t>(std::distance(items.begin(), first));
  }

  window.end = std::min(items.size(), window.begin + pageSize);
  if (window.end < items.size() && window.end > window.begin)
  {
    window.nextCursor = detail::encodeCursor(keyOf(items[window.end - 1]));
  }
  return window;
}

static auto handleList(const SkillCatalog &catalog, const SkillsServerOptions &options, const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response
{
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
                              { return std::find(options.unlistedSkills.begin(), options.unlistedSkills.end(), skill.uri) != options.unlistedSkills.end(); }),
               skills.end());
  const std::optional<PageWindow> window = paginate(skills, parsed.cursor, options.pageSize, [](const Skill &skill) -> const std::string & { return skill.uri; });
  if (!window.has_value())
  {
    return invalidParams(request.id, "Invalid cursor");
  }

  jsonrpc::JsonValue entries = jsonrpc::JsonValue::array();
  for (std::size_t index = window->begin; index < window->end; ++index)
  {
    entries.push_back(skills[index].toJson());
  }

  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["skills"] = std::move(entries);
  if (window->nextCursor.has_value())
  {
    result["nextCursor"] = *window->nextCursor;
  }
  applyCacheFields(result, context, options.cacheControl);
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

static auto handleDirectoryRead(const SkillCatalog &catalog, const SkillsServerOptions &options, const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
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

  const std::optional<PageWindow> window = paginate(*children, parsed.cursor, options.pageSize, [](const SkillDirectoryEntry &entry) -> const std::string & { return entry.uri; });
  if (!window.has_value())
  {
    return invalidParams(request.id, "Invalid cursor");
  }

  jsonrpc::JsonValue resources = jsonrpc::JsonValue::array();
  for (std::size_t index = window->begin; index < window->end; ++index)
  {
    resources.push_back((*children)[index].toJson());
  }

  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["resources"] = std::move(resources);
  if (window->nextCursor.has_value())
  {
    result["nextCursor"] = *window->nextCursor;
  }
  applyCacheFields(result, context, options.cacheControl);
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
  const SkillsServerOptions options = options_;
  server.registerRequestHandler(std::string(kSkillsListMethod),
                                [catalog, options](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> ResponseFuture
                                { return ready(handleList(*catalog, options, context, request)); });
  server.registerRequestHandler(std::string(kSkillsGetMethod),
                                [catalog, options](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> ResponseFuture
                                { return ready(handleGet(*catalog, options, context, request)); });
  // Without directoryRead the method stays unknown (-32601), as the base
  // protocol answers any unknown method.
  if (options_.directoryRead)
  {
    server.registerRequestHandler(std::string(kResourcesDirectoryReadMethod),
                                  [catalog, options](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> ResponseFuture
                                  { return ready(handleDirectoryRead(*catalog, options, context, request)); });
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
