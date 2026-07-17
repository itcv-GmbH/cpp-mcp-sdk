#pragma once

#include <algorithm>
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
 * @brief Fluent builder for a single JSON Schema node (string, integer, object leaf, etc.).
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

/**
 * @brief Fluent builder for JSON Schemas of type "object".
 *
 * Properties are optional by default; the `required*` variants add the
 * property name once to the schema's "required" array. `build()` omits the
 * "required" key entirely when no required properties were declared.
 */
class ObjectSchemaBuilder
{
public:
  ObjectSchemaBuilder()
  {
    schema_["type"] = "object";
    schema_["properties"] = jsonrpc::JsonValue::object();
  }

  // Strings are taken by const reference because jsoncons cannot move-construct
  // a JsonValue from std::string; by-value parameters would only add a copy.
  auto property(const std::string &name, jsonrpc::JsonValue schema) -> ObjectSchemaBuilder &
  {
    schema_["properties"][name] = std::move(schema);
    return *this;
  }

  auto property(const std::string &name, const Schema &schema) -> ObjectSchemaBuilder & { return property(name, schema.build()); }

  auto requiredProperty(const std::string &name, jsonrpc::JsonValue schema) -> ObjectSchemaBuilder &
  {
    schema_["properties"][name] = std::move(schema);
    if (!hasRequiredProperty(name))
    {
      required_.push_back(name);
    }
    return *this;
  }

  auto requiredProperty(const std::string &name, const Schema &schema) -> ObjectSchemaBuilder & { return requiredProperty(name, schema.build()); }

  auto string(const std::string &name) -> ObjectSchemaBuilder & { return property(name, mcp::schema::string()); }

  auto requiredString(const std::string &name) -> ObjectSchemaBuilder & { return requiredProperty(name, mcp::schema::string()); }

  auto integer(const std::string &name) -> ObjectSchemaBuilder & { return property(name, mcp::schema::integer()); }

  auto requiredInteger(const std::string &name) -> ObjectSchemaBuilder & { return requiredProperty(name, mcp::schema::integer()); }

  auto number(const std::string &name) -> ObjectSchemaBuilder & { return property(name, mcp::schema::number()); }

  auto requiredNumber(const std::string &name) -> ObjectSchemaBuilder & { return requiredProperty(name, mcp::schema::number()); }

  auto boolean(const std::string &name) -> ObjectSchemaBuilder & { return property(name, mcp::schema::boolean()); }

  auto requiredBoolean(const std::string &name) -> ObjectSchemaBuilder & { return requiredProperty(name, mcp::schema::boolean()); }

  auto description(const std::string &text) -> ObjectSchemaBuilder &
  {
    schema_["description"] = text;
    return *this;
  }

  [[nodiscard]] auto build() const -> jsonrpc::JsonValue
  {
    jsonrpc::JsonValue schema = schema_;
    if (!required_.empty())
    {
      schema["required"] = required_;
    }
    return schema;
  }

private:
  [[nodiscard]] auto hasRequiredProperty(const std::string &name) const -> bool
  {
    const auto requiredProperties = required_.array_range();
    return std::any_of(
      requiredProperties.begin(), requiredProperties.end(), [&name](const jsonrpc::JsonValue &requiredName) -> bool { return requiredName.as<std::string>() == name; });
  }

  jsonrpc::JsonValue schema_ = jsonrpc::JsonValue::object();
  jsonrpc::JsonValue required_ = jsonrpc::JsonValue::array();
};

[[nodiscard]] inline auto object() -> ObjectSchemaBuilder
{
  return {};
}

}  // namespace mcp::schema
