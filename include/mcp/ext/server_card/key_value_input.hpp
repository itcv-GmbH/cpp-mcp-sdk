#pragma once

#include <map>
#include <optional>
#include <string>

#include <mcp/ext/server_card/input.hpp>

namespace mcp::ext::server_card
{

/**
 * @brief A named Input describing one HTTP header of a remote
 * (`KeyValueInput` in the Server Card schema).
 */
struct KeyValueInput : Input
{
  /// Header name.
  std::string name;

  /// Variables referenced by `{name}` placeholders in `value`.
  std::optional<std::map<std::string, Input>> variables;
};

}  // namespace mcp::ext::server_card
