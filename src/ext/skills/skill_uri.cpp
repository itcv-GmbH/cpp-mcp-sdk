#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/skills/detail/skill_uri.hpp"

#include "mcp/detail/ascii.hpp"
#include "mcp/detail/base64url.hpp"
#include "mcp/ext/skills/constants.hpp"
namespace mcp::ext::skills::detail
{

static constexpr unsigned char kAsciiLimit = 0x80U;
static constexpr unsigned char kContinuationMask = 0xC0U;
static constexpr unsigned char kContinuationTag = 0x80U;
static constexpr unsigned char kContinuationPayload = 0x3FU;
static constexpr unsigned char kTwoByteMask = 0xE0U;
static constexpr unsigned char kTwoByteTag = 0xC0U;
static constexpr unsigned char kTwoBytePayload = 0x1FU;
static constexpr unsigned char kThreeByteMask = 0xF0U;
static constexpr unsigned char kThreeByteTag = 0xE0U;
static constexpr unsigned char kThreeBytePayload = 0x0FU;
static constexpr unsigned char kFourByteMask = 0xF8U;
static constexpr unsigned char kFourByteTag = 0xF0U;
static constexpr unsigned char kFourBytePayload = 0x07U;
static constexpr std::uint32_t kContinuationBits = 6U;
static constexpr std::size_t kTwoBytes = 2;
static constexpr std::size_t kThreeBytes = 3;
static constexpr std::size_t kFourBytes = 4;
static constexpr std::uint32_t kMinimumTwoByte = 0x80U;
static constexpr std::uint32_t kMinimumThreeByte = 0x800U;
static constexpr std::uint32_t kMinimumFourByte = 0x10000U;
static constexpr std::uint32_t kMaximumCodePoint = 0x10FFFFU;
static constexpr std::uint32_t kSurrogateFirst = 0xD800U;
static constexpr std::uint32_t kSurrogateLast = 0xDFFFU;
static constexpr unsigned kNibbleBits = 4U;
static constexpr unsigned kNibbleMask = 0x0FU;
static constexpr int kHexLetterOffset = 10;
static constexpr std::size_t kEscapeLength = 3;
static constexpr std::string_view kUpperHexDigits = "0123456789ABCDEF";
static constexpr std::string_view kCursorPrefix = "after:";

/// Reserved DOS device names, lowercase (Win32 "Naming Files, Paths, and
/// Namespaces"; Windows also takes the superscript digits one to three,
/// UTF-8 C2 B9, C2 B2 and C2 B3, in COM and LPT names), and the console
/// names CreateFile opens.
static constexpr std::array<std::string_view, 30> kDosDeviceNames = {
  "con",         "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",        "com8",        "com9",        "com\xC2\xB9", "com\xC2\xB2",
  "com\xC2\xB3", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9", "lpt\xC2\xB9", "lpt\xC2\xB2", "lpt\xC2\xB3", "conin$",      "conout$",
};
struct Utf8Lead
{
  std::size_t width = 0;
  std::uint32_t payload = 0;
  std::uint32_t minimum = 0;
};

static auto decodeLead(unsigned char lead) noexcept -> std::optional<Utf8Lead>
{
  if ((lead & kTwoByteMask) == kTwoByteTag)
  {
    return Utf8Lead {kTwoBytes, static_cast<std::uint32_t>(lead & kTwoBytePayload), kMinimumTwoByte};
  }
  if ((lead & kThreeByteMask) == kThreeByteTag)
  {
    return Utf8Lead {kThreeBytes, static_cast<std::uint32_t>(lead & kThreeBytePayload), kMinimumThreeByte};
  }
  if ((lead & kFourByteMask) == kFourByteTag)
  {
    return Utf8Lead {kFourBytes, static_cast<std::uint32_t>(lead & kFourBytePayload), kMinimumFourByte};
  }
  return std::nullopt;
}

auto isValidUtf8(std::string_view text) noexcept -> bool
{
  std::size_t index = 0;
  while (index < text.size())
  {
    const auto lead = static_cast<unsigned char>(text[index]);
    if (lead < kAsciiLimit)
    {
      ++index;
      continue;
    }

    const std::optional<Utf8Lead> decoded = decodeLead(lead);
    if (!decoded.has_value() || index + decoded->width > text.size())
    {
      return false;
    }

    std::uint32_t codePoint = decoded->payload;
    for (std::size_t offset = 1; offset < decoded->width; ++offset)
    {
      const auto next = static_cast<unsigned char>(text[index + offset]);
      if ((next & kContinuationMask) != kContinuationTag)
      {
        return false;
      }
      codePoint = (codePoint << kContinuationBits) | static_cast<std::uint32_t>(next & kContinuationPayload);
    }

    if (codePoint < decoded->minimum || codePoint > kMaximumCodePoint || (codePoint >= kSurrogateFirst && codePoint <= kSurrogateLast))
    {
      return false;
    }
    index += decoded->width;
  }
  return true;
}

auto countCodePoints(std::string_view text) noexcept -> std::size_t
{
  return static_cast<std::size_t>(
    std::count_if(text.begin(), text.end(), [](char character) -> bool { return (static_cast<unsigned char>(character) & kContinuationMask) != kContinuationTag; }));
}

static auto appendEscape(std::string &out, unsigned char byte) -> void
{
  const auto value = static_cast<unsigned>(byte);
  out.push_back('%');
  out.push_back(kUpperHexDigits[(value >> kNibbleBits) & kNibbleMask]);
  out.push_back(kUpperHexDigits[value & kNibbleMask]);
}

static auto isAsciiAlphanumeric(unsigned char byte) noexcept -> bool
{
  return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
}

auto percentEncodeComponent(std::string_view text) -> std::string
{
  static constexpr std::string_view kUnreserved = "-_.!~*'()";
  std::string out;
  out.reserve(text.size());
  for (const char character : text)
  {
    const auto byte = static_cast<unsigned char>(character);
    if (isAsciiAlphanumeric(byte) || kUnreserved.find(character) != std::string_view::npos)
    {
      out.push_back(character);
    }
    else
    {
      appendEscape(out, byte);
    }
  }
  return out;
}

auto percentEncodePathSegment(std::string_view segment) -> std::string
{
  if (segment == ".")
  {
    return "%2E";
  }
  if (segment == "..")
  {
    return "%2E%2E";
  }

  // WHATWG URL path percent-encode set (`^` included), plus `%`, `/` and `\`.
  static constexpr std::string_view kKept = "_!$&'()*+,.:;=@[]|~-";
  std::string out;
  out.reserve(segment.size());
  for (const char character : segment)
  {
    const auto byte = static_cast<unsigned char>(character);
    if (isAsciiAlphanumeric(byte) || kKept.find(character) != std::string_view::npos)
    {
      out.push_back(character);
    }
    else
    {
      appendEscape(out, byte);
    }
  }
  return out;
}

static auto hexValue(char character) noexcept -> std::optional<unsigned>
{
  if (character >= '0' && character <= '9')
  {
    return static_cast<unsigned>(character - '0');
  }
  if (character >= 'A' && character <= 'F')
  {
    return static_cast<unsigned>(character - 'A' + kHexLetterOffset);
  }
  if (character >= 'a' && character <= 'f')
  {
    return static_cast<unsigned>(character - 'a' + kHexLetterOffset);
  }
  return std::nullopt;
}

auto percentDecode(std::string_view text) -> std::string
{
  std::string out;
  out.reserve(text.size());
  std::size_t index = 0;
  while (index < text.size())
  {
    if (text[index] == '%' && index + kEscapeLength <= text.size())
    {
      const std::optional<unsigned> high = hexValue(text[index + 1]);
      const std::optional<unsigned> low = hexValue(text[index + 2]);
      if (high.has_value() && low.has_value())
      {
        out.push_back(static_cast<char>((*high << kNibbleBits) | *low));
        index += kEscapeLength;
        continue;
      }
    }
    out.push_back(text[index]);
    ++index;
  }
  return out;
}

auto skillUriFor(const std::vector<std::string> &segments) -> std::string
{
  std::string uri(kSkillUriScheme);
  for (std::size_t index = 0; index < segments.size(); ++index)
  {
    if (index == 0)
    {
      uri += percentEncodeComponent(segments[index]);
      continue;
    }
    uri.push_back('/');
    uri += percentEncodePathSegment(segments[index]);
  }
  return uri;
}

auto splitPath(std::string_view path) -> std::vector<std::string>
{
  std::vector<std::string> segments;
  std::size_t begin = 0;
  while (true)
  {
    const std::size_t end = path.find('/', begin);
    if (end == std::string_view::npos)
    {
      segments.emplace_back(path.substr(begin));
      return segments;
    }
    segments.emplace_back(path.substr(begin, end - begin));
    begin = end + 1;
  }
}

static auto isWindowsSpecialSegment(std::string_view segment) -> bool
{
  if (segment.empty() || segment.back() == '.' || segment.back() == ' ')
  {
    return true;
  }
  std::string_view base = segment.substr(0, segment.find('.'));
  while (!base.empty() && base.back() == ' ')
  {
    base.remove_suffix(1);
  }
  return std::find(kDosDeviceNames.begin(), kDosDeviceNames.end(), mcp::detail::toLowerAscii(base)) != kDosDeviceNames.end();
}

auto isSafePathSegment(std::string_view segment) -> bool
{
  if (segment.empty() || segment == "." || segment == ".." || !isValidUtf8(segment))
  {
    return false;
  }
  if (segment.find('/') != std::string_view::npos || segment.find('\\') != std::string_view::npos || segment.find(':') != std::string_view::npos
      || segment.find('\0') != std::string_view::npos)
  {
    return false;
  }
  return !isWindowsSpecialSegment(segment);
}

auto isSafeRelativePath(std::string_view path) -> bool
{
  if (path.empty())
  {
    return false;
  }
  const std::vector<std::string> segments = splitPath(path);
  return std::all_of(segments.begin(), segments.end(), [](const std::string &segment) -> bool { return isSafePathSegment(segment); });
}

static auto hasScheme(std::string_view uri) -> bool
{
  const std::size_t colon = uri.find(':');
  if (colon == std::string_view::npos || colon == 0 || std::isalpha(static_cast<unsigned char>(uri.front())) == 0)
  {
    return false;
  }
  const std::string_view scheme = uri.substr(0, colon);
  return std::all_of(scheme.begin(),
                     scheme.end(),
                     [](char character) -> bool { return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '+' || character == '.' || character == '-'; });
}

struct ParsedSkillUri
{
  std::string scheme;
  bool hasAuthority = false;
  std::vector<std::string> segments;
};

static auto parseSkillUri(std::string_view uri) -> std::optional<ParsedSkillUri>
{
  if (!hasScheme(uri) || uri.find_first_of("?#") != std::string_view::npos)
  {
    return std::nullopt;
  }

  const std::size_t colon = uri.find(':');
  ParsedSkillUri parsed;
  parsed.scheme = mcp::detail::toLowerAscii(uri.substr(0, colon));
  std::string_view rest = uri.substr(colon + 1);
  if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/')
  {
    parsed.hasAuthority = true;
    rest.remove_prefix(2);
  }
  else if (rest.empty() || rest.front() == '/')
  {
    return std::nullopt;
  }
  if (rest.empty())
  {
    return std::nullopt;
  }

  const std::vector<std::string> rawSegments = splitPath(rest);
  parsed.segments.reserve(rawSegments.size());
  for (const std::string &rawSegment : rawSegments)
  {
    // Percent-encoding is decoded exactly once before every validation/comparison.
    std::string decoded = percentDecode(rawSegment);
    if (!isSafePathSegment(decoded))
    {
      return std::nullopt;
    }
    parsed.segments.push_back(std::move(decoded));
  }
  return parsed;
}

static auto formatCanonicalUri(const ParsedSkillUri &parsed) -> std::string
{
  std::string out = parsed.scheme;
  out.push_back(':');
  if (parsed.hasAuthority)
  {
    out += "//";
  }
  for (std::size_t index = 0; index < parsed.segments.size(); ++index)
  {
    if (index == 0)
    {
      out += parsed.hasAuthority ? percentEncodeComponent(parsed.segments[index]) : percentEncodePathSegment(parsed.segments[index]);
      continue;
    }
    out.push_back('/');
    out += percentEncodePathSegment(parsed.segments[index]);
  }
  return out;
}

auto canonicalizeUri(std::string_view uri) -> std::optional<std::string>
{
  const std::optional<ParsedSkillUri> parsed = parseSkillUri(uri);
  if (!parsed.has_value())
  {
    return std::nullopt;
  }
  return formatCanonicalUri(*parsed);
}

auto relativeSegmentsBelow(std::string_view rootUri, std::string_view uri) -> std::optional<std::vector<std::string>>
{
  const std::optional<ParsedSkillUri> root = parseSkillUri(rootUri);
  const std::optional<ParsedSkillUri> target = parseSkillUri(uri);
  if (!root.has_value() || !target.has_value() || root->scheme != target->scheme || root->hasAuthority != target->hasAuthority || target->segments.size() <= root->segments.size())
  {
    return std::nullopt;
  }
  if (!std::equal(root->segments.begin(), root->segments.end(), target->segments.begin()))
  {
    return std::nullopt;
  }
  return std::vector<std::string>(target->segments.begin() + static_cast<std::ptrdiff_t>(root->segments.size()), target->segments.end());
}

auto isDirectChildOf(std::string_view directoryUri, std::string_view childUri) -> bool
{
  const std::optional<std::vector<std::string>> relative = relativeSegmentsBelow(directoryUri, childUri);
  return relative.has_value() && relative->size() == 1;
}

auto skillRootUri(std::string_view skillMarkdownUri) -> std::optional<std::string>
{
  const std::optional<ParsedSkillUri> parsed = parseSkillUri(skillMarkdownUri);
  if (!parsed.has_value() || parsed->segments.size() < 2 || parsed->segments.back() != kSkillManifestFileName)
  {
    return std::nullopt;
  }
  const std::size_t lastSlash = skillMarkdownUri.rfind('/');
  if (lastSlash == std::string_view::npos)
  {
    return std::nullopt;
  }
  return std::string(skillMarkdownUri.substr(0, lastSlash));
}

auto lastSegmentOf(std::string_view rootUri) -> std::string
{
  const std::size_t slash = rootUri.rfind('/');
  const std::string_view segment = slash == std::string_view::npos ? rootUri : rootUri.substr(slash + 1);
  return percentDecode(segment);
}

auto isWithinRoot(std::string_view rootUri, std::string_view uri) -> bool
{
  return relativeSegmentsBelow(rootUri, uri).has_value();
}

auto fileKey(std::string_view rootUri, std::string_view uri) -> std::string
{
  const std::string_view withoutFragment = uri.substr(0, uri.find('#'));
  if (const std::optional<ParsedSkillUri> parsed = parseSkillUri(withoutFragment); parsed.has_value() && relativeSegmentsBelow(rootUri, withoutFragment).has_value())
  {
    return formatCanonicalUri(*parsed);
  }
  return std::string(withoutFragment);
}

static constexpr std::string_view kBase64Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static constexpr std::size_t kBase64QuantumChars = 4;
static constexpr std::uint32_t kSextetBits = 6U;
static constexpr std::uint32_t kOctetBits = 8U;
static constexpr std::uint32_t kOctetMask = 0xFFU;

auto decodeStandardBase64(std::string_view text) -> std::optional<std::string>
{
  if (text.size() % kBase64QuantumChars == 0 && !text.empty())
  {
    // Strip at most two `=` of the final quantum.
    std::size_t padding = 0;
    while (padding < 2 && !text.empty() && text.back() == '=')
    {
      text.remove_suffix(1);
      ++padding;
    }
  }
  if (text.size() % kBase64QuantumChars == 1)
  {
    return std::nullopt;
  }

  std::string out;
  out.reserve(text.size() * 3 / kBase64QuantumChars);
  std::uint32_t buffer = 0;
  std::uint32_t bits = 0;
  for (const char character : text)
  {
    const std::size_t value = kBase64Alphabet.find(character);
    if (value == std::string_view::npos)
    {
      return std::nullopt;
    }
    buffer = (buffer << kSextetBits) | static_cast<std::uint32_t>(value);
    bits += kSextetBits;
    if (bits >= kOctetBits)
    {
      bits -= kOctetBits;
      out.push_back(static_cast<char>((buffer >> bits) & kOctetMask));
    }
  }

  // Leftover bits of a short final quantum must be zero (canonical encoding).
  if ((buffer & ((1U << bits) - 1U)) != 0U)
  {
    return std::nullopt;
  }
  return out;
}

auto mimeTypeFor(std::string_view fileName) -> std::string
{
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 23> kByExtension = {
    {
      {"md", "text/markdown"}, {"markdown", "text/markdown"}, {"txt", "text/plain"},        {"json", "application/json"}, {"yaml", "application/yaml"}, {"yml", "application/yaml"},
      {"py", "text/x-python"}, {"sh", "application/x-sh"},    {"bash", "application/x-sh"}, {"js", "text/javascript"},    {"mjs", "text/javascript"},   {"ts", "text/typescript"},
      {"html", "text/html"},   {"css", "text/css"},           {"csv", "text/csv"},          {"xml", "application/xml"},   {"svg", "image/svg+xml"},     {"png", "image/png"},
      {"jpg", "image/jpeg"},   {"jpeg", "image/jpeg"},        {"gif", "image/gif"},         {"webp", "image/webp"},       {"pdf", "application/pdf"},
    },
  };

  const std::size_t dot = fileName.rfind('.');
  if (dot == std::string_view::npos || dot == 0)
  {
    return "application/octet-stream";
  }

  std::string extension(fileName.substr(dot + 1));
  std::transform(
    extension.begin(), extension.end(), extension.begin(), [](char character) -> char { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
  // NOLINTNEXTLINE(readability-qualified-auto, llvm-qualified-auto): the iterator is a pointer only on some standard libraries.
  const auto match = std::find_if(kByExtension.begin(), kByExtension.end(), [&extension](const auto &entry) -> bool { return entry.first == extension; });
  return match == kByExtension.end() ? std::string("application/octet-stream") : std::string(match->second);
}

auto encodeCursor(std::string_view uri) -> std::string
{
  std::string payload(kCursorPrefix);
  payload += uri;
  return mcp::detail::encodeBase64UrlNoPad(payload);
}

auto decodeCursor(std::string_view cursor) -> std::optional<std::string>
{
  const std::optional<std::string> decoded = mcp::detail::decodeBase64UrlNoPad(cursor);
  if (!decoded.has_value() || decoded->compare(0, kCursorPrefix.size(), kCursorPrefix) != 0)
  {
    return std::nullopt;
  }
  return decoded->substr(kCursorPrefix.size());
}

}  // namespace mcp::ext::skills::detail
