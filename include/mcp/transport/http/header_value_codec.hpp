#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/detail/ascii.hpp>
#include <mcp/transport/http/header_utils.hpp>

namespace mcp::transport::http
{

/// Base64 sentinel markers (SEP-2243). Case-sensitive: the prefix and suffix
/// MUST appear exactly as shown (lowercase).
inline constexpr std::string_view kBase64SentinelPrefix = "=?base64?";
inline constexpr std::string_view kBase64SentinelSuffix = "?=";

/// Reports whether `text` matches the Base64 sentinel pattern: starts with
/// `=?base64?` and ends with `?=`.
inline auto isBase64SentinelEncoded(std::string_view text) noexcept -> bool
{
  return text.size() >= kBase64SentinelPrefix.size() + kBase64SentinelSuffix.size() && text.compare(0U, kBase64SentinelPrefix.size(), kBase64SentinelPrefix) == 0
    && text.compare(text.size() - kBase64SentinelSuffix.size(), kBase64SentinelSuffix.size(), kBase64SentinelSuffix) == 0;
}

/// RFC 9110 field-name token character check (1*tchar).
/// tchar = "!" / "#" / "$" / "%" / "&" / "'" / "*" / "+" / "-" / "." / "^" /
///         "_" / "`" / "|" / "~" / DIGIT / ALPHA
inline auto isHeaderTokenCharacter(char character) noexcept -> bool
{
  const auto byte = static_cast<unsigned char>(character);
  return std::isalnum(byte) != 0 || std::string_view("!#$%&'*+-.^_`|~").find(character) != std::string_view::npos;
}

/// RFC 9110 field-name token syntax: one or more tchar, no empty names.
inline auto isAsciiToken(std::string_view text) noexcept -> bool
{
  return !text.empty() && std::all_of(text.begin(), text.end(), isHeaderTokenCharacter);
}

/// Reports whether a value can be carried as a plain ASCII header value per
/// the 2026-07-28 value encoding rules: only HTAB, SP, and visible ASCII
/// (0x21-0x7E), no leading/trailing SP or HTAB, and not shaped like the
/// Base64 sentinel (which would be ambiguous with an encoded value).
inline auto isMcpHeaderValueSafe(std::string_view value) noexcept -> bool
{
  if (isBase64SentinelEncoded(value))
  {
    return false;
  }

  if (value.empty())
  {
    return true;
  }

  const auto isFieldText = [](char character) -> bool
  {
    const auto byte = static_cast<unsigned char>(character);
    return byte == static_cast<unsigned char>('\t') || (byte >= static_cast<unsigned char>(' ') && byte <= static_cast<unsigned char>('~'));
  };
  if (!std::all_of(value.begin(), value.end(), isFieldText))
  {
    return false;
  }

  const auto isOuterWhitespace = [](char character) -> bool { return character == ' ' || character == '\t'; };
  return !isOuterWhitespace(value.front()) && !isOuterWhitespace(value.back());
}

namespace detail
{

inline constexpr std::size_t kBase64AlphabetSize = 64U;
inline constexpr std::size_t kBase64DecodeTableSize = 256U;
inline constexpr std::uint32_t kBase64Mask = 0x3FU;
inline constexpr std::uint32_t kBase64Shift18 = 18U;
inline constexpr std::uint32_t kBase64Shift12 = 12U;
inline constexpr std::uint32_t kBase64Shift6 = 6U;
inline constexpr std::uint32_t kByteShift16 = 16U;
inline constexpr std::uint32_t kByteShift8 = 8U;
inline constexpr std::uint32_t kByteMask = 0xFFU;
inline constexpr std::uint32_t kLowFourBitMask = 0x0FU;
inline constexpr std::uint32_t kLowTwoBitMask = 0x03U;

inline auto base64Alphabet() -> const std::array<char, kBase64AlphabetSize> &
{
  static constexpr std::array<char, kBase64AlphabetSize> kAlphabet = []() -> std::array<char, kBase64AlphabetSize>
  {
    std::array<char, kBase64AlphabetSize> table {};
    constexpr std::string_view characters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (std::size_t index = 0U; index < characters.size(); ++index)
    {
      table[index] = characters[index];  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    }
    return table;
  }();
  return kAlphabet;
}

inline auto base64DecodeTable() -> const std::array<std::int8_t, kBase64DecodeTableSize> &
{
  static const std::array<std::int8_t, kBase64DecodeTableSize> kTable = []() -> std::array<std::int8_t, kBase64DecodeTableSize>
  {
    std::array<std::int8_t, kBase64DecodeTableSize> table {};
    table.fill(-1);
    const auto &alphabet = base64Alphabet();
    for (std::size_t index = 0; index < alphabet.size(); ++index)
    {
      table[static_cast<unsigned char>(alphabet[index])] = static_cast<std::int8_t>(index);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    }
    return table;
  }();
  return kTable;
}

inline auto decodeBase64Character(const std::array<std::int8_t, kBase64DecodeTableSize> &table, char character) -> std::uint32_t
{
  const auto byte = static_cast<unsigned char>(character);
  return static_cast<std::uint32_t>(static_cast<std::uint8_t>(table[byte]));  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
}

inline auto decodedBase64Size(std::size_t dataLength) noexcept -> std::size_t
{
  std::size_t size = (dataLength / 4U) * 3U;
  if (dataLength % 4U == 2U)
  {
    ++size;
  }
  else if (dataLength % 4U == 3U)
  {
    size += 2U;
  }
  return size;
}

}  // namespace detail

/// Standard Base64 (RFC 4648 section 4) encoder, with padding.
inline auto encodeBase64(std::string_view bytes) -> std::string
{
  const auto &alphabet = detail::base64Alphabet();
  std::string encoded;
  encoded.reserve(((bytes.size() + 2U) / 3U) * 4U);

  std::size_t index = 0U;
  while (index + 3U <= bytes.size())
  {
    const std::uint32_t triple = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index])) << detail::kByteShift16)
      | (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index + 1U])) << detail::kByteShift8)
      | static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index + 2U]));
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift18) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift12) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift6) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back(alphabet[triple & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    index += 3U;
  }

  const std::size_t remaining = bytes.size() - index;
  if (remaining == 1U)
  {
    const std::uint32_t triple = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index])) << detail::kByteShift16;
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift18) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift12) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.append("==");
  }
  else if (remaining == 2U)
  {
    const std::uint32_t triple = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index])) << detail::kByteShift16)
      | (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index + 1U])) << detail::kByteShift8);
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift18) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift12) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back(alphabet[(triple >> detail::kBase64Shift6) & detail::kBase64Mask]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    encoded.push_back('=');
  }

  return encoded;
}

/// Strict standard Base64 (RFC 4648 section 4) decoder. Padded and unpadded
/// inputs are accepted; anything else (bad alphabet, misplaced padding,
/// length modulo 4 equal to 1, or non-canonical trailing bits) yields
/// std::nullopt.
inline auto decodeBase64(std::string_view text) -> std::optional<std::string>
{
  if (text.empty())
  {
    return std::string {};
  }

  const std::size_t firstPadding = text.find('=');
  const std::size_t dataLength = firstPadding == std::string_view::npos ? text.size() : firstPadding;
  const std::size_t suppliedPadding = text.size() - dataLength;
  if (suppliedPadding > 2U || (suppliedPadding != 0U && text.size() % 4U != 0U) || dataLength % 4U == 1U)
  {
    return std::nullopt;
  }

  const auto &decodeTable = detail::base64DecodeTable();
  const auto isBase64Character = [&decodeTable](char character) -> bool
  { return decodeTable[static_cast<unsigned char>(character)] >= 0; };  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
  const std::string_view data = text.substr(0U, dataLength);
  const std::string_view padding = text.substr(dataLength);
  if (!std::all_of(data.begin(), data.end(), isBase64Character) || !std::all_of(padding.begin(), padding.end(), [](char character) -> bool { return character == '='; }))
  {
    return std::nullopt;
  }

  const std::size_t requiredPadding = (4U - (dataLength % 4U)) % 4U;
  if (suppliedPadding != 0U && suppliedPadding != requiredPadding)
  {
    return std::nullopt;
  }

  std::string decoded;
  decoded.reserve(detail::decodedBase64Size(dataLength));
  std::size_t index = 0U;
  while (index + 4U <= dataLength)
  {
    const std::uint32_t quad = (detail::decodeBase64Character(decodeTable, text[index]) << detail::kBase64Shift18)
      | (detail::decodeBase64Character(decodeTable, text[index + 1U]) << detail::kBase64Shift12)
      | (detail::decodeBase64Character(decodeTable, text[index + 2U]) << detail::kBase64Shift6) | detail::decodeBase64Character(decodeTable, text[index + 3U]);
    decoded.push_back(static_cast<char>((quad >> detail::kByteShift16) & detail::kByteMask));
    decoded.push_back(static_cast<char>((quad >> detail::kByteShift8) & detail::kByteMask));
    decoded.push_back(static_cast<char>(quad & detail::kByteMask));
    index += 4U;
  }

  const std::size_t remainder = dataLength - index;
  if (remainder == 2U)
  {
    const std::uint32_t first = detail::decodeBase64Character(decodeTable, text[index]);
    const std::uint32_t second = detail::decodeBase64Character(decodeTable, text[index + 1U]);
    if ((second & detail::kLowFourBitMask) != 0U)
    {
      return std::nullopt;
    }
    decoded.push_back(static_cast<char>((first << 2U) | (second >> 4U)));
  }
  else if (remainder == 3U)
  {
    const std::uint32_t first = detail::decodeBase64Character(decodeTable, text[index]);
    const std::uint32_t second = detail::decodeBase64Character(decodeTable, text[index + 1U]);
    const std::uint32_t third = detail::decodeBase64Character(decodeTable, text[index + 2U]);
    if ((third & detail::kLowTwoBitMask) != 0U)
    {
      return std::nullopt;
    }
    decoded.push_back(static_cast<char>((first << 2U) | (second >> 4U)));
    decoded.push_back(static_cast<char>(((second & detail::kLowFourBitMask) << 4U) | (third >> 2U)));
  }

  return decoded;
}

/// Encodes a value for use in an `Mcp-Name` or `Mcp-Param-{name}` header per
/// the 2026-07-28 value encoding rules: values that are not safe as plain
/// ASCII (or that merely look like the sentinel pattern) are carried as
/// `=?base64?{Base64EncodedValue}?=`.
inline auto encodeMcpHeaderValue(std::string_view value) -> std::string
{
  if (isMcpHeaderValueSafe(value))
  {
    return std::string(value);
  }

  const std::string payload = encodeBase64(value);
  std::string encoded;
  encoded.reserve(kBase64SentinelPrefix.size() + payload.size() + kBase64SentinelSuffix.size());
  encoded.append(kBase64SentinelPrefix);
  encoded.append(payload);
  encoded.append(kBase64SentinelSuffix);
  return encoded;
}

/// Decodes a header value for comparison against the request body per the
/// 2026-07-28 server validation rules: sentinel-encoded values are
/// Base64-decoded; plain values are returned unchanged. Returns std::nullopt
/// when a sentinel-shaped value has a malformed Base64 payload.
inline auto decodeMcpHeaderValue(std::string_view value) -> std::optional<std::string>
{
  if (!isBase64SentinelEncoded(value))
  {
    return std::string(value);
  }

  const std::size_t payloadStart = kBase64SentinelPrefix.size();
  const std::size_t payloadSize = value.size() - payloadStart - kBase64SentinelSuffix.size();
  return decodeBase64(value.substr(payloadStart, payloadSize));
}

/// Reports whether a header value is acceptable on the wire per the 2026-07-28
/// rules: either a safe plain ASCII value (not sentinel-shaped) or a
/// well-formed Base64 sentinel. Servers use this to reject headers that
/// contain invalid characters without decoding them.
inline auto isValidMcpHeaderValue(std::string_view value) noexcept -> bool
{
  if (!isBase64SentinelEncoded(value))
  {
    return isMcpHeaderValueSafe(value);
  }

  const std::size_t payloadStart = kBase64SentinelPrefix.size();
  const std::size_t payloadSize = value.size() - payloadStart - kBase64SentinelSuffix.size();
  return decodeBase64(value.substr(payloadStart, payloadSize)).has_value();
}

/// Builds the full header name for an annotated tool parameter:
/// `Mcp-Param-{name}`.
inline auto makeMcpParamHeaderName(std::string_view name) -> std::string
{
  std::string headerName;
  headerName.reserve(kHeaderMcpParamNamePrefix.size() + name.size());
  headerName.append(kHeaderMcpParamNamePrefix);
  headerName.append(name);
  return headerName;
}

/// Strips the case-insensitive `Mcp-Param-` prefix from a header name.
/// Returns std::nullopt when the name is not a parameter header.
inline auto extractMcpParamHeaderSuffix(std::string_view headerName) noexcept -> std::optional<std::string_view>
{
  if (headerName.size() <= kHeaderMcpParamNamePrefix.size()
      || !mcp::detail::equalsIgnoreCaseAscii(headerName.substr(0U, kHeaderMcpParamNamePrefix.size()), kHeaderMcpParamNamePrefix))
  {
    return std::nullopt;
  }

  return headerName.substr(kHeaderMcpParamNamePrefix.size());
}

}  // namespace mcp::transport::http
