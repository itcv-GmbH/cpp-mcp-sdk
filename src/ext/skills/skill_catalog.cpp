#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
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

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>

#  include <dirent.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include <jsoncons/json.hpp>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include "mcp/ext/skills/constants.hpp"
#include "mcp/ext/skills/detail/skill_uri.hpp"
#include "mcp/ext/skills/digest.hpp"
#include "mcp/ext/skills/dynamic_skill.hpp"
#include "mcp/ext/skills/frontmatter_error.hpp"
#include "mcp/ext/skills/skill.hpp"
#include "mcp/ext/skills/skill_catalog.hpp"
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
/// Room for what surrounds a result's content in a response: the JSON-RPC
/// envelope with any integer id, `resultType`, `ttlMs`, `cacheScope` and the
/// `_meta` serverInfo a 2026-07-28 server adds (about 200 bytes with a short
/// server name), so estimates err high unless that name runs to hundreds of
/// bytes.
static constexpr std::uint64_t kResponseOverheadBytes = 512;

enum class TreeEntryKind : std::uint8_t
{
  kFile,
  kDirectory,
  kUnsupported,
};

struct DiskRoot;

/// Location of a disk-backed file relative to its registered skill tree root.
struct DiskLocation
{
  std::shared_ptr<const DiskRoot> root;
  std::string relativePath;
};

/// One entry of a skill tree, disk-backed or in memory.
struct TreeEntry
{
  std::string path;
  TreeEntryKind kind = TreeEntryKind::kFile;
  std::optional<DiskLocation> diskLocation;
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
  std::optional<DiskLocation> diskLocation;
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

static auto joinSegments(const std::vector<std::string> &segments) -> std::string
{
  std::string joined;
  for (const std::string &segment : segments)
  {
    if (!joined.empty())
    {
      joined.push_back('/');
    }
    joined += segment;
  }
  return joined;
}

static auto cleanDirectoryPath(const fs::path &root) -> fs::path
{
  fs::path cleaned = root;
  while (!cleaned.relative_path().empty() && !cleaned.has_filename())
  {
    cleaned = cleaned.parent_path();
  }
  return cleaned;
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
  /// Length of the JSON string the file is served as (ServedLength).
  std::uint64_t servedLength = 0;
};

/// Measures, chunk by chunk, the JSON string value contentFor() serves a
/// file's bytes as: the text with jsoncons' default escaping when they are
/// UTF-8, base64 otherwise. UTF-8 is checked with detail::isValidUtf8 on
/// whole sequences; one cut at a chunk's end is completed by the next chunk.
class ServedLength
{
public:
  auto update(std::string_view chunk) -> void
  {
    size_ += chunk.size();
    for (const char character : chunk)
    {
      escaped_ += escapedLength(static_cast<unsigned char>(character));
    }
    if (!utf8_)
    {
      return;
    }
    if (!pending_.empty())
    {
      const std::size_t width = sequenceWidth(pending_.front());
      const std::size_t missing = std::min(width - pending_.size(), chunk.size());
      pending_.append(chunk.substr(0, missing));
      chunk.remove_prefix(missing);
      if (pending_.size() < width)
      {
        return;
      }
      utf8_ = detail::isValidUtf8(pending_);
      pending_.clear();
    }
    const std::size_t complete = completeLength(chunk);
    utf8_ = utf8_ && detail::isValidUtf8(chunk.substr(0, complete));
    pending_.assign(chunk.substr(complete));
  }

  [[nodiscard]] auto finish() const -> std::uint64_t
  {
    if (utf8_ && pending_.empty())
    {
      return escaped_;
    }
    return (size_ + kBase64GroupBytes - 1) / kBase64GroupBytes * kBase64GroupChars;
  }

  [[nodiscard]] static auto of(std::string_view bytes) -> std::uint64_t
  {
    ServedLength length;
    length.update(bytes);
    return length.finish();
  }

private:
  static constexpr std::uint64_t kBase64GroupBytes = 3;
  static constexpr std::uint64_t kBase64GroupChars = 4;
  static constexpr unsigned char kFirstPrintable = 0x20U;
  static constexpr unsigned char kDelete = 0x7FU;
  static constexpr std::uint64_t kShortEscapeLength = 2;  // `\n`
  static constexpr std::uint64_t kUnicodeEscapeLength = 6;  // `\u0001`
  static constexpr std::size_t kMaxSequenceWidth = 4;
  static constexpr unsigned char kContinuationMask = 0xC0U;
  static constexpr unsigned char kContinuationTag = 0x80U;
  static constexpr unsigned char kTwoByteMask = 0xE0U;
  static constexpr unsigned char kTwoByteTag = 0xC0U;
  static constexpr unsigned char kThreeByteMask = 0xF0U;
  static constexpr unsigned char kThreeByteTag = 0xE0U;
  static constexpr unsigned char kFourByteMask = 0xF8U;
  static constexpr unsigned char kFourByteTag = 0xF0U;

  /// Bytes @p byte takes inside a JSON string as jsoncons writes it.
  static auto escapedLength(unsigned char byte) -> std::uint64_t
  {
    if (byte == '"' || byte == '\\' || byte == '\b' || byte == '\f' || byte == '\n' || byte == '\r' || byte == '\t')
    {
      return kShortEscapeLength;
    }
    return byte < kFirstPrintable || byte == kDelete ? kUnicodeEscapeLength : 1;
  }

  /// The length of the UTF-8 sequence @p lead starts; 1 for any other byte.
  static auto sequenceWidth(char lead) -> std::size_t
  {
    const auto byte = static_cast<unsigned char>(lead);
    if ((byte & kTwoByteMask) == kTwoByteTag)
    {
      return 2;
    }
    if ((byte & kThreeByteMask) == kThreeByteTag)
    {
      return 3;
    }
    if ((byte & kFourByteMask) == kFourByteTag)
    {
      return kMaxSequenceWidth;
    }
    return 1;
  }

  /// The length of @p chunk without a sequence cut at its end.
  static auto completeLength(std::string_view chunk) -> std::size_t
  {
    for (std::size_t back = 1; back < kMaxSequenceWidth && back <= chunk.size(); ++back)
    {
      const char last = chunk[chunk.size() - back];
      if ((static_cast<unsigned char>(last) & kContinuationMask) != kContinuationTag)
      {
        return sequenceWidth(last) > back ? chunk.size() - back : chunk.size();
      }
    }
    return chunk.size();
  }

  std::uint64_t size_ = 0;
  std::uint64_t escaped_ = 0;
  bool utf8_ = true;
  std::string pending_;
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

// ---------------------------------------------------------------------------
// Bounded, no-follow disk I/O
// ---------------------------------------------------------------------------

#ifdef _WIN32

static constexpr unsigned kDwordBits = 32U;

class UniqueHandle
{
public:
  UniqueHandle() noexcept = default;

  explicit UniqueHandle(HANDLE handle) noexcept
    : handle_(handle)
  {
  }

  ~UniqueHandle() noexcept { reset(); }

  UniqueHandle(const UniqueHandle &) = delete;
  auto operator=(const UniqueHandle &) -> UniqueHandle & = delete;

  UniqueHandle(UniqueHandle &&other) noexcept
    : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE))
  {
  }

  auto operator=(UniqueHandle &&other) noexcept -> UniqueHandle &
  {
    if (this != &other)
    {
      reset();
      handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
    }
    return *this;
  }

  [[nodiscard]] auto valid() const noexcept -> bool { return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr; }
  [[nodiscard]] auto get() const noexcept -> HANDLE { return handle_; }

private:
  auto reset() noexcept -> void
  {
    if (valid())
    {
      static_cast<void>(::CloseHandle(handle_));
      handle_ = INVALID_HANDLE_VALUE;
    }
  }

  HANDLE handle_ = INVALID_HANDLE_VALUE;
};

static auto finalPathOf(HANDLE handle) -> std::wstring
{
  const DWORD required = ::GetFinalPathNameByHandleW(handle, nullptr, 0U, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
  if (required == 0U)
  {
    throw std::runtime_error("cannot resolve file path");
  }
  std::wstring buffer(static_cast<std::size_t>(required), L'\0');
  const DWORD written = ::GetFinalPathNameByHandleW(handle, buffer.data(), required, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
  if (written == 0U || written >= required)
  {
    throw std::runtime_error("cannot resolve file path");
  }
  buffer.resize(static_cast<std::size_t>(written));
  return buffer;
}

static auto appendFinalPathSegment(const std::wstring &parentFinal, const std::wstring &segment) -> std::wstring
{
  std::wstring expected = parentFinal;
  if (!expected.empty() && expected.back() != L'\\')
  {
    expected.push_back(L'\\');
  }
  expected.append(segment);
  return expected;
}

static auto isSameFinalPath(const std::wstring &actual, const std::wstring &expected) noexcept -> bool
{
  if (actual.empty() || actual.size() != expected.size() || actual.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
  {
    return false;
  }
  const auto length = static_cast<int>(actual.size());
  return ::CompareStringOrdinal(actual.data(), length, expected.data(), length, TRUE) == CSTR_EQUAL;
}

static auto verifyNonReparseDirectory(const fs::path &directory) -> UniqueHandle
{
  // Request FILE_LIST_DIRECTORY (a data-access right) without FILE_SHARE_DELETE so MS-FSA
  // enforces share-mode locking and blocks rename/delete of this directory while held open.
  UniqueHandle handle(::CreateFileW(directory.c_str(),
                                    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                    nullptr));
  if (!handle.valid())
  {
    throw std::runtime_error("cannot open directory");
  }
  BY_HANDLE_FILE_INFORMATION info {};
  if (::GetFileInformationByHandle(handle.get(), &info) == 0 || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U
      || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U)
  {
    throw std::runtime_error("directory is a reparse point or not a directory");
  }
  return handle;
}

struct DiskRoot
{
  fs::path rootPath;
  std::wstring rootFinalPath;
};

struct PinnedDirectory
{
  fs::path path;
  std::wstring finalPath;
  std::vector<UniqueHandle> handles;
};

static auto pinDirectoryChain(const DiskRoot &root, const std::vector<std::string> &segments, std::size_t count) -> PinnedDirectory
{
  PinnedDirectory pinned;
  pinned.path = root.rootPath;
  pinned.finalPath = root.rootFinalPath;
  pinned.handles.reserve(count + 1U);

  UniqueHandle rootHandle = verifyNonReparseDirectory(pinned.path);
  if (!isSameFinalPath(finalPathOf(rootHandle.get()), pinned.finalPath))
  {
    throw std::runtime_error("escaped the skill root");
  }
  pinned.handles.push_back(std::move(rootHandle));

  for (std::size_t index = 0; index < count; ++index)
  {
    const fs::path segmentPath = fs::u8path(segments[index]);
    pinned.path /= segmentPath;
    pinned.finalPath = appendFinalPathSegment(pinned.finalPath, segmentPath.native());
    UniqueHandle dirHandle = verifyNonReparseDirectory(pinned.path);
    if (!isSameFinalPath(finalPathOf(dirHandle.get()), pinned.finalPath))
    {
      throw std::runtime_error("escaped the skill root");
    }
    pinned.handles.push_back(std::move(dirHandle));
  }
  return pinned;
}

static auto openDiskRoot(const fs::path &root) -> std::shared_ptr<const DiskRoot>
{
  std::error_code absError;
  const fs::path absoluteRoot = fs::absolute(cleanDirectoryPath(root), absError);
  if (absError || absoluteRoot.empty())
  {
    throw std::runtime_error("skills directory " + root.string() + " is not a readable directory");
  }
  const fs::path cleaned = cleanDirectoryPath(absoluteRoot);
  try
  {
    const UniqueHandle handle = verifyNonReparseDirectory(cleaned);
    auto opened = std::make_shared<DiskRoot>();
    opened->rootPath = cleaned;
    opened->rootFinalPath = finalPathOf(handle.get());
    return opened;
  }
  catch (const std::runtime_error &)
  {
    throw std::runtime_error("skills directory " + root.string() + " is not a readable directory");
  }
}

struct OpenedDiskFile
{
  UniqueHandle handle;
  std::uint64_t reportedSize = 0;
};

static auto openDiskRegularFile(const DiskLocation &location) -> OpenedDiskFile
{
  if (!location.root)
  {
    throw std::runtime_error("has no disk root");
  }
  const std::vector<std::string> segments = detail::splitPath(location.relativePath);
  if (segments.empty())
  {
    throw std::runtime_error("empty relative path");
  }

  const PinnedDirectory parentDir = pinDirectoryChain(*location.root, segments, segments.size() - 1U);
  const fs::path leafSegment = fs::u8path(segments.back());
  const fs::path leaf = parentDir.path / leafSegment;
  const std::wstring expectedLeafFinal = appendFinalPathSegment(parentDir.finalPath, leafSegment.native());

  UniqueHandle handle(
    ::CreateFileW(leaf.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!handle.valid())
  {
    throw std::runtime_error("cannot be opened");
  }
  if (::GetFileType(handle.get()) != FILE_TYPE_DISK)
  {
    throw std::runtime_error("is not a regular disk file");
  }
  BY_HANDLE_FILE_INFORMATION info {};
  if (::GetFileInformationByHandle(handle.get(), &info) == 0 || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U
      || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U)
  {
    throw std::runtime_error("is a reparse point or directory");
  }
  if (!isSameFinalPath(finalPathOf(handle.get()), expectedLeafFinal))
  {
    throw std::runtime_error("escaped the skill root");
  }
  const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << kDwordBits) | static_cast<std::uint64_t>(info.nFileSizeLow);
  return OpenedDiskFile {std::move(handle), size};
}

static auto readChunk(const OpenedDiskFile &opened, char *buffer, std::size_t count) -> std::size_t
{
  DWORD bytesRead = 0;
  if (::ReadFile(opened.handle.get(), buffer, static_cast<DWORD>(count), &bytesRead, nullptr) == 0)
  {
    throw std::runtime_error("cannot be read");
  }
  return static_cast<std::size_t>(bytesRead);
}

#else

class UniqueFd
{
public:
  UniqueFd() noexcept = default;

  explicit UniqueFd(int fd) noexcept
    : fd_(fd)
  {
  }

  ~UniqueFd() noexcept { reset(); }

  UniqueFd(const UniqueFd &) = delete;
  auto operator=(const UniqueFd &) -> UniqueFd & = delete;

  UniqueFd(UniqueFd &&other) noexcept
    : fd_(std::exchange(other.fd_, -1))
  {
  }

  auto operator=(UniqueFd &&other) noexcept -> UniqueFd &
  {
    if (this != &other)
    {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  [[nodiscard]] auto valid() const noexcept -> bool { return fd_ >= 0; }
  [[nodiscard]] auto get() const noexcept -> int { return fd_; }

  auto release() noexcept -> int { return std::exchange(fd_, -1); }

private:
  auto reset() noexcept -> void
  {
    if (fd_ >= 0)
    {
      static_cast<void>(::close(fd_));
      fd_ = -1;
    }
  }

  int fd_ = -1;
};

static auto openPathNoFollow(const char *path, int flags) noexcept -> UniqueFd
{
  while (true)
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg)
    const int fd = ::open(path, flags);
    if (fd < 0 && errno == EINTR)
    {
      continue;
    }
    return UniqueFd(fd);
  }
}

static auto openAtNoFollow(int dirFd, const char *name, int flags) noexcept -> UniqueFd
{
  while (true)
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg)
    const int fd = ::openat(dirFd, name, flags);
    if (fd < 0 && errno == EINTR)
    {
      continue;
    }
    return UniqueFd(fd);
  }
}

static auto dupCloexec(int fd) -> UniqueFd
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg)
  const int duplicated = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (duplicated < 0)
  {
    throw std::runtime_error("cannot duplicate directory descriptor");
  }
  return UniqueFd(duplicated);
}

static auto walkDirectories(int rootFd, const std::vector<std::string> &segments, std::size_t count) -> UniqueFd
{
  UniqueFd current;
  int parentFd = rootFd;
  for (std::size_t index = 0; index < count; ++index)
  {
    UniqueFd next = openAtNoFollow(parentFd, segments[index].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (!next.valid())
    {
      throw std::runtime_error("cannot open directory component");
    }
    struct stat info {};
    if (::fstat(next.get(), &info) != 0 || !S_ISDIR(info.st_mode))
    {
      throw std::runtime_error("directory component is not a directory");
    }
    current = std::move(next);
    parentFd = current.get();
  }
  if (!current.valid())
  {
    return dupCloexec(rootFd);
  }
  return current;
}

struct DiskRoot
{
  fs::path rootPath;
  UniqueFd rootFd;
};

static auto openDiskRoot(const fs::path &root) -> std::shared_ptr<const DiskRoot>
{
  const fs::path cleaned = cleanDirectoryPath(root);
  UniqueFd rootFd = openPathNoFollow(cleaned.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  struct stat info {};
  if (!rootFd.valid() || ::fstat(rootFd.get(), &info) != 0 || !S_ISDIR(info.st_mode))
  {
    throw std::runtime_error("skills directory " + root.string() + " is not a readable directory");
  }
  auto opened = std::make_shared<DiskRoot>();
  opened->rootPath = cleaned;
  opened->rootFd = std::move(rootFd);
  return opened;
}

struct OpenedDiskFile
{
  UniqueFd fd;
  std::uint64_t reportedSize = 0;
};

static auto openDiskRegularFile(const DiskLocation &location) -> OpenedDiskFile
{
  if (!location.root || !location.root->rootFd.valid())
  {
    throw std::runtime_error("has no disk root");
  }
  const std::vector<std::string> segments = detail::splitPath(location.relativePath);
  if (segments.empty())
  {
    throw std::runtime_error("empty relative path");
  }

  UniqueFd parentDir;
  int parentFd = location.root->rootFd.get();
  if (segments.size() > 1U)
  {
    parentDir = walkDirectories(location.root->rootFd.get(), segments, segments.size() - 1U);
    parentFd = parentDir.get();
  }

  UniqueFd fileFd = openAtNoFollow(parentFd, segments.back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (!fileFd.valid())
  {
    throw std::runtime_error("is not a regular file inside the skill root");
  }
  struct stat info {};
  if (::fstat(fileFd.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0)
  {
    throw std::runtime_error("is not a regular file");
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg)
  const int fileFlags = ::fcntl(fileFd.get(), F_GETFL);
  if (fileFlags < 0)
  {
    throw std::runtime_error("cannot query file status flags");
  }
  const auto nonBlockingBit = static_cast<unsigned>(O_NONBLOCK);
  const auto unsignedFlags = static_cast<unsigned>(fileFlags);
  if ((unsignedFlags & nonBlockingBit) != 0U)
  {
    const auto blockingFlags = static_cast<int>(unsignedFlags & ~nonBlockingBit);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg)
    if (::fcntl(fileFd.get(), F_SETFL, blockingFlags) != 0)
    {
      throw std::runtime_error("cannot clear non-blocking flag");
    }
  }
  return OpenedDiskFile {std::move(fileFd), static_cast<std::uint64_t>(info.st_size)};
}

static auto readChunk(const OpenedDiskFile &opened, char *buffer, std::size_t count) -> std::size_t
{
  while (true)
  {
    const ssize_t result = ::read(opened.fd.get(), buffer, count);
    if (result < 0)
    {
      if (errno == EINTR)
      {
        continue;
      }
      throw std::runtime_error("cannot be read");
    }
    return static_cast<std::size_t>(result);
  }
}

#endif

/// Streams a regular disk file strictly inside its registered root, reading at
/// most @p maxBytes + 1 bytes total, optionally collecting the bytes into
/// @p collected (bounded to at most @p maxBytes) and invoking @p onChunk for
/// each chunk within @p maxBytes.
template<typename OnChunk>
static auto streamDiskFile(const DiskLocation &location, std::uint64_t maxBytes, std::string *collected, const OnChunk &onChunk) -> void
{
  const OpenedDiskFile opened = openDiskRegularFile(location);
  if (opened.reportedSize > maxBytes)
  {
    throw std::runtime_error("is larger than " + std::to_string(maxBytes) + " bytes");
  }
  if (collected != nullptr)
  {
    collected->reserve(static_cast<std::size_t>(opened.reportedSize));
  }

  const std::uint64_t cappedBuffer = maxBytes < static_cast<std::uint64_t>(kHashChunkBytes) ? maxBytes + 1U : static_cast<std::uint64_t>(kHashChunkBytes);
  std::vector<char> buffer(static_cast<std::size_t>(cappedBuffer));
  std::uint64_t totalRead = 0;
  while (true)
  {
    const std::uint64_t remaining = maxBytes - totalRead;
    const std::uint64_t want = remaining < static_cast<std::uint64_t>(buffer.size()) ? remaining + 1U : static_cast<std::uint64_t>(buffer.size());
    const std::size_t count = readChunk(opened, buffer.data(), static_cast<std::size_t>(want));
    if (count == 0U)
    {
      break;
    }
    if (static_cast<std::uint64_t>(count) > remaining)
    {
      throw std::runtime_error("is larger than " + std::to_string(maxBytes) + " bytes");
    }
    totalRead += static_cast<std::uint64_t>(count);
    const std::string_view chunk(buffer.data(), count);
    if (collected != nullptr)
    {
      collected->append(chunk.data(), chunk.size());
    }
    onChunk(chunk);
  }
}
/// Streams a disk file through SHA-256 without holding it in memory, bounded by @p maxBytes.
static auto hashDiskFile(const DiskLocation &location, std::uint64_t maxBytes) -> HashedFile
{
  const std::unique_ptr<EVP_MD_CTX, DigestContextDeleter> context(EVP_MD_CTX_new());
  if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }

  HashedFile hashed;
  ServedLength served;
  streamDiskFile(location,
                 maxBytes,
                 nullptr,
                 [&context, &hashed, &served](std::string_view chunk) -> void
                 {
                   if (EVP_DigestUpdate(context.get(), chunk.data(), chunk.size()) != 1)
                   {
                     throw std::runtime_error("SHA-256 digest computation failed");
                   }
                   hashed.size += static_cast<std::uint64_t>(chunk.size());
                   served.update(chunk);
                 });
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest {};
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context.get(), digest.data(), &length) != 1 || length != digest.size())
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }
  hashed.digest = hexDigest(digest);
  hashed.servedLength = served.finish();
  return hashed;
}

struct ReadAndHashedBytes
{
  std::string bytes;
  std::string digest;
};

/// Reads and hashes a disk file in one bounded no-follow streaming pass.
static auto readAndHashDiskFile(const DiskLocation &location, std::uint64_t maxBytes) -> ReadAndHashedBytes
{
  const std::unique_ptr<EVP_MD_CTX, DigestContextDeleter> context(EVP_MD_CTX_new());
  if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }

  ReadAndHashedBytes result;
  streamDiskFile(location,
                 maxBytes,
                 &result.bytes,
                 [&context](std::string_view chunk) -> void
                 {
                   if (EVP_DigestUpdate(context.get(), chunk.data(), chunk.size()) != 1)
                   {
                     throw std::runtime_error("SHA-256 digest computation failed");
                   }
                 });

  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest {};
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context.get(), digest.data(), &length) != 1 || length != digest.size())
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }
  result.digest = hexDigest(digest);
  return result;
}

static auto readDiskFile(const DiskLocation &location, std::uint64_t maxBytes) -> std::string
{
  std::string bytes;
  streamDiskFile(location, maxBytes, &bytes, [](std::string_view) -> void {});
  return bytes;
}
static auto entryBytes(const TreeEntry &entry, std::uint64_t maxBytes) -> std::string
{
  if (entry.bytes)
  {
    return *entry.bytes;
  }
  if (!entry.diskLocation.has_value())
  {
    throw std::runtime_error("has no content");
  }
  return readDiskFile(*entry.diskLocation, maxBytes);
}

static auto hashEntry(const TreeEntry &entry, std::uint64_t maxBytes) -> HashedFile
{
  if (entry.bytes)
  {
    return HashedFile {static_cast<std::uint64_t>(entry.bytes->size()), computeSkillDigest(*entry.bytes), ServedLength::of(*entry.bytes)};
  }
  if (!entry.diskLocation.has_value())
  {
    throw std::runtime_error("has no content");
  }
  return hashDiskFile(*entry.diskLocation, maxBytes);
}

// ---------------------------------------------------------------------------
// Trees
// ---------------------------------------------------------------------------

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
struct DirectoryWalkBudget
{
  std::size_t maxFiles = 0;
  std::uint64_t maxBytes = 0;
  std::size_t maxDirectories = 0;
  std::size_t files = 0;
  std::size_t directories = 0;
  std::uint64_t bytes = 0;

  static auto forOptions(const SkillCatalogOptions &options) noexcept -> DirectoryWalkBudget
  {
    constexpr std::size_t kMinDirectoryCapBase = 64U;
    constexpr std::size_t kDirectoryCapMultiplier = 4U;
    const std::size_t directoryCapBase = std::max<std::size_t>(options.maxDirectoryFiles, kMinDirectoryCapBase);
    const std::size_t maxSize = std::numeric_limits<std::size_t>::max();
    return DirectoryWalkBudget {
      options.maxDirectoryFiles,
      options.maxDirectoryBytes,
      directoryCapBase > maxSize / kDirectoryCapMultiplier ? maxSize : directoryCapBase * kDirectoryCapMultiplier,
      0U,
      0U,
      0U,
    };
  }

  auto recordDirectory(std::vector<std::string> &problems) -> bool
  {
    ++directories;
    if (directories > maxDirectories)
    {
      problems.push_back("directory exceeds maximum directory count of " + std::to_string(maxDirectories));
      return false;
    }
    return true;
  }

  auto recordFile(std::uint64_t fileSize, std::vector<std::string> &problems) -> bool
  {
    ++files;
    if (files > maxFiles)
    {
      problems.push_back("directory exceeds maxDirectoryFiles limit of " + std::to_string(maxFiles) + " files");
      return false;
    }
    if (fileSize > maxBytes || bytes > maxBytes - fileSize)
    {
      problems.push_back("directory exceeds maxDirectoryBytes limit of " + std::to_string(maxBytes) + " bytes");
      return false;
    }
    bytes += fileSize;
    return true;
  }
};

#ifdef _WIN32

static auto u8Name(const fs::path &path) -> std::string
{
  const auto name = path.filename().u8string();
  return {name.begin(), name.end()};
}

/// The entries of @p pinned sorted by name, listed while @p pinned's ancestor handles stay open.
static auto sortedChildren(const PinnedDirectory &pinned, const std::string &relative) -> std::vector<fs::directory_entry>
{
  std::error_code error;
  std::vector<fs::directory_entry> children;
  fs::directory_iterator iterator(pinned.path, error);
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

static auto classifyWindowsChild(const fs::path &childPath,
                                 const std::wstring &expectedFinalPath,
                                 const std::string &path,
                                 const std::shared_ptr<const DiskRoot> &diskRoot,
                                 DirectoryWalkBudget &budget,
                                 std::vector<std::string> &problems,
                                 bool &capExceeded) -> TreeEntry
{
  TreeEntry entry {path, TreeEntryKind::kUnsupported, DiskLocation {diskRoot, path}, nullptr};
  const UniqueHandle handle(::CreateFileW(childPath.c_str(),
                                          FILE_READ_ATTRIBUTES,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr,
                                          OPEN_EXISTING,
                                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                          nullptr));
  if (!handle.valid())
  {
    return entry;
  }
  BY_HANDLE_FILE_INFORMATION info {};
  if (::GetFileInformationByHandle(handle.get(), &info) == 0 || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)
  {
    return entry;
  }
  const bool isDirectory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U;
  if (!isDirectory && ::GetFileType(handle.get()) != FILE_TYPE_DISK)
  {
    return entry;
  }
  try
  {
    if (!isSameFinalPath(finalPathOf(handle.get()), expectedFinalPath))
    {
      return entry;
    }
  }
  catch (const std::runtime_error &)
  {
    return entry;
  }
  if (isDirectory)
  {
    if (!budget.recordDirectory(problems))
    {
      capExceeded = true;
      return entry;
    }
    entry.kind = TreeEntryKind::kDirectory;
    return entry;
  }
  const std::uint64_t fileSize = (static_cast<std::uint64_t>(info.nFileSizeHigh) << kDwordBits) | static_cast<std::uint64_t>(info.nFileSizeLow);
  if (!budget.recordFile(fileSize, problems))
  {
    capExceeded = true;
    return entry;
  }
  entry.kind = TreeEntryKind::kFile;
  return entry;
}

/// Every non-hidden entry below @p root, each directory's entries sorted by name.
static auto walkDirectory(const fs::path &root, const SkillCatalogOptions &options, std::vector<std::string> &problems, bool &capExceeded) -> std::vector<TreeEntry>
{
  const std::shared_ptr<const DiskRoot> diskRoot = openDiskRoot(root);
  DirectoryWalkBudget budget = DirectoryWalkBudget::forOptions(options);

  struct PendingDirectory
  {
    std::vector<std::string> segments;
    std::string relative;
  };

  std::vector<TreeEntry> tree;
  std::vector<PendingDirectory> pending {{{}, std::string()}};
  while (!pending.empty())
  {
    const PendingDirectory current = std::move(pending.back());
    pending.pop_back();

    const PinnedDirectory pinnedDir = pinDirectoryChain(*diskRoot, current.segments, current.segments.size());
    std::vector<PendingDirectory> subdirectories;
    for (const fs::directory_entry &child : sortedChildren(pinnedDir, current.relative))
    {
      const std::string name = u8Name(child.path());
      if (name.empty() || name.front() == '.')
      {
        continue;
      }
      const std::string path = joinPath(current.relative, name);
      if (!detail::isSafePathSegment(name))
      {
        problems.push_back(path + ": the name is not a safe UTF-8 path segment");
        continue;
      }

      const fs::path childSegment = fs::u8path(name);
      const fs::path childPath = pinnedDir.path / childSegment;
      const std::wstring expectedChildFinal = appendFinalPathSegment(pinnedDir.finalPath, childSegment.native());
      TreeEntry entry = classifyWindowsChild(childPath, expectedChildFinal, path, diskRoot, budget, problems, capExceeded);
      if (capExceeded)
      {
        return tree;
      }
      if (entry.kind == TreeEntryKind::kDirectory)
      {
        std::vector<std::string> nextSegments = current.segments;
        nextSegments.push_back(name);
        subdirectories.push_back(PendingDirectory {std::move(nextSegments), entry.path});
      }
      tree.push_back(std::move(entry));
    }
    pending.insert(pending.end(), std::make_move_iterator(subdirectories.rbegin()), std::make_move_iterator(subdirectories.rend()));
  }
  return tree;
}

#else

struct DirDeleter
{
  auto operator()(DIR *directory) const noexcept -> void
  {
    if (directory != nullptr)
    {
      static_cast<void>(::closedir(directory));
    }
  }
};

static auto sortedChildNames(int dirFd, const std::string &relative) -> std::vector<std::string>
{
  UniqueFd iterFd = dupCloexec(dirFd);
  const std::unique_ptr<DIR, DirDeleter> directory(::fdopendir(iterFd.get()));
  if (!directory)
  {
    std::string message = relative.empty() ? std::string(".") : relative;
    message += " cannot be listed";
    throw std::runtime_error(message);
  }
  static_cast<void>(iterFd.release());

  std::vector<std::string> names;
  while (true)
  {
    errno = 0;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): distinct DIR* per call; readdir_r is deprecated.
    const struct dirent *entry = ::readdir(directory.get());
    if (entry == nullptr)
    {
      if (errno != 0)
      {
        std::string message = relative.empty() ? std::string(".") : relative;
        message += " cannot be listed";
        throw std::runtime_error(message);
      }
      break;
    }
    const std::string_view name(static_cast<const char *>(entry->d_name));
    if (name.empty() || name.front() == '.')
    {
      continue;
    }
    names.emplace_back(name);
  }
  std::sort(names.begin(), names.end());
  return names;
}

static auto classifyPosixChild(int dirFd,
                               const std::string &name,
                               const std::string &path,
                               const std::shared_ptr<const DiskRoot> &diskRoot,
                               DirectoryWalkBudget &budget,
                               std::vector<std::string> &problems,
                               bool &capExceeded) -> TreeEntry
{
  struct stat info {};
  TreeEntry entry {path, TreeEntryKind::kUnsupported, DiskLocation {diskRoot, path}, nullptr};
  if (::fstatat(dirFd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
  {
    return entry;
  }
  if (S_ISDIR(info.st_mode))
  {
    if (!budget.recordDirectory(problems))
    {
      capExceeded = true;
      return entry;
    }
    entry.kind = TreeEntryKind::kDirectory;
    return entry;
  }
  if (S_ISREG(info.st_mode))
  {
    const std::uint64_t fileSize = info.st_size >= 0 ? static_cast<std::uint64_t>(info.st_size) : 0U;
    if (!budget.recordFile(fileSize, problems))
    {
      capExceeded = true;
      return entry;
    }
    entry.kind = TreeEntryKind::kFile;
  }
  return entry;
}

/// Every non-hidden entry below @p root, walked from the open root descriptor
/// without following symlinks and bounded by maxDirectoryFiles / maxDirectoryBytes.
static auto walkDirectory(const fs::path &root, const SkillCatalogOptions &options, std::vector<std::string> &problems, bool &capExceeded) -> std::vector<TreeEntry>
{
  const std::shared_ptr<const DiskRoot> diskRoot = openDiskRoot(root);
  DirectoryWalkBudget budget = DirectoryWalkBudget::forOptions(options);

  struct PendingDirectory
  {
    std::vector<std::string> segments;
    std::string relative;
  };

  std::vector<TreeEntry> tree;
  std::vector<PendingDirectory> pending {{{}, std::string()}};
  while (!pending.empty())
  {
    const PendingDirectory current = std::move(pending.back());
    pending.pop_back();

    const UniqueFd dirFd = walkDirectories(diskRoot->rootFd.get(), current.segments, current.segments.size());
    std::vector<PendingDirectory> subdirectories;
    for (const std::string &name : sortedChildNames(dirFd.get(), current.relative))
    {
      const std::string path = joinPath(current.relative, name);
      if (!detail::isSafePathSegment(name))
      {
        problems.push_back(path + ": the name is not a safe UTF-8 path segment");
        continue;
      }

      TreeEntry entry = classifyPosixChild(dirFd.get(), name, path, diskRoot, budget, problems, capExceeded);
      if (capExceeded)
      {
        return tree;
      }
      if (entry.kind == TreeEntryKind::kDirectory)
      {
        std::vector<std::string> nextSegments = current.segments;
        nextSegments.push_back(name);
        subdirectories.push_back(PendingDirectory {std::move(nextSegments), entry.path});
      }
      tree.push_back(std::move(entry));
    }
    // Reverse, so the stack visits subdirectories in name order.
    pending.insert(pending.end(), std::make_move_iterator(subdirectories.rbegin()), std::make_move_iterator(subdirectories.rend()));
  }
  return tree;
}

#endif

static auto memoryTree(const std::vector<SkillFile> &files, std::vector<std::string> &problems) -> std::vector<TreeEntry>
{
  std::map<std::string, TreeEntry> entries;
  std::set<std::string> directories;
  for (const SkillFile &file : files)
  {
    if (!detail::isSafeRelativePath(file.path))
    {
      problems.push_back(file.path + ": paths must be relative and /-separated with safe UTF-8 segments");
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
  TreeBuilder(const std::vector<TreeEntry> &tree, const CatalogState &catalog, std::vector<std::string> &problems, std::uint64_t diskBytesBudget)
    : tree_(tree)
    , catalog_(catalog)
    , problems_(problems)
    , diskBytesBudget_(diskBytesBudget)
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
    const std::uint64_t remaining = diskBytesBudget_ >= diskBytesRead_ ? diskBytesBudget_ - diskBytesRead_ : 0U;
    HashedFile file = hashEntry(entry, remaining);
    if (entry.diskLocation.has_value())
    {
      diskBytesRead_ += file.size;
    }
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
      const auto existing = hashes_.find(manifest->path);
      std::uint64_t remaining = 0U;
      if (existing != hashes_.end())
      {
        remaining = existing->second.size;
      }
      else if (diskBytesBudget_ >= diskBytesRead_)
      {
        remaining = diskBytesBudget_ - diskBytesRead_;
      }
      const std::string bytes = entryBytes(*manifest, std::min(kMaxSkillMarkdownBytes, remaining));
      if (existing == hashes_.end())
      {
        if (manifest->diskLocation.has_value())
        {
          diskBytesRead_ += static_cast<std::uint64_t>(bytes.size());
        }
        hashes_.emplace(manifest->path, HashedFile {static_cast<std::uint64_t>(bytes.size()), computeSkillDigest(bytes), ServedLength::of(bytes)});
      }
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
    std::string mimeType = detail::mimeTypeFor(basenameOf(entry.path));
    // A file of a nested skill is in two skills' manifests: report it once.
    if (measured_.insert(entry.path).second)
    {
      // `{"uri": ..., "mimeType": ..., "text": ...}`: a URI and a MIME type need no JSON escaping.
      reportOversized(entry.path, "resources/read", kResponseOverheadBytes + uri.size() + mimeType.size() + file.servedLength);
    }
    skill.resources.push_back(SkillResource {uri, file.digest, file.size});
    totalBytes += file.size;
    part_.files.emplace(uri, CatalogFile {uri, std::string(basenameOf(entry.path)), std::move(mimeType), file.size, file.digest, entry.diskLocation, entry.bytes});
    return true;
  }

  /// Reports a @p method response for @p path of about @p bytes that the
  /// configured message limit would refuse.
  auto reportOversized(const std::string &path, std::string_view method, std::uint64_t bytes) const -> void
  {
    const std::size_t limit = catalog_.options.maxMessageSizeBytes;
    if (bytes <= static_cast<std::uint64_t>(limit))
    {
      return;
    }
    std::string message = "its ";
    message += method;
    message += " response needs about ";
    message += std::to_string(bytes);
    message += " bytes, above the message limit of ";
    message += std::to_string(limit);
    message += " bytes (SkillCatalogOptions::maxMessageSizeBytes): a peer whose transport keeps that limit cannot receive it";
    catalog_.warn(SkillWarning {path, std::move(message)});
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
    std::string entryJson;
    skill.toJson().dump(entryJson);
    reportOversized(directory, "skills/get", kResponseOverheadBytes + entryJson.size());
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
  std::uint64_t diskBytesBudget_ = 0;
  std::uint64_t diskBytesRead_ = 0;
  std::set<std::string> skillDirectories_;
  std::map<std::string, HashedFile> hashes_;
  std::set<std::string> measured_;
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
  bool capExceeded = false;
  const std::vector<TreeEntry> tree = walkDirectory(root, impl_->options, problems, capExceeded);
  if (capExceeded)
  {
    throwProblems("skills from " + root.string(), problems);
  }
  CatalogPart part = TreeBuilder(tree, *impl_, problems, impl_->options.maxDirectoryBytes).build();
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
  CatalogPart part = TreeBuilder(tree, *impl_, problems, std::numeric_limits<std::uint64_t>::max()).build();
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
  if (!detail::isSafeRelativePath(skill.skillPath) || isHiddenPath(skill.skillPath))
  {
    problems.push_back(skill.skillPath + ": a skill path must be relative and /-separated with safe non-hidden UTF-8 segments");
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

auto SkillCatalog::options() const noexcept -> const SkillCatalogOptions &
{
  return impl_->options;
}

auto SkillCatalog::findSkill(std::string_view uri) const -> std::optional<Skill>
{
  const std::optional<std::string> canonical = detail::canonicalizeUri(uri);
  if (!canonical.has_value())
  {
    return std::nullopt;
  }
  const auto match = impl_->skills.find(*canonical);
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

/// The current bytes and SHA-256 digest of a disk-backed file, read through
/// the bounded no-follow descriptor/handle reader (symlinks, reparse points,
/// FIFOs and growth past file.size are all rejected).
static auto currentDiskBytes(const CatalogState &impl, const CatalogFile &file) -> ReadAndHashedBytes
{
  if (!file.diskLocation.has_value())
  {
    impl.warn(SkillWarning {file.uri, "has no disk location"});
    throwInternal(file.uri + " could not be read");
  }

  try
  {
    return readAndHashDiskFile(*file.diskLocation, file.size);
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

  ReadAndHashedBytes current = currentDiskBytes(impl, file);
  if (static_cast<std::uint64_t>(current.bytes.size()) != file.size || current.digest != file.digest)
  {
    impl.warn(SkillWarning {file.uri, "changed since the skills catalog was built; rebuild it"});
    throwInternal(file.uri + " changed since the skills catalog was built");
  }
  return contentFor(file.uri, std::move(current.bytes), file.mimeType);
}

auto SkillCatalog::readFile(std::string_view uri) const -> std::optional<server::ResourceContent>
{
  const std::optional<std::string> canonical = detail::canonicalizeUri(uri);
  if (!canonical.has_value())
  {
    return std::nullopt;
  }

  const auto file = impl_->files.find(*canonical);
  if (file != impl_->files.end())
  {
    return readCatalogFile(*impl_, file->second);
  }

  for (const DynamicEntry &entry : impl_->dynamicSkills)
  {
    const std::optional<std::vector<std::string>> segments = detail::relativeSegmentsBelow(entry.rootUri, *canonical);
    if (!segments.has_value())
    {
      continue;
    }
    const std::string relative = joinSegments(*segments);
    std::optional<std::string> bytes = entry.source.readFile(relative);
    if (!bytes.has_value())
    {
      return std::nullopt;
    }
    return contentFor(std::string(uri), std::move(*bytes), detail::mimeTypeFor(basenameOf(relative)));
  }
  return std::nullopt;
}

static auto dynamicChildren(const DynamicEntry &entry, std::string_view relative, std::string_view parentCanonicalUri) -> std::optional<std::vector<SkillDirectoryEntry>>
{
  const std::optional<std::vector<std::string>> names = entry.source.listDirectory(relative);
  if (!names.has_value())
  {
    return std::nullopt;
  }

  std::vector<SkillDirectoryEntry> children;
  for (const std::string &listed : *names)
  {
    const bool directory = !listed.empty() && listed.back() == '/';
    const std::string name = directory ? listed.substr(0, listed.size() - 1U) : listed;
    if (!detail::isSafePathSegment(name) || (relative.empty() && directory && name == kSkillManifestFileName))
    {
      continue;
    }
    std::string childUri(parentCanonicalUri);
    childUri.push_back('/');
    childUri += detail::percentEncodePathSegment(name);
    if (directory)
    {
      children.push_back(SkillDirectoryEntry {std::move(childUri), name, std::string(kDirectoryMimeType), std::nullopt});
    }
    else
    {
      children.push_back(SkillDirectoryEntry {std::move(childUri), name, detail::mimeTypeFor(name), std::nullopt});
    }
  }
  std::sort(children.begin(), children.end(), [](const SkillDirectoryEntry &lhs, const SkillDirectoryEntry &rhs) -> bool { return lhs.uri < rhs.uri; });
  return children;
}

auto SkillCatalog::readDirectory(std::string_view uri) const -> std::optional<std::vector<SkillDirectoryEntry>>
{
  const std::optional<std::string> canonical = detail::canonicalizeUri(uri);
  if (!canonical.has_value())
  {
    return std::nullopt;
  }

  const auto directory = impl_->directories.find(*canonical);
  if (directory != impl_->directories.end())
  {
    return directory->second;
  }

  for (const DynamicEntry &entry : impl_->dynamicSkills)
  {
    if (!entry.source.listDirectory)
    {
      continue;
    }
    if (*canonical == entry.rootUri)
    {
      return dynamicChildren(entry, std::string_view(), entry.rootUri);
    }
    // Canonical SKILL.md guard: rejects SKILL.md, %53KILL.md, SKILL%2Emd, etc.
    if (*canonical == entry.markdownUri)
    {
      return std::nullopt;
    }
    const std::optional<std::vector<std::string>> segments = detail::relativeSegmentsBelow(entry.rootUri, *canonical);
    if (segments.has_value())
    {
      return dynamicChildren(entry, joinSegments(*segments), *canonical);
    }
  }
  return std::nullopt;
}
}  // namespace mcp::ext::skills
