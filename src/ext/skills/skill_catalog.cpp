#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "mcp/ext/skills/skill_catalog.hpp"

#include <jsoncons/json.hpp>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include "mcp/ext/skills/constants.hpp"
#include "mcp/ext/skills/detail/skill_uri.hpp"
#include "mcp/ext/skills/digest.hpp"
#include "mcp/ext/skills/dynamic_skill.hpp"
#include "mcp/ext/skills/frontmatter_error.hpp"
#include "mcp/ext/skills/skill.hpp"
#include "mcp/ext/skills/skill_catalog_options.hpp"
#include "mcp/ext/skills/skill_directory_entry.hpp"
#include "mcp/ext/skills/skill_file.hpp"
#include "mcp/ext/skills/skill_markdown.hpp"
#include "mcp/ext/skills/skill_resource.hpp"
#include "mcp/ext/skills/skill_warning.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_read_handler.hpp"

namespace mcp::ext::skills
{

namespace fs = std::filesystem;

static constexpr std::size_t kHashChunkBytes = 64ULL * 1024ULL;
static constexpr std::uint64_t kMaxSkillMarkdownBytes = kMaxSkillBytes;
static constexpr std::string_view kNotFollowed = "symlinks and other special files are not followed; copy the file instead";

enum class TreeEntryKind : std::uint8_t
{
  kFile,
  kDirectory,
  kUnsupported,
};

/// One entry of a skill tree, disk-backed or in memory.
struct TreeEntry
{
  std::string path;
  TreeEntryKind kind = TreeEntryKind::kFile;
  std::optional<fs::path> diskPath;
  std::shared_ptr<const std::string> bytes;
};

/// A file a skill serves: metadata only, plus the in-memory bytes when the
/// tree came from memory.
struct CatalogFile
{
  std::string uri;
  std::string name;
  std::string mimeType;
  std::uint64_t size = 0;
  std::string digest;
  std::optional<fs::path> diskPath;
  std::shared_ptr<const std::string> bytes;
};

struct DynamicEntry
{
  std::string rootUri;
  std::string markdownUri;
  DynamicSkill source;
};

/// What one add contributes; merged into the catalog only when complete.
struct CatalogPart
{
  std::map<std::string, Skill> skills;
  std::map<std::string, CatalogFile> files;
  std::map<std::string, std::vector<SkillDirectoryEntry>> directories;
};

/// The catalog's content; SkillCatalog::Impl is this state.
struct CatalogState
{
  SkillCatalogOptions options;
  std::map<std::string, Skill> skills;
  std::map<std::string, CatalogFile> files;
  std::map<std::string, std::vector<SkillDirectoryEntry>> directories;
  std::vector<DynamicEntry> dynamicSkills;

  auto warn(const SkillWarning &warning) const -> void
  {
    if (options.onWarning)
    {
      options.onWarning(warning);
      return;
    }
    std::cerr << "mcp skills: " << warning.path << ": " << warning.message << '\n';
  }
};

struct SkillCatalog::Impl : CatalogState
{
};

// ---------------------------------------------------------------------------
// Paths and hashing
// ---------------------------------------------------------------------------

static auto basenameOf(std::string_view path) -> std::string_view
{
  const std::size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

static auto dirnameOf(std::string_view path) -> std::string_view
{
  const std::size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
}

static auto isBelow(std::string_view directory, std::string_view path) -> bool
{
  return path.size() > directory.size() + 1 && path.substr(0, directory.size()) == directory && path[directory.size()] == '/';
}

static auto isHiddenPath(std::string_view path) -> bool
{
  const std::vector<std::string> segments = detail::splitPath(path);
  return std::any_of(segments.begin(), segments.end(), [](const std::string &segment) -> bool { return !segment.empty() && segment.front() == '.'; });
}

/// A `/`-separated relative path that stays inside its tree.
static auto isSafeRelativePath(std::string_view path) -> bool
{
  if (path.empty() || path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos || !detail::isValidUtf8(path))
  {
    return false;
  }
  const std::vector<std::string> segments = detail::splitPath(path);
  return std::all_of(segments.begin(), segments.end(), [](const std::string &segment) -> bool { return !segment.empty() && segment != "." && segment != ".."; });
}

static auto uriOfPath(std::string_view path) -> std::string
{
  return detail::skillUriFor(detail::splitPath(path));
}

struct DigestContextDeleter
{
  auto operator()(EVP_MD_CTX *context) const noexcept -> void { EVP_MD_CTX_free(context); }
};

struct HashedFile
{
  std::uint64_t size = 0;
  std::string digest;
};

using Sha256Bytes = std::array<unsigned char, SHA256_DIGEST_LENGTH>;

/// `sha256:` + lowercase hex of @p digest (the format of computeSkillDigest).
static auto hexDigest(const Sha256Bytes &digest) -> std::string
{
  static constexpr std::string_view kHex = "0123456789abcdef";
  static constexpr unsigned kNibbleBits = 4U;
  static constexpr unsigned kNibbleMask = 0x0FU;
  std::string out(kDigestPrefix);
  for (const unsigned char byte : digest)
  {
    const auto value = static_cast<unsigned>(byte);
    out.push_back(kHex[(value >> kNibbleBits) & kNibbleMask]);
    out.push_back(kHex[value & kNibbleMask]);
  }
  return out;
}

/// Streams a disk file through SHA-256 without holding it in memory.
static auto hashDiskFile(const fs::path &path) -> HashedFile
{
  std::ifstream stream(path, std::ios::binary);
  if (!stream)
  {
    throw std::runtime_error("cannot be read");
  }

  const std::unique_ptr<EVP_MD_CTX, DigestContextDeleter> context(EVP_MD_CTX_new());
  if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }

  HashedFile hashed;
  std::vector<char> buffer(kHashChunkBytes);
  while (stream)
  {
    stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize count = stream.gcount();
    if (count > 0)
    {
      if (EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(count)) != 1)
      {
        throw std::runtime_error("SHA-256 digest computation failed");
      }
      hashed.size += static_cast<std::uint64_t>(count);
    }
  }
  if (stream.bad())
  {
    throw std::runtime_error("cannot be read");
  }

  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest {};
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context.get(), digest.data(), &length) != 1 || length != digest.size())
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }
  hashed.digest = hexDigest(digest);
  return hashed;
}

static auto readDiskFile(const fs::path &path, std::uint64_t maxBytes) -> std::string
{
  std::error_code error;
  const std::uintmax_t size = fs::file_size(path, error);
  if (error)
  {
    throw std::runtime_error("cannot be read: " + error.message());
  }
  if (size > maxBytes)
  {
    throw std::runtime_error("is larger than " + std::to_string(maxBytes) + " bytes");
  }

  std::ifstream stream(path, std::ios::binary);
  if (!stream)
  {
    throw std::runtime_error("cannot be read");
  }
  std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  if (stream.bad())
  {
    throw std::runtime_error("cannot be read");
  }
  return bytes;
}

static auto entryBytes(const TreeEntry &entry, std::uint64_t maxBytes) -> std::string
{
  if (entry.bytes)
  {
    return *entry.bytes;
  }
  if (!entry.diskPath.has_value())
  {
    throw std::runtime_error("has no content");
  }
  return readDiskFile(*entry.diskPath, maxBytes);
}

static auto hashEntry(const TreeEntry &entry) -> HashedFile
{
  if (entry.bytes)
  {
    return HashedFile {static_cast<std::uint64_t>(entry.bytes->size()), computeSkillDigest(*entry.bytes)};
  }
  if (!entry.diskPath.has_value())
  {
    throw std::runtime_error("has no content");
  }
  return hashDiskFile(*entry.diskPath);
}

// ---------------------------------------------------------------------------
// Trees
// ---------------------------------------------------------------------------

static auto u8Name(const fs::path &path) -> std::string
{
  const auto name = path.filename().u8string();
  return {name.begin(), name.end()};
}

/// The entries of @p directory sorted by name.
static auto sortedChildren(const fs::path &directory, const std::string &relative) -> std::vector<fs::directory_entry>
{
  std::error_code error;
  std::vector<fs::directory_entry> children;
  fs::directory_iterator iterator(directory, error);
  const fs::directory_iterator end;
  while (!error && iterator != end)
  {
    children.push_back(*iterator);
    iterator.increment(error);
  }
  if (error)
  {
    std::string message = relative.empty() ? std::string(".") : relative;
    message += " cannot be listed: ";
    message += error.message();
    throw std::runtime_error(message);
  }
  std::sort(children.begin(), children.end(), [](const fs::directory_entry &lhs, const fs::directory_entry &rhs) -> bool { return u8Name(lhs.path()) < u8Name(rhs.path()); });
  return children;
}

/// A tree entry for @p child; symlinks and special files are never followed.
static auto classify(const fs::directory_entry &child, std::string path) -> TreeEntry
{
  std::error_code error;
  const fs::file_status status = child.symlink_status(error);
  TreeEntry entry {std::move(path), TreeEntryKind::kUnsupported, child.path(), nullptr};
  if (error)
  {
    return entry;
  }
  if (fs::is_directory(status))
  {
    entry.kind = TreeEntryKind::kDirectory;
  }
  else if (fs::is_regular_file(status))
  {
    entry.kind = TreeEntryKind::kFile;
  }
  return entry;
}

static auto joinPath(const std::string &relative, const std::string &name) -> std::string
{
  if (relative.empty())
  {
    return name;
  }
  std::string path = relative;
  path.push_back('/');
  path += name;
  return path;
}

/// Every non-hidden entry below @p root, each directory's entries sorted by name.
static auto walkDirectory(const fs::path &root, std::vector<std::string> &problems) -> std::vector<TreeEntry>
{
  std::error_code error;
  if (!fs::is_directory(fs::symlink_status(root, error)) || error)
  {
    throw std::runtime_error("skills directory " + root.string() + " is not a readable directory");
  }

  std::vector<TreeEntry> tree;
  std::vector<std::pair<fs::path, std::string>> pending {{root, std::string()}};
  while (!pending.empty())
  {
    const auto [directory, relative] = std::move(pending.back());
    pending.pop_back();

    std::vector<std::pair<fs::path, std::string>> subdirectories;
    for (const fs::directory_entry &child : sortedChildren(directory, relative))
    {
      const std::string name = u8Name(child.path());
      if (name.empty() || name.front() == '.')
      {
        continue;
      }
      const std::string path = joinPath(relative, name);
      if (!detail::isValidUtf8(name))
      {
        problems.push_back(path + ": the name is not valid UTF-8");
        continue;
      }

      TreeEntry entry = classify(child, path);
      if (entry.kind == TreeEntryKind::kDirectory)
      {
        subdirectories.emplace_back(child.path(), entry.path);
      }
      tree.push_back(std::move(entry));
    }
    // Reverse, so the stack visits subdirectories in name order.
    pending.insert(pending.end(), std::make_move_iterator(subdirectories.rbegin()), std::make_move_iterator(subdirectories.rend()));
  }
  return tree;
}

static auto memoryTree(const std::vector<SkillFile> &files, std::vector<std::string> &problems) -> std::vector<TreeEntry>
{
  std::map<std::string, TreeEntry> entries;
  std::set<std::string> directories;
  for (const SkillFile &file : files)
  {
    if (!isSafeRelativePath(file.path))
    {
      problems.push_back(file.path + ": paths must be relative and /-separated, without empty, '.' or '..' segments");
      continue;
    }
    if (isHiddenPath(file.path))
    {
      continue;
    }
    if (!entries.emplace(file.path, TreeEntry {file.path, TreeEntryKind::kFile, std::nullopt, std::make_shared<const std::string>(file.content)}).second)
    {
      problems.push_back(file.path + ": listed more than once");
    }
    for (std::string_view parent = dirnameOf(file.path); !parent.empty(); parent = dirnameOf(parent))
    {
      directories.insert(std::string(parent));
    }
  }

  for (const std::string &directory : directories)
  {
    if (entries.count(directory) != 0)
    {
      problems.push_back(directory + ": is both a file and a directory");
      continue;
    }
    entries.emplace(directory, TreeEntry {directory, TreeEntryKind::kDirectory, std::nullopt, nullptr});
  }

  std::vector<TreeEntry> tree;
  tree.reserve(entries.size());
  for (auto &entry : entries)
  {
    tree.push_back(std::move(entry.second));
  }
  return tree;
}

// ---------------------------------------------------------------------------
// Building skills from a tree
// ---------------------------------------------------------------------------

class TreeBuilder
{
public:
  TreeBuilder(const std::vector<TreeEntry> &tree, const CatalogState &catalog, std::vector<std::string> &problems)
    : tree_(tree)
    , catalog_(catalog)
    , problems_(problems)
  {
  }

  auto build() -> CatalogPart
  {
    collectSkillDirectories();
    reportUnsupportedOutsideSkills();
    for (const std::string &directory : skillDirectories_)
    {
      buildSkill(directory);
    }
    collectDirectories();
    return std::move(part_);
  }

private:
  auto collectSkillDirectories() -> void
  {
    for (const TreeEntry &entry : tree_)
    {
      if (entry.kind == TreeEntryKind::kDirectory || basenameOf(entry.path) != kSkillManifestFileName)
      {
        continue;
      }
      const std::string_view directory = dirnameOf(entry.path);
      if (directory.empty())
      {
        problems_.push_back(entry.path + ": a SKILL.md at the tree root has no skill path; register its parent directory instead");
        continue;
      }
      if (entry.kind == TreeEntryKind::kUnsupported)
      {
        problems_.push_back(entry.path + ": " + std::string(kNotFollowed));
        continue;
      }
      skillDirectories_.insert(std::string(directory));
    }
  }

  [[nodiscard]] auto insideSomeSkill(std::string_view path) const -> bool
  {
    return std::any_of(skillDirectories_.begin(), skillDirectories_.end(), [path](const std::string &directory) -> bool { return isBelow(directory, path); });
  }

  auto reportUnsupportedOutsideSkills() const -> void
  {
    for (const TreeEntry &entry : tree_)
    {
      if (entry.kind == TreeEntryKind::kUnsupported && basenameOf(entry.path) != kSkillManifestFileName && !insideSomeSkill(entry.path))
      {
        catalog_.warn(SkillWarning {entry.path, std::string(kNotFollowed) + " (skipped)"});
      }
    }
  }

  auto hashed(const TreeEntry &entry) -> HashedFile
  {
    const auto cached = hashes_.find(entry.path);
    if (cached != hashes_.end())
    {
      return cached->second;
    }
    HashedFile file = hashEntry(entry);
    hashes_.emplace(entry.path, file);
    return file;
  }

  auto parseManifest(const std::string &directory) -> std::optional<jsoncons::json>
  {
    const std::string manifestPath = directory + "/" + std::string(kSkillManifestFileName);
    const auto manifest = std::find_if(tree_.begin(), tree_.end(), [&manifestPath](const TreeEntry &entry) -> bool { return entry.path == manifestPath; });
    if (manifest == tree_.end())
    {
      problems_.push_back(manifestPath + ": missing");
      return std::nullopt;
    }
    try
    {
      const std::string bytes = entryBytes(*manifest, kMaxSkillMarkdownBytes);
      hashes_.emplace(manifest->path, HashedFile {static_cast<std::uint64_t>(bytes.size()), computeSkillDigest(bytes)});
      return SkillMarkdown::parse(bytes).frontmatter;
    }
    catch (const FrontmatterError &error)
    {
      problems_.push_back(manifestPath + ": frontmatter: " + error.what());
    }
    catch (const std::runtime_error &error)
    {
      problems_.push_back(manifestPath + ": " + error.what());
    }
    return std::nullopt;
  }

  auto addFile(const TreeEntry &entry, Skill &skill, std::uint64_t &totalBytes) -> bool
  {
    HashedFile file;
    try
    {
      file = hashed(entry);
    }
    catch (const std::runtime_error &error)
    {
      problems_.push_back(entry.path + ": " + error.what());
      return false;
    }

    const std::string uri = uriOfPath(entry.path);
    skill.resources.push_back(SkillResource {uri, file.digest, file.size});
    totalBytes += file.size;
    part_.files.emplace(uri,
                        CatalogFile {uri, std::string(basenameOf(entry.path)), detail::mimeTypeFor(basenameOf(entry.path)), file.size, file.digest, entry.diskPath, entry.bytes});
    return true;
  }

  auto buildSkill(const std::string &directory) -> void
  {
    const std::optional<jsoncons::json> frontmatter = parseManifest(directory);
    if (!frontmatter.has_value())
    {
      return;
    }

    Skill skill;
    skill.uri = uriOfPath(directory + "/" + std::string(kSkillManifestFileName));
    skill.frontmatter = *frontmatter;
    std::uint64_t totalBytes = 0;
    bool complete = true;
    for (const TreeEntry &entry : tree_)
    {
      if (!isBelow(directory, entry.path))
      {
        continue;
      }
      if (entry.kind == TreeEntryKind::kUnsupported)
      {
        problems_.push_back(entry.path + ": " + std::string(kNotFollowed));
        complete = false;
      }
      else if (entry.kind == TreeEntryKind::kFile)
      {
        complete = addFile(entry, skill, totalBytes) && complete;
      }
    }
    if (!complete)
    {
      return;
    }

    std::sort(skill.resources.begin(), skill.resources.end(), [](const SkillResource &lhs, const SkillResource &rhs) -> bool { return lhs.uri < rhs.uri; });
    const std::string manifestPath = directory + "/" + std::string(kSkillManifestFileName);
    for (const std::string &problem : skill.problems())
    {
      std::string message = manifestPath;
      message += ": ";
      message += problem;
      problems_.push_back(std::move(message));
    }
    if (skill.resources.size() > catalog_.options.warnFileCount || totalBytes > catalog_.options.warnTotalBytes)
    {
      std::string message = std::to_string(skill.resources.size());
      message += " files / ";
      message += std::to_string(totalBytes);
      message += " bytes exceeds the limit of ";
      message += std::to_string(catalog_.options.warnFileCount);
      message += " files / ";
      message += std::to_string(catalog_.options.warnTotalBytes);
      message += " bytes; some hosts may decline this skill";
      catalog_.warn(SkillWarning {directory, std::move(message)});
    }
    part_.skills.emplace(skill.uri, std::move(skill));
  }

  auto collectDirectories() -> void
  {
    std::set<std::string> directoryPaths(skillDirectories_.begin(), skillDirectories_.end());
    for (const TreeEntry &entry : tree_)
    {
      if (entry.kind == TreeEntryKind::kDirectory && insideSomeSkill(entry.path))
      {
        directoryPaths.insert(entry.path);
      }
    }

    for (const std::string &directory : directoryPaths)
    {
      std::vector<SkillDirectoryEntry> children;
      for (const TreeEntry &entry : tree_)
      {
        if (dirnameOf(entry.path) != directory)
        {
          continue;
        }
        const std::string uri = uriOfPath(entry.path);
        if (entry.kind == TreeEntryKind::kDirectory)
        {
          children.push_back(SkillDirectoryEntry {uri, std::string(basenameOf(entry.path)), std::string(kDirectoryMimeType), std::nullopt});
          continue;
        }
        const auto file = part_.files.find(uri);
        if (entry.kind == TreeEntryKind::kFile && file != part_.files.end())
        {
          children.push_back(SkillDirectoryEntry {uri, file->second.name, file->second.mimeType, file->second.size});
        }
      }
      std::sort(children.begin(), children.end(), [](const SkillDirectoryEntry &lhs, const SkillDirectoryEntry &rhs) -> bool { return lhs.uri < rhs.uri; });
      part_.directories.emplace(uriOfPath(directory), std::move(children));
    }
  }

  const std::vector<TreeEntry> &tree_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  const CatalogState &catalog_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::vector<std::string> &problems_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::set<std::string> skillDirectories_;
  std::map<std::string, HashedFile> hashes_;
  CatalogPart part_;
};

static auto throwProblems(std::string_view what, const std::vector<std::string> &problems) -> void
{
  if (problems.empty())
  {
    return;
  }
  std::string message = "cannot register " + std::string(what) + ":";
  for (const std::string &problem : problems)
  {
    message += "\n  " + problem;
  }
  throw std::invalid_argument(message);
}

/// The root URI of every registered skill, static and dynamic.
static auto skillRoots(const CatalogState &impl) -> std::vector<std::string>
{
  std::vector<std::string> roots;
  roots.reserve(impl.skills.size() + impl.dynamicSkills.size());
  for (const auto &entry : impl.skills)
  {
    roots.push_back(entry.second.rootUri());
  }
  for (const DynamicEntry &entry : impl.dynamicSkills)
  {
    roots.push_back(entry.rootUri);
  }
  return roots;
}

/// Problems merging skills with these roots and files into @p impl.
static auto conflicts(const CatalogState &impl, const std::vector<std::string> &newRoots, const std::vector<std::string> &newFiles) -> std::vector<std::string>
{
  std::vector<std::string> problems;
  const std::vector<std::string> existing = skillRoots(impl);
  for (const std::string &root : newRoots)
  {
    for (const std::string &other : existing)
    {
      if (root == other || isBelow(root, other) || isBelow(other, root))
      {
        std::string problem = root;
        problem += ": overlaps the registered skill directory ";
        problem += other;
        problems.push_back(std::move(problem));
      }
    }
  }
  for (const std::string &uri : newFiles)
  {
    if (impl.files.count(uri) != 0)
    {
      problems.push_back(uri + ": already served by another skill");
    }
  }
  return problems;
}

static auto mergePart(CatalogState &impl, CatalogPart part, std::string_view what) -> void
{
  std::vector<std::string> roots;
  roots.reserve(part.skills.size());
  for (const auto &entry : part.skills)
  {
    roots.push_back(entry.second.rootUri());
  }
  std::vector<std::string> files;
  files.reserve(part.files.size());
  for (const auto &entry : part.files)
  {
    files.push_back(entry.first);
  }
  throwProblems(what, conflicts(impl, roots, files));

  impl.skills.merge(part.skills);
  impl.files.merge(part.files);
  impl.directories.merge(part.directories);
}

// ---------------------------------------------------------------------------
// SkillCatalog
// ---------------------------------------------------------------------------

SkillCatalog::SkillCatalog(SkillCatalogOptions options)
  : impl_(std::make_unique<Impl>())
{
  impl_->options = std::move(options);
}

SkillCatalog::~SkillCatalog() = default;

SkillCatalog::SkillCatalog(SkillCatalog &&other) noexcept = default;

auto SkillCatalog::operator=(SkillCatalog &&other) noexcept -> SkillCatalog & = default;

auto SkillCatalog::addDirectory(const fs::path &root) -> void
{
  std::vector<std::string> problems;
  const std::vector<TreeEntry> tree = walkDirectory(root, problems);
  CatalogPart part = TreeBuilder(tree, *impl_, problems).build();
  throwProblems("skills from " + root.string(), problems);
  if (part.skills.empty())
  {
    impl_->warn(SkillWarning {".", "no skills found in " + root.string() + " (a skill is a directory containing SKILL.md)"});
  }
  mergePart(*impl_, std::move(part), "skills from " + root.string());
}

auto SkillCatalog::addFiles(const std::vector<SkillFile> &files) -> void
{
  std::vector<std::string> problems;
  const std::vector<TreeEntry> tree = memoryTree(files, problems);
  CatalogPart part = TreeBuilder(tree, *impl_, problems).build();
  throwProblems("in-memory skills", problems);
  if (part.skills.empty())
  {
    impl_->warn(SkillWarning {".", "no skills found in the in-memory files (a skill is a directory containing SKILL.md)"});
  }
  mergePart(*impl_, std::move(part), "in-memory skills");
}

auto SkillCatalog::addDynamicSkill(DynamicSkill skill) -> void
{
  std::vector<std::string> problems;
  if (!isSafeRelativePath(skill.skillPath) || isHiddenPath(skill.skillPath))
  {
    problems.push_back(skill.skillPath + ": a skill path must be relative and /-separated, without empty, hidden, '.' or '..' segments");
  }
  if (!skill.readFile)
  {
    problems.push_back(skill.skillPath + ": readFile is required");
  }
  throwProblems("dynamic skill", problems);

  Skill entry;
  entry.uri = uriOfPath(skill.skillPath + "/" + std::string(kSkillManifestFileName));
  entry.dynamic = true;
  const std::optional<std::string> markdown = skill.readFile(kSkillManifestFileName);
  if (!markdown.has_value())
  {
    problems.push_back(skill.skillPath + ": readFile returned no SKILL.md");
  }
  else
  {
    try
    {
      entry.frontmatter = SkillMarkdown::parse(*markdown).frontmatter;
      for (const std::string &problem : entry.problems())
      {
        problems.push_back(skill.skillPath + "/SKILL.md: " + problem);
      }
    }
    catch (const FrontmatterError &error)
    {
      problems.push_back(skill.skillPath + "/SKILL.md: frontmatter: " + error.what());
    }
  }
  throwProblems("dynamic skill", problems);

  const std::string root = entry.rootUri();
  throwProblems("dynamic skill", conflicts(*impl_, {root}, {}));
  impl_->dynamicSkills.push_back(DynamicEntry {root, entry.uri, std::move(skill)});
  impl_->skills.emplace(entry.uri, std::move(entry));
}

auto SkillCatalog::skills() const -> std::vector<Skill>
{
  std::vector<Skill> entries;
  entries.reserve(impl_->skills.size());
  for (const auto &entry : impl_->skills)
  {
    entries.push_back(entry.second);
  }
  return entries;
}

auto SkillCatalog::findSkill(std::string_view uri) const -> std::optional<Skill>
{
  const auto match = impl_->skills.find(std::string(uri));
  if (match == impl_->skills.end())
  {
    return std::nullopt;
  }
  return match->second;
}

static auto contentFor(std::string uri, std::string bytes, std::string mimeType) -> server::ResourceContent
{
  // Text whenever the bytes are valid UTF-8, whatever the MIME type; a blob otherwise.
  if (detail::isValidUtf8(bytes))
  {
    return server::ResourceContent::text(std::move(uri), std::move(bytes), std::move(mimeType));
  }
  return server::ResourceContent::blobBase64(std::move(uri), server::detail::encodeStandardBase64(bytes), std::move(mimeType));
}

[[noreturn]] static auto throwInternal(const std::string &message) -> void
{
  throw server::ResourceReadError(jsonrpc::makeInternalError(std::nullopt, message));
}

/// The current bytes of a disk-backed file, only while it is still a regular
/// file (a later symlink swap is never followed).
static auto currentDiskBytes(const CatalogState &impl, const CatalogFile &file) -> std::string
{
  std::error_code error;
  const bool regular = file.diskPath.has_value() && fs::is_regular_file(fs::symlink_status(*file.diskPath, error)) && !error;
  if (!regular || !file.diskPath.has_value())
  {
    impl.warn(SkillWarning {file.uri, "is no longer a regular file"});
    throwInternal(file.uri + " could not be read");
  }

  try
  {
    return readDiskFile(*file.diskPath, file.size);
  }
  catch (const std::runtime_error &readError)
  {
    impl.warn(SkillWarning {file.uri, std::string("could not be read: ") + readError.what()});
    throwInternal(file.uri + " could not be read");
  }
}

static auto readCatalogFile(const CatalogState &impl, const CatalogFile &file) -> server::ResourceContent
{
  if (file.bytes)
  {
    return contentFor(file.uri, *file.bytes, file.mimeType);
  }

  std::string bytes = currentDiskBytes(impl, file);
  if (static_cast<std::uint64_t>(bytes.size()) != file.size || computeSkillDigest(bytes) != file.digest)
  {
    impl.warn(SkillWarning {file.uri, "changed since the skills catalog was built; rebuild it"});
    throwInternal(file.uri + " changed since the skills catalog was built");
  }
  return contentFor(file.uri, std::move(bytes), file.mimeType);
}

/// The decoded `/`-separated path of @p uri below @p rootUri.
static auto relativePathBelow(std::string_view rootUri, std::string_view uri) -> std::string
{
  std::string relative;
  for (const std::string &segment : detail::splitPath(uri.substr(rootUri.size() + 1)))
  {
    if (!relative.empty())
    {
      relative.push_back('/');
    }
    relative += detail::percentDecode(segment);
  }
  return relative;
}

auto SkillCatalog::readFile(std::string_view uri) const -> std::optional<server::ResourceContent>
{
  const auto file = impl_->files.find(std::string(uri));
  if (file != impl_->files.end())
  {
    return readCatalogFile(*impl_, file->second);
  }

  for (const DynamicEntry &entry : impl_->dynamicSkills)
  {
    if (uri != entry.markdownUri && !detail::isWithinRoot(entry.rootUri, uri))
    {
      continue;
    }
    const std::string relative = relativePathBelow(entry.rootUri, uri);
    std::optional<std::string> bytes = entry.source.readFile(relative);
    if (!bytes.has_value())
    {
      return std::nullopt;
    }
    return contentFor(std::string(uri), std::move(*bytes), detail::mimeTypeFor(basenameOf(relative)));
  }
  return std::nullopt;
}

static auto dynamicChildren(const DynamicEntry &entry, std::string_view uri) -> std::optional<std::vector<SkillDirectoryEntry>>
{
  const std::string relative = uri == entry.rootUri ? std::string() : relativePathBelow(entry.rootUri, uri);
  const std::optional<std::vector<std::string>> names = entry.source.listDirectory(relative);
  if (!names.has_value())
  {
    return std::nullopt;
  }

  std::vector<SkillDirectoryEntry> children;
  for (const std::string &listed : *names)
  {
    const bool directory = !listed.empty() && listed.back() == '/';
    const std::string name = directory ? listed.substr(0, listed.size() - 1) : listed;
    if (!isSafeRelativePath(name) || name.find('/') != std::string::npos)
    {
      continue;
    }
    const std::string childUri = std::string(uri) + "/" + detail::percentEncodePathSegment(name);
    if (directory)
    {
      children.push_back(SkillDirectoryEntry {childUri, name, std::string(kDirectoryMimeType), std::nullopt});
    }
    else
    {
      children.push_back(SkillDirectoryEntry {childUri, name, detail::mimeTypeFor(name), std::nullopt});
    }
  }
  std::sort(children.begin(), children.end(), [](const SkillDirectoryEntry &lhs, const SkillDirectoryEntry &rhs) -> bool { return lhs.uri < rhs.uri; });
  return children;
}

auto SkillCatalog::readDirectory(std::string_view uri) const -> std::optional<std::vector<SkillDirectoryEntry>>
{
  const auto directory = impl_->directories.find(std::string(uri));
  if (directory != impl_->directories.end())
  {
    return directory->second;
  }

  for (const DynamicEntry &entry : impl_->dynamicSkills)
  {
    if (entry.source.listDirectory && (uri == entry.rootUri || (detail::isWithinRoot(entry.rootUri, uri) && uri != entry.markdownUri)))
    {
      return dynamicChildren(entry, uri);
    }
  }
  return std::nullopt;
}

}  // namespace mcp::ext::skills
