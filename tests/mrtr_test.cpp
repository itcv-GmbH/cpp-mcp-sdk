#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/root_entry.hpp>
#include <mcp/jsonrpc/error_factories.hpp>
#include <mcp/jsonrpc/response_factories.hpp>
#include <mcp/mrtr/codec.hpp>
#include <mcp/mrtr/input_fetcher.hpp>
#include <mcp/mrtr/round.hpp>
#include <mcp/mrtr/types.hpp>
#include <mcp/server/server.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestId;
using mcp::jsonrpc::Response;
using mcp::jsonrpc::SuccessResponse;
using mcp::mrtr::InputRequests;
using mcp::mrtr::InputResponses;
using mcp::mrtr::MrtrRoundTrip;

auto parse(std::string_view text) -> JsonValue
{
  return JsonValue::parse(std::string(text));
}

auto successResponse(std::int64_t id, JsonValue result) -> Response
{
  SuccessResponse response;
  response.id = RequestId {id};
  response.result = std::move(result);
  return Response(std::move(response));
}

auto intId(const RequestId &id) -> std::int64_t
{
  return std::get<std::int64_t>(id);
}

}  // namespace

TEST_CASE("mrtr classifyResultType", "[mrtr]")
{
  mcp::mrtr::ResultKind kind = mcp::mrtr::ResultKind::kComplete;
  std::string error;

  // Absent resultType is treated as complete (legacy peers).
  REQUIRE(mcp::mrtr::classifyResultType(parse(R"({"content":[]})"), &kind, &error));
  CHECK(kind == mcp::mrtr::ResultKind::kComplete);

  REQUIRE(mcp::mrtr::classifyResultType(parse(R"({"resultType":"complete"})"), &kind, &error));
  CHECK(kind == mcp::mrtr::ResultKind::kComplete);

  REQUIRE(mcp::mrtr::classifyResultType(parse(R"({"resultType":"input_required"})"), &kind, &error));
  CHECK(kind == mcp::mrtr::ResultKind::kInputRequired);

  // Extension result type (e.g. the tasks extension's "task").
  REQUIRE(mcp::mrtr::classifyResultType(parse(R"({"resultType":"task"})"), &kind, &error));
  CHECK(kind == mcp::mrtr::ResultKind::kOther);

  CHECK_FALSE(mcp::mrtr::classifyResultType(parse(R"({"resultType":42})"), &kind, &error));
  CHECK_FALSE(error.empty());

  CHECK_FALSE(mcp::mrtr::classifyResultType(parse(R"([1,2,3])"), &kind, &error));

  CHECK(mcp::mrtr::resultKindToString(mcp::mrtr::ResultKind::kComplete) == "complete");
  CHECK(mcp::mrtr::resultKindToString(mcp::mrtr::ResultKind::kInputRequired) == "input_required");
}

TEST_CASE("mrtr parseInputRequiredResult", "[mrtr]")
{
  mcp::mrtr::InputRequiredResult parsed;
  std::string error;

  const auto specExample = parse(R"({
    "resultType": "input_required",
    "inputRequests": {
      "github_login": {
        "method": "elicitation/create",
        "params": {
          "mode": "form",
          "message": "Please provide your GitHub username",
          "requestedSchema": { "type": "object", "properties": { "name": { "type": "string" } }, "required": ["name"] }
        }
      },
      "capital_of_france": {
        "method": "sampling/createMessage",
        "params": { "messages": [ { "role": "user", "content": { "type": "text", "text": "What is the capital of France?" } } ], "maxTokens": 100 }
      }
    },
    "requestState": "AEAD-protected blob"
  })");

  REQUIRE(mcp::mrtr::parseInputRequiredResult(specExample, parsed, &error));
  REQUIRE(parsed.inputRequests.has_value());
  REQUIRE(parsed.inputRequests->size() == 2);
  CHECK(parsed.inputRequests->count("github_login") == 1);
  CHECK(parsed.inputRequests->count("capital_of_france") == 1);
  REQUIRE(parsed.requestState.has_value());
  CHECK(*parsed.requestState == "AEAD-protected blob");

  // requestState only (load shedding) is valid.
  mcp::mrtr::InputRequiredResult stateOnly;
  REQUIRE(mcp::mrtr::parseInputRequiredResult(parse(R"({"resultType":"input_required","requestState":"s"})"), stateOnly, &error));
  CHECK_FALSE(stateOnly.inputRequests.has_value());
  REQUIRE(stateOnly.requestState.has_value());

  // Neither field is present: schema violation.
  mcp::mrtr::InputRequiredResult neither;
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parse(R"({"resultType":"input_required"})"), neither, &error));
  CHECK_FALSE(error.empty());

  // inputRequests with an unsupported method must be rejected.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parse(R"({"resultType":"input_required","inputRequests":{"x":{"method":"bogus/method","params":{}}}})"), parsed, &error));

  // Malformed value (non-object) must be rejected.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parse(R"({"resultType":"input_required","inputRequests":{"x":[1,2]}})"), parsed, &error));

  // requestState must be a string.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parse(R"({"resultType":"input_required","requestState":42})"), parsed, &error));
}

TEST_CASE("mrtr serializeInputRequiredResult", "[mrtr]")
{
  mcp::mrtr::InputRequiredResult inputRequired;
  JsonValue serialized;

  inputRequired.inputRequests = InputRequests {};
  (*inputRequired.inputRequests)["q"] = parse(R"({"method":"roots/list","params":{}})");
  inputRequired.requestState = "state-1";

  mcp::mrtr::serializeInputRequiredResult(inputRequired, serialized);
  CHECK(serialized.at("resultType").as<std::string>() == "input_required");
  CHECK(serialized.at("inputRequests").at("q").at("method").as<std::string>() == "roots/list");
  CHECK(serialized.at("requestState").as<std::string>() == "state-1");

  // Round trip.
  mcp::mrtr::InputRequiredResult reparsed;
  std::string error;
  REQUIRE(mcp::mrtr::parseInputRequiredResult(serialized, reparsed, &error));
  CHECK(reparsed.inputRequests->count("q") == 1);
  CHECK(*reparsed.requestState == "state-1");

  // Both fields absent is a schema violation.
  mcp::mrtr::InputRequiredResult empty;
  CHECK_THROWS_AS(mcp::mrtr::serializeInputRequiredResult(empty, serialized), std::invalid_argument);
}

TEST_CASE("mrtr retry params", "[mrtr]")
{
  std::string error;

  // addRetryInputs preserves original params and adds the modern fields.
  JsonValue params = parse(R"({"name":"tool","arguments":{"x":1}})");
  InputResponses responses;
  responses["q"] = parse(R"({"action":"accept","content":{"name":"octocat"}})");
  REQUIRE(mcp::mrtr::addRetryInputs(params, responses, std::string_view("state-1"), &error));
  CHECK(params.at("name").as<std::string>() == "tool");
  CHECK(params.at("inputResponses").at("q").at("action").as<std::string>() == "accept");
  CHECK(params.at("requestState").as<std::string>() == "state-1");

  // Empty responses and absent requestState must not emit fields.
  JsonValue minimal = parse(R"({"name":"tool"})");
  const InputResponses emptyResponses;
  REQUIRE(mcp::mrtr::addRetryInputs(minimal, emptyResponses, std::nullopt, &error));
  CHECK_FALSE(minimal.contains("inputResponses"));
  CHECK_FALSE(minimal.contains("requestState"));

  // Non-object params are rejected.
  JsonValue arrayParams = parse(R"([1,2])");
  CHECK_FALSE(mcp::mrtr::addRetryInputs(arrayParams, emptyResponses, std::nullopt, &error));

  // extractRetryInputs round trips a retry payload.
  InputResponses extracted;
  std::optional<mcp::mrtr::RequestState> state;
  REQUIRE(mcp::mrtr::extractRetryInputs(params, extracted, state, &error));
  CHECK(extracted.count("q") == 1);
  REQUIRE(state.has_value());
  CHECK(*state == "state-1");

  // Malformed response values are rejected.
  CHECK_FALSE(mcp::mrtr::extractRetryInputs(parse(R"({"inputResponses":{"q":42}})"), extracted, state, &error));
  CHECK_FALSE(mcp::mrtr::extractRetryInputs(parse(R"({"requestState":7})"), extracted, state, &error));

  // checkInputResponseKeys: exact match, missing, unknown.
  mcp::mrtr::InputRequests expected;
  expected["a"] = parse(R"({"method":"roots/list"})");
  expected["b"] = parse(R"({"method":"roots/list"})");
  InputResponses full;
  full["a"] = parse(R"({"roots":[]})");
  full["b"] = parse(R"({"roots":[]})");
  std::vector<std::string> missing;
  std::vector<std::string> unknown;
  REQUIRE(mcp::mrtr::checkInputResponseKeys(full, expected, missing, unknown, &error));
  CHECK(missing.empty());

  InputResponses partial;
  partial["a"] = parse(R"({"roots":[]})");
  // Unknown key delivers a hard error...
  InputResponses withUnknown = partial;
  withUnknown["stale_key"] = parse(R"({"roots":[]})");
  CHECK_FALSE(mcp::mrtr::checkInputResponseKeys(withUnknown, expected, missing, unknown, &error));
  CHECK(unknown.size() == 1);
  // ...and missing keys are reported for the caller to re-request.
  CHECK(mcp::mrtr::checkInputResponseKeys(partial, expected, missing, unknown, &error));
  CHECK(missing.size() == 1);
  CHECK(missing[0] == "b");
}

TEST_CASE("mrtr duplicate object keys", "[mrtr]")
{
  std::string duplicateKey;
  CHECK_FALSE(mcp::mrtr::hasDuplicateObjectKeys(R"({"a":1,"b":{"c":2}})", &duplicateKey));

  CHECK(mcp::mrtr::hasDuplicateObjectKeys(R"({"a":1,"a":2})", &duplicateKey));
  CHECK(duplicateKey == "a");

  // Duplicates nested inside objects are found too.
  CHECK(mcp::mrtr::hasDuplicateObjectKeys(R"({"a":{"x":1,"x":2}})", nullptr));
}

TEST_CASE("mrtr elicit request parsing", "[mrtr]")
{
  mcp::mrtr::ElicitRequest request;
  std::string error;

  // Form mode defaults without an explicit mode; no elicitationId required
  // in the 2026-07-28 revision.
  REQUIRE(mcp::mrtr::parseElicitRequest(
    parse(R"({"method":"elicitation/create","params":{"message":"Please provide your GitHub username","requestedSchema":{"type":"object","properties":{}}}})"), request, &error));
  CHECK(request.mode == mcp::mrtr::ElicitationMode::kForm);
  CHECK(request.message == "Please provide your GitHub username");
  CHECK_FALSE(request.elicitationId.has_value());

  // URL mode: url required, elicitationId optional.
  REQUIRE(mcp::mrtr::parseElicitRequest(
    parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"Provide your API key","url":"https://mcp.example.com/ui/set_api_key"}})"), request, &error));
  CHECK(request.mode == mcp::mrtr::ElicitationMode::kUrl);
  CHECK(*request.url == "https://mcp.example.com/ui/set_api_key");

  // Legacy shape with elicitationId still parses (kept for legacy peers).
  REQUIRE(mcp::mrtr::parseElicitRequest(
    parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"m","url":"https://example.com","elicitationId":"id-1"}})"), request, &error));
  CHECK(*request.elicitationId == "id-1");

  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parse(R"({"method":"elicitation/create","params":{"mode":"bogus"}})"), request, &error));
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"m"}})"), request, &error));
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parse(R"({"method":"other/create","params":{}})"), request, &error));

  // ElicitResult serialization.
  mcp::mrtr::ElicitResult result;
  result.action = mcp::mrtr::ElicitationAction::kAccept;
  result.content = parse(R"({"name":"octocat"})");
  JsonValue serialized;
  mcp::mrtr::serializeElicitResult(result, serialized);
  CHECK(serialized.at("action").as<std::string>() == "accept");
  CHECK(serialized.at("content").at("name").as<std::string>() == "octocat");

  result.action = mcp::mrtr::ElicitationAction::kDecline;
  result.content.reset();
  mcp::mrtr::serializeElicitResult(result, serialized);
  CHECK(serialized.at("action").as<std::string>() == "decline");
  CHECK_FALSE(serialized.contains("content"));
}

TEST_CASE("mrtr capability gating", "[mrtr]")
{
  mcp::mrtr::ClientCapabilityKinds kinds;

  // Empty elicitation capability declares form mode only.
  mcp::mrtr::parseClientCapabilityKinds(parse(R"({"elicitation":{}})"), kinds);
  CHECK(kinds.elicitationForm);
  CHECK_FALSE(kinds.elicitationUrl);
  CHECK_FALSE(kinds.sampling);

  mcp::mrtr::parseClientCapabilityKinds(parse(R"({"elicitation":{"form":{},"url":{}},"sampling":{},"roots":{}})"), kinds);
  CHECK(kinds.elicitationForm);
  CHECK(kinds.elicitationUrl);
  CHECK(kinds.sampling);
  CHECK(kinds.roots);

  CHECK(mcp::mrtr::supportsElicitationMode(mcp::mrtr::ElicitationMode::kUrl, kinds));
  CHECK(mcp::mrtr::supportsInputRequest(mcp::mrtr::InputRequestKind::kSampling, kinds));

  mcp::mrtr::parseClientCapabilityKinds(parse(R"({})"), kinds);
  CHECK_FALSE(kinds.elicitationForm);
  CHECK_FALSE(mcp::mrtr::supportsInputRequest(mcp::mrtr::InputRequestKind::kRoots, kinds));
}

TEST_CASE("mrtr round end to end with two input rounds", "[mrtr]")
{
  std::int64_t nextWireId = 100;
  std::vector<std::int64_t> issuedIds;
  MrtrRoundTrip::WireIdProvider provider = [&]
  {
    issuedIds.push_back(nextWireId);
    return RequestId {nextWireId++};
  };

  const JsonValue baseParams = parse(R"({"name":"deploy","arguments":{"env":"prod"}})");
  const std::string state1 = "AEAD-protected blob v1";
  std::optional<InputResponses> collected;
  MrtrRoundTrip::InputFetcher fetcher = [&](const mcp::mrtr::InputRequiredResult &inputRequired) -> std::optional<InputResponses>
  {
    CHECK(inputRequired.requestState.has_value());
    CHECK(*inputRequired.requestState == state1);
    collected = inputRequired.inputRequests;
    InputResponses responses;
    responses["github_login"] = parse(R"({"action":"accept","content":{"name":"octocat"}})");
    responses["project"] = parse(R"({"roots":[{"uri":"file:///repo"}]})");
    return responses;
  };

  MrtrRoundTrip round("tools/call", baseParams, RequestId {std::int64_t {1}}, RequestId {std::int64_t {1}}, fetcher, provider);

  CHECK(round.isAwaitingSend());
  CHECK(!round.isAwaitingResponse());

  const Request first = round.buildNextRequest();
  CHECK(intId(first.id) == 100);
  CHECK(round.attempts() == 1);
  CHECK(round.isAwaitingResponse());
  CHECK_FALSE(first.params->contains("inputResponses"));
  CHECK_FALSE(first.params->contains("requestState"));

  // Round 1: server asks for input (elicitation + roots) with requestState.
  std::string problem;
  const auto inputRequired1 = parse(R"({
    "resultType": "input_required",
    "inputRequests": {
      "github_login": {
        "method": "elicitation/create",
        "params": { "mode": "form", "message": "Please provide your GitHub username", "requestedSchema": { "type": "object", "properties": {} } }
      },
      "project": { "method": "roots/list", "params": {} }
    },
    "requestState": "AEAD-protected blob v1"
  })");

  const auto out1 = round.accept(successResponse(intId(first.id), inputRequired1), &problem);
  CHECK(out1 == MrtrRoundTrip::Outcome::kRetry);
  CHECK(problem.empty());
  CHECK(collected.has_value());

  // Retry 1: fresh wire id, exact requestState echo, responses attached,
  // original params preserved.
  const Request attempt2 = round.buildNextRequest();
  CHECK(intId(attempt2.id) == 101);
  CHECK(round.attempts() == 2);
  CHECK(round.logicalId() == RequestId {std::int64_t {1}});
  REQUIRE(attempt2.params.has_value());
  CHECK(attempt2.params->at("name").as<std::string>() == "deploy");
  CHECK(attempt2.params->at("inputResponses").at("github_login").at("action").as<std::string>() == "accept");
  CHECK(attempt2.params->at("inputResponses").at("project").at("roots").at(0).at("uri").as<std::string>() == "file:///repo");
  CHECK(attempt2.params->at("requestState").as<std::string>() == state1);

  // Round 2: input_required with requestState only (no inputRequests):
  // retry immediately, requestState refreshed, no inputResponses carried.
  const auto inputRequired2 = parse(R"({"resultType":"input_required","requestState":"AEAD-protected blob v2"})");
  const auto out2 = round.accept(successResponse(intId(attempt2.id), inputRequired2), &problem);
  CHECK(out2 == MrtrRoundTrip::Outcome::kRetry);

  const Request attempt3 = round.buildNextRequest();
  CHECK(intId(attempt3.id) == 102);
  CHECK_FALSE(attempt3.params->contains("inputResponses"));
  CHECK(attempt3.params->at("requestState").as<std::string>() == "AEAD-protected blob v2");

  // Round 3: complete terminates the round.
  const auto out3 = round.accept(successResponse(intId(attempt3.id), parse(R"({"resultType":"complete","content":[{"type":"text","text":"deployed"}]})")), &problem);
  CHECK(out3 == MrtrRoundTrip::Outcome::kComplete);
  CHECK(problem.empty());
  CHECK(round.isFinished());
  CHECK(round.attempts() == 3);

  // Every wire id was distinct (initial + two retries).
  REQUIRE(issuedIds.size() == 3);
  CHECK(issuedIds[0] == 100);
  CHECK(issuedIds[1] == 101);
  CHECK(issuedIds[2] == 102);
}

TEST_CASE("mrtr round legacy result without resultType completes", "[mrtr]")
{
  MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {7}});
  const Request attempt = round.buildNextRequest();
  std::string problem;
  const auto outcome = round.accept(successResponse(intId(attempt.id), parse(R"({"content":[{"type":"text","text":"ok"}]})")), &problem);
  CHECK(outcome == MrtrRoundTrip::Outcome::kComplete);
  CHECK(problem.empty());
}

TEST_CASE("mrtr round rejects protocol violations deterministically", "[mrtr]")
{
  std::string problem;

  SECTION("json rpc error response terminates the round")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    const Response errorResponse = mcp::jsonrpc::makeErrorResponse(mcp::jsonrpc::makeInvalidParamsError(std::nullopt, "bad params"), attempt.id);
    CHECK(round.accept(errorResponse, &problem) == MrtrRoundTrip::Outcome::kComplete);
    CHECK(round.isFinished());
  }

  SECTION("response id mismatch is rejected without poisoning later requests")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    CHECK(round.accept(successResponse(intId(attempt.id) + 1, parse(R"({"resultType":"complete"})")), &problem) == MrtrRoundTrip::Outcome::kRejected);
    CHECK_FALSE(problem.empty());
    CHECK(round.isFinished());
  }

  SECTION("duplicate accept of the same round is rejected")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    REQUIRE(round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"input_required","requestState":"s"})")), &problem) == MrtrRoundTrip::Outcome::kRetry);
    CHECK(round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"complete"})")), &problem) == MrtrRoundTrip::Outcome::kRejected);
    CHECK_FALSE(problem.empty());
  }

  SECTION("double build while in flight throws")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    round.buildNextRequest();
    CHECK_THROWS_AS(round.buildNextRequest(), std::logic_error);
  }

  SECTION("input_required with neither field is rejected")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    CHECK(round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"input_required"})")), &problem) == MrtrRoundTrip::Outcome::kRejected);
    CHECK_FALSE(problem.empty());
  }

  SECTION("malformed resultType is rejected")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    CHECK(round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":7})")), &problem) == MrtrRoundTrip::Outcome::kRejected);
  }

  SECTION("inputRequests without a fetcher are rejected")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    const auto outcome = round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"input_required","inputRequests":{"q":{"method":"roots/list"}}})")), &problem);
    CHECK(outcome == MrtrRoundTrip::Outcome::kRejected);
    CHECK(problem.find("no input fetcher") != std::string::npos);
  }

  SECTION("declined input collection is rejected")
  {
    MrtrRoundTrip round("tools/call",
                        JsonValue::object(),
                        RequestId {std::int64_t {1}},
                        std::nullopt,
                        [](const mcp::mrtr::InputRequiredResult &) -> std::optional<InputResponses> { return std::nullopt; });
    const Request attempt = round.buildNextRequest();
    CHECK(round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"input_required","inputRequests":{"q":{"method":"roots/list"}}})")), &problem)
          == MrtrRoundTrip::Outcome::kRejected);
    CHECK(problem.find("declined") != std::string::npos);
  }

  SECTION("response with unknown inputRequests key is rejected")
  {
    MrtrRoundTrip round("tools/call",
                        JsonValue::object(),
                        RequestId {std::int64_t {1}},
                        std::nullopt,
                        [](const mcp::mrtr::InputRequiredResult &) -> std::optional<InputResponses>
                        {
                          InputResponses responses;
                          responses["stale"] = JsonValue::object();
                          return responses;
                        });
    const Request attempt = round.buildNextRequest();
    const auto outcome = round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"input_required","inputRequests":{"q":{"method":"roots/list"}}})")), &problem);
    CHECK(outcome == MrtrRoundTrip::Outcome::kRejected);
    CHECK(problem.find("stale") != std::string::npos);
  }

  SECTION("response missing an inputRequests entry is rejected")
  {
    MrtrRoundTrip round("tools/call",
                        JsonValue::object(),
                        RequestId {std::int64_t {1}},
                        std::nullopt,
                        [](const mcp::mrtr::InputRequiredResult &) -> std::optional<InputResponses>
                        {
                          InputResponses responses;
                          responses["a"] = JsonValue::object();
                          return responses;
                        });
    const Request attempt = round.buildNextRequest();
    const auto outcome = round.accept(
      successResponse(intId(attempt.id), parse(R"({"resultType":"input_required","inputRequests":{"a":{"method":"roots/list"},"b":{"method":"roots/list"}}})")), &problem);
    CHECK(outcome == MrtrRoundTrip::Outcome::kRejected);
    CHECK(problem.find("'b'") != std::string::npos);
  }

  SECTION("cancel rejects further activity")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    round.cancel();
    CHECK(round.cancelled());
    CHECK(round.isFinished());
    CHECK_THROWS_AS(round.buildNextRequest(), std::logic_error);
    std::string cancelProblem;
    CHECK(round.accept(successResponse(1, parse(R"({"resultType":"complete"})")), &cancelProblem) == MrtrRoundTrip::Outcome::kRejected);
    CHECK(cancelProblem.find("cancelled") != std::string::npos);
  }

  SECTION("wire id reuse by the provider is rejected")
  {
    std::int64_t counter = 0;
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}}, std::nullopt, nullptr, [&] { return RequestId {counter}; });
    const Request attempt = round.buildNextRequest();
    CHECK(intId(attempt.id) == 0);
    REQUIRE(round.accept(successResponse(intId(attempt.id), parse(R"({"resultType":"input_required","requestState":"s"})")), &problem) == MrtrRoundTrip::Outcome::kRetry);
    // The provider returns the same id again: the round must refuse it.
    CHECK_THROWS_AS(round.buildNextRequest(), std::logic_error);
  }

  SECTION("retries after a rejected round are not possible")
  {
    MrtrRoundTrip round("tools/call", JsonValue::object(), RequestId {std::int64_t {1}});
    const Request attempt = round.buildNextRequest();
    CHECK(round.accept(successResponse(intId(attempt.id) + 5, parse(R"({"resultType":"complete"})")), &problem) == MrtrRoundTrip::Outcome::kRejected);
    CHECK_THROWS_AS(round.buildNextRequest(), std::logic_error);
  }
}

TEST_CASE("mrtr logicalId is preserved across retries", "[mrtr]")
{
  const RequestId logicalId {std::string("user-visible-request-7")};
  MrtrRoundTrip round("resources/read", JsonValue::object(), RequestId {std::int64_t {11}}, logicalId);
  const Request attempt1 = round.buildNextRequest();
  CHECK(round.logicalId() == logicalId);

  std::string problem;
  REQUIRE(round.accept(successResponse(intId(attempt1.id), parse(R"({"resultType":"input_required","requestState":"s"})")), &problem) == MrtrRoundTrip::Outcome::kRetry);
  const Request attempt2 = round.buildNextRequest();
  CHECK(round.logicalId() == logicalId);
  // Fallback ids stay distinct from the initial wire id.
  CHECK(intId(attempt2.id) == 12);
}

TEST_CASE("mrtr roots and sampling input requests", "[mrtr]")
{
  std::string error;

  mcp::mrtr::ListRootsRequest rootsRequest;
  REQUIRE(mcp::mrtr::parseListRootsRequest(parse(R"({"method":"roots/list","params":{}})"), rootsRequest, &error));
  REQUIRE(rootsRequest.meta.has_value());
  CHECK(rootsRequest.meta->is_object());

  mcp::mrtr::ListRootsRequest rootsWithoutParams;
  REQUIRE(mcp::mrtr::parseListRootsRequest(parse(R"({"method":"roots/list"})"), rootsWithoutParams, &error));
  CHECK_FALSE(rootsWithoutParams.meta.has_value());

  mcp::mrtr::CreateMessageRequest samplingRequest;
  REQUIRE(mcp::mrtr::parseCreateMessageRequest(
    parse(R"({"method":"sampling/createMessage","params":{"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"maxTokens":10}})"), samplingRequest, &error));
  CHECK(samplingRequest.params.at("maxTokens").as<int>() == 10);

  CHECK_FALSE(mcp::mrtr::parseListRootsRequest(parse(R"({"method":"roots/list","params":42})"), rootsRequest, &error));
  CHECK_FALSE(mcp::mrtr::parseCreateMessageRequest(parse(R"({"method":"sampling/createMessage"})"), samplingRequest, &error));
  CHECK_FALSE(mcp::mrtr::parseCreateMessageRequest(parse(R"({"method":"tools/call"})"), samplingRequest, &error));
}

TEST_CASE("mrtr server method gate and capability negatives", "[mrtr]")
{
  CHECK(mcp::mrtr::isInputRequiredSupportedMethod("tools/call"));
  CHECK(mcp::mrtr::isInputRequiredSupportedMethod("resources/read"));
  CHECK(mcp::mrtr::isInputRequiredSupportedMethod("prompts/get"));
  CHECK_FALSE(mcp::mrtr::isInputRequiredSupportedMethod("resources/list"));
  CHECK_FALSE(mcp::mrtr::isInputRequiredSupportedMethod("tasks/get"));

  mcp::mrtr::ClientCapabilityKinds kinds;
  mcp::mrtr::parseClientCapabilityKinds(parse(R"({"elicitation":{"url":{}}})"), kinds);
  CHECK_FALSE(kinds.elicitationForm);
  CHECK(kinds.elicitationUrl);
  CHECK_FALSE(mcp::mrtr::supportsElicitationMode(mcp::mrtr::ElicitationMode::kForm, kinds));
  CHECK(mcp::mrtr::supportsElicitationMode(mcp::mrtr::ElicitationMode::kUrl, kinds));

  // Malformed JSON text reports no duplicates (callers reject unparseable
  // payloads through the normal parse path).
  CHECK_FALSE(mcp::mrtr::hasDuplicateObjectKeys(R"({"a": )", nullptr));
}

TEST_CASE("mrtr makeInputFetcher translates inputRequests", "[mrtr]")
{
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &request)
  {
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"name":"octocat"})");
    return result;
  };
  handlers.roots = [](const mcp::client::RootsListContext &) -> std::vector<mcp::client::RootEntry>
  {
    mcp::client::RootEntry root;
    root.uri = "file:///repo";
    root.name = "repo";
    return {root};
  };

  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult required;
  required.inputRequests = mcp::mrtr::InputRequests {};
  (*required.inputRequests)["github_login"] =
    parse(R"({"method":"elicitation/create","params":{"message":"Please provide your GitHub username","requestedSchema":{"type":"object","properties":{}}}})");
  (*required.inputRequests)["project"] = parse(R"({"method":"roots/list","params":{}})");

  const auto responses = fetcher(required);
  REQUIRE(responses.has_value());
  CHECK(responses->at("github_login").at("action").as<std::string>() == "accept");
  CHECK(responses->at("github_login").at("content").at("name").as<std::string>() == "octocat");
  CHECK(responses->at("project").at("roots").at(0).at("uri").as<std::string>() == "file:///repo");

  // A request kind with no registered handler declines the whole round.
  mcp::mrtr::InputRequiredResult samplingOnly;
  samplingOnly.inputRequests = mcp::mrtr::InputRequests {};
  (*samplingOnly.inputRequests)["q"] = parse(R"({"method":"sampling/createMessage","params":{"maxTokens":1}})");
  CHECK_FALSE(fetcher(samplingOnly).has_value());

  // requestState-only rounds collect nothing (and are not a decline).
  mcp::mrtr::InputRequiredResult stateOnly;
  stateOnly.requestState = "s";
  const auto emptyResponses = fetcher(stateOnly);
  REQUIRE(emptyResponses.has_value());
  CHECK(emptyResponses->empty());

  // URL elicitation without elicitationId maps to the legacy handler with an
  // empty id (the modern revision removed the field).
  mcp::mrtr::InputHandlerSet urlHandlers;
  urlHandlers.urlElicitation = [](const mcp::client::ElicitationCreateContext &, const mcp::client::UrlElicitationRequest &request)
  {
    CHECK(request.elicitationId.empty());
    CHECK(request.url == "https://mcp.example.com/ui/set_api_key");
    mcp::client::UrlElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    return result;
  };
  const auto urlFetcher = mcp::mrtr::makeInputFetcher(std::move(urlHandlers), mcp::jsonrpc::RequestContext {});
  mcp::mrtr::InputRequiredResult urlRequired;
  urlRequired.inputRequests = mcp::mrtr::InputRequests {};
  (*urlRequired.inputRequests)["auth"] =
    parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"Provide your API key","url":"https://mcp.example.com/ui/set_api_key"}})");
  const auto urlResponses = urlFetcher(urlRequired);
  REQUIRE(urlResponses.has_value());
  CHECK(urlResponses->at("auth").at("action").as<std::string>() == "accept");
  CHECK_FALSE(urlResponses->at("auth").contains("content"));
}

TEST_CASE("mrtr server tools/call end-to-end two input rounds", "[mrtr][server]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  int handlerCalls = 0;
  std::optional<InputResponses> lastInputResponses;
  std::optional<mcp::mrtr::RequestState> lastRequestState;
  mcp::server::ToolDefinition definition;
  definition.name = "deploy";
  definition.description = "Deploy";
  definition.inputSchema = parse(R"({"type":"object"})");
  server->registerTool(definition,
                       [&](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         ++handlerCalls;
                         lastInputResponses = context.inputResponses;
                         lastRequestState = context.requestState;
                         mcp::server::CallToolResult result;
                         if (handlerCalls == 1)
                         {
                           mcp::mrtr::InputRequiredResult required;
                           required.inputRequests = InputRequests {};
                           (*required.inputRequests)["confirm"] =
                             parse(R"({"method":"elicitation/create","params":{"message":"confirm?","requestedSchema":{"type":"object","properties":{}}}})");
                           required.requestState = "state-1";
                           result.inputRequired = std::move(required);
                           return result;
                         }
                         if (handlerCalls == 2)
                         {
                           mcp::mrtr::InputRequiredResult required;
                           required.requestState = "state-2";
                           result.inputRequired = std::move(required);
                           return result;
                         }
                         return mcp::server::CallToolResult::text("deployed");
                       });

  const auto makeModernCall = [](std::int64_t id)
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "tools/call";
    request.params = JsonValue::object();
    (*request.params)["name"] = "deploy";
    (*request.params)["arguments"] = JsonValue::object();
    (*request.params)["_meta"] = JsonValue::object();
    (*request.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20260728);
    (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = JsonValue::object();
    (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["elicitation"] = JsonValue::object();
    (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["elicitation"]["form"] = JsonValue::object();
    return request;
  };

  // Round 1: initial request -> input_required with elicitation inputRequest
  // and requestState "state-1".
  mcp::jsonrpc::Request initial = makeModernCall(1);
  const mcp::jsonrpc::Response round1 = server->handleRequest(mcp::jsonrpc::RequestContext {}, initial).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(round1));
  const auto &result1 = std::get<mcp::jsonrpc::SuccessResponse>(round1).result;
  CHECK(result1.at("resultType").as<std::string>() == "input_required");
  CHECK(result1.at("inputRequests").at("confirm").at("method").as<std::string>() == "elicitation/create");
  CHECK(result1.at("requestState").as<std::string>() == "state-1");
  CHECK(handlerCalls == 1);

  // Retry 1: inputResponses + exact requestState echo -> input_required with
  // requestState "state-2" only (no inputRequests).
  mcp::jsonrpc::Request retry1 = makeModernCall(2);
  (*retry1.params)["inputResponses"] = JsonValue::object();
  (*retry1.params)["inputResponses"]["confirm"] = parse(R"({"action":"accept","content":{"name":"octocat"}})");
  (*retry1.params)["requestState"] = "state-1";
  const mcp::jsonrpc::Response round2 = server->handleRequest(mcp::jsonrpc::RequestContext {}, retry1).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(round2));
  const auto &result2 = std::get<mcp::jsonrpc::SuccessResponse>(round2).result;
  CHECK(result2.at("resultType").as<std::string>() == "input_required");
  CHECK_FALSE(result2.contains("inputRequests"));
  CHECK(result2.at("requestState").as<std::string>() == "state-2");
  CHECK(handlerCalls == 2);
  REQUIRE(lastInputResponses.has_value());
  CHECK(lastInputResponses->at("confirm").at("action").as<std::string>() == "accept");
  REQUIRE(lastRequestState.has_value());
  CHECK(*lastRequestState == "state-1");

  // Retry 2: requestState-only continuation -> complete.
  mcp::jsonrpc::Request retry2 = makeModernCall(3);
  (*retry2.params)["requestState"] = "state-2";
  const mcp::jsonrpc::Response round3 = server->handleRequest(mcp::jsonrpc::RequestContext {}, retry2).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(round3));
  const auto &result3 = std::get<mcp::jsonrpc::SuccessResponse>(round3).result;
  CHECK(result3.at("resultType").as<std::string>() == "complete");
  CHECK(result3.at("content").at(0).at("text").as<std::string>() == "deployed");
  CHECK(handlerCalls == 3);
  REQUIRE(lastRequestState.has_value());
  CHECK(*lastRequestState == "state-2");

  // Malformed retry inputs fail deterministically with -32602.
  mcp::jsonrpc::Request malformedRetry = makeModernCall(4);
  (*malformedRetry.params)["inputResponses"] = parse(R"({"q":42})");
  const mcp::jsonrpc::Response bad = server->handleRequest(mcp::jsonrpc::RequestContext {}, malformedRetry).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(bad));
  CHECK(std::get<mcp::jsonrpc::ErrorResponse>(bad).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams));

  // A retry is routed synchronously even when the tasks extension is
  // declared (MRTR takes priority over task handles).
  mcp::jsonrpc::Request taskRetry = makeModernCall(5);
  (*taskRetry.params)["requestState"] = "state-2";
  (*taskRetry.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = JsonValue::object();
  (*taskRetry.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = JsonValue::object();
  const mcp::jsonrpc::Response taskRetryResponse = server->handleRequest(mcp::jsonrpc::RequestContext {}, taskRetry).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(taskRetryResponse));
  CHECK(std::get<mcp::jsonrpc::SuccessResponse>(taskRetryResponse).result.at("resultType").as<std::string>() == "complete");
  CHECK(handlerCalls == 4);
}

TEST_CASE("mrtr server rejects undeclared input capabilities with -32021", "[mrtr][server]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));
  mcp::server::ToolDefinition definition;
  definition.name = "needs-elicitation";
  definition.inputSchema = parse(R"({"type":"object"})");
  server->registerTool(definition,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         mcp::mrtr::InputRequiredResult required;
                         required.inputRequests = InputRequests {};
                         (*required.inputRequests)["github_login"] =
                           parse(R"({"method":"elicitation/create","params":{"message":"username?","requestedSchema":{"type":"object","properties":{}}}})");
                         (*required.inputRequests)["repo"] = parse(R"({"method":"roots/list","params":{}})");
                         result.inputRequired = std::move(required);
                         return result;
                       });

  // The client declares NO input capabilities: the server MUST NOT send a
  // partial inputRequests; it fails all-or-nothing with -32021.
  mcp::jsonrpc::Request request;
  request.id = 1;
  request.method = "tools/call";
  request.params = JsonValue::object();
  (*request.params)["name"] = "needs-elicitation";
  (*request.params)["arguments"] = JsonValue::object();
  (*request.params)["_meta"] = JsonValue::object();
  (*request.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = JsonValue::object();

  const mcp::jsonrpc::Response response = server->handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(response).error;
  CHECK(error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
  REQUIRE(error.data.has_value());
  // requiredCapabilities is a ClientCapabilities object (2026-07-28).
  CHECK(error.data->at("requiredCapabilities").at("elicitation").contains("form"));
  CHECK(error.data->at("requiredCapabilities").at("roots").is_object());

  // Mixed: roots declared, elicitation not -> still all-or-nothing -32021.
  mcp::jsonrpc::Request mixedRequest;
  mixedRequest.id = 2;
  mixedRequest.method = "tools/call";
  mixedRequest.params = JsonValue::object();
  (*mixedRequest.params)["name"] = "needs-elicitation";
  (*mixedRequest.params)["arguments"] = JsonValue::object();
  (*mixedRequest.params)["_meta"] = JsonValue::object();
  (*mixedRequest.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*mixedRequest.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = JsonValue::object();
  (*mixedRequest.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["roots"] = JsonValue::object();
  const mcp::jsonrpc::Response mixedResponse = server->handleRequest(mcp::jsonrpc::RequestContext {}, mixedRequest).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(mixedResponse));
  CHECK(std::get<mcp::jsonrpc::ErrorResponse>(mixedResponse).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
}
TEST_CASE("TSK-12: makeInputFetcher rejects unsafe or malformed URL-mode elicitation URLs without invoking handler", "[mrtr][TSK-N-490]")
{
  int invokedCount = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.urlElicitation = [&invokedCount](const mcp::client::ElicitationCreateContext &, const mcp::client::UrlElicitationRequest &) -> mcp::client::UrlElicitationResult
  {
    ++invokedCount;
    mcp::client::UrlElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  const std::vector<std::string> rejectedUrls = {
    "javascript:alert(1)",
    "javascript://example.com/%0aalert(1)",
    "file:///etc/passwd",
    "file://localhost/etc/passwd",
    "data:text/html,<script>alert(1)</script>",
    "ftp://example.com/auth",
    "/relative/path",
    "https://user:pass@example.com/auth",
    "https://example.com:70000/auth",
    "https://example .com/auth",
    "https://example.com/auth\nnext",
    "https://",
  };

  for (const std::string &badUrl : rejectedUrls)
  {
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    JsonValue request = JsonValue::object();
    request["method"] = "elicitation/create";
    request["params"] = JsonValue::object();
    request["params"]["mode"] = "url";
    request["params"]["message"] = "Sign in";
    request["params"]["url"] = badUrl;
    (*required.inputRequests)["auth"] = std::move(request);

    const auto responses = fetcher(required);
    CHECK_FALSE(responses.has_value());
  }
  REQUIRE(invokedCount == 0);
}

TEST_CASE("TSK-12: makeInputFetcher rejects non-primitive or malformed form requestedSchema without invoking handler", "[mrtr][TSK-N-491]")
{
  int invokedCount = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&invokedCount](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
  {
    ++invokedCount;
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"name":"octocat"})");
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  const std::vector<std::string_view> badSchemas = {
    R"({"type":"object","properties":{"profile":{"type":"object"}}})",
    R"({"type":"object","properties":{"tags":{"type":"array"}}})",
    R"({"type":"object","properties":{"nested":{"type":"string","properties":{}}}})",
    R"({"type":"object","properties":{"extra":{"type":"string","additionalProperties":false}}})",
    R"({"type":"array","properties":{"name":{"type":"string"}}})",
    R"({"type":"object"})",
    R"({"type":"object","properties":{"name":{"type":"string"}},"required":"name"})",
    R"({"type":"object","properties":{"name":{"type":"string"}},"required":[42]})",
  };

  for (const std::string_view schemaJson : badSchemas)
  {
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    JsonValue request = JsonValue::object();
    request["method"] = "elicitation/create";
    request["params"] = JsonValue::object();
    request["params"]["mode"] = "form";
    request["params"]["message"] = "Provide details";
    request["params"]["requestedSchema"] = parse(schemaJson);
    (*required.inputRequests)["details"] = std::move(request);

    const auto responses = fetcher(required);
    CHECK_FALSE(responses.has_value());
  }
  REQUIRE(invokedCount == 0);
}

TEST_CASE("TSK-12: makeInputFetcher rejects form elicitation content violating flat primitive or requestedSchema rules", "[mrtr][TSK-N-492]")
{
  const JsonValue formRequest = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Provide profile",
      "requestedSchema": {
        "type": "object",
        "properties": {
          "name": { "type": "string" },
          "age": { "type": "integer", "minimum": 18 }
        },
        "required": ["name"]
      }
    }
  })");

  auto runCase = [&](const mcp::client::FormElicitationResult &handlerResult) -> std::optional<InputResponses>
  {
    mcp::mrtr::InputHandlerSet handlers;
    handlers.formElicitation = [handlerResult](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
    { return handlerResult; };
    const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    (*required.inputRequests)["profile"] = formRequest;
    return fetcher(required);
  };

  {
    mcp::client::FormElicitationResult missingContent;
    missingContent.action = mcp::client::ElicitationAction::kAccept;
    CHECK_FALSE(runCase(missingContent).has_value());
  }
  {
    mcp::client::FormElicitationResult nestedContent;
    nestedContent.action = mcp::client::ElicitationAction::kAccept;
    nestedContent.content = parse(R"({"name":{"first":"octocat"}})");
    CHECK_FALSE(runCase(nestedContent).has_value());
  }
  {
    mcp::client::FormElicitationResult missingRequired;
    missingRequired.action = mcp::client::ElicitationAction::kAccept;
    missingRequired.content = parse(R"({"age":21})");
    CHECK_FALSE(runCase(missingRequired).has_value());
  }
  {
    mcp::client::FormElicitationResult wrongType;
    wrongType.action = mcp::client::ElicitationAction::kAccept;
    wrongType.content = parse(R"({"name":123})");
    CHECK_FALSE(runCase(wrongType).has_value());
  }
  {
    mcp::client::FormElicitationResult belowMinimum;
    belowMinimum.action = mcp::client::ElicitationAction::kAccept;
    belowMinimum.content = parse(R"({"name":"octocat","age":10})");
    CHECK_FALSE(runCase(belowMinimum).has_value());
  }
  {
    mcp::client::FormElicitationResult nullField;
    nullField.action = mcp::client::ElicitationAction::kAccept;
    nullField.content = parse(R"({"name":"octocat","extra":null})");
    CHECK_FALSE(runCase(nullField).has_value());
  }
  {
    mcp::client::FormElicitationResult declineWithContent;
    declineWithContent.action = mcp::client::ElicitationAction::kDecline;
    declineWithContent.content = parse(R"({"name":"octocat"})");
    CHECK_FALSE(runCase(declineWithContent).has_value());
  }
  {
    mcp::client::FormElicitationResult cancelWithContent;
    cancelWithContent.action = mcp::client::ElicitationAction::kCancel;
    cancelWithContent.content = parse(R"({"name":"octocat"})");
    CHECK_FALSE(runCase(cancelWithContent).has_value());
  }
}

TEST_CASE("TSK-12: makeInputFetcher rejects invalid sampling request semantics without invoking handler", "[mrtr][TSK-N-493]")
{
  int invokedCount = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.sampling = [&invokedCount](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
  {
    ++invokedCount;
    return parse(R"({"role":"assistant","model":"test-model","content":{"type":"text","text":"ok"}})");
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  const std::vector<std::string_view> badSamplingParams = {
    R"({"maxTokens":16})",
    R"({"maxTokens":16,"messages":"not-an-array"})",
    R"({"maxTokens":16,"messages":[{"role":"system","content":{"type":"text","text":"hi"}}]})",
    R"({"maxTokens":16,"messages":[{"role":"user","content":[{"type":"text","text":"hi"},{"type":"tool_result","toolUseId":"t1","content":"done"}]}]})",
    R"({"maxTokens":16,"messages":[
      {"role":"user","content":[{"type":"text","text":"go"}]},
      {"role":"assistant","content":[{"type":"tool_use","id":"tu-1","name":"f","input":{}}]},
      {"role":"user","content":[{"type":"tool_result","toolUseId":"tu-2","content":"done"}]}
    ]})",
    R"({"maxTokens":16,"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"tools":[{"name":"t","inputSchema":{"type":"object"}}]})",
    R"({"maxTokens":16,"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"toolChoice":{"mode":"auto"}})",
    // Shape errors that the CreateMessageRequest schema catches.
    R"({"messages":[{"role":"user","content":{"type":"text","text":"hi"}}]})",
    R"({"maxTokens":"many","messages":[{"role":"user","content":{"type":"text","text":"hi"}}]})",
    R"({"maxTokens":16,"messages":[{"role":"user","content":{"type":"text"}}]})",
  };

  for (const std::string_view paramsJson : badSamplingParams)
  {
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    JsonValue request = JsonValue::object();
    request["method"] = "sampling/createMessage";
    request["params"] = parse(paramsJson);
    (*required.inputRequests)["sample"] = std::move(request);

    const auto responses = fetcher(required);
    CHECK_FALSE(responses.has_value());
  }
  REQUIRE(invokedCount == 0);
}

TEST_CASE("TSK-12: makeInputFetcher rejects malformed sampling CreateMessageResult payloads", "[mrtr][TSK-N-494]")
{
  const JsonValue validSampling = parse(R"({
    "method": "sampling/createMessage",
    "params": {
      "maxTokens": 32,
      "messages": [
        { "role": "user", "content": { "type": "text", "text": "hello" } }
      ]
    }
  })");

  const std::vector<std::string_view> badResults = {
    R"({"role":"assistant","content":{"type":"text","text":"ok"}})",
    R"({"role":"assistant","model":"test-model"})",
    R"({"role":"system","model":"test-model","content":{"type":"text","text":"ok"}})",
    R"({"role":"assistant","model":"test-model","content":{"type":"text"}})",
    R"("plain-string")",
  };

  for (const std::string_view resultJson : badResults)
  {
    mcp::mrtr::InputHandlerSet handlers;
    handlers.sampling = [resultJson](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue> { return parse(resultJson); };
    const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    (*required.inputRequests)["sample"] = validSampling;

    const auto responses = fetcher(required);
    CHECK_FALSE(responses.has_value());
  }
}

TEST_CASE("TSK-14: makeInputFetcher rejects a mixed inputRequests batch before invoking any handler", "[mrtr][TSK-N-495]")
{
  int formInvoked = 0;
  int urlInvoked = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&formInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
  {
    ++formInvoked;
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"name":"octocat"})");
    return result;
  };
  handlers.urlElicitation = [&urlInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::UrlElicitationRequest &) -> mcp::client::UrlElicitationResult
  {
    ++urlInvoked;
    mcp::client::UrlElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult mixedBadUrl;
  mixedBadUrl.inputRequests = InputRequests {};
  (*mixedBadUrl.inputRequests)["a_valid_form"] = parse(
    R"({"method":"elicitation/create","params":{"mode":"form","message":"Name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}})");
  (*mixedBadUrl.inputRequests)["z_bad_url"] = parse(R"json({"method":"elicitation/create","params":{"mode":"url","message":"Click","url":"javascript:alert(1)"}})json");
  CHECK_FALSE(fetcher(mixedBadUrl).has_value());
  CHECK(formInvoked == 0);
  CHECK(urlInvoked == 0);

  mcp::mrtr::InputRequiredResult mixedMissingHandler;
  mixedMissingHandler.inputRequests = InputRequests {};
  (*mixedMissingHandler.inputRequests)["a_valid_form"] = parse(
    R"({"method":"elicitation/create","params":{"mode":"form","message":"Name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}})");
  (*mixedMissingHandler.inputRequests)["z_sampling"] =
    parse(R"({"method":"sampling/createMessage","params":{"maxTokens":16,"messages":[{"role":"user","content":{"type":"text","text":"hi"}}]}})");
  CHECK_FALSE(fetcher(mixedMissingHandler).has_value());
  CHECK(formInvoked == 0);
}

TEST_CASE("TSK-12: makeInputFetcher accepts valid form, URL, sampling, and roots inputRequests and returns validated answers", "[mrtr][TSK-P-496]")
{
  int formInvoked = 0;
  int urlInvoked = 0;
  int samplingInvoked = 0;
  int rootsInvoked = 0;

  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&formInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &request) -> mcp::client::FormElicitationResult
  {
    ++formInvoked;
    mcp::client::FormElicitationResult result;
    if (request.message == "Decline me")
    {
      result.action = mcp::client::ElicitationAction::kDecline;
      return result;
    }
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"name":"octocat","age":30})");
    return result;
  };
  handlers.urlElicitation = [&urlInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::UrlElicitationRequest &) -> mcp::client::UrlElicitationResult
  {
    ++urlInvoked;
    mcp::client::UrlElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    return result;
  };
  handlers.sampling = [&samplingInvoked](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
  {
    ++samplingInvoked;
    return parse(R"({"role":"assistant","model":"test-model","stopReason":"endTurn","content":{"type":"text","text":"Paris"}})");
  };
  handlers.roots = [&rootsInvoked](const mcp::client::RootsListContext &) -> std::vector<mcp::client::RootEntry>
  {
    ++rootsInvoked;
    mcp::client::RootEntry root;
    root.uri = "file:///workspace";
    root.name = "workspace";
    return {root};
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult required;
  required.inputRequests = InputRequests {};
  (*required.inputRequests)["form_ok"] = parse(
    R"({"method":"elicitation/create","params":{"mode":"form","message":"Profile","requestedSchema":{"type":"object","properties":{"name":{"type":"string"},"age":{"type":"integer","minimum":18}},"required":["name"]}}})");
  (*required.inputRequests)["form_decline"] =
    parse(R"({"method":"elicitation/create","params":{"mode":"form","message":"Decline me","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}}}}})");
  (*required.inputRequests)["url_https"] = parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"Sign in","url":"https://mcp.example.com/auth"}})");
  (*required.inputRequests)["url_http_dev"] = parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"Local login","url":"http://127.0.0.1:8080/auth"}})");
  (*required.inputRequests)["sample_ok"] =
    parse(R"({"method":"sampling/createMessage","params":{"maxTokens":32,"messages":[{"role":"user","content":{"type":"text","text":"Capital of France?"}}]}})");
  (*required.inputRequests)["roots_ok"] = parse(R"({"method":"roots/list","params":{}})");

  const auto responses = fetcher(required);
  REQUIRE(responses.has_value());
  CHECK(formInvoked == 2);
  CHECK(urlInvoked == 2);
  CHECK(samplingInvoked == 1);
  CHECK(rootsInvoked == 1);
  CHECK(responses->at("form_ok").at("action").as<std::string>() == "accept");
  CHECK(responses->at("form_ok").at("content").at("name").as<std::string>() == "octocat");
  CHECK(responses->at("form_ok").at("content").at("age").as<int>() == 30);
  CHECK(responses->at("form_decline").at("action").as<std::string>() == "decline");
  CHECK_FALSE(responses->at("form_decline").contains("content"));
  CHECK(responses->at("url_https").at("action").as<std::string>() == "accept");
  CHECK(responses->at("url_http_dev").at("action").as<std::string>() == "accept");
  CHECK(responses->at("sample_ok").at("model").as<std::string>() == "test-model");
  CHECK(responses->at("sample_ok").at("content").at("text").as<std::string>() == "Paris");
  CHECK(responses->at("roots_ok").at("roots").at(0).at("uri").as<std::string>() == "file:///workspace");
}

TEST_CASE("TSK-14: makeInputFetcher refuses inputRequests for undeclared client capabilities even when handlers exist", "[mrtr][TSK-N-497]")
{
  int formInvoked = 0;
  int urlInvoked = 0;
  int samplingInvoked = 0;
  int rootsInvoked = 0;

  auto makeAllHandlers = [&]() -> mcp::mrtr::InputHandlerSet
  {
    mcp::mrtr::InputHandlerSet handlers;
    handlers.formElicitation = [&formInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
    {
      ++formInvoked;
      mcp::client::FormElicitationResult result;
      result.action = mcp::client::ElicitationAction::kAccept;
      result.content = parse(R"({"name":"octocat"})");
      return result;
    };
    handlers.urlElicitation = [&urlInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::UrlElicitationRequest &) -> mcp::client::UrlElicitationResult
    {
      ++urlInvoked;
      mcp::client::UrlElicitationResult result;
      result.action = mcp::client::ElicitationAction::kAccept;
      return result;
    };
    handlers.sampling = [&samplingInvoked](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
    {
      ++samplingInvoked;
      return parse(R"({"role":"assistant","model":"test-model","content":{"type":"text","text":"ok"}})");
    };
    handlers.roots = [&rootsInvoked](const mcp::client::RootsListContext &) -> std::vector<mcp::client::RootEntry>
    {
      ++rootsInvoked;
      mcp::client::RootEntry root;
      root.uri = "file:///workspace";
      return {root};
    };
    return handlers;
  };

  // Empty capabilities: every kind is refused even with all handlers registered.
  {
    const mcp::mrtr::ClientCapabilityKinds none;
    const auto fetcher = mcp::mrtr::makeInputFetcher(makeAllHandlers(), none, mcp::jsonrpc::RequestContext {});

    mcp::mrtr::InputRequiredResult formReq;
    formReq.inputRequests = InputRequests {};
    (*formReq.inputRequests)["form"] =
      parse(R"({"method":"elicitation/create","params":{"mode":"form","message":"Name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}}}}})");
    CHECK_FALSE(fetcher(formReq).has_value());

    mcp::mrtr::InputRequiredResult urlReq;
    urlReq.inputRequests = InputRequests {};
    (*urlReq.inputRequests)["url"] = parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"Sign in","url":"https://mcp.example.com/auth"}})");
    CHECK_FALSE(fetcher(urlReq).has_value());

    mcp::mrtr::InputRequiredResult samplingReq;
    samplingReq.inputRequests = InputRequests {};
    (*samplingReq.inputRequests)["sample"] =
      parse(R"({"method":"sampling/createMessage","params":{"maxTokens":16,"messages":[{"role":"user","content":{"type":"text","text":"hi"}}]}})");
    CHECK_FALSE(fetcher(samplingReq).has_value());

    mcp::mrtr::InputRequiredResult rootsReq;
    rootsReq.inputRequests = InputRequests {};
    (*rootsReq.inputRequests)["roots"] = parse(R"({"method":"roots/list","params":{}})");
    CHECK_FALSE(fetcher(rootsReq).has_value());
  }

  // Form-only elicitation refuses URL mode; URL-only refuses form mode.
  {
    mcp::mrtr::ClientCapabilityKinds formOnly;
    formOnly.elicitationForm = true;
    const auto fetcher = mcp::mrtr::makeInputFetcher(makeAllHandlers(), formOnly, mcp::jsonrpc::RequestContext {});
    mcp::mrtr::InputRequiredResult urlReq;
    urlReq.inputRequests = InputRequests {};
    (*urlReq.inputRequests)["url"] = parse(R"({"method":"elicitation/create","params":{"mode":"url","message":"Sign in","url":"https://mcp.example.com/auth"}})");
    CHECK_FALSE(fetcher(urlReq).has_value());
  }
  {
    mcp::mrtr::ClientCapabilityKinds urlOnly;
    urlOnly.elicitationUrl = true;
    const auto fetcher = mcp::mrtr::makeInputFetcher(makeAllHandlers(), urlOnly, mcp::jsonrpc::RequestContext {});
    mcp::mrtr::InputRequiredResult formReq;
    formReq.inputRequests = InputRequests {};
    (*formReq.inputRequests)["form"] =
      parse(R"({"method":"elicitation/create","params":{"mode":"form","message":"Name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}}}}})");
    CHECK_FALSE(fetcher(formReq).has_value());
  }

  // Sampling without sampling.tools refuses tools/toolChoice.
  {
    mcp::mrtr::ClientCapabilityKinds samplingNoTools;
    mcp::mrtr::parseClientCapabilityKinds(parse(R"({"sampling":{}})"), samplingNoTools);
    REQUIRE(samplingNoTools.sampling);
    REQUIRE_FALSE(samplingNoTools.samplingTools);
    const auto fetcher = mcp::mrtr::makeInputFetcher(makeAllHandlers(), samplingNoTools, mcp::jsonrpc::RequestContext {});
    mcp::mrtr::InputRequiredResult withTools;
    withTools.inputRequests = InputRequests {};
    (*withTools.inputRequests)["sample"] = parse(
      R"({"method":"sampling/createMessage","params":{"maxTokens":16,"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"tools":[{"name":"t","inputSchema":{"type":"object"}}]}})");
    CHECK_FALSE(fetcher(withTools).has_value());
  }

  CHECK(formInvoked == 0);
  CHECK(urlInvoked == 0);
  CHECK(samplingInvoked == 0);
  CHECK(rootsInvoked == 0);
}

TEST_CASE("TSK-14: makeInputFetcher accepts sampling tools requests when sampling.tools capability is declared", "[mrtr][TSK-P-498]")
{
  mcp::mrtr::ClientCapabilityKinds kinds;
  mcp::mrtr::parseClientCapabilityKinds(parse(R"({"sampling":{"tools":{}}})"), kinds);
  REQUIRE(kinds.sampling);
  REQUIRE(kinds.samplingTools);

  int samplingInvoked = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.sampling = [&samplingInvoked](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
  {
    ++samplingInvoked;
    return parse(R"({"role":"assistant","model":"test-model","stopReason":"endTurn","content":{"type":"text","text":"sunny"}})");
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), kinds, mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult required;
  required.inputRequests = InputRequests {};
  (*required.inputRequests)["sample"] = parse(R"({
    "method": "sampling/createMessage",
    "params": {
      "maxTokens": 32,
      "messages": [
        {"role": "user", "content": [{"type": "text", "text": "weather?"}]},
        {"role": "assistant", "content": [{"type": "tool_use", "id": "tu-1", "name": "weather", "input": {}}]},
        {"role": "user", "content": [{"type": "tool_result", "toolUseId": "tu-1", "content": [{"type": "text", "text": "sunny"}]}]}
      ],
      "tools": [{"name": "weather", "inputSchema": {"type": "object"}}],
      "toolChoice": {"mode": "auto"}
    }
  })");

  const auto responses = fetcher(required);
  REQUIRE(responses.has_value());
  CHECK(samplingInvoked == 1);
  CHECK(responses->at("sample").at("content").at("text").as<std::string>() == "sunny");
}

TEST_CASE("TSK-12: makeInputFetcher accepts multi-select and single-select enum schemas and string-array answers", "[mrtr][TSK-P-840]")
{
  int formInvoked = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&formInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &request) -> mcp::client::FormElicitationResult
  {
    ++formInvoked;
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    if (request.message == "Empty optional multi-select")
    {
      result.content = parse(R"({"tags":[]})");
      return result;
    }
    result.content = parse(R"({
      "colors": ["Red", "Blue"],
      "hexColors": ["#FF0000", "#0000FF"],
      "primary": "Green",
      "accent": "#00FF00",
      "legacy": "high"
    })");
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult required;
  required.inputRequests = InputRequests {};
  (*required.inputRequests)["enums"] = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Select options",
      "requestedSchema": {
        "type": "object",
        "properties": {
          "colors": {
            "type": "array",
            "title": "Colors",
            "description": "Pick 1-2 colors",
            "minItems": 1,
            "maxItems": 2,
            "items": { "type": "string", "enum": ["Red", "Green", "Blue"] },
            "default": ["Red"]
          },
          "hexColors": {
            "type": "array",
            "title": "Hex Colors",
            "minItems": 1,
            "maxItems": 2,
            "items": {
              "anyOf": [
                { "const": "#FF0000", "title": "Red" },
                { "const": "#00FF00", "title": "Green" },
                { "const": "#0000FF", "title": "Blue" }
              ]
            },
            "default": ["#FF0000"]
          },
          "primary": {
            "type": "string",
            "enum": ["Red", "Green", "Blue"],
            "default": "Red"
          },
          "accent": {
            "type": "string",
            "oneOf": [
              { "const": "#FF0000", "title": "Red" },
              { "const": "#00FF00", "title": "Green" }
            ],
            "default": "#FF0000"
          },
          "legacy": {
            "type": "string",
            "enum": ["low", "high"],
            "enumNames": ["Low", "High"],
            "default": "low"
          }
        },
        "required": ["colors", "hexColors", "primary", "accent", "legacy"]
      }
    }
  })");
  (*required.inputRequests)["optional_empty"] = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Empty optional multi-select",
      "requestedSchema": {
        "type": "object",
        "properties": {
          "tags": {
            "type": "array",
            "minItems": 0,
            "items": { "type": "string", "enum": ["alpha", "beta"] }
          }
        }
      }
    }
  })");

  const auto responses = fetcher(required);
  REQUIRE(responses.has_value());
  CHECK(formInvoked == 2);
  REQUIRE(responses->at("enums").at("action").as<std::string>() == "accept");
  const auto &colors = responses->at("enums").at("content").at("colors");
  REQUIRE(colors.is_array());
  REQUIRE(colors.size() == 2U);
  CHECK(colors[0].as<std::string>() == "Red");
  CHECK(colors[1].as<std::string>() == "Blue");
  const auto &hexColors = responses->at("enums").at("content").at("hexColors");
  REQUIRE(hexColors.is_array());
  REQUIRE(hexColors.size() == 2U);
  CHECK(hexColors[0].as<std::string>() == "#FF0000");
  CHECK(hexColors[1].as<std::string>() == "#0000FF");
  CHECK(responses->at("optional_empty").at("content").at("tags").is_array());
  CHECK(responses->at("optional_empty").at("content").at("tags").empty());
}

TEST_CASE("TSK-12: makeInputFetcher rejects malformed multi-select enum schemas and invalid array answers", "[mrtr][TSK-N-841]")
{
  int invokedCount = 0;
  mcp::mrtr::InputHandlerSet badSchemaHandlers;
  badSchemaHandlers.formElicitation = [&invokedCount](const mcp::client::ElicitationCreateContext &,
                                                      const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
  {
    ++invokedCount;
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"tags":["Red"]})");
    return result;
  };
  const auto badSchemaFetcher = mcp::mrtr::makeInputFetcher(std::move(badSchemaHandlers), mcp::jsonrpc::RequestContext {});

  const std::vector<std::string_view> badArraySchemas = {
    R"({"type":"object","properties":{"tags":{"type":"array"}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"type":"string"}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"type":"integer","enum":[1,2]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"type":"object","properties":{"x":{"type":"string"}}}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"type":"string","enum":[]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"type":"string","enum":["Red",42]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"anyOf":[]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"anyOf":[{"const":"#FF0000"}]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"anyOf":[{"const":1,"title":"One"}]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","items":{"$ref":"#/$defs/Color"}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","minItems":-1,"items":{"type":"string","enum":["Red"]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","maxItems":"two","items":{"type":"string","enum":["Red"]}}}})",
    R"({"type":"object","properties":{"tags":{"type":"array","default":["Red",1],"items":{"type":"string","enum":["Red"]}}}})",
  };

  for (const std::string_view schemaJson : badArraySchemas)
  {
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    JsonValue request = JsonValue::object();
    request["method"] = "elicitation/create";
    request["params"] = JsonValue::object();
    request["params"]["mode"] = "form";
    request["params"]["message"] = "Pick";
    request["params"]["requestedSchema"] = parse(schemaJson);
    (*required.inputRequests)["pick"] = std::move(request);

    CHECK_FALSE(badSchemaFetcher(required).has_value());
  }
  REQUIRE(invokedCount == 0);

  const JsonValue validMultiSelect = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Pick 1-2 colors",
      "requestedSchema": {
        "type": "object",
        "properties": {
          "colors": {
            "type": "array",
            "minItems": 1,
            "maxItems": 2,
            "items": { "type": "string", "enum": ["Red", "Green", "Blue"] }
          }
        },
        "required": ["colors"]
      }
    }
  })");

  const std::vector<std::string_view> badAnswers = {
    R"({"colors":["Yellow"]})",
    R"({"colors":[]})",
    R"({"colors":["Red","Green","Blue"]})",
    R"({"colors":[1,2]})",
    R"({"colors":["Red",42]})",
    R"({"colors":[["Red"]]})",
  };

  for (const std::string_view answerJson : badAnswers)
  {
    mcp::mrtr::InputHandlerSet handlers;
    handlers.formElicitation = [answerJson](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
    {
      mcp::client::FormElicitationResult result;
      result.action = mcp::client::ElicitationAction::kAccept;
      result.content = parse(answerJson);
      return result;
    };
    const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    (*required.inputRequests)["pick"] = validMultiSelect;
    CHECK_FALSE(fetcher(required).has_value());
  }
}

TEST_CASE("TSK-12: makeInputFetcher accepts fractional number values in form elicitation results", "[mrtr][TSK-P-844]")
{
  int formInvoked = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&formInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
  {
    ++formInvoked;
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"rating":4.5,"offset":-0.25,"whole":3})");
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult required;
  required.inputRequests = InputRequests {};
  (*required.inputRequests)["score"] = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Rate experience",
      "requestedSchema": {
        "type": "object",
        "properties": {
          "rating": { "type": "number", "minimum": 0.5, "maximum": 5.0, "default": 3.5 },
          "offset": { "type": "number", "minimum": -1.5, "maximum": 1.5 },
          "whole": { "type": "integer", "minimum": 1, "maximum": 10 }
        },
        "required": ["rating", "offset", "whole"]
      }
    }
  })");

  const auto responses = fetcher(required);
  REQUIRE(responses.has_value());
  CHECK(formInvoked == 1);
  REQUIRE(responses->at("score").at("action").as<std::string>() == "accept");
  CHECK(responses->at("score").at("content").at("rating").as<double>() == 4.5);
  CHECK(responses->at("score").at("content").at("offset").as<double>() == -0.25);
  CHECK(responses->at("score").at("content").at("whole").as<std::int64_t>() == 3);
}

TEST_CASE("TSK-12: makeInputFetcher rejects fractional values for integer fields, out-of-range numbers, and non-finite doubles", "[mrtr][TSK-N-845]")
{
  const JsonValue numberForm = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Provide numbers",
      "requestedSchema": {
        "type": "object",
        "properties": {
          "rating": { "type": "number", "minimum": 0.5, "maximum": 5.0 },
          "count": { "type": "integer", "minimum": 1, "maximum": 10 }
        },
        "required": ["rating", "count"]
      }
    }
  })");

  auto runContent = [&](JsonValue content) -> std::optional<InputResponses>
  {
    mcp::mrtr::InputHandlerSet handlers;
    handlers.formElicitation = [content = std::move(content)](const mcp::client::ElicitationCreateContext &,
                                                              const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
    {
      mcp::client::FormElicitationResult result;
      result.action = mcp::client::ElicitationAction::kAccept;
      result.content = content;
      return result;
    };
    const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    (*required.inputRequests)["nums"] = numberForm;
    return fetcher(required);
  };

  CHECK_FALSE(runContent(parse(R"({"rating":4.5,"count":2.5})")).has_value());
  CHECK_FALSE(runContent(parse(R"({"rating":5.25,"count":2})")).has_value());
  CHECK_FALSE(runContent(parse(R"({"rating":0.25,"count":2})")).has_value());
  CHECK_FALSE(runContent(parse(R"({"rating":"4.5","count":2})")).has_value());

  JsonValue nanContent = JsonValue::object();
  nanContent["rating"] = std::numeric_limits<double>::quiet_NaN();
  nanContent["count"] = 2;
  CHECK_FALSE(runContent(std::move(nanContent)).has_value());

  JsonValue infContent = JsonValue::object();
  infContent["rating"] = std::numeric_limits<double>::infinity();
  infContent["count"] = 2;
  CHECK_FALSE(runContent(std::move(infContent)).has_value());
}

TEST_CASE("TSK-12: makeInputFetcher accepts valid compilable form requestedSchema with supported dialect and constraints", "[mrtr][TSK-P-848]")
{
  int formInvoked = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&formInvoked](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
  {
    ++formInvoked;
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kAccept;
    result.content = parse(R"({"handle":"octocat","email":"octocat@example.com","active":true})");
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  mcp::mrtr::InputRequiredResult required;
  required.inputRequests = InputRequests {};
  (*required.inputRequests)["profile"] = parse(R"({
    "method": "elicitation/create",
    "params": {
      "mode": "form",
      "message": "Profile",
      "requestedSchema": {
        "$schema": "https://json-schema.org/draft/2020-12/schema",
        "title": "UserProfile",
        "description": "Flat user profile fields",
        "type": "object",
        "additionalProperties": false,
        "properties": {
          "handle": { "type": "string", "minLength": 3, "maxLength": 20, "pattern": "^[a-z]+$" },
          "email": { "type": "string", "format": "email" },
          "active": { "type": "boolean", "default": true }
        },
        "required": ["handle", "email"]
      }
    }
  })");

  const auto responses = fetcher(required);
  REQUIRE(responses.has_value());
  CHECK(formInvoked == 1);
  CHECK(responses->at("profile").at("content").at("handle").as<std::string>() == "octocat");
  CHECK(responses->at("profile").at("content").at("email").as<std::string>() == "octocat@example.com");
  CHECK(responses->at("profile").at("content").at("active").as<bool>());
}

TEST_CASE("TSK-12: makeInputFetcher refuses uncompilable, $ref/$defs, or unsupported-keyword form requestedSchema before invoking handler", "[mrtr][TSK-N-849]")
{
  int invokedCount = 0;
  mcp::mrtr::InputHandlerSet handlers;
  handlers.formElicitation = [&invokedCount](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
  {
    ++invokedCount;
    // Even if the handler declines, an invalid requestedSchema must be refused in Pass 1 before any callback runs.
    mcp::client::FormElicitationResult result;
    result.action = mcp::client::ElicitationAction::kDecline;
    return result;
  };
  const auto fetcher = mcp::mrtr::makeInputFetcher(std::move(handlers), mcp::jsonrpc::RequestContext {});

  const std::vector<std::string_view> badSchemas = {
    R"({"type":"object","$defs":{"Name":{"type":"string"}},"properties":{"name":{"$ref":"#/$defs/Name"}}})",
    R"({"type":"object","$defs":{"Unused":{"type":"string"}},"properties":{"name":{"type":"string"}}})",
    R"({"type":"object","definitions":{"Unused":{"type":"string"}},"properties":{"name":{"type":"string"}}})",
    R"({"type":"object","properties":{"name":{"type":"string","$ref":"#/$defs/Name"}}})",
    R"({"type":"object","$id":"https://example.com/schema","properties":{"name":{"type":"string"}}})",
    R"({"$schema":"https://example.com/unknown-dialect","type":"object","properties":{"name":{"type":"string"}}})",
    R"({"$schema":123,"type":"object","properties":{"name":{"type":"string"}}})",
    R"({"type":"object","properties":{"name":{"type":"string","pattern":"["}}})",
    R"({"type":"object","properties":{"name":{"type":"string","minLength":"bad"}}})",
    R"({"type":"object","properties":{"name":{"type":"string","minLength":-1}}})",
    R"({"type":"object","properties":{"name":{"type":"string","maxLength":1.5}}})",
    R"({"type":"object","properties":{"name":{"type":"string","format":"bogus"}}})",
    R"({"type":"object","properties":{"age":{"type":"number","minimum":"bad"}}})",
    R"({"type":"object","properties":{"flag":{"type":"boolean","default":"true"}}})",
    R"({"type":"object","allOf":[{"required":["name"]}],"properties":{"name":{"type":"string"}}})",
    R"({"type":"object","not":{"required":["secret"]},"properties":{"name":{"type":"string"}}})",
    R"({"type":"object","patternProperties":{"^x-":{"type":"string"}},"properties":{"name":{"type":"string"}}})",
    R"({"type":"object","additionalProperties":{"type":"string"},"properties":{"name":{"type":"string"}}})",
    R"({"type":"object","properties":{"name":{"type":"string","anyOf":[{"minLength":1}]}}})",
    R"({"type":"object","properties":{"name":{"type":"string","oneOf":[{"const":"a","title":"A","$ref":"#/$defs/X"}]}}})",
  };

  for (const std::string_view schemaJson : badSchemas)
  {
    mcp::mrtr::InputRequiredResult required;
    required.inputRequests = InputRequests {};
    JsonValue request = JsonValue::object();
    request["method"] = "elicitation/create";
    request["params"] = JsonValue::object();
    request["params"]["mode"] = "form";
    request["params"]["message"] = "Provide details";
    request["params"]["requestedSchema"] = parse(schemaJson);
    (*required.inputRequests)["details"] = std::move(request);

    CHECK_FALSE(fetcher(required).has_value());
  }
  REQUIRE(invokedCount == 0);
}
