// SKL Skills extension: SKILL.md frontmatter parsing (YAML 1.2 core schema,
// strict subset), manifest digests, entry validation and field-by-field
// frontmatter comparison (rows SKL-04 and SKL-11).

#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <jsoncons/json.hpp>
#include <mcp/ext/skills/all.hpp>

namespace
{

using jsoncons::json;
namespace skills = mcp::ext::skills;

auto markdownWith(std::string_view yaml) -> std::string
{
  std::string markdown = "---\n";
  markdown += yaml;
  markdown += "---\n\n# Body\n";
  return markdown;
}

auto parseYaml(std::string_view yaml) -> json
{
  return skills::SkillMarkdown::parse(markdownWith(yaml)).frontmatter;
}

auto validEntry() -> json
{
  return json::parse(R"({
    "uri": "skill://pdf-processing/SKILL.md",
    "frontmatter": {"name": "pdf-processing", "description": "Extract, fill, and assemble PDF documents"},
    "resources": [
      {"uri": "skill://pdf-processing/SKILL.md", "digest": "sha256:99b737495721155ece826d57521e2d66141ebdc1344a400487481ea2642ab19e", "size": 151},
      {"uri": "skill://pdf-processing/templates/invoice.md", "digest": "sha256:61f4ea6d2c75fde1b4977219e7e3107d491c3c26aefb6686e84d6281c088d9ee", "size": 29}
    ]
  })");
}

}  // namespace

TEST_CASE("SKL-04: YAML edge cases render to the JSON the spec expects", "[ext][ext_skills][SKL-P-042]")
{
  const json parsed = parseYaml(R"yaml(name: edge-cases
description: "Quoted: with a colon"
license: 'It''s MIT'
version: 1.0
count: 42
negative: -7
ratio: 0.5
exponent: 1e3
octal: 0o17
hex: 0x1F
yes-word: yes
off-word: off
enabled: True
disabled: FALSE
nothing: ~
empty:
quoted-number: "42"
quoted-bool: 'true'
literal: |
  line one
  line two
folded: >
  folded one
  folded two
stripped: |-
  no trailing newline
plain-multi: first
  second
metadata:
  author: Jane
  nested:
    deep: value
tags:
  - alpha
  - 2
  - "three"
flow-list: [a, 1, true, null]
flow-map: {x: 1, y: "two"}
unicode: "caf\u00e9 \U0001F600"
comment: value # trailing comment
)yaml");

  const json expected = json::parse(R"({
    "name": "edge-cases",
    "description": "Quoted: with a colon",
    "license": "It's MIT",
    "version": 1,
    "count": 42,
    "negative": -7,
    "ratio": 0.5,
    "exponent": 1000,
    "octal": 15,
    "hex": 31,
    "yes-word": "yes",
    "off-word": "off",
    "enabled": true,
    "disabled": false,
    "nothing": null,
    "empty": null,
    "quoted-number": "42",
    "quoted-bool": "true",
    "literal": "line one\nline two\n",
    "folded": "folded one folded two\n",
    "stripped": "no trailing newline",
    "plain-multi": "first second",
    "metadata": {"author": "Jane", "nested": {"deep": "value"}},
    "tags": ["alpha", 2, "three"],
    "flow-list": ["a", 1, true, null],
    "flow-map": {"x": 1, "y": "two"},
    "unicode": "caf\u00e9 \ud83d\ude00",
    "comment": "value"
  })");

  REQUIRE(skills::frontmatterDifferences(expected, parsed).empty());
  // Types, not only values: integral floats render as integers, quoted and
  // YAML 1.1 words stay strings.
  REQUIRE(parsed["version"].is_int64());
  REQUIRE(parsed["ratio"].is_double());
  REQUIRE(parsed["quoted-number"].is_string());
  REQUIRE(parsed["yes-word"].is_string());
  REQUIRE(parsed["enabled"].is_bool());
  REQUIRE(parsed["nothing"].is_null());
  REQUIRE(parsed.to_string().find("\"version\":1,") != std::string::npos);

  // CRLF line endings and a byte order mark parse to the same frontmatter.
  const std::string crlf = "\xEF\xBB\xBF---\r\nname: crlf-skill\r\ndescription: Windows line endings\r\n---\r\nbody\r\n";
  const skills::SkillMarkdown windows = skills::SkillMarkdown::parse(crlf);
  REQUIRE(windows.frontmatter == json::parse(R"({"name": "crlf-skill", "description": "Windows line endings"})"));
  REQUIRE(windows.body == "body\n");
}

TEST_CASE("SKL-04: manifest digests are sha256 of the raw bytes in lowercase hex", "[ext][ext_skills][SKL-P-043]")
{
  REQUIRE(skills::computeSkillDigest("abc") == "sha256:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  REQUIRE(skills::computeSkillDigest("") == "sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

  // The worked example of the Skills specification (sizes 151 and 29).
  const std::string skillMarkdown =
    "---\nname: pdf-processing\ndescription: Extract, fill, and assemble PDF documents\n---\n\n# PDF processing\n\nChoose the matching template from `templates/`.\n";
  REQUIRE(skillMarkdown.size() == 151);
  REQUIRE(skills::computeSkillDigest(skillMarkdown) == "sha256:99b737495721155ece826d57521e2d66141ebdc1344a400487481ea2642ab19e");
  REQUIRE(skills::computeSkillDigest("# Invoice\n\nCustomer:\nAmount:\n") == "sha256:61f4ea6d2c75fde1b4977219e7e3107d491c3c26aefb6686e84d6281c088d9ee");
  REQUIRE(skills::isValidSkillDigest(skills::computeSkillDigest(std::string("\x00\xFF", 2))));

  // The spec example entry is a valid entry.
  const skills::Skill entry = skills::Skill::fromJson(validEntry());
  REQUIRE(entry.rootUri() == "skill://pdf-processing");
  REQUIRE(entry.resources.size() == 2);
  REQUIRE(entry.findResource("skill://pdf-processing/templates/invoice.md").has_value());
  REQUIRE(entry.toJson() == validEntry());
}

TEST_CASE("SKL-04: malformed frontmatter is rejected at registration", "[ext][ext_skills][SKL-N-040]")
{
  const std::vector<std::string> malformed = {
    "name: bad\ndescription: [unterminated\n",
    "name: bad\ndescription: \"unterminated\n",
    "name: bad\ndescription: 'unterminated\n",
    "name: bad\ndescription: {unterminated: 1\n",
    "name: bad\ndescription: x: y\n",
    "- name\n- bad\n",
    "plain text only\n",
    "name: bad\n",
    "description: no name\n",
    "name: 12\ndescription: numeric name\n",
  };

  for (const std::string &yaml : malformed)
  {
    CAPTURE(yaml);
    skills::SkillCatalog catalog;
    REQUIRE_THROWS_AS(catalog.addFiles({{"bad/SKILL.md", markdownWith(yaml)}, {"bad/notes.md", "notes\n"}}), std::invalid_argument);
    REQUIRE(catalog.skills().empty());
    REQUIRE_FALSE(catalog.readFile("skill://bad/SKILL.md").has_value());
    REQUIRE_FALSE(catalog.readFile("skill://bad/notes.md").has_value());
  }

  // Not frontmatter at all: no opening or closing fence, invalid UTF-8.
  const std::vector<std::string> notMarkdown = {
    "name: bad\ndescription: no fence\n",
    "---\nname: bad\ndescription: never closed\n",
    "---\nname: bad\ndescription: \xC3\x28\n---\n",
  };
  for (const std::string &markdown : notMarkdown)
  {
    CAPTURE(markdown);
    skills::SkillCatalog catalog;
    REQUIRE_THROWS_AS(catalog.addFiles({{"bad/SKILL.md", markdown}}), std::invalid_argument);
    REQUIRE(catalog.skills().empty());
  }
}

TEST_CASE("SKL-04: anchors, aliases, tags, duplicate and non-string keys are refused", "[ext][ext_skills][SKL-N-041]")
{
  const std::vector<std::string> refused = {
    "name: a\ndescription: &anchor text\n",
    "name: a\ndescription: &anchor text\nother: *anchor\n",
    "name: a\ndescription: !!str 12\n",
    "name: a\ndescription: !custom value\n",
    "name: a\ndescription: x\nname: b\n",
    "name: a\ndescription: x\n1: number key\n",
    "name: a\ndescription: x\ntrue: bool key\n",
    "name: a\ndescription: x\n? [complex]\n: key\n",
    "name: a\ndescription: x\nflow: {k: 1, k: 2}\n",
    "name: a\ndescription: .inf\n",
    "name: a\ndescription: .nan\n",
    "name: a\ndescription: x\n...\nsecond: document\n",
    "name: a\ndescription: \"nul\\0byte\"\n" + std::string("bad: \0\n", 7),
  };

  for (const std::string &yaml : refused)
  {
    CAPTURE(yaml);
    REQUIRE_THROWS_AS(parseYaml(yaml), skills::FrontmatterError);
  }

  // Nesting deeper than 32 levels.
  std::string deep = "name: a\ndescription: x\nroot:";
  std::string indent;
  for (int level = 0; level < 40; ++level)
  {
    indent += "  ";
    deep += "\n" + indent + "k:";
  }
  deep += " leaf\n";
  REQUIRE_THROWS_AS(parseYaml(deep), skills::FrontmatterError);
}

TEST_CASE("SKL-04: invalid skill entries from a peer are refused", "[ext][ext_skills][SKL-N-042]")
{
  const auto refuses = [](const std::function<void(json &)> &mutate) -> void
  {
    json entry = validEntry();
    mutate(entry);
    CAPTURE(entry.to_string());
    REQUIRE_THROWS_AS(skills::Skill::fromJson(entry), std::invalid_argument);
  };

  refuses([](json &entry) -> void { entry["resources"][1]["digest"] = "sha256:61F4EA6D2C75FDE1B4977219E7E3107D491C3C26AEFB6686E84D6281C088D9EE"; });
  refuses([](json &entry) -> void { entry["resources"][1]["digest"] = "md5:61f4ea6d2c75fde1b4977219e7e3107d"; });
  refuses([](json &entry) -> void { entry["resources"][1]["size"] = -1; });
  refuses([](json &entry) -> void { entry["resources"] = "static"; });
  refuses([](json &entry) -> void { entry.erase("resources"); });
  refuses([](json &entry) -> void { entry["resources"].erase(entry["resources"].array_range().begin()); });
  refuses([](json &entry) -> void { entry["resources"][1]["uri"] = "skill://other-skill/templates/invoice.md"; });
  refuses([](json &entry) -> void { entry["resources"][1]["uri"] = "skill://pdf-processing/templates/../../escape.md"; });
  refuses([](json &entry) -> void { entry["resources"].push_back(entry["resources"][1]); });
  refuses([](json &entry) -> void { entry["frontmatter"]["name"] = "other-name"; });
  refuses([](json &entry) -> void { entry["frontmatter"]["name"] = "PDF_Processing"; });
  refuses([](json &entry) -> void { entry["frontmatter"].erase("description"); });
  refuses([](json &entry) -> void { entry["frontmatter"]["metadata"] = json::parse(R"({"nested": {"no": "strings only"}})"); });
  refuses([](json &entry) -> void { entry["uri"] = "skill://pdf-processing/README.md"; });

  REQUIRE_FALSE(skills::isValidSkillDigest("sha256:abc"));
  REQUIRE_FALSE(skills::isValidSkillDigest("SHA256:99b737495721155ece826d57521e2d66141ebdc1344a400487481ea2642ab19e"));
}

TEST_CASE("SKL-11: identical frontmatter compares equal field by field", "[ext][ext_skills][SKL-P-111]")
{
  const json entry = json::parse(R"({"name": "a", "description": "d", "version": 1, "tags": ["x", 2], "metadata": {"k": "v", "j": "w"}})");
  // Another key order and a float spelling of the same number.
  const json parsed = parseYaml("metadata:\n  j: w\n  k: v\ntags: [x, 2.0]\nversion: 1.0\ndescription: d\nname: a\n");
  REQUIRE(skills::frontmatterDifferences(entry, parsed).empty());
  REQUIRE(skills::frontmatterDifferences(json::parse(R"({"n": 0.5})"), json::parse(R"({"n": 0.5})")).empty());
}

TEST_CASE("SKL-11: every differing frontmatter field is reported", "[ext][ext_skills][SKL-N-111]")
{
  const json entry = json::parse(R"({"name": "a", "description": "d", "version": "1", "tags": ["x"], "extra": true, "metadata": {"k": "v"}})");
  const json parsed = json::parse(R"({"name": "a", "description": "D", "version": 1, "tags": ["x", "y"], "metadata": {"k": "w"}, "added": null})");
  const std::vector<std::string> differences = skills::frontmatterDifferences(entry, parsed);
  REQUIRE(differences.size() == 6);
  const auto reports = [&differences](std::string_view field) -> bool
  {
    for (const std::string &difference : differences)
    {
      if (difference.rfind(std::string(field) + ":", 0) == 0)
      {
        return true;
      }
    }
    return false;
  };
  REQUIRE(reports("description"));
  REQUIRE(reports("version"));
  REQUIRE(reports("tags"));
  REQUIRE(reports("extra"));
  REQUIRE(reports("metadata.k"));
  REQUIRE(reports("added"));
}

TEST_CASE("SKL-11: a peer's SKILL.md is refused for tags outside the core schema and values their tag rejects", "[ext][ext_skills][SKL-N-112]")
{
  const std::vector<std::string> refused = {
    "name: a\ndescription: !custom value\n",
    "name: a\ndescription: !!binary aGk=\n",
    "name: a\ndescription: !!int abc\n",
    "name: a\ndescription: !!int 1.5\n",
    "name: a\ndescription: !!float abc\n",
    "name: a\ndescription: !!float .inf\n",
    "name: a\ndescription: !!bool yes\n",
    "name: a\ndescription: !!null value\n",
    "name: a\ndescription: !!map [a]\n",
    "name: a\ndescription: !!seq {k: v}\n",
    "name: a\ndescription: !!str [a]\n",
    "name: a\ndescription: x\n!!int 1: number key\n",
    "name: a\ndescription: &anchor text\nother: *anchor\n",
    "name: a\ndescription: x\nlast: !custom\n",
    "name: a\ndescription: !!str \"never closed\n",
  };
  for (const std::string &yaml : refused)
  {
    CAPTURE(yaml);
    REQUIRE_THROWS_AS(skills::SkillMarkdown::parseRemote(markdownWith(yaml)), skills::FrontmatterError);
  }

  // Registration stays strict: no tag is accepted there, including one on
  // an empty value that ends the frontmatter.
  for (const std::string &yaml : {std::string("name: a\ndescription: !!str 12\n"), std::string("name: a\ndescription: x\nlast: !!str\n")})
  {
    CAPTURE(yaml);
    REQUIRE_THROWS_AS(parseYaml(yaml), skills::FrontmatterError);
  }
}
TEST_CASE("SKL-05: skill entries with traversal, unsafe separators, or Windows device names in skill or file paths are refused", "[ext][ext_skills][SKL-N-551]")
{
  const auto refusesSkill = [](const std::function<void(json &)> &mutate) -> void
  {
    json entry = validEntry();
    mutate(entry);
    CAPTURE(entry.to_string());
    REQUIRE_THROWS_AS(skills::Skill::fromJson(entry), std::invalid_argument);
  };

  // Unsafe <skill-path> segments (raw and percent-encoded).
  const std::vector<std::string> badSkillUris = {
    "skill://org/../pdf-processing/SKILL.md",
    "skill://org/%2e%2e/pdf-processing/SKILL.md",
    "skill://org/./pdf-processing/SKILL.md",
    "skill://org/%2e/pdf-processing/SKILL.md",
    "skill://org//pdf-processing/SKILL.md",
    "skill:///pdf-processing/SKILL.md",
    "skill://org\\sub/pdf-processing/SKILL.md",
    "skill://org%5Csub/pdf-processing/SKILL.md",
    "skill://org%2Fsub/pdf-processing/SKILL.md",
    "skill://c:drive/pdf-processing/SKILL.md",
    "skill://c%3Adrive/pdf-processing/SKILL.md",
    "skill://CON/pdf-processing/SKILL.md",
    "skill://nul.txt/pdf-processing/SKILL.md",
    "skill://COM1/pdf-processing/SKILL.md",
    "skill://%43ON/pdf-processing/SKILL.md",
    "skill://org./pdf-processing/SKILL.md",
    "skill://org%20/pdf-processing/SKILL.md",
  };
  for (const std::string &badUri : badSkillUris)
  {
    refusesSkill(
      [&badUri](json &entry) -> void
      {
        entry["uri"] = badUri;
        entry["resources"] = "dynamic";
      });
  }

  // Unsafe <file-path> segments inside resources.
  const std::vector<std::string> badFileUris = {
    "skill://pdf-processing/%2e%2e/escape.md",
    "skill://pdf-processing/./invoice.md",
    "skill://pdf-processing//invoice.md",
    "skill://pdf-processing/a\\b.md",
    "skill://pdf-processing/a%5Cb.md",
    "skill://pdf-processing/a%2Fb.md",
    "skill://pdf-processing/C:evil.md",
    "skill://pdf-processing/file%3Astream.md",
    "skill://pdf-processing/CON",
    "skill://pdf-processing/nul.md",
    "skill://pdf-processing/COM1.txt",
    "skill://pdf-processing/LPT1",
    "skill://pdf-processing/%4eul.txt",
    "skill://pdf-processing/trailing.",
    "skill://pdf-processing/space%20",
    "skill://pdf-processing/%FF.md",
  };
  for (const std::string &badUri : badFileUris)
  {
    refusesSkill([&badUri](json &entry) -> void { entry["resources"][1]["uri"] = badUri; });
  }

  // Directory entries: unsafe URIs and unsafe names.
  const std::vector<std::string> badDirUris = {
    "not-a-uri",
    "skill://pdf-processing/../secret.md",
    "skill://pdf-processing/%2e%2e/secret.md",
    "skill://pdf-processing/./invoice.md",
    "skill://pdf-processing//invoice.md",
    "skill://pdf-processing/a\\b.md",
    "skill://pdf-processing/a%5Cb.md",
    "skill://pdf-processing/a%2Fb.md",
    "skill://pdf-processing/C:evil.md",
    "skill://pdf-processing/CON.txt",
    "skill://pdf-processing/NUL",
    "skill://pdf-processing/COM1",
    "skill://pdf-processing/invoice.md?q=1",
    "skill://pdf-processing/invoice.md#frag",
  };
  for (const std::string &badUri : badDirUris)
  {
    json item = json::object();
    item["uri"] = badUri;
    item["name"] = "invoice.md";
    CAPTURE(badUri);
    REQUIRE_THROWS_AS(skills::SkillDirectoryEntry::fromJson(item), std::invalid_argument);
  }

  const std::vector<std::string> badDirNames = {
    "",
    ".",
    "..",
    "a/b",
    "a\\b",
    "C:evil",
    "CON",
    "nul.md",
    "COM1.txt",
    "trailing.",
    "space ",
  };
  for (const std::string &badName : badDirNames)
  {
    json item = json::object();
    item["uri"] = "skill://pdf-processing/templates/invoice.md";
    item["name"] = badName;
    CAPTURE(badName);
    REQUIRE_THROWS_AS(skills::SkillDirectoryEntry::fromJson(item), std::invalid_argument);
  }
}
