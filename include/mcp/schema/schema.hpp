#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <mcp/jsonrpc/types.hpp>

namespace mcp::schema
{

/**
 * @brief Fluent builder for a single JSON Schema node (string, integer, array, etc.).
 *
 * Use free factories such as `string()` / `integer()` and chain constraints, then pass the
 * result to `ObjectSchemaBuilder::property` or call `build()`.
 */
class Schema
{
public:
  explicit Schema(jsonrpc::JsonValue schema)
    : schema_(std::move(schema))
  {
  }

  auto description(const std::string &text) -> Schema &
  {
    schema_["description"] = text;
    return *this;
  }

  auto format(const std::string &format) -> Schema &
  {
    schema_["format"] = format;
    return *this;
  }

  auto minLength(std::size_t length) -> Schema &
  {
    schema_["minLength"] = length;
    return *this;
  }

  auto maxLength(std::size_t length) -> Schema &
  {
    schema_["maxLength"] = length;
    return *this;
  }

  auto minimum(std::int64_t value) -> Schema &
  {
    schema_["minimum"] = value;
    return *this;
  }

  auto maximum(std::int64_t value) -> Schema &
  {
    schema_["maximum"] = value;
    return *this;
  }

  auto enumValues(std::initializer_list<std::string> values) -> Schema &
  {
    jsonrpc::JsonValue enumeration = jsonrpc::JsonValue::array();
    for (const std::string &value : values)
    {
      enumeration.push_back(value);
    }
    schema_["enum"] = std::move(enumeration);
    return *this;
  }

  auto enumValues(const std::vector<std::string> &values) -> Schema &
  {
    jsonrpc::JsonValue enumeration = jsonrpc::JsonValue::array();
    for (const std::string &value : values)
    {
      enumeration.push_back(value);
    }
    schema_["enum"] = std::move(enumeration);
    return *this;
  }

  auto enumValues(std::initializer_list<std::int64_t> values) -> Schema &
  {
    jsonrpc::JsonValue enumeration = jsonrpc::JsonValue::array();
    for (const std::int64_t value : values)
    {
      enumeration.push_back(value);
    }
    schema_["enum"] = std::move(enumeration);
    return *this;
  }

  [[nodiscard]] auto build() const -> jsonrpc::JsonValue { return schema_; }

private:
  jsonrpc::JsonValue schema_;
};

[[nodiscard]] inline auto string() -> Schema
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "string";
  return Schema(std::move(schema));
}

[[nodiscard]] inline auto integer() -> Schema
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "integer";
  return Schema(std::move(schema));
}

[[nodiscard]] inline auto number() -> Schema
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "number";
  return Schema(std::move(schema));
}

[[nodiscard]] inline auto boolean() -> Schema
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "boolean";
  return Schema(std::move(schema));
}

[[nodiscard]] inline auto array(const Schema &items) -> Schema
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "array";
  schema["items"] = items.build();
  return Schema(std::move(schema));
}

[[nodiscard]] inline auto array(jsonrpc::JsonValue items) -> Schema
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "array";
  schema["items"] = std::move(items);
  return Schema(std::move(schema));
}

}  // namespace mcp::schema
