#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

#include "mcp/auth/jwt/strict_json.hpp"
#include "mcp/auth/jwt/strict_json_status.hpp"

// The scanner recurses once per nested object or array; scanStrictJsonObject's depth limit
// bounds the recursion.
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, hicpp-signed-bitwise, misc-no-recursion)

namespace mcp::auth::jwt
{
namespace
{

constexpr std::uint32_t kHighSurrogateFirst = 0xD800U;
constexpr std::uint32_t kHighSurrogateLast = 0xDBFFU;
constexpr std::uint32_t kLowSurrogateFirst = 0xDC00U;
constexpr std::uint32_t kLowSurrogateLast = 0xDFFFU;
constexpr std::uint32_t kSupplementaryPlaneBase = 0x10000U;
constexpr std::uint32_t kSurrogatePayloadBits = 10U;
constexpr std::uint32_t kFirstControlCharacterAbove = 0x20U;
constexpr std::size_t kUnicodeEscapeDigits = 4U;
constexpr std::uint32_t kHexDigitBits = 4U;
constexpr std::uint32_t kDecimalDigitValueLimit = 10U;

/// Shape of a multi-octet UTF-8 sequence: how many continuation octets follow the lead octet
/// and the allowed range of the first one (RFC 3629 section 4).
struct Utf8SequenceShape
{
  std::size_t continuationCount = 0;
  unsigned char secondMinimum = 0x80U;
  unsigned char secondMaximum = 0xBFU;
};

/// The narrowed second-octet ranges exclude overlong forms, surrogates (U+D800..U+DFFF) and
/// values above U+10FFFF.
auto utf8SequenceShape(unsigned char lead) noexcept -> std::optional<Utf8SequenceShape>
{
  if (lead >= 0xC2U && lead <= 0xDFU)
  {
    return Utf8SequenceShape {1U, 0x80U, 0xBFU};
  }

  if (lead == 0xE0U)
  {
    return Utf8SequenceShape {2U, 0xA0U, 0xBFU};
  }

  if ((lead >= 0xE1U && lead <= 0xECU) || lead == 0xEEU || lead == 0xEFU)
  {
    return Utf8SequenceShape {2U, 0x80U, 0xBFU};
  }

  if (lead == 0xEDU)
  {
    return Utf8SequenceShape {2U, 0x80U, 0x9FU};
  }

  if (lead == 0xF0U)
  {
    return Utf8SequenceShape {3U, 0x90U, 0xBFU};
  }

  if (lead >= 0xF1U && lead <= 0xF3U)
  {
    return Utf8SequenceShape {3U, 0x80U, 0xBFU};
  }

  if (lead == 0xF4U)
  {
    return Utf8SequenceShape {3U, 0x80U, 0x8FU};
  }

  return std::nullopt;
}

auto isWellFormedUtf8(std::string_view text) noexcept -> bool
{
  std::size_t index = 0;
  while (index < text.size())
  {
    const auto lead = static_cast<unsigned char>(text[index]);
    if (lead < 0x80U)
    {
      ++index;
      continue;
    }

    const std::optional<Utf8SequenceShape> shape = utf8SequenceShape(lead);
    if (!shape.has_value() || text.size() - index <= shape->continuationCount)
    {
      return false;
    }

    const auto second = static_cast<unsigned char>(text[index + 1U]);
    if (second < shape->secondMinimum || second > shape->secondMaximum)
    {
      return false;
    }

    for (std::size_t offset = 2; offset <= shape->continuationCount; ++offset)
    {
      const auto continuation = static_cast<unsigned char>(text[index + offset]);
      if (continuation < 0x80U || continuation > 0xBFU)
      {
        return false;
      }
    }

    index += shape->continuationCount + 1U;
  }

  return true;
}

auto appendUtf8(std::string &output, std::uint32_t codePoint) -> void
{
  if (codePoint < 0x80U)
  {
    output.push_back(static_cast<char>(codePoint));
  }
  else if (codePoint < 0x800U)
  {
    output.push_back(static_cast<char>(0xC0U | (codePoint >> 6U)));
    output.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
  }
  else if (codePoint < kSupplementaryPlaneBase)
  {
    output.push_back(static_cast<char>(0xE0U | (codePoint >> 12U)));
    output.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
    output.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
  }
  else
  {
    output.push_back(static_cast<char>(0xF0U | (codePoint >> 18U)));
    output.push_back(static_cast<char>(0x80U | ((codePoint >> 12U) & 0x3FU)));
    output.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
    output.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
  }
}

auto hexValue(char character) noexcept -> int
{
  if (character >= '0' && character <= '9')
  {
    return character - '0';
  }

  if (character >= 'a' && character <= 'f')
  {
    return character - 'a' + static_cast<int>(kDecimalDigitValueLimit);
  }

  if (character >= 'A' && character <= 'F')
  {
    return character - 'A' + static_cast<int>(kDecimalDigitValueLimit);
  }

  return -1;
}

auto isDigit(char character) noexcept -> bool
{
  return character >= '0' && character <= '9';
}

/// Recursive-descent RFC 8259 validator. Recursion depth is bounded by `maxDepth`.
class Scanner
{
public:
  Scanner(std::string_view text, std::size_t maxDepth) noexcept
    : text_(text)
    , maxDepth_(maxDepth)
  {
  }

  auto scanDocument() -> StrictJsonStatus
  {
    skipWhitespace();
    if (atEnd())
    {
      return StrictJsonStatus::kInvalidSyntax;
    }

    if (peek() != '{')
    {
      return StrictJsonStatus::kNotAnObject;
    }

    if (!object(1U))
    {
      return status_;
    }

    skipWhitespace();
    return atEnd() ? StrictJsonStatus::kValid : StrictJsonStatus::kInvalidSyntax;
  }

private:
  [[nodiscard]] auto atEnd() const noexcept -> bool { return position_ >= text_.size(); }

  [[nodiscard]] auto peek() const noexcept -> char { return text_[position_]; }

  auto fail(StrictJsonStatus status) noexcept -> bool
  {
    if (status_ == StrictJsonStatus::kValid)
    {
      status_ = status;
    }

    return false;
  }

  auto skipWhitespace() noexcept -> void
  {
    while (!atEnd() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r'))
    {
      ++position_;
    }
  }

  auto consume(char expected) noexcept -> bool
  {
    if (atEnd() || peek() != expected)
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    ++position_;
    return true;
  }

  auto value(std::size_t depth) -> bool
  {
    if (atEnd())
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    switch (peek())
    {
      case '{':
        return object(depth + 1U);
      case '[':
        return array(depth + 1U);
      case '"':
        return string(nullptr);
      case 't':
        return literal("true");
      case 'f':
        return literal("false");
      case 'n':
        return literal("null");
      default:
        return number();
    }
  }

  auto object(std::size_t depth) -> bool
  {
    if (depth > maxDepth_)
    {
      return fail(StrictJsonStatus::kTooDeep);
    }

    ++position_;
    skipWhitespace();
    if (!atEnd() && peek() == '}')
    {
      ++position_;
      return true;
    }

    std::unordered_set<std::string> names;
    while (true)
    {
      skipWhitespace();
      std::string name;
      if (atEnd() || peek() != '"' || !string(&name))
      {
        return fail(StrictJsonStatus::kInvalidSyntax);
      }

      // RFC 8259 section 8.3: names are compared after unescaping, code unit by code unit.
      if (!names.insert(std::move(name)).second)
      {
        return fail(StrictJsonStatus::kDuplicateMember);
      }

      skipWhitespace();
      if (!consume(':'))
      {
        return false;
      }

      skipWhitespace();
      if (!value(depth))
      {
        return false;
      }

      skipWhitespace();
      if (atEnd())
      {
        return fail(StrictJsonStatus::kInvalidSyntax);
      }

      if (peek() == ',')
      {
        ++position_;
        continue;
      }

      return consume('}');
    }
  }

  auto array(std::size_t depth) -> bool
  {
    if (depth > maxDepth_)
    {
      return fail(StrictJsonStatus::kTooDeep);
    }

    ++position_;
    skipWhitespace();
    if (!atEnd() && peek() == ']')
    {
      ++position_;
      return true;
    }

    while (true)
    {
      skipWhitespace();
      if (!value(depth))
      {
        return false;
      }

      skipWhitespace();
      if (atEnd())
      {
        return fail(StrictJsonStatus::kInvalidSyntax);
      }

      if (peek() == ',')
      {
        ++position_;
        continue;
      }

      return consume(']');
    }
  }

  auto unicodeEscape(std::uint32_t &codeUnit) noexcept -> bool
  {
    if (text_.size() - position_ < kUnicodeEscapeDigits)
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    codeUnit = 0;
    for (std::size_t digit = 0; digit < kUnicodeEscapeDigits; ++digit)
    {
      const int nibble = hexValue(text_[position_ + digit]);
      if (nibble < 0)
      {
        return fail(StrictJsonStatus::kInvalidSyntax);
      }

      codeUnit = (codeUnit << kHexDigitBits) | static_cast<std::uint32_t>(nibble);
    }

    position_ += kUnicodeEscapeDigits;
    return true;
  }

  /// A \uXXXX escape whose "\u" was consumed: one BMP code unit or a surrogate pair.
  auto unicodeCodePoint(std::uint32_t &codePoint) noexcept -> bool
  {
    if (!unicodeEscape(codePoint))
    {
      return false;
    }

    if (codePoint >= kLowSurrogateFirst && codePoint <= kLowSurrogateLast)
    {
      return fail(StrictJsonStatus::kInvalidUtf8);
    }

    if (codePoint < kHighSurrogateFirst || codePoint > kHighSurrogateLast)
    {
      return true;
    }

    if (text_.size() - position_ < 2U || text_[position_] != '\\' || text_[position_ + 1U] != 'u')
    {
      return fail(StrictJsonStatus::kInvalidUtf8);
    }

    position_ += 2U;
    std::uint32_t low = 0;
    if (!unicodeEscape(low))
    {
      return false;
    }

    if (low < kLowSurrogateFirst || low > kLowSurrogateLast)
    {
      return fail(StrictJsonStatus::kInvalidUtf8);
    }

    codePoint = kSupplementaryPlaneBase + (((codePoint - kHighSurrogateFirst) << kSurrogatePayloadBits) | (low - kLowSurrogateFirst));
    return true;
  }

  /// An escape sequence whose backslash was consumed (RFC 8259 section 7).
  auto escapeSequence(std::string *decoded) -> bool
  {
    if (atEnd())
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    const char escape = peek();
    ++position_;
    if (escape == 'u')
    {
      std::uint32_t codePoint = 0;
      if (!unicodeCodePoint(codePoint))
      {
        return false;
      }

      if (decoded != nullptr)
      {
        appendUtf8(*decoded, codePoint);
      }

      return true;
    }

    constexpr std::string_view kEscapes = "\"\\/bfnrt";
    constexpr std::string_view kEscaped = "\"\\/\b\f\n\r\t";
    const std::size_t index = kEscapes.find(escape);
    if (index == std::string_view::npos)
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    if (decoded != nullptr)
    {
      decoded->push_back(kEscaped[index]);
    }

    return true;
  }

  /// Validates a string; when `decoded` is set, also stores the unescaped UTF-8 value.
  auto string(std::string *decoded) -> bool
  {
    ++position_;
    while (!atEnd())
    {
      const char character = peek();
      ++position_;
      if (character == '"')
      {
        return true;
      }

      if (static_cast<unsigned char>(character) < kFirstControlCharacterAbove)
      {
        return fail(StrictJsonStatus::kInvalidSyntax);
      }

      if (character == '\\')
      {
        if (!escapeSequence(decoded))
        {
          return false;
        }
      }
      else if (decoded != nullptr)
      {
        decoded->push_back(character);
      }
    }

    return fail(StrictJsonStatus::kInvalidSyntax);
  }

  auto digits() noexcept -> bool
  {
    if (atEnd() || !isDigit(peek()))
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    while (!atEnd() && isDigit(peek()))
    {
      ++position_;
    }

    return true;
  }

  /// RFC 8259 section 6: [ "-" ] ( "0" / 1-9 *DIGIT ) [ "." 1*DIGIT ] [ ( "e" / "E" ) [ "+" / "-" ] 1*DIGIT ]
  auto number() noexcept -> bool
  {
    if (!atEnd() && peek() == '-')
    {
      ++position_;
    }

    if (atEnd())
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    if (peek() == '0')
    {
      ++position_;
    }
    else if (!digits())
    {
      return false;
    }

    if (!atEnd() && peek() == '.')
    {
      ++position_;
      if (!digits())
      {
        return false;
      }
    }

    if (!atEnd() && (peek() == 'e' || peek() == 'E'))
    {
      ++position_;
      if (!atEnd() && (peek() == '+' || peek() == '-'))
      {
        ++position_;
      }

      if (!digits())
      {
        return false;
      }
    }

    return true;
  }

  auto literal(std::string_view word) noexcept -> bool
  {
    if (text_.substr(position_, word.size()) != word)
    {
      return fail(StrictJsonStatus::kInvalidSyntax);
    }

    position_ += word.size();
    return true;
  }

  std::string_view text_;
  std::size_t maxDepth_;
  std::size_t position_ = 0;
  StrictJsonStatus status_ = StrictJsonStatus::kValid;
};

}  // namespace

auto scanStrictJsonObject(std::string_view text, std::size_t maxDepth) -> StrictJsonStatus
{
  if (!isWellFormedUtf8(text))
  {
    return StrictJsonStatus::kInvalidUtf8;
  }

  Scanner scanner(text, maxDepth);
  return scanner.scanDocument();
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, hicpp-signed-bitwise, misc-no-recursion)
