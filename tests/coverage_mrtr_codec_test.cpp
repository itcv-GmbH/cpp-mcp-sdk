// Coverage-targeted suite: MRTR codec edge/error paths (src/mrtr/codec.cpp).
//
// The lenient reparse scanner (hasDuplicateObjectKeys -> scanValue/scanArray/scanObject/
// scanNumber/scanLiteral/parseString) reports no error position, so each error branch is pinned
// by a discriminating pair: a well-formed probe that MUST still detect a duplicate placed AFTER
// the construct (proving the scanner descended through it), and the same payload with the
// construct broken (proving the scan aborts before the duplicate is reached).
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/codec.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::mrtr::ClientCapabilityKinds;
using mcp::mrtr::CreateMessageRequest;
using mcp::mrtr::ElicitationAction;
using mcp::mrtr::ElicitationMode;
using mcp::mrtr::ElicitRequest;
using mcp::mrtr::ElicitResult;
using mcp::mrtr::InputRequestKind;
using mcp::mrtr::InputRequests;
using mcp::mrtr::InputResponses;
using mcp::mrtr::ListRootsRequest;
using mcp::mrtr::ResultKind;

auto parseJson(std::string_view text) -> JsonValue
{
  return JsonValue::parse(std::string(text));
}

/**
 * @brief Runs the duplicate-key scanner over raw JSON text.
 * @return Whether a duplicate member name was reported; `key` is only written on `true`.
 */
auto hasDup(std::string_view text, std::string &key) -> bool
{
  key.clear();
  return mcp::mrtr::hasDuplicateObjectKeys(text, &key);
}

/** The scanner must traverse this payload and report the duplicate member `key`. */
auto dupFound(std::string_view text, std::string_view key) -> bool
{
  std::string found;
  const bool result = hasDup(text, found);
  INFO("text=" << text << " expectedDuplicate=" << key << " reported=" << found << " detected=" << result);
  return result && found == key;
}

/** The scanner must abort on this payload: no duplicate reported (parse failed or never reached). */
auto dupRejected(std::string_view text) -> bool
{
  std::string found;
  const bool result = hasDup(text, found);
  INFO("text=" << text << " reported=" << found << " detected=" << result);
  return !result && found.empty();
}

}  // namespace

TEST_CASE("coverage mrtr scanner descends arrays and finds nested duplicates", "[coverage][mrtr]")
{
  // Empty array / empty object short-circuits inside scanArray/scanObject.
  CHECK(dupFound(R"j({"a":[],"b":{"c":[{"d":1,"d":2}]}})j", "d"));
  CHECK(dupFound(R"j([[{"k":1,"k":2}]])j", "k"));

  // Deeply nested array-of-arrays-of-objects: recursion scanArray -> scanValue -> scanObject.
  CHECK(dupFound(R"j([[[[{"deep":1,"deep":2}]]]])j", "deep"));
  CHECK(dupFound(R"j({"outer":[{"inner":[[[{"z":{},"z":[]}]]]}]})j", "z"));

  // Mixed element kinds inside one array, with whitespace variety (space/tab/CR/LF).
  CHECK(dupFound("{\n\"a\"\t:\r[\n 1 ,\t\"s\" , true , false , null , -2.5e+1 , [ [] ] , {\"m\":1,\"m\":2} ] }", "m"));
  std::string key;
  // Duplicate scoping is per object instance: the same key in two sibling objects is fine...
  CHECK_FALSE(hasDup(R"j([{"q":1},{"q":2}])j", key));
  // ... while a repeated key inside a single array element is reported.
  CHECK(dupFound(R"j([{"q":1,"q":2}])j", "q"));

  // Well-formed array payloads without duplicates stay negative.
  CHECK_FALSE(hasDup(R"j({"a":[1,2,[3,{"b":1},null],"c":{"d":true}})j", key));
  CHECK(key.empty());
}

TEST_CASE("coverage mrtr scanner rejects malformed arrays", "[coverage][mrtr]")
{
  // Positive control: the well-formed array is scanned and the trailing duplicate is reached.
  CHECK(dupFound(R"j({"a":[1,2],"z":1,"z":2})j", "z"));

  // Missing comma between array values (scanArray separator check).
  CHECK(dupRejected(R"j({"a":[1 2],"z":1,"z":2})j"));
  // Trailing comma: scanValue is re-entered and sees ']'.
  CHECK(dupRejected(R"j({"a":[1,],"z":1,"z":2})j"));
  // A bad element inside an array aborts the whole scan.
  CHECK(dupRejected(R"j({"a":[oops],"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":[,1],"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":[tru],"z":1,"z":2})j"));
  // Array truncated after a value (no ']' and no ','), and truncated at a comma.
  CHECK(dupRejected(R"j({"a":[1)j"));
  CHECK(dupRejected(R"j({"a":[1,)j"));
  CHECK(dupRejected(R"j({"a":[[1],[2],"z":1,"z":2})j"));
  // Object opened but closed with ']'.
  CHECK(dupRejected(R"j({"a":[{"b":1],"z":1,"z":2})j"));
  // Unterminated arrays.
  CHECK(dupRejected(R"j({"a":[1,2)j"));
  CHECK(dupRejected("["));
  CHECK(dupRejected("[1"));
  // A stray ']' cannot open an array and is not a number.
  CHECK(dupRejected("]]"));
}

TEST_CASE("coverage mrtr scanner number grammar", "[coverage][mrtr]")
{
  // Valid grammar variants must not disturb duplicate detection.
  CHECK(dupFound(R"j({"a":0,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":-0,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":123,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":-123,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1.500,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":-1.5e10,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1e5,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1E5,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1e+5,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1e-5,"z":1,"z":2})j", "z"));
  // Detection is lexical: out-of-range exponents still scan clean (no numeric conversion).
  CHECK(dupFound(R"j({"a":1e999,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1e-999,"z":1,"z":2})j", "z"));
  // Lenient scanner accepts leading zeros that strict JSON rejects.
  CHECK(dupFound(R"j({"a":007,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":1e0000000000000000000005,"z":1,"z":2})j", "z"));

  // Missing fraction digits after '.'.
  CHECK(dupRejected(R"j({"a":1.,"z":1,"z":2})j"));
  // Lone minus, and minus followed by a non-digit (no digits found at all).
  CHECK(dupRejected(R"j({"a":-,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":[-.5],"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":[-x],"z":1,"z":2})j"));
  // Exponent marker without digits.
  CHECK(dupRejected(R"j({"a":1e,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":1e+,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":1e-,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":1eE5,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":1.5e,"z":1,"z":2})j"));
  // A non-numeric leading character falls through scanValue's default into scanNumber and fails.
  CHECK(dupRejected(R"j({"a":xyz,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":+1,"z":1,"z":2})j"));

  // Numbers truncated at end of input.
  CHECK(dupRejected("[1."));
  CHECK(dupRejected("[-"));
  CHECK(dupRejected("[1e"));
  CHECK(dupRejected("[1e+"));

  // Well-formed numbers terminating the document scan cleanly (no duplicate).
  std::string key;
  CHECK_FALSE(hasDup("[1.5e-3]", key));
  CHECK_FALSE(hasDup("-0", key));
}

TEST_CASE("coverage mrtr scanner literals", "[coverage][mrtr]")
{
  CHECK(dupFound(R"j({"t":true,"f":false,"n":null,"z":1,"z":2})j", "z"));
  CHECK(dupFound(R"j({"a":[true,false,null],"z":1,"z":2})j", "z"));

  // Truncated literals (scanLiteral mismatch at end of input).
  CHECK(dupRejected(R"j({"a":tru,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":fals,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":nul,"z":1,"z":2})j"));
  // Case-sensitive literals.
  CHECK(dupRejected(R"j({"a":TRUE,"z":1,"z":2})j"));
  // Wrong trailing character (substr mismatch without truncation).
  CHECK(dupRejected(R"j({"a":nulx,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a":[truex],"z":1,"z":2})j"));
  // Literal followed immediately by another token breaks the array separator check.
  CHECK(dupRejected(R"j({"a":[true false],"z":1,"z":2})j"));
  // Bare truncated literals as the whole document.
  CHECK(dupRejected("tru"));
  CHECK(dupRejected("fals"));
  CHECK(dupRejected("nul"));

  std::string key;
  CHECK_FALSE(hasDup("true", key));
  CHECK_FALSE(hasDup("false", key));
  CHECK_FALSE(hasDup("null", key));
  CHECK_FALSE(hasDup("[true,false,null]", key));
}

TEST_CASE("coverage mrtr scanner strings: escapes, control characters, raw bytes", "[coverage][mrtr]")
{
  // Escape sequences are copied verbatim (only the char after the backslash is kept), so
  // `a\b` reduces to the key `ab`.
  // All payloads containing backslashes are hoisted to locals, never passed as raw
  // string literals directly inside Catch macro arguments: MSVC re-tokenizes macro
  // arguments as ordinary string literals, which hard-errors on `\"` (C2017/C3680),
  // warns on unknown escapes like `\}` (C4129), and silently corrupts valid-looking
  // escapes (`\b` -> backspace, `\u0041` -> 'A').
  const std::string backspaceKeyDoc {R"j({"a\b":1,"a\b":2})j"};
  CHECK(dupFound(backspaceKeyDoc, "ab"));
  // \u escapes are NOT decoded: the backslash consumes only the next character, so an escaped
  // `\u0041` collapses to the byte key `\u0041`...
  const std::string escapedUKeyDoc {R"j({"\\u0041":1,"\\u0041":2})j"};
  const std::string rawUKey {R"j(\u0041)j"};
  CHECK(dupFound(escapedUKeyDoc, rawUKey));
  // ... and JSON-escaped `\` + `\u0041` likewise, while the literal `A` stays a distinct key.
  std::string key;
  const std::string literalADoc {R"j({"A":1,"\\u0041":2})j"};
  CHECK_FALSE(hasDup(literalADoc, key));

  // Escapes of every structural character must not confuse the string terminator or separators.
  const std::string escapedQuoteDoc {R"j({"a\"b":1,"a\"b":2})j"};
  CHECK(dupFound(escapedQuoteDoc, "a\"b"));
  const std::string escapedBackslashDoc {R"j({"a\\b":1,"a\\b":2})j"};
  CHECK(dupFound(escapedBackslashDoc, "a\\b"));
  const std::string escapedBraceDoc {R"j({"a\}b":1,"a\}b":2})j"};
  CHECK(dupFound(escapedBraceDoc, "a}b"));
  CHECK(dupFound(R"j({"a]:b":1,"a]:b":2})j", "a]:b"));
  CHECK(dupFound(R"j({"a,e":1,"a,e":2})j", "a,e"));

  // Raw control characters inside strings are copied, not rejected; surrounding ones are skipped.
  CHECK(dupFound("{\r\n\t\"a\nb\":1,\"a\nb\":2}", "a\nb"));
  CHECK(
    dupFound("{\"a\x01"
             "b\":1,\"a\x01"
             "b\":2}",
             "a\x01"
             "b"));

  // Invalid UTF-8 byte sequences are matched byte-for-byte (no decoding).
  CHECK(
    dupFound("{\"a\xff"
             "\xfe"
             "b\":1,\"a\xff"
             "\xfe"
             "b\":2}",
             "a\xff"
             "\xfe"
             "b"));

  // Unterminated strings and dangling escapes.
  CHECK(dupRejected(R"j({"a":")j"));
  CHECK(dupRejected(R"j({"a":"b)j"));
  const std::string danglingEscapeDoc {R"j({"a":"\)j"};
  CHECK(dupRejected(danglingEscapeDoc));
  CHECK(dupRejected(R"j({"a)j"));
  CHECK(dupRejected(R"j({"a":)j"));
  CHECK(dupRejected("\"unterminated"));
  CHECK(dupRejected("\"dangling\\"));

  // A control character where a value is expected is not whitespace: falls to scanNumber, fails.
  CHECK(
    dupRejected("{\x01"
                "\"a\":1,\"a\":2}"));

  // An unquoted key reaches parseString's opening-quote guard.
  CHECK(dupRejected("{5:1}"));
  CHECK(dupRejected(R"j({x:1})j"));
}

TEST_CASE("coverage mrtr scanner object structural errors", "[coverage][mrtr]")
{
  // Well-formed multi-member objects (positive control).
  CHECK(dupFound(R"j({"a":1,"b":{"c":2},"d":[3],"e":4,"z":1,"z":2})j", "z"));

  // Missing ':' after the key.
  CHECK(dupRejected(R"j({"a"1,"z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a","z":1,"z":2})j"));
  CHECK(dupRejected(R"j({"a")j"));
  // Missing ',' between members.
  CHECK(dupRejected(R"j({"a":1"b":2,"z":1,"z":2})j"));
  // Truncated at member boundaries.
  CHECK(dupRejected(R"j({"a":1,)j"));
  CHECK(dupRejected(R"j({"a":1 "z":1,"z":2})j"));
  CHECK(dupRejected("{"));
  CHECK(dupRejected(R"j({"a)j"));
  CHECK(dupRejected(R"j({"a":)j"));
  // A duplicate found before a later syntax error is still reported (scan order).
  CHECK(dupFound(R"j({"z":1,"z":2,])j", "z"));

  std::string key;
  CHECK_FALSE(hasDup("{}", key));
  CHECK_FALSE(hasDup(R"j({"a":{}})j", key));
  CHECK_FALSE(hasDup(R"j({"a":"","b":""})j", key));
  CHECK_FALSE(hasDup("", key));
  CHECK_FALSE(hasDup("   ", key));
  // Documents without any member name never report duplicates.
  CHECK_FALSE(hasDup("[1,2,3]", key));
  CHECK_FALSE(hasDup("42", key));
}

TEST_CASE("coverage mrtr validateInputRequests", "[coverage][mrtr]")
{
  std::string error;

  // Every known method validates.
  InputRequests good;
  good.emplace("elicit", parseJson(R"({"method":"elicitation/create","params":{"message":"m","requestedSchema":{}}})"));
  good.emplace("sampling", parseJson(R"({"method":"sampling/createMessage","params":{"messages":[]}})"));
  good.emplace("roots", parseJson(R"({"method":"roots/list"})"));
  error = "unset";
  CHECK(mcp::mrtr::validateInputRequests(good, &error));
  CHECK(error == "unset");

  // An empty map validates trivially; the null error sink must not crash.
  InputRequests empty;
  error.clear();
  CHECK(mcp::mrtr::validateInputRequests(empty, &error));
  CHECK(error.empty());
  CHECK(mcp::mrtr::validateInputRequests(good, nullptr));

  // Value is not an object.
  InputRequests notObject;
  notObject.emplace("bad", parseJson(R"("just a string")"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(notObject, &error));
  CHECK(error == "inputRequests entry 'bad' is malformed");

  InputRequests arrayValue;
  arrayValue.emplace("bad", parseJson(R"([1,2])"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(arrayValue, &error));
  CHECK(error == "inputRequests entry 'bad' is malformed");

  // Missing 'method'.
  InputRequests noMethod;
  noMethod.emplace("k1", parseJson(R"({"params":{}})"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(noMethod, &error));
  CHECK(error == "inputRequests entry 'k1' is malformed");

  // 'method' present but not a string.
  InputRequests methodNotString;
  methodNotString.emplace("k2", parseJson(R"({"method":42})"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(methodNotString, &error));
  CHECK(error == "inputRequests entry 'k2' is malformed");
  methodNotString.clear();
  methodNotString.emplace("k2", parseJson(R"({"method":["elicitation/create"]})"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(methodNotString, &error));
  CHECK(error == "inputRequests entry 'k2' is malformed");

  // 'params' present but not an object.
  InputRequests paramsNotObject;
  paramsNotObject.emplace("k3", parseJson(R"({"method":"elicitation/create","params":"oops"})"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(paramsNotObject, &error));
  CHECK(error == "inputRequests entry 'k3' is malformed");
  paramsNotObject.clear();
  paramsNotObject.emplace("k3", parseJson(R"({"method":"roots/list","params":[1]})"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(paramsNotObject, &error));
  CHECK(error == "inputRequests entry 'k3' is malformed");

  // Well-formed but unknown method.
  InputRequests unknownMethod;
  unknownMethod.emplace("weird", parseJson(R"({"method":"some/other","params":{}})"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(unknownMethod, &error));
  CHECK(error == "inputRequests entry 'weird' has unsupported method");

  // The first bad entry in map order wins: 'a' validates, 'm' fails before 'z'.
  InputRequests mixed;
  mixed.emplace("z", parseJson(R"({"method":"bogus/method"})"));
  mixed.emplace("a", parseJson(R"({"method":"elicitation/create"})"));
  mixed.emplace("m", parseJson(R"(42)"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(mixed, &error));
  CHECK(error == "inputRequests entry 'm' is malformed");

  // Null-valued entries reach classifyInputRequest's object guard.
  InputRequests nullValue;
  nullValue.emplace("n", JsonValue::parse("null"));
  CHECK_FALSE(mcp::mrtr::validateInputRequests(nullValue, &error));
  CHECK(error == "inputRequests entry 'n' is malformed");
}

TEST_CASE("coverage mrtr parseInputRequiredResult inputRequests branches", "[coverage][mrtr]")
{
  mcp::mrtr::InputRequiredResult out;
  std::string error;

  // inputRequests is not an object.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"inputRequests":[]})"), out, &error));
  CHECK(error == "inputRequests must be an object");

  // Entry rejected by classifyInputRequest.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"inputRequests":{"a":{"method":7}}})"), out, &error));
  CHECK(error == "inputRequests entry 'a' is malformed");

  // Entry with an unsupported method.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"inputRequests":{"b":{"method":"nope"}},"requestState":"s"})"), out, &error));
  CHECK(error == "inputRequests entry 'b' has unsupported method");

  // requestState not a string.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"inputRequests":{},"requestState":5})"), out, &error));
  CHECK(error == "requestState must be a string");

  // resultType present but not a string.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"resultType":true})"), out, &error));
  CHECK(error == "input_required result.resultType must be a string when present");

  // Result is not an object at all.
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"([1])"), out, &error));
  CHECK(error == "input_required result must be an object");

  // inputRequests present but EMPTY validates (the field exists); the at-least-one branch only
  // fires when neither field is present.
  CHECK(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"inputRequests":{}})"), out, &error));
  REQUIRE(out.inputRequests.has_value());
  CHECK(out.inputRequests->empty());
  CHECK_FALSE(out.requestState.has_value());
  CHECK_FALSE(mcp::mrtr::parseInputRequiredResult(parseJson(R"({"resultType":"input_required"})"), out, &error));
  CHECK(error == "input_required result must include at least one of inputRequests or requestState");
}

TEST_CASE("coverage mrtr serializeElicitResult cancel action", "[coverage][mrtr]")
{
  JsonValue serialized;
  ElicitResult result;
  result.action = ElicitationAction::kCancel;
  result.content = parseJson(R"({"name":"ignored"})");
  mcp::mrtr::serializeElicitResult(result, serialized);
  CHECK(serialized.at("action").as<std::string>() == "cancel");
  // Content is only emitted for accepted form-mode submissions.
  CHECK_FALSE(serialized.contains("content"));

  // Decline with content present is likewise dropped.
  result.action = ElicitationAction::kDecline;
  mcp::mrtr::serializeElicitResult(result, serialized);
  CHECK(serialized.at("action").as<std::string>() == "decline");
  CHECK_FALSE(serialized.contains("content"));

  // Accept with no content emits only the action.
  result.action = ElicitationAction::kAccept;
  result.content.reset();
  mcp::mrtr::serializeElicitResult(result, serialized);
  CHECK(serialized.at("action").as<std::string>() == "accept");
  CHECK_FALSE(serialized.contains("content"));
  CHECK(serialized.size() == 1);
}

TEST_CASE("coverage mrtr resultKindToString extension and unknown kinds", "[coverage][mrtr]")
{
  ResultKind kind = ResultKind::kComplete;
  std::string error;

  // Extension result types classify as kOther and round-trip to the empty view.
  REQUIRE(mcp::mrtr::classifyResultType(parseJson(R"({"resultType":"task"})"), &kind, &error));
  CHECK(kind == ResultKind::kOther);
  CHECK(mcp::mrtr::resultKindToString(ResultKind::kOther).empty());

  CHECK(mcp::mrtr::resultKindToString(ResultKind::kComplete) == "complete");
  CHECK(mcp::mrtr::resultKindToString(ResultKind::kInputRequired) == "input_required");

  // Defensive: an out-of-range enum value (only reachable via a cast) must not report a core
  // result type.
  CHECK(mcp::mrtr::resultKindToString(static_cast<ResultKind>(99)).empty());
}

TEST_CASE("coverage mrtr capability bool elicitation and supportsInputRequest", "[coverage][mrtr]")
{
  ClientCapabilityKinds kinds;

  // A boolean elicitation capability is the legacy shorthand: true declares both modes.
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"({"elicitation":true})"), kinds);
  CHECK(kinds.elicitationForm);
  CHECK(kinds.elicitationUrl);
  CHECK(mcp::mrtr::supportsInputRequest(InputRequestKind::kElicit, kinds));
  CHECK(mcp::mrtr::supportsElicitationMode(ElicitationMode::kForm, kinds));
  CHECK(mcp::mrtr::supportsElicitationMode(ElicitationMode::kUrl, kinds));

  // `false` must never read as declared.
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"({"elicitation":false})"), kinds);
  CHECK_FALSE(kinds.elicitationForm);
  CHECK_FALSE(kinds.elicitationUrl);
  CHECK_FALSE(mcp::mrtr::supportsInputRequest(InputRequestKind::kElicit, kinds));

  // A non-object, non-bool elicitation capability declares nothing.
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"({"elicitation":12})"), kinds);
  CHECK_FALSE(kinds.elicitationForm);
  CHECK_FALSE(kinds.elicitationUrl);

  // sampling/roots as booleans.
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"({"sampling":true,"roots":false})"), kinds);
  CHECK(kinds.sampling);
  CHECK_FALSE(kinds.roots);
  CHECK(mcp::mrtr::supportsInputRequest(InputRequestKind::kSampling, kinds));
  CHECK_FALSE(mcp::mrtr::supportsInputRequest(InputRequestKind::kRoots, kinds));
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"({"sampling":false,"roots":true})"), kinds);
  CHECK_FALSE(mcp::mrtr::supportsInputRequest(InputRequestKind::kSampling, kinds));
  CHECK(mcp::mrtr::supportsInputRequest(InputRequestKind::kRoots, kinds));

  // url declared as boolean false on an object elicitation capability clears url but keeps form.
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"({"elicitation":{"form":{},"url":false}})"), kinds);
  CHECK(kinds.elicitationForm);
  CHECK_FALSE(kinds.elicitationUrl);

  // Unknown kinds are never supported (kOther arm and the unreachable default).
  CHECK_FALSE(mcp::mrtr::supportsInputRequest(InputRequestKind::kOther, kinds));
  CHECK_FALSE(mcp::mrtr::supportsInputRequest(static_cast<InputRequestKind>(200), kinds));

  // Non-object capability documents reset everything.
  mcp::mrtr::parseClientCapabilityKinds(parseJson(R"("nonsense")"), kinds);
  CHECK_FALSE(kinds.elicitationForm);
  CHECK_FALSE(kinds.sampling);
  CHECK_FALSE(kinds.roots);
}

TEST_CASE("coverage mrtr checkInputResponseKeys unknown key reporting", "[coverage][mrtr]")
{
  std::vector<std::string> missing;
  std::vector<std::string> unknown;
  std::string error;

  InputRequests expected;
  expected.emplace("a", parseJson(R"({"method":"roots/list"})"));
  expected.emplace("b", parseJson(R"({"method":"roots/list"})"));

  InputResponses responses;
  responses.emplace("y", parseJson(R"({"roots":[]})"));
  responses.emplace("x", parseJson(R"({"roots":[]})"));

  CHECK_FALSE(mcp::mrtr::checkInputResponseKeys(responses, expected, missing, unknown, &error));
  CHECK(unknown == std::vector<std::string> {"x", "y"});
  CHECK(missing == std::vector<std::string> {"a", "b"});
  // Both unknown keys are joined into the message with a separator.
  CHECK(error == "inputResponses contains keys not present in inputRequests: 'x', 'y'");

  // A single unknown key reports no separator.
  responses.clear();
  responses.emplace("solo", parseJson(R"({"roots":[]})"));
  CHECK_FALSE(mcp::mrtr::checkInputResponseKeys(responses, expected, missing, unknown, &error));
  CHECK(error == "inputResponses contains keys not present in inputRequests: 'solo'");
  CHECK(missing == std::vector<std::string> {"a", "b"});

  // Fully matching keys succeed and clear stale vectors.
  responses.clear();
  responses.emplace("a", parseJson(R"({"roots":[]})"));
  responses.emplace("b", parseJson(R"({"roots":[]})"));
  missing.push_back("stale");
  unknown.push_back("stale");
  CHECK(mcp::mrtr::checkInputResponseKeys(responses, expected, missing, unknown, &error));
  CHECK(missing.empty());
  CHECK(unknown.empty());

  // Missing-only is a soft condition: still succeeds.
  responses.clear();
  CHECK(mcp::mrtr::checkInputResponseKeys(responses, expected, missing, unknown, &error));
  CHECK(missing == std::vector<std::string> {"a", "b"});
  CHECK(unknown.empty());
}

TEST_CASE("coverage mrtr extractRetryInputs and addRetryInputs errors", "[coverage][mrtr]")
{
  InputResponses responses;
  std::optional<mcp::mrtr::RequestState> requestState;
  std::string error;

  CHECK_FALSE(mcp::mrtr::extractRetryInputs(parseJson(R"([1,2])"), responses, requestState, &error));
  CHECK(error == "request params must be an object");

  CHECK_FALSE(mcp::mrtr::extractRetryInputs(parseJson(R"({"inputResponses":[]})"), responses, requestState, &error));
  CHECK(error == "inputResponses must be an object");

  CHECK_FALSE(mcp::mrtr::extractRetryInputs(parseJson(R"({"inputResponses":{"a":5}})"), responses, requestState, &error));
  CHECK(error == "inputResponses entry 'a' must be an object");

  CHECK_FALSE(mcp::mrtr::extractRetryInputs(parseJson(R"({"requestState":7})"), responses, requestState, &error));
  CHECK(error == "requestState must be a string");

  CHECK(mcp::mrtr::extractRetryInputs(parseJson(R"({"inputResponses":{"a":{"action":"accept"}},"requestState":"s"})"), responses, requestState, &error));
  REQUIRE(responses.size() == 1);
  REQUIRE(requestState.has_value());
  CHECK(*requestState == "s");

  // addRetryInputs: non-object params.
  JsonValue arrayParams = parseJson(R"([1])");
  CHECK_FALSE(mcp::mrtr::addRetryInputs(arrayParams, responses, std::nullopt, &error));
  CHECK(error == "retry params must be an object");

  JsonValue params = JsonValue::object();
  CHECK(mcp::mrtr::addRetryInputs(params, InputResponses {}, std::nullopt, &error));
  CHECK(params.empty());
}

TEST_CASE("coverage mrtr classifyInputRequest and parse helper rejections", "[coverage][mrtr]")
{
  InputRequestKind kind = InputRequestKind::kElicit;
  std::string error;

  CHECK_FALSE(mcp::mrtr::classifyInputRequest(parseJson(R"(null)"), &kind, &error));
  CHECK(error == "input request must be an object");
  CHECK_FALSE(mcp::mrtr::classifyInputRequest(parseJson(R"({"method":1})"), &kind, &error));
  CHECK(error == "input request requires string 'method'");
  CHECK_FALSE(mcp::mrtr::classifyInputRequest(parseJson(R"({"method":"roots/list","params":[]})"), &kind, &error));
  CHECK(error == "input request 'params' must be an object when present");

  CHECK(mcp::mrtr::classifyInputRequest(parseJson(R"({"method":"sampling/createMessage"})"), &kind, &error));
  CHECK(kind == InputRequestKind::kSampling);
  CHECK(mcp::mrtr::classifyInputRequest(parseJson(R"({"method":"other"})"), &kind, &error));
  CHECK(kind == InputRequestKind::kOther);

  // parseElicitRequest branch order: message -> mode -> mode-specific payload -> elicitationId.
  ElicitRequest elicit;
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create"})"), elicit, &error));
  CHECK(error == "elicitation/create requires object params");
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{}})"), elicit, &error));
  CHECK(error == "elicitation/create requires string params.message");
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{"mode":"url","message":"m"}})"), elicit, &error));
  CHECK(error == "elicitation/create url mode requires string params.url");
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{"mode":"bogus","message":"m"}})"), elicit, &error));
  CHECK(error == "elicitation/create params.mode must be 'form' or 'url'");
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{"mode":3,"message":"m"}})"), elicit, &error));
  CHECK(error == "elicitation/create params.mode must be a string when present");
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{"message":"m"}})"), elicit, &error));
  CHECK(error == "elicitation/create form mode requires object params.requestedSchema");
  CHECK_FALSE(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{"message":"m","requestedSchema":{},"elicitationId":7}})"), elicit, &error));
  CHECK(error == "elicitation/create params.elicitationId must be a string when present");
  // Valid URL mode without the legacy elicitationId.
  CHECK(mcp::mrtr::parseElicitRequest(parseJson(R"({"method":"elicitation/create","params":{"mode":"url","message":"m","url":"https://example.test"}})"), elicit, &error));
  CHECK(elicit.mode == ElicitationMode::kUrl);
  REQUIRE(elicit.url.has_value());
  CHECK(*elicit.url == "https://example.test");

  // The roots/sampling parsers reuse the classifier's error, then add their own message.
  ListRootsRequest roots;
  CHECK_FALSE(mcp::mrtr::parseListRootsRequest(parseJson(R"({"method":"bogus"})"), roots, &error));
  CHECK(error == "roots/list request is malformed");
  CHECK(mcp::mrtr::parseListRootsRequest(parseJson(R"({"method":"roots/list","params":{"x":1}})"), roots, &error));
  CHECK(roots.meta.has_value());

  CreateMessageRequest sampling;
  CHECK_FALSE(mcp::mrtr::parseCreateMessageRequest(parseJson(R"({"method":"sampling/createMessage","params":[]})"), sampling, &error));
  CHECK(error == "sampling/createMessage request is malformed");
  CHECK_FALSE(mcp::mrtr::parseCreateMessageRequest(parseJson(R"({"method":"sampling/createMessage"})"), sampling, &error));
  CHECK(error == "sampling/createMessage requires object params");
  CHECK_FALSE(mcp::mrtr::parseCreateMessageRequest(parseJson(R"({"method":"bogus"})"), sampling, &error));
  CHECK(error == "sampling/createMessage request is malformed");
}

TEST_CASE("coverage mrtr serializeInputRequiredResult throws on empty", "[coverage][mrtr]")
{
  mcp::mrtr::InputRequiredResult empty;
  JsonValue out;
  CHECK_THROWS_AS(mcp::mrtr::serializeInputRequiredResult(empty, out), std::invalid_argument);

  // requestState-only serialization round-trips through the parser.
  mcp::mrtr::InputRequiredResult stateOnly;
  stateOnly.requestState = "s";
  mcp::mrtr::serializeInputRequiredResult(stateOnly, out);
  CHECK(out.at("resultType").as<std::string>() == "input_required");
  CHECK_FALSE(out.contains("inputRequests"));

  mcp::mrtr::InputRequiredResult reparsed;
  CHECK(mcp::mrtr::parseInputRequiredResult(out, reparsed, nullptr));
}
