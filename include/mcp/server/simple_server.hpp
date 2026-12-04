#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/tasks_capability.hpp>
#include <mcp/server/prompt_argument_definition.hpp>
#include <mcp/server/prompt_handler.hpp>
#include <mcp/server/resource_definition.hpp>
#include <mcp/server/resource_read_handler.hpp>
#include <mcp/server/resource_template_definition.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/stdio_server_runner_options.hpp>
#include <mcp/server/tool_handler.hpp>
#include <mcp/server/tool_task_support.hpp>

namespace mcp::server
{

/**
 * @brief High-level, registration-first server wrapper for common MCP setups.
 *
 * Registrations are static for the lifetime of a built server: capabilities therefore
 * advertise `listChanged = false`. Each `build()` call materializes an independent
 * `Server` from the sealed registration set (safe for dual-transport runners). After
 * the first `build()`, further registration methods throw `std::logic_error`.
 */
class MCP_SDK_EXPORT SimpleServer final
{
public:
  [[nodiscard]] static auto create(std::string name, std::string version, std::optional<std::string> instructions = std::nullopt) -> SimpleServer;

  SimpleServer(SimpleServer &&) noexcept;
  auto operator=(SimpleServer &&) noexcept -> SimpleServer &;
  SimpleServer(const SimpleServer &) = delete;
  auto operator=(const SimpleServer &) -> SimpleServer & = delete;
  ~SimpleServer();

  auto tool(std::string name, std::string description, jsonrpc::JsonValue inputSchema, ToolHandler handler) -> SimpleServer &;
  auto tool(std::string name, std::string description, jsonrpc::JsonValue inputSchema, ToolTaskSupport taskSupport, ToolHandler handler) -> SimpleServer &;
  auto resource(ResourceDefinition definition, ResourceReadHandler handler) -> SimpleServer &;
  auto resourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> SimpleServer &;
  auto staticResource(std::string uri, std::string name, std::string description, std::string text, std::string mimeType = "text/plain") -> SimpleServer &;
  auto prompt(std::string name, std::string description, std::vector<PromptArgumentDefinition> arguments, PromptHandler handler) -> SimpleServer &;

  /// Enable tasks with tools/call, list, and cancel support.
  auto enableTasks() -> SimpleServer &;
  /// Enable tasks with an explicit capability subset.
  auto enableTasks(lifecycle::session::TasksCapability capability) -> SimpleServer &;

  /**
   * @brief Opts in to an extension (F1-02): every built Server advertises
   * @p identifier with @p settings in its capabilities. Extensions stay off
   * unless enabled here.
   * @throws std::invalid_argument for an invalid identifier or non-object
   * settings; std::logic_error after build().
   */
  auto extension(std::string identifier, jsoncons::json settings = jsoncons::json::object()) -> SimpleServer &;

  /// Runs @p configurer on every built Server after the registrations, e.g.
  /// to register extension descriptors and method handlers. Hooks run in
  /// the order they were added.
  auto configure(std::function<void(Server &)> configurer) -> SimpleServer &;

  /// Materialize a fresh Server. Safe to call multiple times; seals further registrations.
  [[nodiscard]] auto build() -> std::shared_ptr<Server>;

  auto runStdio() -> int;
  auto runStdio(StdioServerRunnerOptions options) -> int;

private:
  struct Impl;

  explicit SimpleServer(std::unique_ptr<Impl> implementation);

  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::server
