#pragma once

#include <cstddef>
#include <string>

namespace mcp::ext::skills
{

/// A `skills/list` entry that was not loaded: it is invalid, or its URI is
/// listed more than once (every copy is left out). The other entries of the
/// listing are unaffected.
struct SkillEntryProblem
{
  /// Position of the entry in the listing (pages in order, from 0).
  std::size_t index = 0;
  /// The entry's `uri` when it has a string one; empty otherwise.
  std::string uri;
  std::string message;
};

}  // namespace mcp::ext::skills
