#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/extension_descriptor.hpp>
#include <mcp/sdk/meta.hpp>

namespace mcp::ext
{

/**
 * @brief Per-peer table of the extensions this side implements.
 *
 * `server::Server` and `client::Client` each own one
 * (`extensionRegistry()`). It answers:
 * - F1-03: which extension a JSON-RPC method belongs to (server gating);
 * - F1-04: which `params` member feeds `Mcp-Name` for an extension method;
 * - F1-07: which extra `resultType` values a method may return;
 * - F1-08: whether a peer's settings object is acceptable (revision rule).
 *
 * The registry starts with `io.modelcontextprotocol/ui` (stable revision
 * `2026-01-26`); the server and client also register
 * `io.modelcontextprotocol/tasks` with methods `tasks/get`, `tasks/update`
 * and `tasks/cancel` at construction.
 *
 * @par Thread safety: all members may be called concurrently.
 */
class MCP_SDK_EXPORT ExtensionRegistry
{
public:
  ExtensionRegistry();
  ~ExtensionRegistry() = default;
  ExtensionRegistry(const ExtensionRegistry &) = delete;
  ExtensionRegistry(ExtensionRegistry &&) = delete;
  auto operator=(const ExtensionRegistry &) -> ExtensionRegistry & = delete;
  auto operator=(ExtensionRegistry &&) -> ExtensionRegistry & = delete;

  /**
   * @brief Adds @p descriptor, replacing any descriptor with the same id.
   *
   * @throws std::invalid_argument for an invalid extension id, an empty
   * revision, method or field, a core or reserved method, a method already
   * bound to another extension, an `Mcp-Name` mapping for a method not in
   * `methods`, or a core `resultType` value. Nothing changes on failure.
   */
  auto registerExtension(ExtensionDescriptor descriptor) -> void;

  /// Removes the descriptor and its bindings; false when unknown.
  auto unregisterExtension(std::string_view extensionId) -> bool;

  [[nodiscard]] auto find(std::string_view extensionId) const -> std::optional<ExtensionDescriptor>;

  /// Extension a request or notification method is bound to.
  [[nodiscard]] auto extensionForMethod(std::string_view method) const -> std::optional<std::string>;

  /// `params` member feeding `Mcp-Name` for an extension method.
  [[nodiscard]] auto mcpNameField(std::string_view method) const -> std::optional<std::string>;

  /// Extension that defines @p resultType for @p method.
  [[nodiscard]] auto resultTypeExtension(std::string_view method, std::string_view resultType) const -> std::optional<std::string>;

  /// F1-08 revision rule for one peer settings object (unregistered
  /// extensions know only the initial revision). Non-objects are refused.
  [[nodiscard]] auto acceptsSettings(std::string_view extensionId, const jsoncons::json &settings) const -> bool;

  /// Validates a peer's `extensions` object on receipt: drops invalid ids,
  /// non-object settings and settings this side does not accept.
  [[nodiscard]] auto acceptPeerExtensions(const jsoncons::json &extensions) const -> sdk::ExtensionsMap;

  /// Map overload of acceptPeerExtensions.
  [[nodiscard]] auto acceptPeerExtensions(const sdk::ExtensionsMap &extensions) const -> sdk::ExtensionsMap;

private:
  auto acceptsSettingsLocked(std::string_view extensionId, const jsoncons::json &settings) const -> bool;

  mutable std::mutex mutex_;
  std::map<std::string, ExtensionDescriptor, std::less<>> descriptors_;
  std::map<std::string, std::string, std::less<>> extensionByMethod_;
};

}  // namespace mcp::ext
