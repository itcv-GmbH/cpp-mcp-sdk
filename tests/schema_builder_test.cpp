#include <cstddef>
#include <cstdint>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <mcp/schema/schema_builder.hpp>

TEST_CASE("Leaf factories produce typed schema objects", "[schema][builder]")
{
  REQUIRE(mcp::schema::string().build()["type"].as<std::string>() == "string");
  REQUIRE(mcp::schema::integer().build()["type"].as<std::string>() == "integer");
  REQUIRE(mcp::schema::number().build()["type"].as<std::string>() == "number");
  REQUIRE(mcp::schema::boolean().build()["type"].as<std::string>() == "boolean");
}

TEST_CASE("Array factory embeds the item schema", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue schema = mcp::schema::array(mcp::schema::string()).build();

  REQUIRE(schema["type"].as<std::string>() == "array");
  REQUIRE(schema["items"]["type"].as<std::string>() == "string");
}

TEST_CASE("Object builder marks only required* properties as required", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue schema = mcp::schema::object()
                                           .string("nickname")
                                           .requiredString("text")
                                           .integer("page")
                                           .requiredInteger("count")
                                           .number("ratio")
                                           .requiredNumber("threshold")
                                           .boolean("verbose")
                                           .requiredBoolean("enabled")
                                           .build();

  REQUIRE(schema["type"].as<std::string>() == "object");

  const mcp::jsonrpc::JsonValue &properties = schema["properties"];
  REQUIRE(properties["nickname"]["type"].as<std::string>() == "string");
  REQUIRE(properties["text"]["type"].as<std::string>() == "string");
  REQUIRE(properties["page"]["type"].as<std::string>() == "integer");
  REQUIRE(properties["count"]["type"].as<std::string>() == "integer");
  REQUIRE(properties["ratio"]["type"].as<std::string>() == "number");
  REQUIRE(properties["threshold"]["type"].as<std::string>() == "number");
  REQUIRE(properties["verbose"]["type"].as<std::string>() == "boolean");
  REQUIRE(properties["enabled"]["type"].as<std::string>() == "boolean");

  const mcp::jsonrpc::JsonValue &required = schema["required"];
  REQUIRE(required.is_array());
  REQUIRE(required.size() == 4);
  REQUIRE(required[0].as<std::string>() == "text");
  REQUIRE(required[1].as<std::string>() == "count");
  REQUIRE(required[2].as<std::string>() == "threshold");
  REQUIRE(required[3].as<std::string>() == "enabled");
}

TEST_CASE("Object builder emits each required property name once", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue schema = mcp::schema::object()
                                           .requiredProperty("id", mcp::schema::string())
                                           .requiredProperty("id", mcp::schema::integer())
                                           .requiredString("id")
                                           .requiredBoolean("enabled")
                                           .requiredBoolean("enabled")
                                           .build();

  const mcp::jsonrpc::JsonValue &required = schema["required"];
  REQUIRE(required.is_array());
  REQUIRE(required.size() == 2);
  REQUIRE(required[0].is_string());
  REQUIRE(required[0].as<std::string>() == "id");
  REQUIRE(required[1].is_string());
  REQUIRE(required[1].as<std::string>() == "enabled");
  REQUIRE(schema["properties"]["id"]["type"].as<std::string>() == "string");
}

TEST_CASE("Object builder supports nested object properties", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue nested = mcp::schema::object().requiredString("city").build();
  const mcp::jsonrpc::JsonValue schema =
    mcp::schema::object().property("address", nested).requiredProperty("home", mcp::schema::object().requiredBoolean("primary").build()).build();

  const mcp::jsonrpc::JsonValue &address = schema["properties"]["address"];
  REQUIRE(address["type"].as<std::string>() == "object");
  REQUIRE(address["properties"]["city"]["type"].as<std::string>() == "string");
  REQUIRE(address["required"][0].as<std::string>() == "city");

  const mcp::jsonrpc::JsonValue &home = schema["properties"]["home"];
  REQUIRE(home["properties"]["primary"]["type"].as<std::string>() == "boolean");

  REQUIRE(schema["required"].size() == 1);
  REQUIRE(schema["required"][0].as<std::string>() == "home");
}

TEST_CASE("Object builder attaches a description", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue schema = mcp::schema::object().description("Echo tool arguments").requiredString("text").build();

  REQUIRE(schema["description"].as<std::string>() == "Echo tool arguments");
  REQUIRE(schema["required"][0].as<std::string>() == "text");
}

TEST_CASE("Object builder omits the required key when nothing is required", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue schema = mcp::schema::object().string("optional").build();

  REQUIRE(schema.contains("properties"));
  REQUIRE_FALSE(schema.contains("required"));
}

TEST_CASE("Leaf schema builder supports description format length enum and bounds", "[schema][builder]")
{
  const mcp::jsonrpc::JsonValue location = mcp::schema::string().description("City name or zip code").minLength(1).maxLength(64).format("postal-code").build();
  REQUIRE(location["type"].as<std::string>() == "string");
  REQUIRE(location["description"].as<std::string>() == "City name or zip code");
  REQUIRE(location["minLength"].as<std::size_t>() == 1);
  REQUIRE(location["maxLength"].as<std::size_t>() == 64);
  REQUIRE(location["format"].as<std::string>() == "postal-code");

  const mcp::jsonrpc::JsonValue mode = mcp::schema::string().enumValues({"read", "write"}).build();
  REQUIRE(mode["enum"].size() == 2);
  REQUIRE(mode["enum"][0].as<std::string>() == "read");
  REQUIRE(mode["enum"][1].as<std::string>() == "write");

  const mcp::jsonrpc::JsonValue count = mcp::schema::integer().minimum(1).maximum(10).enumValues({1, 2, 5}).build();
  REQUIRE(count["minimum"].as<std::int64_t>() == 1);
  REQUIRE(count["maximum"].as<std::int64_t>() == 10);
  REQUIRE(count["enum"][2].as<std::int64_t>() == 5);

  const mcp::jsonrpc::JsonValue schema = mcp::schema::object().requiredProperty("location", mcp::schema::string().description("Where").minLength(1)).property("mode", mode).build();
  REQUIRE(schema["properties"]["location"]["description"].as<std::string>() == "Where");
  REQUIRE(schema["properties"]["mode"]["enum"][0].as<std::string>() == "read");
  REQUIRE(schema["required"][0].as<std::string>() == "location");
}
