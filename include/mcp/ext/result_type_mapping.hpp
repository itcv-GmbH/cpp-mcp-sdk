#pragma once

#include <string>
#include <vector>

namespace mcp::ext
{

/**
 * @brief An additional `resultType` value an extension defines for specific
 * methods (2026-07-28 basic/index "ResultType": the supported set is the
 * core set plus the values of supported extensions advertised via
 * capabilities; any other value is invalid).
 */
struct ResultTypeMapping
{
  /// The extension's result type, e.g. "task". Must not be a core value
  /// ("complete", "input_required").
  std::string resultType;
  /// Methods whose results may carry this value; must not be empty.
  std::vector<std::string> methods;
};

}  // namespace mcp::ext
