// C++ server fixture for the official MCP conformance suite
// (@modelcontextprotocol/conformance, server mode, protocol revision
// 2026-07-28).
//
// It implements the suite's server contract (the tool, resource and prompt
// names each scenario description asks for) using only the SDK's public API.
// Where the public API cannot express a contract item, the fixture does the
// closest thing the SDK allows and the gap is recorded in KNOWN_GAPS.md; it
// never bypasses the SDK's request handling.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <mcp/security/crypto_random.hpp>
#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>

namespace
{

// Same payloads as the suite's reference everything-server: a 1x1 red PNG
// and a minimal WAV file.
constexpr std::string_view kTestImageBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAFBQIAX8jx0gAAAABJRU5ErkJggg==";
constexpr std::string_view kTestAudioBase64 = "UklGRiYAAABXQVZFZm10IBAAAAABAAEAQB8AAAB9AAACABAAZGF0YQIAAAA=";

constexpr std::chrono::milliseconds kListCacheTtl {300000};
constexpr std::chrono::milliseconds kStepDelay {50};
constexpr std::size_t kRequestStateNonceBytes = 16;
constexpr std::uint8_t kLowNibbleMask = 0x0FU;
// maxTokens of the sampling input requests the scenario descriptions spell out.
constexpr std::int64_t kAnswerMaxTokens = 100;
constexpr std::int64_t kShortMaxTokens = 50;
constexpr std::int64_t kProbeMaxTokens = 10;

struct Options
{
  std::string bindAddress = "127.0.0.1";
  std::uint16_t port = 0;
  std::string path = "/mcp";
};

using mcp::jsonrpc::JsonValue;

auto randomHex(std::size_t byteCount) -> std::string
{
  constexpr std::string_view kDigits = "0123456789abcdef";
  const std::vector<std::uint8_t> bytes = mcp::security::cryptoRandomBytes(byteCount);
  std::string hex;
  hex.reserve(bytes.size() * 2U);
  for (const std::uint8_t byte : bytes)
  {
    hex.push_back(kDigits[byte >> 4U]);
    hex.push_back(kDigits[byte & kLowNibbleMask]);
  }
  return hex;
}

/// Every requestState the MRTR tools issue stays on the server, keyed by its
/// exact value. An echoed state is accepted only when it matches an issued
/// value of the expected kind, so any modification fails verification. The
/// payload carries data a later round needs (multi-round: the first answer).
class RequestStateLedger
{
public:
  auto issue(std::string_view kind, std::string payload = {}) -> std::string
  {
    std::string state = std::string(kind) + ':' + randomHex(kRequestStateNonceBytes);
    const std::scoped_lock lock(mutex_);
    issued_.emplace(state, std::move(payload));
    return state;
  }

  [[nodiscard]] auto verify(const std::optional<std::string> &state, std::string_view kind) const -> std::optional<std::string>
  {
    if (!state.has_value() || state->compare(0, kind.size() + 1U, std::string(kind) + ':') != 0)
    {
      return std::nullopt;
    }

    const std::scoped_lock lock(mutex_);
    const auto found = issued_.find(*state);
    if (found == issued_.end())
    {
      return std::nullopt;
    }
    return found->second;
  }

private:
  mutable std::mutex mutex_;
  std::map<std::string, std::string> issued_;
};

auto parsePort(const std::string &value) -> std::uint16_t
{
  const auto parsed = static_cast<std::uint64_t>(std::strtoull(value.c_str(), nullptr, 10));  // NOLINT(cert-err34-c)
  if (parsed > static_cast<std::uint64_t>(std::numeric_limits<std::uint16_t>::max()))
  {
    throw std::invalid_argument("port must be <= 65535");
  }
  return static_cast<std::uint16_t>(parsed);
}

auto parseOptions(int argc, char **argv) -> Options
{
  Options options;
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int index = 1; index < argc; ++index)
  {
    arguments.emplace_back(argv[index]);
  }

  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string_view argument = arguments[index];
    const auto requireValue = [&arguments, &index](std::string_view name) -> std::string
    {
      if (index + 1 >= arguments.size())
      {
        throw std::invalid_argument("Missing value for argument: " + std::string(name));
      }
      ++index;
      return arguments[index];
    };

    if (argument == "--bind")
    {
      options.bindAddress = requireValue(argument);
    }
    else if (argument == "--port")
    {
      options.port = parsePort(requireValue(argument));
    }
    else if (argument == "--path")
    {
      options.path = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }
  return options;
}

auto emptyObjectSchema() -> JsonValue
{
  JsonValue schema = JsonValue::object();
  schema["type"] = "object";
  schema["properties"] = JsonValue::object();
  return schema;
}

auto imageContent() -> JsonValue
{
  JsonValue content = JsonValue::object();
  content["type"] = "image";
  content["data"] = std::string(kTestImageBase64);
  content["mimeType"] = "image/png";
  return content;
}

auto embeddedTextResource(std::string_view uri, std::string_view mimeType, std::string_view text) -> JsonValue
{
  JsonValue resource = JsonValue::object();
  resource["uri"] = std::string(uri);
  resource["mimeType"] = std::string(mimeType);
  resource["text"] = std::string(text);

  JsonValue content = JsonValue::object();
  content["type"] = "resource";
  content["resource"] = std::move(resource);
  return content;
}

auto contentResult(std::vector<JsonValue> blocks) -> mcp::server::CallToolResult
{
  mcp::server::CallToolResult result;
  for (JsonValue &block : blocks)
  {
    result.content.push_back(std::move(block));
  }
  return result;
}

auto elicitationRequest(std::string_view message, std::string_view field, std::string_view fieldType) -> JsonValue
{
  JsonValue property = JsonValue::object();
  property["type"] = std::string(fieldType);

  JsonValue schema = JsonValue::object();
  schema["type"] = "object";
  schema["properties"] = JsonValue::object();
  schema["properties"][field] = std::move(property);
  schema["required"] = JsonValue::array();
  schema["required"].push_back(std::string(field));

  JsonValue params = JsonValue::object();
  params["message"] = std::string(message);
  params["requestedSchema"] = std::move(schema);

  JsonValue request = JsonValue::object();
  request["method"] = std::string(mcp::mrtr::kElicitationCreateMethod);
  request["params"] = std::move(params);
  return request;
}

auto samplingRequest(std::string_view prompt, std::int64_t maxTokens) -> JsonValue
{
  JsonValue content = JsonValue::object();
  content["type"] = "text";
  content["text"] = std::string(prompt);

  JsonValue message = JsonValue::object();
  message["role"] = "user";
  message["content"] = std::move(content);

  JsonValue params = JsonValue::object();
  params["messages"] = JsonValue::array();
  params["messages"].push_back(std::move(message));
  params["maxTokens"] = maxTokens;

  JsonValue request = JsonValue::object();
  request["method"] = std::string(mcp::mrtr::kSamplingCreateMessageMethod);
  request["params"] = std::move(params);
  return request;
}

auto rootsRequest() -> JsonValue
{
  JsonValue request = JsonValue::object();
  request["method"] = std::string(mcp::mrtr::kRootsListMethod);
  request["params"] = JsonValue::object();
  return request;
}

auto inputRequired(mcp::mrtr::InputRequests requests, std::optional<std::string> requestState = std::nullopt) -> mcp::server::CallToolResult
{
  mcp::server::CallToolResult result;
  result.inputRequired = mcp::mrtr::InputRequiredResult {std::move(requests), std::move(requestState)};
  return result;
}

/// The client's response for `key` on a retried request, or nullptr.
auto findInputResponse(const mcp::server::ToolCallContext &context, const std::string &key) -> const JsonValue *
{
  if (!context.inputResponses.has_value())
  {
    return nullptr;
  }
  const auto found = context.inputResponses->find(key);
  return found == context.inputResponses->end() ? nullptr : &found->second;
}

auto hasResponse(const mcp::server::ToolCallContext &context, const std::string &key) -> bool
{
  return findInputResponse(context, key) != nullptr;
}

/// Reads `content.<field>` of an elicitation or sampling response.
auto responseContentText(const mcp::server::ToolCallContext &context, const std::string &key, std::string_view field, std::string_view fallback) -> std::string
{
  const JsonValue *response = findInputResponse(context, key);
  if (response != nullptr && response->is_object() && response->contains("content") && (*response)["content"].is_object() && (*response)["content"].contains(field)
      && (*response)["content"][field].is_string())
  {
    return (*response)["content"][field].as<std::string>();
  }
  return std::string(fallback);
}

auto elicitedText(const mcp::server::ToolCallContext &context, const std::string &key, std::string_view field) -> std::string
{
  return responseContentText(context, key, field, "unknown");
}

auto sampledText(const mcp::server::ToolCallContext &context, const std::string &key) -> std::string
{
  return responseContentText(context, key, "text", "no response");
}

auto rootCount(const mcp::server::ToolCallContext &context, const std::string &key) -> std::size_t
{
  const JsonValue *response = findInputResponse(context, key);
  if (response != nullptr && response->is_object() && response->contains("roots") && (*response)["roots"].is_array())
  {
    return (*response)["roots"].size();
  }
  return 0;
}

auto clientDeclares(const mcp::server::ToolCallContext &context, std::string_view capability) -> bool
{
  const std::optional<JsonValue> &capabilities = context.requestContext.clientCapabilities;
  return capabilities.has_value() && capabilities->is_object() && capabilities->contains(capability);
}

auto registerSimpleTool(mcp::server::Server &server, std::string name, std::string description, mcp::server::ToolHandler handler) -> void
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.inputSchema = emptyObjectSchema();
  server.registerTool(std::move(definition), std::move(handler));
}

auto registerContentTools(mcp::server::Server &server, const std::weak_ptr<mcp::server::Server> &weakServer) -> void
{
  registerSimpleTool(server,
                     "test_simple_text",
                     "Returns simple text content",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                     { return mcp::server::CallToolResult::text("This is a simple text response for testing."); });

  registerSimpleTool(
    server, "test_image_content", "Returns image content", [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return contentResult({imageContent()}); });

  registerSimpleTool(server,
                     "test_audio_content",
                     "Returns audio content",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                     {
                       JsonValue audio = JsonValue::object();
                       audio["type"] = "audio";
                       audio["data"] = std::string(kTestAudioBase64);
                       audio["mimeType"] = "audio/wav";
                       return contentResult({std::move(audio)});
                     });

  registerSimpleTool(server,
                     "test_embedded_resource",
                     "Returns an embedded resource",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                     { return contentResult({embeddedTextResource("test://embedded-resource", "text/plain", "This is an embedded resource content.")}); });

  registerSimpleTool(server,
                     "test_multiple_content_types",
                     "Returns mixed content types",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                     {
                       return contentResult({
                         mcp::server::textContent("Multiple content types test:"),
                         imageContent(),
                         embeddedTextResource("test://mixed-content-resource", "application/json", R"({"test":"data","value":123})"),
                       });
                     });

  registerSimpleTool(server,
                     "test_error_handling",
                     "Always returns an error result",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                     { return mcp::server::CallToolResult::errorText("This tool intentionally returns an error for testing"); });

  registerSimpleTool(server,
                     "test_tool_with_logging",
                     "Emits log messages during execution",
                     [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       const std::shared_ptr<mcp::server::Server> owner = weakServer.lock();
                       if (owner == nullptr)
                       {
                         throw std::runtime_error("server is shutting down");
                       }
                       static_cast<void>(owner->emitLogMessage(context.requestContext, mcp::server::LogLevel::kInfo, "Tool execution started"));
                       std::this_thread::sleep_for(kStepDelay);
                       static_cast<void>(owner->emitLogMessage(context.requestContext, mcp::server::LogLevel::kInfo, "Tool processing data"));
                       std::this_thread::sleep_for(kStepDelay);
                       static_cast<void>(owner->emitLogMessage(context.requestContext, mcp::server::LogLevel::kInfo, "Tool execution completed"));
                       return mcp::server::CallToolResult::text("Tool with logging executed successfully");
                     });

  // The contract asks for notifications/progress 0, 50 and 100 of 100 against
  // the request's `_meta.progressToken`. ToolCallContext does not expose that
  // token and Server has no public progress emitter, so the handler can only
  // run the delays (KNOWN_GAPS.md, tools-call-with-progress).
  registerSimpleTool(server,
                     "test_tool_with_progress",
                     "Reports progress notifications",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                     {
                       std::this_thread::sleep_for(kStepDelay);
                       std::this_thread::sleep_for(kStepDelay);
                       return mcp::server::CallToolResult::text("Tool with progress executed successfully");
                     });

  // server-stateless diagnostics.
  registerSimpleTool(server,
                     "test_streaming_elicitation",
                     "Diagnostic tool validating response streams",
                     [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("Streaming complete"); });

  registerSimpleTool(server,
                     "test_logging_tool",
                     "Diagnostic logging validator tool",
                     [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       const std::shared_ptr<mcp::server::Server> owner = weakServer.lock();
                       if (owner == nullptr)
                       {
                         throw std::runtime_error("server is shutting down");
                       }
                       // The SDK drops this when the request set no logLevel.
                       static_cast<void>(owner->emitLogMessage(context.requestContext, mcp::server::LogLevel::kInfo, "Diagnostic trace logging activated"));
                       return mcp::server::CallToolResult::text("Logging evaluated");
                     });

  // Hooks the server-stateless subscription checks call to make the server
  // publish a list change to open subscriptions/listen streams.
  registerSimpleTool(server,
                     "test_trigger_tool_change",
                     "Diagnostic hook: publishes notifications/tools/list_changed",
                     [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       const std::shared_ptr<mcp::server::Server> owner = weakServer.lock();
                       if (owner == nullptr)
                       {
                         throw std::runtime_error("server is shutting down");
                       }
                       static_cast<void>(owner->notifyToolsListChanged(context.requestContext));
                       return mcp::server::CallToolResult::text("Mutation triggered");
                     });

  registerSimpleTool(server,
                     "test_trigger_prompt_change",
                     "Diagnostic hook: publishes notifications/prompts/list_changed",
                     [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       const std::shared_ptr<mcp::server::Server> owner = weakServer.lock();
                       if (owner == nullptr)
                       {
                         throw std::runtime_error("server is shutting down");
                       }
                       static_cast<void>(owner->notifyPromptsListChanged(context.requestContext));
                       return mcp::server::CallToolResult::text("Mutation triggered");
                     });
}

auto registerSingleRoundInputTools(mcp::server::Server &server) -> void
{
  // A tool that needs sampling asks for it through inputRequests; the SDK
  // refuses requests whose client did not declare the capability (-32021).
  registerSimpleTool(server,
                     "test_missing_capability",
                     "Requires the sampling client capability",
                     [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "sample"))
                       {
                         return mcp::server::CallToolResult::text("Success");
                       }
                       return inputRequired({{"sample", samplingRequest("Capability probe", kProbeMaxTokens)}});
                     });

  registerSimpleTool(server,
                     "test_input_required_result_elicitation",
                     "MRTR: returns InputRequiredResult with an elicitation request",
                     [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "user_name"))
                       {
                         return mcp::server::CallToolResult::text("Hello, " + elicitedText(context, "user_name", "name") + "!");
                       }
                       return inputRequired({{"user_name", elicitationRequest("What is your name?", "name", "string")}});
                     });

  registerSimpleTool(server,
                     "test_input_required_result_sampling",
                     "MRTR: returns InputRequiredResult with a sampling request",
                     [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "capital_question"))
                       {
                         return mcp::server::CallToolResult::text("Sampling result: " + sampledText(context, "capital_question"));
                       }
                       return inputRequired({{"capital_question", samplingRequest("What is the capital of France?", kAnswerMaxTokens)}});
                     });

  registerSimpleTool(server,
                     "test_input_required_result_list_roots",
                     "MRTR: returns InputRequiredResult with a roots/list request",
                     [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "client_roots"))
                       {
                         return mcp::server::CallToolResult::text("Found " + std::to_string(rootCount(context, "client_roots")) + " root(s)");
                       }
                       return inputRequired({{"client_roots", rootsRequest()}});
                     });
}

auto registerStatefulInputTools(mcp::server::Server &server, const std::shared_ptr<RequestStateLedger> &ledger) -> void
{
  registerSimpleTool(server,
                     "test_input_required_result_request_state",
                     "MRTR: returns InputRequiredResult with requestState",
                     [ledger](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "confirm") && ledger->verify(context.requestState, "request-state").has_value())
                       {
                         return mcp::server::CallToolResult::text("state-ok: requestState validated");
                       }
                       return inputRequired({{"confirm", elicitationRequest("Please confirm", "ok", "boolean")}}, ledger->issue("request-state"));
                     });

  registerSimpleTool(server,
                     "test_input_required_result_multiple_inputs",
                     "MRTR: returns InputRequiredResult with multiple input requests",
                     [ledger](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "user_name") && hasResponse(context, "greeting") && hasResponse(context, "client_roots")
                           && ledger->verify(context.requestState, "multiple-inputs").has_value())
                       {
                         return mcp::server::CallToolResult::text("Name: " + elicitedText(context, "user_name", "name") + "; Greeting: " + sampledText(context, "greeting")
                                                                  + "; Roots: " + std::to_string(rootCount(context, "client_roots")));
                       }
                       return inputRequired(
                         {
                           {"user_name", elicitationRequest("What is your name?", "name", "string")},
                           {"greeting", samplingRequest("Generate a greeting", kShortMaxTokens)},
                           {"client_roots", rootsRequest()},
                         },
                         ledger->issue("multiple-inputs"));
                     });

  registerSimpleTool(server,
                     "test_input_required_result_multi_round",
                     "MRTR: multi-round InputRequiredResult workflow",
                     [ledger](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (hasResponse(context, "step2"))
                       {
                         const std::optional<std::string> name = ledger->verify(context.requestState, "multi-round-2");
                         if (name.has_value())
                         {
                           return mcp::server::CallToolResult::text("Multi-round complete for " + *name + " who likes " + elicitedText(context, "step2", "color"));
                         }
                       }
                       if (hasResponse(context, "step1") && ledger->verify(context.requestState, "multi-round-1").has_value())
                       {
                         return inputRequired({{"step2", elicitationRequest("Step 2: What is your favorite color?", "color", "string")}},
                                              ledger->issue("multi-round-2", elicitedText(context, "step1", "name")));
                       }
                       return inputRequired({{"step1", elicitationRequest("Step 1: What is your name?", "name", "string")}}, ledger->issue("multi-round-1"));
                     });
}

auto registerStateCheckingInputTools(mcp::server::Server &server, const std::shared_ptr<RequestStateLedger> &ledger) -> void
{
  // The contract asks for a JSON-RPC error (-32602) on a tampered state. A
  // tool handler cannot return a JSON-RPC error through the public API (any
  // exception becomes an isError tool result), so this is the closest the
  // SDK allows (KNOWN_GAPS.md, input-required-result-tampered-state).
  registerSimpleTool(server,
                     "test_input_required_result_tampered_state",
                     "MRTR: integrity-protected requestState",
                     [ledger](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (context.requestState.has_value())
                       {
                         if (!ledger->verify(context.requestState, "tamper-test").has_value())
                         {
                           return mcp::server::CallToolResult::errorText("requestState integrity check failed");
                         }
                         if (hasResponse(context, "confirm"))
                         {
                           return mcp::server::CallToolResult::text("integrity-ok: state verified");
                         }
                       }
                       return inputRequired({{"confirm", elicitationRequest("Please confirm", "ok", "boolean")}}, ledger->issue("tamper-test"));
                     });

  registerSimpleTool(server,
                     "test_input_required_result_capabilities",
                     "MRTR: only requests input kinds the client declared",
                     [ledger](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                     {
                       if (context.inputResponses.has_value() && !context.inputResponses->empty())
                       {
                         std::string received;
                         for (const auto &entry : *context.inputResponses)
                         {
                           received += (received.empty() ? "" : ",") + entry.first;
                         }
                         return mcp::server::CallToolResult::text("capabilities-ok: received " + received);
                       }

                       mcp::mrtr::InputRequests requests;
                       if (clientDeclares(context, mcp::mrtr::kElicitationCapability))
                       {
                         requests.emplace("elicit_input", elicitationRequest("Elicitation input", "value", "string"));
                       }
                       if (clientDeclares(context, mcp::mrtr::kSamplingCapability))
                       {
                         requests.emplace("sample_input", samplingRequest("Sample request", kShortMaxTokens));
                       }
                       if (requests.empty())
                       {
                         return mcp::server::CallToolResult::text("No supported capabilities declared");
                       }
                       return inputRequired(std::move(requests), ledger->issue("capabilities-test"));
                     });
}

auto registerResources(mcp::server::Server &server) -> void
{
  mcp::server::ResourceDefinition staticText;
  staticText.uri = "test://static-text";
  staticText.name = "static-text";
  staticText.title = "Static Text Resource";
  staticText.description = "A static text resource for testing";
  staticText.mimeType = "text/plain";
  server.registerResource(std::move(staticText),
                          [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                          { return {mcp::server::ResourceContent::text("test://static-text", "This is the content of the static text resource.", std::string("text/plain"))}; });

  mcp::server::ResourceDefinition staticBinary;
  staticBinary.uri = "test://static-binary";
  staticBinary.name = "static-binary";
  staticBinary.title = "Static Binary Resource";
  staticBinary.description = "A static binary resource (image) for testing";
  staticBinary.mimeType = "image/png";
  server.registerResource(std::move(staticBinary),
                          [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                          { return {mcp::server::ResourceContent::blobBase64("test://static-binary", std::string(kTestImageBase64), std::string("image/png"))}; });

  mcp::server::ResourceDefinition watched;
  watched.uri = "test://watched-resource";
  watched.name = "watched-resource";
  watched.title = "Watched Resource";
  watched.description = "A resource clients may watch for updates";
  watched.mimeType = "text/plain";
  server.registerResource(std::move(watched),
                          [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                          { return {mcp::server::ResourceContent::text("test://watched-resource", "Watched resource content", std::string("text/plain"))}; });

  mcp::server::ResourceTemplateDefinition dataTemplate;
  dataTemplate.uriTemplate = "test://template/{id}/data";
  dataTemplate.name = "template";
  dataTemplate.title = "Resource Template";
  dataTemplate.description = "A resource template with parameter substitution";
  dataTemplate.mimeType = "application/json";
  server.registerResourceTemplate(std::move(dataTemplate),
                                  [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                                  {
                                    const auto found = context.templateVariables.find("id");
                                    const std::string id = found == context.templateVariables.end() ? std::string() : found->second;
                                    JsonValue data = JsonValue::object();
                                    data["id"] = id;
                                    data["templateTest"] = true;
                                    data["data"] = "Data for ID: " + id;
                                    return {mcp::server::ResourceContent::text(context.uri, data.to_string(), std::string("application/json"))};
                                  });
}

auto promptArgument(std::string name, std::string description) -> mcp::server::PromptArgumentDefinition
{
  mcp::server::PromptArgumentDefinition argument;
  argument.name = std::move(name);
  argument.description = std::move(description);
  argument.required = true;
  return argument;
}

auto promptMessage(JsonValue content) -> mcp::server::PromptMessage
{
  mcp::server::PromptMessage message;
  message.role = "user";
  message.content = std::move(content);
  return message;
}

auto argumentText(const mcp::server::PromptGetContext &context, const std::string &name) -> std::string
{
  if (context.arguments.is_object() && context.arguments.contains(name) && context.arguments[name].is_string())
  {
    return context.arguments[name].as<std::string>();
  }
  return {};
}

// test_input_required_result_prompt is not registered: PromptHandler results
// cannot carry an InputRequiredResult and PromptGetContext carries no
// inputResponses (KNOWN_GAPS.md, input-required-result-non-tool-request).
auto registerPrompts(mcp::server::Server &server) -> void
{
  mcp::server::PromptDefinition simple;
  simple.name = "test_simple_prompt";
  simple.title = "Simple Test Prompt";
  simple.description = "A simple prompt without arguments";
  server.registerPrompt(std::move(simple),
                        [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                        {
                          mcp::server::PromptGetResult result;
                          result.messages.push_back(mcp::server::PromptMessage::userText("This is a simple prompt for testing."));
                          return result;
                        });

  mcp::server::PromptDefinition withArguments;
  withArguments.name = "test_prompt_with_arguments";
  withArguments.title = "Prompt With Arguments";
  withArguments.description = "A prompt with required arguments";
  withArguments.arguments.push_back(promptArgument("arg1", "First test argument"));
  withArguments.arguments.push_back(promptArgument("arg2", "Second test argument"));
  server.registerPrompt(std::move(withArguments),
                        [](const mcp::server::PromptGetContext &context) -> mcp::server::PromptGetResult
                        {
                          mcp::server::PromptGetResult result;
                          result.messages.push_back(mcp::server::PromptMessage::userText("Prompt with arguments: arg1='" + argumentText(context, "arg1") + "', arg2='"
                                                                                         + argumentText(context, "arg2") + "'"));
                          return result;
                        });

  mcp::server::PromptDefinition withResource;
  withResource.name = "test_prompt_with_embedded_resource";
  withResource.title = "Prompt With Embedded Resource";
  withResource.description = "A prompt that includes an embedded resource";
  withResource.arguments.push_back(promptArgument("resourceUri", "URI of the resource to embed"));
  server.registerPrompt(
    std::move(withResource),
    [](const mcp::server::PromptGetContext &context) -> mcp::server::PromptGetResult
    {
      mcp::server::PromptGetResult result;
      result.messages.push_back(promptMessage(embeddedTextResource(argumentText(context, "resourceUri"), "text/plain", "Embedded resource content for testing.")));
      result.messages.push_back(mcp::server::PromptMessage::userText("Please process the embedded resource above."));
      return result;
    });

  mcp::server::PromptDefinition withImage;
  withImage.name = "test_prompt_with_image";
  withImage.title = "Prompt With Image";
  withImage.description = "A prompt that includes image content";
  server.registerPrompt(std::move(withImage),
                        [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                        {
                          mcp::server::PromptGetResult result;
                          result.messages.push_back(promptMessage(imageContent()));
                          result.messages.push_back(mcp::server::PromptMessage::userText("Please analyze the image above."));
                          return result;
                        });
}

auto makeServer(const std::shared_ptr<RequestStateLedger> &ledger) -> std::shared_ptr<mcp::server::Server>
{
  // listChanged lets server-stateless exercise subscriptions/listen delivery
  // through the test_trigger_* hooks.
  mcp::lifecycle::session::ToolsCapability tools;
  tools.listChanged = true;
  mcp::lifecycle::session::ResourcesCapability resources;
  mcp::lifecycle::session::PromptsCapability prompts;
  prompts.listChanged = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    mcp::lifecycle::session::LoggingCapability {}, mcp::lifecycle::session::CompletionsCapability {}, prompts, resources, tools, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-conformance-server", "1.0.0");
  const mcp::server::CacheControl listCache {kListCacheTtl, mcp::server::CacheScope::kPublic};
  configuration.toolsListCacheControl = listCache;
  configuration.promptsListCacheControl = listCache;
  configuration.resourcesListCacheControl = listCache;
  configuration.resourceTemplatesListCacheControl = listCache;
  configuration.resourcesReadCacheControl = mcp::server::CacheControl {kListCacheTtl, mcp::server::CacheScope::kPrivate};

  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));
  registerContentTools(*server, server);
  registerSingleRoundInputTools(*server);
  registerStatefulInputTools(*server, ledger);
  registerStateCheckingInputTools(*server, ledger);
  registerResources(*server);
  registerPrompts(*server);
  server->setCompletionHandler(
    [](const mcp::server::CompletionRequest &) -> mcp::server::CompletionResult
    {
      mcp::server::CompletionResult result;
      result.total = 0;
      result.hasMore = false;
      return result;
    });
  return server;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    const std::shared_ptr<RequestStateLedger> ledger = std::make_shared<RequestStateLedger>();

    // Localhost bind, no authorization: the dns-rebinding-protection
    // scenario targets exactly this deployment shape. requireSessionId stays
    // at its default (false): the lane runs the stateless 2026-07-28 wire,
    // and a session requirement would turn the unknown-version probe of
    // server-stateless into a session error instead of exercising version
    // negotiation.
    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = options.bindAddress;
    runnerOptions.transportOptions.http.endpoint.bindLocalhostOnly = true;
    runnerOptions.transportOptions.http.endpoint.port = options.port;
    runnerOptions.transportOptions.http.endpoint.path = options.path;

    mcp::server::StreamableHttpServerRunner runner([ledger]() -> std::shared_ptr<mcp::server::Server> { return makeServer(ledger); }, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp conformance server listening on http://" << options.bindAddress << ':' << runner.localPort() << options.path << '\n';
    std::cout.flush();

    // The runner script owns this process: closing stdin stops the server.
    std::string ignoredLine;
    while (std::getline(std::cin, ignoredLine))
    {
    }

    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_conformance_server_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
