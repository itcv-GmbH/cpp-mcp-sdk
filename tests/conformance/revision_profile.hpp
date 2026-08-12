// Revision/transport profile model for the parametric compatibility matrix.
//
// This header is the single source of truth for the R2 version-matrix
// harness: which protocol revisions exist, which transports each revision
// may use, what protocol-surface deltas each revision introduced, and how
// the 45 client/server pair lanes are derived deterministically from that
// data. Product behavior is deliberately out of scope here; the harness
// consumes these profiles to compute lanes and expectations.
//
// The profiles mirror the migration plan's revision table:
//   - 2024-11-05: base lifecycle; stdio + legacy HTTP+SSE.
//   - 2025-03-26: Streamable HTTP appears (MCP-Protocol-Version header not
//     yet normative); JSON-RPC batching defined (removed in 2025-06-18).
//   - 2025-06-18: MCP-Protocol-Version header MUST be carried by clients.
//   - 2025-11-25: SSE event-id resumability (Last-Event-ID) added.
//   - 2026-07-28: stateless core (modern era).
//
// Pinned references: .docs/requirements/mcp-spec-2026-07-28/ and
// .docs/requirements/mcp-spec-2025-11-25/.
//
// NOTE: this header is C++17 (the project standard). No C++20 constructs.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mcp::test::matrix
{

enum class ProtocolEra
{
  kLegacy,
  kModern,
};

/// Per-revision spec facts. Every delta in the migration plan's revision
/// table is expressed as data here so per-revision behavior stays data,
/// not special cases in the driver.
struct RevisionProfile
{
  std::string_view id;
  ProtocolEra era;
  /// Chronological order (0 == oldest). Used for deterministic ordering.
  std::size_t rank;
  /// Spec defined JSON-RPC batching in this revision. The SDK never
  /// implemented batch parsing; lanes assert single-message enforcement
  /// regardless of revision.
  bool jsonRpcBatching;
  /// MCP-Protocol-Version header exists in this revision (Streamable HTTP).
  bool versionHeaderDefined;
  /// MCP-Protocol-Version header is MUST-carry (Streamable HTTP).
  bool versionHeaderRequired;
  /// SSE event-id resumability (Last-Event-ID) exists in this revision.
  bool sseResumability;
  /// Mcp-Session-Id sessions exist in this revision (removed 2026-07-28).
  bool sessionful;
  /// Stateless core: no initialize handshake, per-request _meta.
  bool stateless;
};

inline constexpr std::array<RevisionProfile, 5> kRevisionProfiles = {{
  // id           era      rank  batch  vhdr     vhdrReq  sseResume sessionful stateless
  {"2024-11-05", ProtocolEra::kLegacy, 0, false, false, false, false, true, false},
  {"2025-03-26", ProtocolEra::kLegacy, 1, true, true, false, false, true, false},
  {"2025-06-18", ProtocolEra::kLegacy, 2, false, true, true, false, true, false},
  {"2025-11-25", ProtocolEra::kLegacy, 3, false, true, true, true, true, false},
  {"2026-07-28", ProtocolEra::kModern, 4, false, true, true, false, false, true},
}};

/// Wire id of the modern-era revision (era == kModern). The harness arms
/// modern assertions only when the SDK itself re-targets this revision.
inline constexpr std::string_view kModernRevisionId = "2026-07-28";

[[nodiscard]] constexpr auto findRevision(std::string_view id) -> const RevisionProfile &
{
  for (const auto &profile : kRevisionProfiles)
  {
    if (profile.id == id)
    {
      return profile;
    }
  }
  // Unreachable at runtime: callers only pass ids present in
  // kRevisionProfiles. Compile-time evaluation would reject a bad id.
  return kRevisionProfiles[0];  // LCOV_EXCL_LINE: unreachable safety fallback
}

/// Transport availability model: which revision ids a transport can carry.
/// Pointer+size instead of std::span (project is C++17).
struct TransportProfile
{
  std::string_view id;
  const std::string_view *revisions;
  std::size_t revisionCount;
};

inline constexpr std::string_view kStdioRevisionIds[] = {
  "2024-11-05",
  "2025-03-26",
  "2025-06-18",
  "2025-11-25",
  "2026-07-28",
};

inline constexpr std::string_view kStreamableHttpRevisionIds[] = {
  "2025-03-26",
  "2025-06-18",
  "2025-11-25",
  "2026-07-28",
};

inline constexpr std::string_view kHttpSseRevisionIds[] = {
  "2024-11-05",
  "2025-03-26",
};

inline constexpr std::array<TransportProfile, 3> kTransportProfiles = {{
  // Transport ordering is part of the deterministic lane ordering contract.
  {"stdio", kStdioRevisionIds, 5},
  {"streamable_http", kStreamableHttpRevisionIds, 4},
  {"http_sse", kHttpSseRevisionIds, 2},
}};

/// Expected outcome of a client/server pair lane, derived exclusively from
/// the era-pair classification (per the spec interop matrix):
///   legacy client / legacy server -> initialize handshake interop.
///   modern client / legacy server -> server/discover probe, then fall back
///     to initialize (any non-modern error identifies a legacy server).
///   legacy client / modern server -> explicit UnsupportedProtocolVersionError
///     (-32022); this is the matrix's "incompatible negotiation" and must
///     have a defined outcome rather than vanish.
///   modern client / modern server -> stateless interop, no initialize.
enum class LaneExpectation
{
  kLegacyInterop,
  kDiscoverAndFallback,
  kUnsupportedVersion,
  kStatelessInterop,
};

struct Lane
{
  std::string_view transport;
  std::string_view clientRevision;
  std::string_view serverRevision;
  ProtocolEra clientEra;
  ProtocolEra serverEra;
  LaneExpectation expectation;
  /// Deterministic ordinal 0..(kLaneCount-1); part of the ordering contract.
  std::size_t index;
};

[[nodiscard]] constexpr auto expectationFor(ProtocolEra clientEra, ProtocolEra serverEra) noexcept -> LaneExpectation
{
  if (clientEra == ProtocolEra::kLegacy && serverEra == ProtocolEra::kLegacy)
  {
    return LaneExpectation::kLegacyInterop;
  }
  if (clientEra == ProtocolEra::kModern && serverEra == ProtocolEra::kLegacy)
  {
    return LaneExpectation::kDiscoverAndFallback;
  }
  if (clientEra == ProtocolEra::kLegacy && serverEra == ProtocolEra::kModern)
  {
    return LaneExpectation::kUnsupportedVersion;
  }
  return LaneExpectation::kStatelessInterop;
}

[[nodiscard]] constexpr auto computeLaneCount() noexcept -> std::size_t
{
  std::size_t total = 0;
  for (const auto &transport : kTransportProfiles)
  {
    total += transport.revisionCount * transport.revisionCount;
  }
  return total;
}

/// Exactly 45 lanes: stdio 5x5 + Streamable HTTP 4x4 + legacy HTTP+SSE 2x2.
inline constexpr std::size_t kLaneCount = computeLaneCount();
static_assert(kLaneCount == 45, "revision matrix must contain exactly 45 pair lanes (5x5 + 4x4 + 2x2)");

[[nodiscard]] constexpr auto makeLanes() -> std::array<Lane, kLaneCount>
{
  std::array<Lane, kLaneCount> lanes {};
  std::size_t index = 0;
  for (const auto &transport : kTransportProfiles)
  {
    for (std::size_t client = 0; client < transport.revisionCount; ++client)
    {
      for (std::size_t server = 0; server < transport.revisionCount; ++server)
      {
        const std::string_view clientRevision = transport.revisions[client];
        const std::string_view serverRevision = transport.revisions[server];
        lanes[index] = Lane {
          transport.id,
          clientRevision,
          serverRevision,
          findRevision(clientRevision).era,
          findRevision(serverRevision).era,
          expectationFor(findRevision(clientRevision).era, findRevision(serverRevision).era),
          index,
        };
        ++index;
      }
    }
  }
  return lanes;
}

/// Deterministic lane table (see Lane::index for ordering).
inline constexpr std::array<Lane, kLaneCount> kMatrixLanes = makeLanes();

[[nodiscard]] inline auto laneId(const Lane &lane) -> std::string
{
  std::string id;
  id.reserve(lane.transport.size() + lane.clientRevision.size() + lane.serverRevision.size() + 6);
  id.append(lane.transport);
  id.push_back('/');
  id.append(lane.clientRevision);
  id.append("_x_");
  id.append(lane.serverRevision);
  return id;
}

[[nodiscard]] inline auto findLane(std::string_view transport, std::string_view clientRevision, std::string_view serverRevision) -> const Lane &
{
  for (const auto &lane : kMatrixLanes)
  {
    if (lane.transport == transport && lane.clientRevision == clientRevision && lane.serverRevision == serverRevision)
    {
      return lane;
    }
  }
  return kMatrixLanes[0];  // LCOV_EXCL_LINE: unreachable for valid profile data
}

/// Conformance mirror of the SDK's server-side version selection rule
/// (src/lifecycle/session.cpp, selectServerProtocolVersion): accept the
/// client's proposal when the server supports it, otherwise negotiate the
/// newest revision the server supports. Lanes assert that the observable
/// negotiated version matches this rule for every era pair; when the modern
/// stateless dispatch lands and changes the rule, this mirror is the single
/// place the matrix updates.
[[nodiscard]] inline auto expectedNegotiatedProtocolVersion(std::string_view clientProposed, const std::vector<std::string> &serverSupported) -> std::optional<std::string>
{
  for (const auto &supported : serverSupported)
  {
    if (supported == clientProposed)
    {
      return std::string(clientProposed);
    }
  }
  if (serverSupported.empty())
  {
    return std::nullopt;
  }
  return *std::max_element(serverSupported.begin(), serverSupported.end());
}

}  // namespace mcp::test::matrix
