#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mcp/server/detail/uri_template_matcher.hpp"

namespace mcp::server::detail
{

namespace
{

constexpr int kHexBase = 10;
constexpr unsigned kNibbleShift = 4U;

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

auto isHexDigit(char character) -> bool
{
  return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'F') || (character >= 'a' && character <= 'f');
}

auto hexValue(char character) -> unsigned
{
  if (character >= '0' && character <= '9')
  {
    return static_cast<unsigned>(character - '0');
  }
  if (character >= 'A' && character <= 'F')
  {
    return static_cast<unsigned>(character - 'A' + kHexBase);
  }
  return static_cast<unsigned>(character - 'a' + kHexBase);
}

/// Percent-decode a URI capture. Invalid encodings are left intact (best-effort).
auto percentDecode(std::string_view encoded) -> std::string
{
  std::string decoded;
  decoded.reserve(encoded.size());

  for (std::size_t index = 0; index < encoded.size(); ++index)
  {
    const char character = encoded[index];
    if (character == '%' && index + 2 < encoded.size() && isHexDigit(encoded[index + 1]) && isHexDigit(encoded[index + 2]))
    {
      const unsigned high = hexValue(encoded[index + 1]);
      const unsigned low = hexValue(encoded[index + 2]);
      decoded.push_back(static_cast<char>((high << kNibbleShift) | low));
      index += 2;
      continue;
    }
    decoded.push_back(character);
  }

  return decoded;
}

/// Reject captures that look like path-traversal or absolute filesystem paths.
auto isPathSafeCapture(std::string_view value) -> bool
{
  if (value.empty())
  {
    return true;
  }

  // Absolute paths (Unix or Windows drive)
  if (value.front() == '/' || value.front() == '\\')
  {
    return false;
  }
  if (value.size() >= 2 && std::isalpha(static_cast<unsigned char>(value.front())) != 0 && value[1] == ':')
  {
    return false;
  }

  // Null bytes
  if (value.find('\0') != std::string_view::npos)
  {
    return false;
  }

  // Path segment traversal: any ".." segment
  std::size_t begin = 0;
  while (begin <= value.size())
  {
    std::size_t end = value.find_first_of("/\\", begin);
    if (end == std::string_view::npos)
    {
      end = value.size();
    }
    const std::string_view segment = value.substr(begin, end - begin);
    if (segment == "..")
    {
      return false;
    }
    if (end == value.size())
    {
      break;
    }
    begin = end + 1;
  }

  return true;
}

struct TemplateSegment
{
  enum class Kind : std::uint8_t
  {
    kLiteral,
    kSimpleVar,  // {var} — single path segment
    kReservedVar,  // {+var} — may span multiple segments (including '/')
  };

  Kind kind = Kind::kLiteral;
  std::string value;  // literal text or variable name
};

/// Split on '/' while retaining empty segments (needed for schemes like file:///).
auto splitPathSegments(std::string_view path) -> std::vector<std::string_view>
{
  std::vector<std::string_view> segments;
  if (path.empty())
  {
    return segments;
  }

  std::size_t begin = 0;
  while (begin <= path.size())
  {
    const std::size_t end = path.find('/', begin);
    if (end == std::string_view::npos)
    {
      segments.push_back(path.substr(begin));
      break;
    }
    segments.push_back(path.substr(begin, end - begin));
    begin = end + 1;
    if (begin == path.size())
    {
      // Trailing slash → final empty segment
      segments.emplace_back();
      break;
    }
  }
  return segments;
}

auto parseTemplateSegment(std::string_view segment) -> TemplateSegment
{
  TemplateSegment parsed;
  if (segment.size() > 2 && segment.front() == '{' && segment.back() == '}')
  {
    std::string_view body = segment.substr(1, segment.size() - 2);
    if (!body.empty() && body.front() == '+')
    {
      parsed.kind = TemplateSegment::Kind::kReservedVar;
      body.remove_prefix(1);
      parsed.value = std::string(body);
      return parsed;
    }
    parsed.kind = TemplateSegment::Kind::kSimpleVar;
    parsed.value = std::string(body);
    return parsed;
  }

  parsed.kind = TemplateSegment::Kind::kLiteral;
  parsed.value = std::string(segment);
  return parsed;
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto matchUriTemplate(std::string_view uriTemplate, std::string_view uri) -> UriTemplateMatch
{
  UriTemplateMatch result;

  const std::vector<std::string_view> templateSegments = splitPathSegments(uriTemplate);
  const std::vector<std::string_view> uriSegments = splitPathSegments(uri);

  std::unordered_map<std::string, std::string> captures;
  captures.reserve(templateSegments.size());

  std::size_t uriIndex = 0;
  for (std::size_t templateIndex = 0; templateIndex < templateSegments.size(); ++templateIndex)
  {
    const TemplateSegment parsed = parseTemplateSegment(templateSegments[templateIndex]);

    if (parsed.kind == TemplateSegment::Kind::kLiteral)
    {
      if (uriIndex >= uriSegments.size() || uriSegments[uriIndex] != parsed.value)
      {
        return result;
      }
      ++uriIndex;
      continue;
    }

    if (parsed.value.empty())
    {
      // Reject empty variable names such as {} or {+}
      return result;
    }

    if (parsed.kind == TemplateSegment::Kind::kSimpleVar)
    {
      if (uriIndex >= uriSegments.size())
      {
        return result;
      }

      const std::string decoded = percentDecode(uriSegments[uriIndex]);
      if (!isPathSafeCapture(decoded))
      {
        return result;
      }
      captures[parsed.value] = decoded;
      ++uriIndex;
      continue;
    }

    // {+var}: consume URI segments. When this is the last template segment, take
    // the remainder. Otherwise leave enough segments for the literal/simple suffix.
    if (uriIndex > uriSegments.size())
    {
      return result;
    }

    std::size_t consumeEnd = uriSegments.size();
    if (templateIndex + 1 < templateSegments.size())
    {
      const std::size_t remainingTemplate = templateSegments.size() - templateIndex - 1;

      bool suffixHasReserved = false;
      for (std::size_t look = templateIndex + 1; look < templateSegments.size(); ++look)
      {
        if (parseTemplateSegment(templateSegments[look]).kind == TemplateSegment::Kind::kReservedVar)
        {
          suffixHasReserved = true;
          break;
        }
      }

      if (suffixHasReserved)
      {
        // Conservative: take a single segment when another {+var} follows
        if (uriIndex >= uriSegments.size())
        {
          return result;
        }
        consumeEnd = uriIndex + 1;
      }
      else
      {
        if (uriSegments.size() < uriIndex + remainingTemplate)
        {
          return result;
        }
        consumeEnd = uriSegments.size() - remainingTemplate;
        if (consumeEnd < uriIndex)
        {
          return result;
        }
      }
    }
    else if (uriIndex == uriSegments.size())
    {
      // Final {+var} with nothing left — empty capture
      captures[parsed.value] = std::string();
      continue;
    }

    std::string joined;
    for (std::size_t part = uriIndex; part < consumeEnd; ++part)
    {
      if (part > uriIndex)
      {
        joined.push_back('/');
      }
      joined.append(uriSegments[part]);
    }

    const std::string decoded = percentDecode(joined);
    if (!isPathSafeCapture(decoded))
    {
      return result;
    }
    captures[parsed.value] = decoded;
    uriIndex = consumeEnd;
  }

  if (uriIndex != uriSegments.size())
  {
    return result;
  }

  result.matched = true;
  result.captures = std::move(captures);
  return result;
}

}  // namespace mcp::server::detail
