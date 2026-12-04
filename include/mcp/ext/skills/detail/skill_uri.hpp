#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mcp::ext::skills::detail
{

// URI, encoding and byte helpers shared by the Skills catalog, server and
// client. Internal: not part of the supported API.

auto isValidUtf8(std::string_view text) noexcept -> bool;

/// Code points of valid UTF-8 @p text.
auto countCodePoints(std::string_view text) noexcept -> std::size_t;

/// encodeURIComponent: keeps `A-Za-z0-9-_.!~*'()`, escapes every other byte.
auto percentEncodeComponent(std::string_view text) -> std::string;

/// One path segment as WHATWG URL serialises it, with `%`, `/` and `\`
/// escaped too, and `.` / `..` written as `%2E` / `%2E%2E`.
auto percentEncodePathSegment(std::string_view segment) -> std::string;

/// Decodes every valid `%XX` escape; a `%` not followed by two hex digits
/// stays as it is.
auto percentDecode(std::string_view text) -> std::string;

/// `skill://` + encoded authority (first segment) + `/`-joined encoded segments.
auto skillUriFor(const std::vector<std::string> &segments) -> std::string;

/// Splits @p path at `/` (empty segments kept).
auto splitPath(std::string_view path) -> std::vector<std::string>;

/// True when a single decoded path segment is safe across POSIX and Windows:
/// non-empty valid UTF-8, not `.` or `..`, no `/`, `\`, `:` or NUL, not
/// ending in `.` or space, and not a reserved Windows device name (with or
/// without extension).
auto isSafePathSegment(std::string_view segment) -> bool;

/// True when @p path is a non-empty `/`-separated relative path whose every
/// segment satisfies isSafePathSegment().
auto isSafeRelativePath(std::string_view path) -> bool;

/// Canonical form of @p uri after decoding percent-escapes in each segment
/// exactly once and verifying scheme, absence of `?`/`#`, and
/// isSafePathSegment() on every segment; std::nullopt when invalid.
auto canonicalizeUri(std::string_view uri) -> std::optional<std::string>;

/// Decoded relative path segments of @p uri strictly below @p rootUri after
/// single-pass percent decoding and segment validation; std::nullopt when
/// either URI is invalid or @p uri is not strictly inside @p rootUri.
auto relativeSegmentsBelow(std::string_view rootUri, std::string_view uri) -> std::optional<std::vector<std::string>>;

/// True when @p childUri is a direct child (exactly one safe segment below)
/// of directory @p directoryUri.
auto isDirectChildOf(std::string_view directoryUri, std::string_view childUri) -> bool;

/// The skill root of a `.../SKILL.md` URI (no trailing slash); std::nullopt
/// when @p skillMarkdownUri is not one, carries a query or fragment, or
/// contains any unsafe path segment.
auto skillRootUri(std::string_view skillMarkdownUri) -> std::optional<std::string>;

/// The decoded last segment of directory URI @p rootUri.
auto lastSegmentOf(std::string_view rootUri) -> std::string;

/// True when @p uri is strictly below @p rootUri and every segment (decoded
/// once) satisfies isSafePathSegment().
auto isWithinRoot(std::string_view rootUri, std::string_view uri) -> bool;

/// The one spelling every percent-encoding of a file URI below @p rootUri
/// shares (`Q&A.md`, `Q%26A.md`); @p uri itself when it is not below it.
auto fileKey(std::string_view rootUri, std::string_view uri) -> std::string;
/// Standard base64 (RFC 4648 section 4), padded or not; std::nullopt for
/// any other character or a bad length.
auto decodeStandardBase64(std::string_view text) -> std::optional<std::string>;

/// The MIME type of a file name by extension; `application/octet-stream`
/// when unknown.
auto mimeTypeFor(std::string_view fileName) -> std::string;

/// Opaque, URL-safe pagination cursor meaning "after @p uri".
auto encodeCursor(std::string_view uri) -> std::string;

/// The URI a cursor points after; std::nullopt when it is not one of ours.
auto decodeCursor(std::string_view cursor) -> std::optional<std::string>;

}  // namespace mcp::ext::skills::detail
