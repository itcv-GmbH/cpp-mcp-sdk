#pragma once

#include <algorithm>
#include <string>
#include <utility>

#include <mcp/jsonrpc/types.hpp>

namespace mcp::schema
{

[[nodiscard]] inline auto string() -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "string";
  return schema;
}

[[nodiscard]] inline auto integer() -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "integer";
  return schema;
}

[[nodiscard]] inline auto number() -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "number";
  return schema;
}

[[nodiscard]] inline auto boolean() -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "boolean";
  return schema;
}

[[nodiscard]] inline auto array(jsonrpc::JsonValue items) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue schema = jsonrpc::JsonValue::object();
  schema["type"] = "array";
  schema["items"] = std::move(items);
  return schema;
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

  auto requiredProperty(const std::string &name, jsonrpc::JsonValue schema) -> ObjectSchemaBuilder &
  {
    schema_["properties"][name] = std::move(schema);
    if (!hasRequiredProperty(name))
    {
      required_.push_back(name);
    }
    return *this;
  }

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
