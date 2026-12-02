#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mcp::ext::server_card
{

/**
 * @brief A user-supplied or pre-set input value of a Server Card remote: a URL
 * variable or the value of a header (`Input` in the Server Card schema).
 */
struct Input
{
  /// Human-readable explanation of the input.
  std::optional<std::string> description;

  /// Whether the input must be supplied for the connection to succeed.
  std::optional<bool> isRequired;

  /// Whether the input is a secret (password, token). A published card never
  /// carries a literal value or default for a secret input.
  std::optional<bool> isSecret;

  /// One of "string", "number", "boolean", "filepath".
  std::optional<std::string> format;

  /// Default value (`default` on the wire).
  std::optional<std::string> defaultValue;

  /// Example shown while the input is configured.
  std::optional<std::string> placeholder;

  /// Pre-set value; `{name}` placeholders are replaced from the input's
  /// variables.
  std::optional<std::string> value;

  /// Allowed values; when present the resolved value must be one of them.
  std::optional<std::vector<std::string>> choices;
};

}  // namespace mcp::ext::server_card
