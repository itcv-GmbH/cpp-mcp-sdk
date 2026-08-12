#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mcp/detail/initialize_codec.hpp"

#include <jsoncons/json.hpp>  // NOLINT(misc-include-cleaner)

#include "mcp/lifecycle/session/client_capabilities.hpp"
#include "mcp/lifecycle/session/completions_capability.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/logging_capability.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/sdk/meta.hpp"

namespace mcp::detail
{

namespace
{

// NOLINTNEXTLINE(readability-function-cognitive-complexity, llvm-prefer-static-over-anonymous-namespace, misc-include-cleaner)
auto parseIcon(const jsoncons::json &iconJson) -> std::optional<lifecycle::session::Icon>
{
  if (!iconJson.is_object() || !iconJson.contains("src") || !iconJson["src"].is_string())
  {
    return std::nullopt;
  }

  std::optional<std::string> mimeType;
  if (iconJson.contains("mimeType") && iconJson["mimeType"].is_string())
  {
    mimeType = iconJson["mimeType"].as<std::string>();
  }

  std::optional<std::vector<std::string>> sizes;
  if (iconJson.contains("sizes") && iconJson["sizes"].is_array())
  {
    std::vector<std::string> parsedSizes;
    for (const auto &sizeValue : iconJson["sizes"].array_range())
    {
      if (sizeValue.is_string())
      {
        parsedSizes.push_back(sizeValue.as<std::string>());
      }
    }

    sizes = std::move(parsedSizes);
  }

  std::optional<std::string> theme;
  if (iconJson.contains("theme") && iconJson["theme"].is_string())
  {
    theme = iconJson["theme"].as<std::string>();
  }

  return lifecycle::session::Icon {iconJson["src"].as<std::string>(), std::move(mimeType), std::move(sizes), std::move(theme)};
}

}  // namespace

auto iconToJson(const lifecycle::session::Icon &icon) -> jsoncons::json
{
  jsoncons::json iconJson = jsoncons::json::object();
  iconJson["src"] = icon.src();

  if (icon.mimeType().has_value())
  {
    iconJson["mimeType"] = *icon.mimeType();
  }

  if (icon.sizes().has_value())
  {
    iconJson["sizes"] = jsoncons::json::array(icon.sizes()->begin(), icon.sizes()->end());
  }

  if (icon.theme().has_value())
  {
    iconJson["theme"] = *icon.theme();
  }

  return iconJson;
}

auto implementationToJson(const lifecycle::session::Implementation &implementation) -> jsoncons::json
{
  jsoncons::json implementationJson = jsoncons::json::object();
  implementationJson["name"] = implementation.name();
  implementationJson["version"] = implementation.version();

  if (implementation.title().has_value())
  {
    implementationJson["title"] = *implementation.title();
  }

  if (implementation.description().has_value())
  {
    implementationJson["description"] = *implementation.description();
  }

  if (implementation.websiteUrl().has_value())
  {
    implementationJson["websiteUrl"] = *implementation.websiteUrl();
  }

  if (implementation.icons().has_value())
  {
    jsoncons::json iconsJson = jsoncons::json::array();
    for (const auto &icon : *implementation.icons())
    {
      iconsJson.push_back(iconToJson(icon));
    }

    implementationJson["icons"] = std::move(iconsJson);
  }

  return implementationJson;
}

auto parseImplementation(const jsoncons::json &implementationJson, std::string defaultName, std::string defaultVersion) -> lifecycle::session::Implementation
{
  if (!implementationJson.is_object())
  {
    return {std::move(defaultName), std::move(defaultVersion)};
  }

  std::string name = implementationJson.contains("name") && implementationJson["name"].is_string() ? implementationJson["name"].as<std::string>() : std::move(defaultName);

  std::string version =
    implementationJson.contains("version") && implementationJson["version"].is_string() ? implementationJson["version"].as<std::string>() : std::move(defaultVersion);

  std::optional<std::string> title;
  if (implementationJson.contains("title") && implementationJson["title"].is_string())
  {
    title = implementationJson["title"].as<std::string>();
  }

  std::optional<std::string> description;
  if (implementationJson.contains("description") && implementationJson["description"].is_string())
  {
    description = implementationJson["description"].as<std::string>();
  }

  std::optional<std::string> websiteUrl;
  if (implementationJson.contains("websiteUrl") && implementationJson["websiteUrl"].is_string())
  {
    websiteUrl = implementationJson["websiteUrl"].as<std::string>();
  }

  std::optional<std::vector<lifecycle::session::Icon>> icons;
  if (implementationJson.contains("icons") && implementationJson["icons"].is_array())
  {
    std::vector<lifecycle::session::Icon> parsedIcons;
    for (const auto &iconValue : implementationJson["icons"].array_range())
    {
      const auto parsedIcon = parseIcon(iconValue);
      if (parsedIcon.has_value())
      {
        parsedIcons.push_back(*parsedIcon);
      }
    }

    icons = std::move(parsedIcons);
  }

  return {std::move(name), std::move(version), std::move(title), std::move(description), std::move(websiteUrl), std::move(icons)};
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto clientCapabilitiesToJson(const lifecycle::session::ClientCapabilities &capabilities) -> jsoncons::json
{
  jsoncons::json capabilitiesJson = jsoncons::json::object();

  if (capabilities.experimental().has_value())
  {
    capabilitiesJson["experimental"] = *capabilities.experimental();
  }

  if (capabilities.roots().has_value())
  {
    jsoncons::json rootsJson = jsoncons::json::object();
    rootsJson["listChanged"] = capabilities.roots()->listChanged;
    capabilitiesJson["roots"] = std::move(rootsJson);
  }

  if (capabilities.sampling().has_value())
  {
    jsoncons::json samplingJson = jsoncons::json::object();
    if (capabilities.sampling()->context)
    {
      samplingJson["context"] = jsoncons::json::object();
    }

    if (capabilities.sampling()->tools)
    {
      samplingJson["tools"] = jsoncons::json::object();
    }

    capabilitiesJson["sampling"] = std::move(samplingJson);
  }

  if (capabilities.elicitation().has_value())
  {
    jsoncons::json elicitationJson = jsoncons::json::object();
    if (capabilities.elicitation()->form)
    {
      elicitationJson["form"] = jsoncons::json::object();
    }

    if (capabilities.elicitation()->url)
    {
      elicitationJson["url"] = jsoncons::json::object();
    }

    capabilitiesJson["elicitation"] = std::move(elicitationJson);
  }

  if (capabilities.tasks().has_value())
  {
    jsoncons::json tasksJson = jsoncons::json::object();
    if (capabilities.tasks()->list)
    {
      tasksJson["list"] = jsoncons::json::object();
    }

    if (capabilities.tasks()->cancel)
    {
      tasksJson["cancel"] = jsoncons::json::object();
    }

    if (capabilities.tasks()->samplingCreateMessage || capabilities.tasks()->elicitationCreate || capabilities.tasks()->toolsCall)
    {
      jsoncons::json requestsJson = jsoncons::json::object();
      if (capabilities.tasks()->samplingCreateMessage)
      {
        jsoncons::json samplingJson = jsoncons::json::object();
        samplingJson["createMessage"] = jsoncons::json::object();
        requestsJson["sampling"] = std::move(samplingJson);
      }

      if (capabilities.tasks()->elicitationCreate)
      {
        jsoncons::json elicitationJson = jsoncons::json::object();
        elicitationJson["create"] = jsoncons::json::object();
        requestsJson["elicitation"] = std::move(elicitationJson);
      }

      if (capabilities.tasks()->toolsCall)
      {
        jsoncons::json toolsJson = jsoncons::json::object();
        toolsJson["call"] = jsoncons::json::object();
        requestsJson["tools"] = std::move(toolsJson);
      }

      tasksJson["requests"] = std::move(requestsJson);
    }

    capabilitiesJson["tasks"] = std::move(tasksJson);
  }

  if (capabilities.extensions().has_value())
  {
    jsoncons::json extensionsJson = jsoncons::json::object();
    for (const auto &[identifier, settings] : *capabilities.extensions())
    {
      if (sdk::isValidExtensionIdentifier(identifier) && settings.is_object())
      {
        extensionsJson[identifier] = settings;
      }
    }

    if (!extensionsJson.empty())
    {
      capabilitiesJson["extensions"] = std::move(extensionsJson);
    }
  }

  return capabilitiesJson;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto parseClientCapabilities(const jsoncons::json &capabilitiesJson) -> lifecycle::session::ClientCapabilities
{
  if (!capabilitiesJson.is_object())
  {
    return lifecycle::session::ClientCapabilities {};
  }

  std::optional<lifecycle::session::RootsCapability> roots;
  if (capabilitiesJson.contains("roots") && capabilitiesJson["roots"].is_object())
  {
    lifecycle::session::RootsCapability rootsCapability;
    if (capabilitiesJson["roots"].contains("listChanged") && capabilitiesJson["roots"]["listChanged"].is_bool())
    {
      rootsCapability.listChanged = capabilitiesJson["roots"]["listChanged"].as<bool>();
    }

    roots = rootsCapability;
  }

  std::optional<lifecycle::session::SamplingCapability> sampling;
  if (capabilitiesJson.contains("sampling") && capabilitiesJson["sampling"].is_object())
  {
    lifecycle::session::SamplingCapability samplingCapability;
    samplingCapability.context = capabilitiesJson["sampling"].contains("context") && capabilitiesJson["sampling"]["context"].is_object();
    samplingCapability.tools = capabilitiesJson["sampling"].contains("tools") && capabilitiesJson["sampling"]["tools"].is_object();
    sampling = samplingCapability;
  }

  std::optional<lifecycle::session::ElicitationCapability> elicitation;
  if (capabilitiesJson.contains("elicitation") && capabilitiesJson["elicitation"].is_object())
  {
    const auto &elicitationJson = capabilitiesJson["elicitation"];
    lifecycle::session::ElicitationCapability elicitationCapability;
    elicitationCapability.form = elicitationJson.contains("form") && elicitationJson["form"].is_object();
    elicitationCapability.url = elicitationJson.contains("url") && elicitationJson["url"].is_object();
    if (!elicitationCapability.form && !elicitationCapability.url && elicitationJson.empty())
    {
      elicitationCapability.form = true;
    }

    elicitation = elicitationCapability;
  }

  std::optional<lifecycle::session::TasksCapability> tasks;
  if (capabilitiesJson.contains("tasks") && capabilitiesJson["tasks"].is_object())
  {
    lifecycle::session::TasksCapability tasksCapability;
    const auto &tasksJson = capabilitiesJson["tasks"];
    tasksCapability.list = tasksJson.contains("list") && tasksJson["list"].is_object();
    tasksCapability.cancel = tasksJson.contains("cancel") && tasksJson["cancel"].is_object();

    if (tasksJson.contains("requests") && tasksJson["requests"].is_object())
    {
      const auto &requestsJson = tasksJson["requests"];
      if (requestsJson.contains("sampling") && requestsJson["sampling"].is_object())
      {
        tasksCapability.samplingCreateMessage = requestsJson["sampling"].contains("createMessage") && requestsJson["sampling"]["createMessage"].is_object();
      }

      if (requestsJson.contains("elicitation") && requestsJson["elicitation"].is_object())
      {
        tasksCapability.elicitationCreate = requestsJson["elicitation"].contains("create") && requestsJson["elicitation"]["create"].is_object();
      }

      if (requestsJson.contains("tools") && requestsJson["tools"].is_object())
      {
        tasksCapability.toolsCall = requestsJson["tools"].contains("call") && requestsJson["tools"]["call"].is_object();
      }
    }

    tasks = tasksCapability;
  }

  std::optional<jsoncons::json> experimental;
  if (capabilitiesJson.contains("experimental") && capabilitiesJson["experimental"].is_object())
  {
    experimental = capabilitiesJson["experimental"];
  }

  std::optional<sdk::ExtensionsMap> extensions;
  if (capabilitiesJson.contains("extensions") && capabilitiesJson["extensions"].is_object())
  {
    sdk::ExtensionsMap parsedExtensions;
    for (const auto &entry : capabilitiesJson["extensions"].object_range())
    {
      if (sdk::isValidExtensionIdentifier(entry.key()) && entry.value().is_object())
      {
        parsedExtensions.emplace(std::string(entry.key()), entry.value());
      }
    }

    if (!parsedExtensions.empty())
    {
      extensions = std::move(parsedExtensions);
    }
  }

  return {roots, sampling, elicitation, tasks, std::move(experimental), std::move(extensions)};
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto serverCapabilitiesToJson(const lifecycle::session::ServerCapabilities &capabilities) -> jsoncons::json
{
  jsoncons::json capabilitiesJson = jsoncons::json::object();

  if (capabilities.experimental().has_value())
  {
    capabilitiesJson["experimental"] = *capabilities.experimental();
  }

  if (capabilities.logging().has_value())
  {
    capabilitiesJson["logging"] = jsoncons::json::object();
  }

  if (capabilities.completions().has_value())
  {
    capabilitiesJson["completions"] = jsoncons::json::object();
  }

  if (capabilities.prompts().has_value())
  {
    jsoncons::json promptsJson = jsoncons::json::object();
    if (capabilities.prompts()->listChanged)
    {
      promptsJson["listChanged"] = true;
    }

    capabilitiesJson["prompts"] = std::move(promptsJson);
  }

  if (capabilities.resources().has_value())
  {
    jsoncons::json resourcesJson = jsoncons::json::object();
    if (capabilities.resources()->subscribe)
    {
      resourcesJson["subscribe"] = true;
    }

    if (capabilities.resources()->listChanged)
    {
      resourcesJson["listChanged"] = true;
    }

    capabilitiesJson["resources"] = std::move(resourcesJson);
  }

  if (capabilities.tools().has_value())
  {
    jsoncons::json toolsJson = jsoncons::json::object();
    if (capabilities.tools()->listChanged)
    {
      toolsJson["listChanged"] = true;
    }

    capabilitiesJson["tools"] = std::move(toolsJson);
  }

  if (capabilities.tasks().has_value())
  {
    jsoncons::json tasksJson = jsoncons::json::object();
    if (capabilities.tasks()->list)
    {
      tasksJson["list"] = jsoncons::json::object();
    }

    if (capabilities.tasks()->cancel)
    {
      tasksJson["cancel"] = jsoncons::json::object();
    }

    if (capabilities.tasks()->toolsCall)
    {
      jsoncons::json requestsJson = jsoncons::json::object();
      jsoncons::json toolsJson = jsoncons::json::object();
      toolsJson["call"] = jsoncons::json::object();
      requestsJson["tools"] = std::move(toolsJson);
      tasksJson["requests"] = std::move(requestsJson);
    }

    capabilitiesJson["tasks"] = std::move(tasksJson);
  }

  if (capabilities.extensions().has_value())
  {
    jsoncons::json extensionsJson = jsoncons::json::object();
    for (const auto &[identifier, settings] : *capabilities.extensions())
    {
      if (sdk::isValidExtensionIdentifier(identifier) && settings.is_object())
      {
        extensionsJson[identifier] = settings;
      }
    }

    if (!extensionsJson.empty())
    {
      capabilitiesJson["extensions"] = std::move(extensionsJson);
    }
  }

  return capabilitiesJson;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto parseServerCapabilities(const jsoncons::json &capabilitiesJson) -> lifecycle::session::ServerCapabilities
{
  if (!capabilitiesJson.is_object())
  {
    return lifecycle::session::ServerCapabilities {};
  }

  std::optional<lifecycle::session::LoggingCapability> logging;
  if (capabilitiesJson.contains("logging") && capabilitiesJson["logging"].is_object())
  {
    logging = lifecycle::session::LoggingCapability {};
  }

  std::optional<lifecycle::session::CompletionsCapability> completions;
  if (capabilitiesJson.contains("completions") && capabilitiesJson["completions"].is_object())
  {
    completions = lifecycle::session::CompletionsCapability {};
  }

  std::optional<lifecycle::session::PromptsCapability> prompts;
  if (capabilitiesJson.contains("prompts") && capabilitiesJson["prompts"].is_object())
  {
    lifecycle::session::PromptsCapability promptsCapability;
    if (capabilitiesJson["prompts"].contains("listChanged") && capabilitiesJson["prompts"]["listChanged"].is_bool())
    {
      promptsCapability.listChanged = capabilitiesJson["prompts"]["listChanged"].as<bool>();
    }

    prompts = promptsCapability;
  }

  std::optional<lifecycle::session::ResourcesCapability> resources;
  if (capabilitiesJson.contains("resources") && capabilitiesJson["resources"].is_object())
  {
    lifecycle::session::ResourcesCapability resourcesCapability;
    if (capabilitiesJson["resources"].contains("subscribe") && capabilitiesJson["resources"]["subscribe"].is_bool())
    {
      resourcesCapability.subscribe = capabilitiesJson["resources"]["subscribe"].as<bool>();
    }

    if (capabilitiesJson["resources"].contains("listChanged") && capabilitiesJson["resources"]["listChanged"].is_bool())
    {
      resourcesCapability.listChanged = capabilitiesJson["resources"]["listChanged"].as<bool>();
    }

    resources = resourcesCapability;
  }

  std::optional<lifecycle::session::ToolsCapability> tools;
  if (capabilitiesJson.contains("tools") && capabilitiesJson["tools"].is_object())
  {
    lifecycle::session::ToolsCapability toolsCapability;
    if (capabilitiesJson["tools"].contains("listChanged") && capabilitiesJson["tools"]["listChanged"].is_bool())
    {
      toolsCapability.listChanged = capabilitiesJson["tools"]["listChanged"].as<bool>();
    }

    tools = toolsCapability;
  }

  std::optional<lifecycle::session::TasksCapability> tasks;
  if (capabilitiesJson.contains("tasks") && capabilitiesJson["tasks"].is_object())
  {
    lifecycle::session::TasksCapability tasksCapability;
    const auto &tasksJson = capabilitiesJson["tasks"];
    tasksCapability.list = tasksJson.contains("list") && tasksJson["list"].is_object();
    tasksCapability.cancel = tasksJson.contains("cancel") && tasksJson["cancel"].is_object();

    if (tasksJson.contains("requests") && tasksJson["requests"].is_object())
    {
      const auto &requestsJson = tasksJson["requests"];
      if (requestsJson.contains("tools") && requestsJson["tools"].is_object())
      {
        tasksCapability.toolsCall = requestsJson["tools"].contains("call") && requestsJson["tools"]["call"].is_object();
      }
    }

    tasks = tasksCapability;
  }

  std::optional<jsoncons::json> experimental;
  if (capabilitiesJson.contains("experimental") && capabilitiesJson["experimental"].is_object())
  {
    experimental = capabilitiesJson["experimental"];
  }

  std::optional<sdk::ExtensionsMap> extensions;
  if (capabilitiesJson.contains("extensions") && capabilitiesJson["extensions"].is_object())
  {
    sdk::ExtensionsMap parsedExtensions;
    for (const auto &entry : capabilitiesJson["extensions"].object_range())
    {
      if (sdk::isValidExtensionIdentifier(entry.key()) && entry.value().is_object())
      {
        parsedExtensions.emplace(std::string(entry.key()), entry.value());
      }
    }

    if (!parsedExtensions.empty())
    {
      extensions = std::move(parsedExtensions);
    }
  }

  return {logging, completions, prompts, resources, tools, tasks, std::move(experimental), std::move(extensions)};
}

}  // namespace mcp::detail
