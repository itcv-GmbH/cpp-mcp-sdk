#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "mcp/server/detail/uri_template_matcher.hpp"

namespace mcp::server::detail
{

static auto splitBySlash(std::string_view path) -> std::vector<std::string_view>
{
  std::vector<std::string_view> segments;

  if (path.empty())
  {
    return segments;
  }

  if (path.front() == '/')
  {
    path.remove_prefix(1);
  }

  while (!path.empty())
  {
    const auto slashPos = path.find('/');
    if (slashPos == std::string_view::npos)
    {
      segments.push_back(path);
      break;
    }

    segments.push_back(path.substr(0, slashPos));
    path.remove_prefix(slashPos + 1);
  }

  return segments;
}

auto matchUriTemplate(std::string_view uriTemplate, std::string_view uri) -> UriTemplateMatch
{
  UriTemplateMatch result;
  result.matched = false;

  const std::vector<std::string_view> templateSegments = splitBySlash(uriTemplate);
  const std::vector<std::string_view> uriSegments = splitBySlash(uri);

  if (templateSegments.size() != uriSegments.size())
  {
    return result;
  }

  std::unordered_map<std::string, std::string> captures;
  captures.reserve(templateSegments.size());

  for (std::size_t i = 0; i < templateSegments.size(); ++i)
  {
    const std::string_view templateSegment = templateSegments[i];
    const std::string_view uriSegment = uriSegments[i];

    if (templateSegment.size() > 2 && templateSegment.front() == '{' && templateSegment.back() == '}')
    {
      const std::string varName(templateSegment.substr(1, templateSegment.size() - 2));
      captures[varName] = std::string(uriSegment);
    }
    else if (templateSegment != uriSegment)
    {
      return result;
    }
  }

  result.matched = true;
  result.captures = std::move(captures);
  return result;
}

}  // namespace mcp::server::detail
