#pragma once

#include <string>
#include <string_view>
#include <unordered_map>

namespace mcp::server::detail
{

struct UriTemplateMatch
{
  bool matched = false;
  std::unordered_map<std::string, std::string> captures;
};

auto matchUriTemplate(std::string_view uriTemplate, std::string_view uri) -> UriTemplateMatch;

}  // namespace mcp::server::detail
