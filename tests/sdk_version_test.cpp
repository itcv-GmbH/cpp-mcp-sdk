#include <algorithm>
#include <array>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(readability-function-cognitive-complexity)

TEST_CASE("SDK version retrieval", "[sdk][version]")
{
  // Test that getLibraryVersion returns non-null
  const char *libraryVersion = mcp::getLibraryVersion();
  REQUIRE(libraryVersion != nullptr);
  REQUIRE_FALSE(std::string(libraryVersion).empty());

  // Test that getLibraryVersion equals kSdkVersion
  std::string expectedVersion {mcp::kSdkVersion};
  REQUIRE(expectedVersion == libraryVersion);

  // Test that sdk::get_version() returns the same version string
  const char *sdkVersion = mcp::sdk::get_version();
  REQUIRE(sdkVersion != nullptr);
  REQUIRE(std::string(sdkVersion) == expectedVersion);
}

TEST_CASE("SDK version constant consistency", "[sdk][version]")
{
  // Verify get_version() returns the same as getLibraryVersion()
  const char *version1 = mcp::getLibraryVersion();
  const char *version2 = mcp::sdk::get_version();

  REQUIRE(version1 != nullptr);
  REQUIRE(version2 != nullptr);
  REQUIRE(std::string(version1) == std::string(version2));
}

TEST_CASE("Protocol version constants format", "[sdk][version]")
{
  // Validate kLatestProtocolVersion matches YYYY-MM-DD format
  std::string_view latest = mcp::kLatestProtocolVersion;
  REQUIRE(mcp::transport::http::isValidProtocolVersion(latest));

  // Validate kFallbackProtocolVersion matches YYYY-MM-DD format
  std::string_view fallback = mcp::kFallbackProtocolVersion;
  REQUIRE(mcp::transport::http::isValidProtocolVersion(fallback));

  // Validate kStableProtocolVersion matches YYYY-MM-DD format
  std::string_view stable = mcp::kStableProtocolVersion;
  REQUIRE(mcp::transport::http::isValidProtocolVersion(stable));

  // Validate kLegacyProtocolVersion matches YYYY-MM-DD format
  std::string_view legacy = mcp::kLegacyProtocolVersion;
  REQUIRE(mcp::transport::http::isValidProtocolVersion(legacy));
}

TEST_CASE("All per-revision protocol constants are valid and distinct", "[sdk][version]")
{
  const std::array<std::string_view, 5> revisionConstants = {
    mcp::sdk::kProtocolVersion20260728,
    mcp::sdk::kProtocolVersion20251125,
    mcp::sdk::kProtocolVersion20250618,
    mcp::sdk::kProtocolVersion20250326,
    mcp::sdk::kProtocolVersion20241105,
  };

  for (const std::string_view revision : revisionConstants)
  {
    REQUIRE(mcp::transport::http::isValidProtocolVersion(revision));
  }

  for (std::size_t first = 0; first < revisionConstants.size(); ++first)
  {
    for (std::size_t second = first + 1; second < revisionConstants.size(); ++second)
    {
      REQUIRE(revisionConstants[first] != revisionConstants[second]);
    }
  }
}

TEST_CASE("Named protocol constants bind the expected revisions", "[sdk][version]")
{
  REQUIRE(mcp::kLatestProtocolVersion == "2026-07-28");
  REQUIRE(mcp::sdk::kProtocolVersion20260728 == "2026-07-28");
  REQUIRE(mcp::sdk::kProtocolVersion20251125 == "2025-11-25");
  REQUIRE(mcp::sdk::kProtocolVersion20250618 == "2025-06-18");
  REQUIRE(mcp::sdk::kProtocolVersion20250326 == "2025-03-26");
  REQUIRE(mcp::sdk::kProtocolVersion20241105 == "2024-11-05");
  REQUIRE(mcp::kStableProtocolVersion == "2025-06-18");
  REQUIRE(mcp::kFallbackProtocolVersion == "2025-03-26");
  REQUIRE(mcp::kLegacyProtocolVersion == "2024-11-05");
}

TEST_CASE("Supported protocol version set is ordered newest first", "[sdk][version]")
{
  REQUIRE(mcp::sdk::kSupportedProtocolVersions.size() == 5);
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[0] == "2026-07-28");
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[1] == "2025-11-25");
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[2] == "2025-06-18");
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[3] == "2025-03-26");
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[4] == "2024-11-05");
  REQUIRE(mcp::sdk::kSupportedProtocolVersions.front() == mcp::sdk::kProtocolVersion20260728);
  REQUIRE(mcp::sdk::kSupportedProtocolVersions.back() == mcp::sdk::kProtocolVersion20241105);
}

TEST_CASE("isSupportedProtocolVersion recognizes every revision and rejects unknown values", "[sdk][version]")
{
  for (const std::string_view revision : mcp::sdk::kSupportedProtocolVersions)
  {
    REQUIRE(mcp::sdk::isSupportedProtocolVersion(revision));
  }

  REQUIRE_FALSE(mcp::sdk::isSupportedProtocolVersion("2027-01-01"));
  REQUIRE_FALSE(mcp::sdk::isSupportedProtocolVersion(""));
  REQUIRE_FALSE(mcp::sdk::isSupportedProtocolVersion("not-a-version"));
}

TEST_CASE("Reserved meta key constants match the specification", "[sdk][meta]")
{
  REQUIRE(mcp::sdk::kMetaProtocolVersionKey == "io.modelcontextprotocol/protocolVersion");
  REQUIRE(mcp::sdk::kMetaClientCapabilitiesKey == "io.modelcontextprotocol/clientCapabilities");
  REQUIRE(mcp::sdk::kMetaClientInfoKey == "io.modelcontextprotocol/clientInfo");
  REQUIRE(mcp::sdk::kMetaServerInfoKey == "io.modelcontextprotocol/serverInfo");
  REQUIRE(mcp::sdk::kMetaLogLevelKey == "io.modelcontextprotocol/logLevel");
  REQUIRE(mcp::sdk::kMetaSubscriptionIdKey == "io.modelcontextprotocol/subscriptionId");
  REQUIRE(mcp::sdk::kResultTypeKey == "resultType");
  REQUIRE(mcp::sdk::kResultTypeComplete == "complete");
  REQUIRE(mcp::sdk::kResultTypeInputRequired == "input_required");
  REQUIRE(mcp::sdk::kResultTypeTask == "task");
}

TEST_CASE("isValidMetaKey enforces the _meta naming rules", "[sdk][meta]")
{
  REQUIRE(mcp::sdk::isValidMetaKey("progressToken"));
  REQUIRE(mcp::sdk::isValidMetaKey("io.modelcontextprotocol/protocolVersion"));
  REQUIRE(mcp::sdk::isValidMetaKey("com.example/vendor-key"));
  REQUIRE(mcp::sdk::isValidMetaKey("prefix/name.with.dots"));
  REQUIRE(mcp::sdk::isValidMetaKey("prefix/name_with_underscores"));
  REQUIRE_FALSE(mcp::sdk::isValidMetaKey(""));
  REQUIRE(mcp::sdk::isValidMetaKey("prefix/"));  // Empty name after a valid prefix is permitted.
  REQUIRE_FALSE(mcp::sdk::isValidMetaKey("/name"));
  REQUIRE_FALSE(mcp::sdk::isValidMetaKey("1starts-with-digit/name"));  // Labels must start with a letter.
  REQUIRE_FALSE(mcp::sdk::isValidMetaKey("prefix/name!"));
  // A name after a valid prefix may begin with any alphanumeric (spec
  // basic/index.md, "_meta" Name rule).
  REQUIRE(mcp::sdk::isValidMetaKey("prefix/1name"));
}

TEST_CASE("isValidExtensionIdentifier requires a mandatory prefix", "[sdk][meta]")
{
  REQUIRE(mcp::sdk::isValidExtensionIdentifier("io.modelcontextprotocol/tasks"));
  REQUIRE(mcp::sdk::isValidExtensionIdentifier("com.example/ext"));
  REQUIRE_FALSE(mcp::sdk::isValidExtensionIdentifier("tasks"));
  REQUIRE_FALSE(mcp::sdk::isValidExtensionIdentifier("/tasks"));
  REQUIRE_FALSE(mcp::sdk::isValidExtensionIdentifier(""));
}

TEST_CASE("Meta accessors read valid fields and tolerate malformed input", "[sdk][meta]")
{
  jsoncons::json meta = jsoncons::json::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  meta["io.modelcontextprotocol/clientCapabilities"] = jsoncons::json::object();
  meta["io.modelcontextprotocol/clientInfo"] = jsoncons::json::object();
  meta["io.modelcontextprotocol/logLevel"] = "debug";
  meta["io.modelcontextprotocol/subscriptionId"] = "sub-1";

  REQUIRE(mcp::sdk::hasRequiredRequestMeta(meta));
  REQUIRE(mcp::sdk::getMetaProtocolVersion(meta) == std::string("2026-07-28"));
  REQUIRE(mcp::sdk::getMetaClientCapabilities(meta).has_value());
  REQUIRE(mcp::sdk::getMetaClientInfo(meta).has_value());
  REQUIRE(mcp::sdk::getMetaLogLevel(meta) == std::string("debug"));
  REQUIRE(mcp::sdk::getMetaSubscriptionId(meta) == std::string("sub-1"));
  REQUIRE_FALSE(mcp::sdk::getMetaServerInfo(meta).has_value());

  // Missing required fields.
  jsoncons::json emptyMeta = jsoncons::json::object();
  REQUIRE_FALSE(mcp::sdk::hasRequiredRequestMeta(emptyMeta));

  // Wrong types and non-object meta are rejected safely.
  jsoncons::json malformed = jsoncons::json::object();
  malformed["io.modelcontextprotocol/protocolVersion"] = 42;
  malformed["io.modelcontextprotocol/clientCapabilities"] = "nope";
  REQUIRE_FALSE(mcp::sdk::hasRequiredRequestMeta(malformed));
  REQUIRE_FALSE(mcp::sdk::getMetaProtocolVersion(malformed).has_value());
  REQUIRE_FALSE(mcp::sdk::getMetaClientCapabilities(malformed).has_value());

  const jsoncons::json scalar = jsoncons::json::array();
  REQUIRE_FALSE(mcp::sdk::getMetaProtocolVersion(scalar).has_value());
  REQUIRE_FALSE(mcp::sdk::hasRequiredRequestMeta(scalar));
}

TEST_CASE("setMetaValue writes into object meta and ignores non-objects", "[sdk][meta]")
{
  jsoncons::json meta = jsoncons::json::object();
  mcp::sdk::setMetaValue(meta, mcp::sdk::kMetaServerInfoKey, jsoncons::json::object());
  REQUIRE(meta.contains("io.modelcontextprotocol/serverInfo"));

  jsoncons::json notObject = jsoncons::json::array();
  mcp::sdk::setMetaValue(notObject, mcp::sdk::kMetaServerInfoKey, jsoncons::json::object());
  REQUIRE_FALSE(notObject.is_object());
}

TEST_CASE("Protocol version constants are distinct", "[sdk][version]")
{
  // All protocol version constants should be different
  REQUIRE(mcp::kLatestProtocolVersion != mcp::kFallbackProtocolVersion);
  REQUIRE(mcp::kLatestProtocolVersion != mcp::kStableProtocolVersion);
  REQUIRE(mcp::kStableProtocolVersion != mcp::kFallbackProtocolVersion);
  REQUIRE(mcp::kStableProtocolVersion != mcp::kLegacyProtocolVersion);
  REQUIRE(mcp::kFallbackProtocolVersion != mcp::kLegacyProtocolVersion);
  REQUIRE(mcp::kLatestProtocolVersion != mcp::kLegacyProtocolVersion);
}

TEST_CASE("JSON-RPC version constant format", "[sdk][version]")
{
  // Verify JSON-RPC version is 2.0
  REQUIRE(mcp::kJsonRpcVersion == "2.0");
}

// NOLINTEND(readability-function-cognitive-complexity)
