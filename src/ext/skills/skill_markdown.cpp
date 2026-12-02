#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/skills/skill_markdown.hpp"

#include <jsoncons/json.hpp>
#include <yaml-cpp/anchor.h>
#include <yaml-cpp/emitterstyle.h>
#include <yaml-cpp/eventhandler.h>
#include <yaml-cpp/exceptions.h>
#include <yaml-cpp/mark.h>
#include <yaml-cpp/parser.h>

#include "mcp/ext/skills/detail/skill_uri.hpp"
#include "mcp/ext/skills/frontmatter_error.hpp"

namespace mcp::ext::skills
{

static constexpr std::size_t kMaxFrontmatterBytes = 1024ULL * 1024ULL;
static constexpr std::size_t kMaxFrontmatterDepth = 32;
static constexpr double kMaxExactJsonInteger = 9007199254740992.0;  // 2^53
static constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";
static constexpr std::string_view kFence = "---";
static constexpr int kOctalBase = 8;
static constexpr int kHexBase = 16;
static constexpr int kDecimalBase = 10;
static constexpr std::size_t kRadixPrefixLength = 2;

// ---------------------------------------------------------------------------
// YAML 1.2 core schema resolution of plain scalars
// ---------------------------------------------------------------------------

static auto isDigits(std::string_view text, int base) -> bool
{
  return !text.empty()
    && std::all_of(text.begin(),
                   text.end(),
                   [base](char character) -> bool
                   {
                     if (base == kHexBase)
                     {
                       return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
                     }
                     return character >= '0' && character < static_cast<char>('0' + base);
                   });
}

/// `[-+]?(\.[0-9]+|[0-9]+(\.[0-9]*)?)([eE][-+]?[0-9]+)?`
static auto isCoreFloat(std::string_view text) -> bool
{
  std::size_t index = 0;
  if (index < text.size() && (text[index] == '+' || text[index] == '-'))
  {
    ++index;
  }

  const std::size_t integerStart = index;
  while (index < text.size() && text[index] >= '0' && text[index] <= '9')
  {
    ++index;
  }
  const bool integerDigits = index > integerStart;

  bool fractionDigits = false;
  if (index < text.size() && text[index] == '.')
  {
    ++index;
    const std::size_t fractionStart = index;
    while (index < text.size() && text[index] >= '0' && text[index] <= '9')
    {
      ++index;
    }
    fractionDigits = index > fractionStart;
  }

  if (!integerDigits && !fractionDigits)
  {
    return false;
  }

  if (index < text.size() && (text[index] == 'e' || text[index] == 'E'))
  {
    ++index;
    if (index < text.size() && (text[index] == '+' || text[index] == '-'))
    {
      ++index;
    }
    const std::size_t exponentStart = index;
    while (index < text.size() && text[index] >= '0' && text[index] <= '9')
    {
      ++index;
    }
    if (index == exponentStart)
    {
      return false;
    }
  }
  return index == text.size();
}

static auto isCoreInteger(std::string_view text) -> bool
{
  const std::string_view digits = !text.empty() && (text.front() == '+' || text.front() == '-') ? text.substr(1) : text;
  return isDigits(digits, kDecimalBase);
}

/// A JSON value from @p value (never an initializer list: `{true}` would be an array).
template<typename Value>
static auto toJson(const Value &value) -> jsoncons::json
{
  jsoncons::json json(value);
  return json;
}

static auto numberJson(double value, std::string_view text) -> jsoncons::json
{
  if (!std::isfinite(value))
  {
    throw FrontmatterError("\"" + std::string(text) + "\" cannot be represented in JSON; quote it");
  }
  // JSON numbers are read as doubles by most peers: an integral value is
  // rendered as an integer (`1.0` -> `1`), as JavaScript renders it.
  if (std::floor(value) == value && std::fabs(value) <= kMaxExactJsonInteger)
  {
    return toJson(static_cast<std::int64_t>(value));
  }
  return toJson(value);
}

static auto parseDouble(std::string_view text) -> double
{
  std::istringstream stream {std::string(text)};
  stream.imbue(std::locale::classic());
  double value = 0.0;
  stream >> value;
  if (stream.fail())
  {
    // Out of range for a double: no JSON form.
    return std::numeric_limits<double>::infinity();
  }
  return value;
}

static auto digitValue(char character) -> std::uint64_t
{
  static constexpr std::uint64_t kLetterOffset = 10;
  const auto byte = static_cast<std::uint64_t>(static_cast<unsigned char>(character));
  if (character >= '0' && character <= '9')
  {
    return byte - static_cast<std::uint64_t>('0');
  }
  if (character >= 'a' && character <= 'f')
  {
    return byte - static_cast<std::uint64_t>('a') + kLetterOffset;
  }
  return byte - static_cast<std::uint64_t>('A') + kLetterOffset;
}

/// An unsigned integer in @p base; a double when it exceeds 64 bits.
static auto radixJson(std::string_view digits, int base, std::string_view text) -> jsoncons::json
{
  const auto radix = static_cast<std::uint64_t>(base);
  std::uint64_t value = 0;
  double approximate = 0.0;
  bool overflow = false;
  for (const char character : digits)
  {
    const std::uint64_t digit = digitValue(character);
    approximate = (approximate * static_cast<double>(base)) + static_cast<double>(digit);
    if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / radix)
    {
      overflow = true;
    }
    value = (value * radix) + digit;
  }

  if (overflow)
  {
    return numberJson(approximate, text);
  }
  if (value <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
  {
    return toJson(static_cast<std::int64_t>(value));
  }
  return toJson(value);
}

static auto decimalIntegerJson(std::string_view text) -> jsoncons::json
{
  const bool negative = text.front() == '-';
  const std::string_view digits = text.front() == '+' || text.front() == '-' ? text.substr(1) : text;
  if (!negative)
  {
    return radixJson(digits, kDecimalBase, text);
  }

  const jsoncons::json magnitude = radixJson(digits, kDecimalBase, text);
  if (magnitude.is_int64())
  {
    return toJson(-magnitude.as<std::int64_t>());
  }
  if (magnitude.is_uint64() && magnitude.as<std::uint64_t>() == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U)
  {
    return toJson(std::numeric_limits<std::int64_t>::min());
  }
  return numberJson(-magnitude.as<double>(), text);
}

/// Resolves a plain scalar under the YAML 1.2 core schema (null is reported
/// by yaml-cpp as a null event, so it does not reach this function).
static auto resolvePlain(const std::string &text) -> jsoncons::json
{
  if (text == "true" || text == "True" || text == "TRUE")
  {
    return toJson(/*value=*/true);
  }
  if (text == "false" || text == "False" || text == "FALSE")
  {
    return toJson(/*value=*/false);
  }
  if (text == "~" || text == "null" || text == "Null" || text == "NULL")
  {
    return jsoncons::json::null();
  }
  if (isCoreInteger(text))
  {
    return decimalIntegerJson(text);
  }
  if (text.size() > kRadixPrefixLength && text.compare(0, kRadixPrefixLength, "0o") == 0 && isDigits(std::string_view(text).substr(kRadixPrefixLength), kOctalBase))
  {
    return radixJson(std::string_view(text).substr(kRadixPrefixLength), kOctalBase, text);
  }
  if (text.size() > kRadixPrefixLength && text.compare(0, kRadixPrefixLength, "0x") == 0 && isDigits(std::string_view(text).substr(kRadixPrefixLength), kHexBase))
  {
    return radixJson(std::string_view(text).substr(kRadixPrefixLength), kHexBase, text);
  }
  if (isCoreFloat(text))
  {
    return numberJson(parseDouble(text), text);
  }

  static constexpr std::array<std::string_view, 9> kSpecialFloats = {".inf", ".Inf", ".INF", "+.inf", "+.Inf", "+.INF", "-.inf", "-.Inf", "-.INF"};
  const bool nan = text == ".nan" || text == ".NaN" || text == ".NAN";
  if (nan || std::find(kSpecialFloats.begin(), kSpecialFloats.end(), text) != kSpecialFloats.end())
  {
    throw FrontmatterError("\"" + text + "\" cannot be represented in JSON; quote it");
  }
  return toJson(text);
}

/// True when the quoted scalar starting at @p start of @p source has its
/// closing quote. yaml-cpp 0.9.0 lets end of input close a quoted scalar.
static auto quotedScalarCloses(std::string_view source, std::size_t start) -> bool
{
  const char quote = source[start];
  std::size_t index = start + 1;
  while (index < source.size())
  {
    const char character = source[index];
    if (quote == '"' && character == '\\')
    {
      index += 2;
      continue;
    }
    if (character == quote)
    {
      if (quote == '\'' && index + 1 < source.size() && source[index + 1] == '\'')
      {
        index += 2;
        continue;
      }
      return true;
    }
    ++index;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Event handler building the JSON frontmatter
// ---------------------------------------------------------------------------

namespace
{

/// Builds JSON from yaml-cpp parse events, refusing everything outside the
/// accepted subset. Errors carry the 1-based line of the SKILL.md file.
class FrontmatterBuilder final : public YAML::EventHandler
{
public:
  FrontmatterBuilder(std::string_view source, int firstLine)
    : source_(source)
    , firstLine_(firstLine)
  {
  }

  void OnDocumentStart(const YAML::Mark & /*mark*/) override {}

  void OnDocumentEnd() override {}

  void OnNull(const YAML::Mark &mark, YAML::anchor_t anchor) override
  {
    rejectAnchor(mark, anchor);
    if (expectingKey())
    {
      fail(mark, "keys must be strings; quote it");
    }
    addValue(mark, jsoncons::json::null());
  }

  void OnAlias(const YAML::Mark &mark, YAML::anchor_t /*anchor*/) override { fail(mark, "anchors, aliases and tags are not supported"); }

  void OnScalar(const YAML::Mark &mark, const std::string &tag, YAML::anchor_t anchor, const std::string &value) override
  {
    rejectAnchor(mark, anchor);
    if (tag != "?" && tag != "!")
    {
      fail(mark, "anchors, aliases and tags are not supported");
    }

    // `!` is yaml-cpp's tag for quoted and block scalars: always strings.
    if (tag == "!" && mark.pos >= 0)
    {
      const auto start = static_cast<std::size_t>(mark.pos);
      if (start < source_.size() && (source_[start] == '"' || source_[start] == '\'') && !quotedScalarCloses(source_, start))
      {
        fail(mark, "a quoted value is never closed");
      }
    }
    jsoncons::json resolved = tag == "!" ? jsoncons::json(value) : resolvePlainAt(mark, value);
    if (expectingKey())
    {
      if (!resolved.is_string())
      {
        fail(mark, "key \"" + value + "\" must be a string; quote it");
      }
      acceptKey(mark, value);
      return;
    }
    addValue(mark, std::move(resolved));
  }

  void OnSequenceStart(const YAML::Mark &mark, const std::string &tag, YAML::anchor_t anchor, YAML::EmitterStyle::value /*style*/) override
  {
    openCollection(mark, tag, anchor, jsoncons::json::array());
  }

  void OnSequenceEnd() override { closeCollection(); }

  void OnMapStart(const YAML::Mark &mark, const std::string &tag, YAML::anchor_t anchor, YAML::EmitterStyle::value /*style*/) override
  {
    openCollection(mark, tag, anchor, jsoncons::json::object());
  }

  void OnMapEnd() override { closeCollection(); }

  void OnAnchor(const YAML::Mark &mark, const std::string & /*anchorName*/) override { fail(mark, "anchors, aliases and tags are not supported"); }

  [[nodiscard]] auto takeRoot() -> std::optional<jsoncons::json> { return std::move(root_); }

private:
  struct Frame
  {
    jsoncons::json value;
    std::optional<std::string> pendingKey;
    std::set<std::string> keys;
  };

  [[noreturn]] auto fail(const YAML::Mark &mark, const std::string &message) const -> void
  {
    if (mark.is_null())
    {
      throw FrontmatterError(message);
    }
    throw FrontmatterError("line " + std::to_string(firstLine_ + mark.line) + ": " + message);
  }

  auto rejectAnchor(const YAML::Mark &mark, YAML::anchor_t anchor) const -> void
  {
    if (anchor != YAML::NullAnchor)
    {
      fail(mark, "anchors, aliases and tags are not supported");
    }
  }

  [[nodiscard]] auto resolvePlainAt(const YAML::Mark &mark, const std::string &value) const -> jsoncons::json
  {
    try
    {
      return resolvePlain(value);
    }
    catch (const FrontmatterError &error)
    {
      fail(mark, error.what());
    }
  }

  [[nodiscard]] auto expectingKey() const -> bool { return !frames_.empty() && frames_.back().value.is_object() && !frames_.back().pendingKey.has_value(); }

  auto acceptKey(const YAML::Mark &mark, const std::string &key) -> void
  {
    Frame &frame = frames_.back();
    if (!frame.keys.insert(key).second)
    {
      fail(mark, "duplicate key \"" + key + "\"");
    }
    frame.pendingKey = key;
  }

  auto addValue(const YAML::Mark &mark, jsoncons::json value) -> void
  {
    if (frames_.empty())
    {
      if (root_.has_value())
      {
        fail(mark, "unexpected content");
      }
      root_ = std::move(value);
      return;
    }

    Frame &frame = frames_.back();
    if (frame.value.is_array())
    {
      frame.value.push_back(std::move(value));
      return;
    }
    if (!frame.pendingKey.has_value())
    {
      fail(mark, "keys must be strings; quote it");
    }
    frame.value.insert_or_assign(*frame.pendingKey, std::move(value));
    frame.pendingKey.reset();
  }

  auto openCollection(const YAML::Mark &mark, const std::string &tag, YAML::anchor_t anchor, jsoncons::json empty) -> void
  {
    rejectAnchor(mark, anchor);
    if (tag != "?")
    {
      fail(mark, "anchors, aliases and tags are not supported");
    }
    if (expectingKey())
    {
      fail(mark, "keys must be strings; complex keys are not supported");
    }
    if (frames_.size() >= kMaxFrontmatterDepth)
    {
      fail(mark, "nesting deeper than 32 levels is not supported");
    }
    frames_.push_back(Frame {std::move(empty), std::nullopt, {}});
  }

  auto closeCollection() -> void
  {
    Frame frame = std::move(frames_.back());
    frames_.pop_back();
    addValue(YAML::Mark::null_mark(), std::move(frame.value));
  }

  std::string_view source_;
  int firstLine_;
  std::vector<Frame> frames_;
  std::optional<jsoncons::json> root_;
};

}  // namespace

// ---------------------------------------------------------------------------
// SKILL.md splitting
// ---------------------------------------------------------------------------

struct SplitMarkdown
{
  std::string yaml;
  std::string body;
};

static auto isFenceLine(std::string_view line) -> bool
{
  if (line.substr(0, kFence.size()) != kFence)
  {
    return false;
  }
  const std::string_view rest = line.substr(kFence.size());
  return std::all_of(rest.begin(), rest.end(), [](char character) -> bool { return character == ' ' || character == '\t'; });
}

static auto splitFrontmatter(std::string_view markdown) -> SplitMarkdown
{
  if (!detail::isValidUtf8(markdown))
  {
    throw FrontmatterError("SKILL.md is not valid UTF-8");
  }

  std::string text;
  text.reserve(markdown.size());
  if (markdown.substr(0, kByteOrderMark.size()) == kByteOrderMark)
  {
    markdown.remove_prefix(kByteOrderMark.size());
  }
  for (std::size_t index = 0; index < markdown.size(); ++index)
  {
    if (markdown[index] == '\r' && index + 1 < markdown.size() && markdown[index + 1] == '\n')
    {
      continue;
    }
    text.push_back(markdown[index]);
  }

  const std::string_view view(text);
  if (view.substr(0, kFence.size() + 1) != "---\n")
  {
    throw FrontmatterError("line 1: SKILL.md must begin with a \"---\" line");
  }

  std::size_t lineStart = kFence.size() + 1;
  while (lineStart <= view.size())
  {
    const std::size_t lineEnd = view.find('\n', lineStart);
    const std::string_view line = view.substr(lineStart, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - lineStart);
    if (isFenceLine(line))
    {
      SplitMarkdown split;
      split.yaml = std::string(view.substr(kFence.size() + 1, lineStart - kFence.size() - 1));
      split.body = lineEnd == std::string_view::npos ? std::string() : std::string(view.substr(lineEnd + 1));
      return split;
    }
    if (lineEnd == std::string_view::npos)
    {
      break;
    }
    lineStart = lineEnd + 1;
  }
  throw FrontmatterError("frontmatter has no closing \"---\" line");
}

static auto parseFrontmatterYaml(const std::string &yaml) -> jsoncons::json
{
  if (yaml.size() > kMaxFrontmatterBytes)
  {
    throw FrontmatterError("frontmatter is larger than 1 MiB");
  }
  if (yaml.find('\0') != std::string::npos)
  {
    throw FrontmatterError("frontmatter must not contain NUL");
  }
  if (yaml.compare(0, kByteOrderMark.size(), kByteOrderMark) == 0)
  {
    throw FrontmatterError("line 2: a byte order mark inside the frontmatter is not supported");
  }

  // The YAML starts on line 2 of SKILL.md (after the opening `---`).
  static constexpr int kFirstYamlLine = 2;
  std::istringstream stream(yaml);
  YAML::Parser parser(stream);
  FrontmatterBuilder builder(yaml, kFirstYamlLine);
  try
  {
    if (!parser.HandleNextDocument(builder))
    {
      return jsoncons::json::object();
    }

    FrontmatterBuilder extra(yaml, kFirstYamlLine);
    if (parser.HandleNextDocument(extra))
    {
      throw FrontmatterError("frontmatter must hold a single YAML document");
    }
  }
  catch (const YAML::Exception &error)
  {
    throw FrontmatterError((error.mark.is_null() ? std::string() : "line " + std::to_string(kFirstYamlLine + error.mark.line) + ": ") + error.msg);
  }

  std::optional<jsoncons::json> root = builder.takeRoot();
  if (!root.has_value() || root->is_null())
  {
    return jsoncons::json::object();
  }
  if (!root->is_object())
  {
    throw FrontmatterError("frontmatter must be a mapping of keys to values");
  }
  return std::move(*root);
}

auto SkillMarkdown::parse(std::string_view markdown) -> SkillMarkdown
{
  SplitMarkdown split = splitFrontmatter(markdown);
  SkillMarkdown result;
  result.frontmatter = parseFrontmatterYaml(split.yaml);
  result.body = std::move(split.body);
  return result;
}

// ---------------------------------------------------------------------------
// Field-by-field comparison
// ---------------------------------------------------------------------------

static auto numbersEqual(const jsoncons::json &lhs, const jsoncons::json &rhs) -> bool
{
  if (!lhs.is_double() && !rhs.is_double())
  {
    if (lhs.is_int64() && rhs.is_int64())
    {
      return lhs.as<std::int64_t>() == rhs.as<std::int64_t>();
    }
    if (lhs.is_uint64() && rhs.is_uint64())
    {
      return lhs.as<std::uint64_t>() == rhs.as<std::uint64_t>();
    }
    return false;
  }
  return lhs.as<double>() == rhs.as<double>();
}

static auto describe(const jsoncons::json *value) -> std::string
{
  return value != nullptr ? value->to_string() : std::string("nothing");
}

static auto scalarsEqual(const jsoncons::json &entry, const jsoncons::json &parsed) -> bool
{
  if (entry.is_number() || parsed.is_number())
  {
    return entry.is_number() && parsed.is_number() && numbersEqual(entry, parsed);
  }
  return entry == parsed;
}

static auto childPath(const std::string &path, const std::string &key) -> std::string
{
  if (path.empty())
  {
    return key;
  }
  std::string child = path;
  child.push_back('.');
  child += key;
  return child;
}

static auto indexPath(const std::string &path, std::size_t index) -> std::string
{
  std::string child = path;
  child.push_back('[');
  child += std::to_string(index);
  child.push_back(']');
  return child;
}

// Recursion is bounded by the 32-level frontmatter depth.
// NOLINTBEGIN(misc-no-recursion)
static auto collectDifferences(const std::string &path, const jsoncons::json *entry, const jsoncons::json *parsed, std::vector<std::string> &out) -> void;

static auto collectArrayDifferences(const std::string &path, const jsoncons::json &entry, const jsoncons::json &parsed, std::vector<std::string> &out) -> void
{
  if (entry.size() != parsed.size())
  {
    std::string message = path.empty() ? std::string("(frontmatter)") : path;
    message += ": the entry has " + std::to_string(entry.size());
    message += " items, SKILL.md has " + std::to_string(parsed.size());
    out.push_back(std::move(message));
    return;
  }
  for (std::size_t index = 0; index < entry.size(); ++index)
  {
    collectDifferences(indexPath(path, index), &entry[index], &parsed[index], out);
  }
}

static auto collectObjectDifferences(const std::string &path, const jsoncons::json &entry, const jsoncons::json &parsed, std::vector<std::string> &out) -> void
{
  std::set<std::string> keys;
  for (const auto &member : entry.object_range())
  {
    keys.insert(std::string(member.key()));
  }
  for (const auto &member : parsed.object_range())
  {
    keys.insert(std::string(member.key()));
  }
  for (const std::string &key : keys)
  {
    const jsoncons::json *fromEntry = entry.contains(key) ? &entry[key] : nullptr;
    const jsoncons::json *fromParsed = parsed.contains(key) ? &parsed[key] : nullptr;
    collectDifferences(childPath(path, key), fromEntry, fromParsed, out);
  }
}

static auto collectDifferences(const std::string &path, const jsoncons::json *entry, const jsoncons::json *parsed, std::vector<std::string> &out) -> void
{
  if (entry != nullptr && parsed != nullptr)
  {
    if (entry->is_array() && parsed->is_array())
    {
      collectArrayDifferences(path, *entry, *parsed, out);
      return;
    }
    if (entry->is_object() && parsed->is_object())
    {
      collectObjectDifferences(path, *entry, *parsed, out);
      return;
    }
    if (scalarsEqual(*entry, *parsed))
    {
      return;
    }
  }

  std::string message = path.empty() ? std::string("(frontmatter)") : path;
  message += ": the entry has " + describe(entry);
  message += ", SKILL.md has " + describe(parsed);
  out.push_back(std::move(message));
}
// NOLINTEND(misc-no-recursion)

auto frontmatterDifferences(const jsoncons::json &entry, const jsoncons::json &parsed) -> std::vector<std::string>
{
  std::vector<std::string> differences;
  collectDifferences(std::string(), &entry, &parsed, differences);
  return differences;
}

}  // namespace mcp::ext::skills
