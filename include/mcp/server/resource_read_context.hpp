#pragma once

#include <string>
#include <unordered_map>

#include <mcp/jsonrpc/all.hpp>

namespace mcp::server
{

struct ResourceReadContext
{
  jsonrpc::RequestContext requestContext;
  std::string uri;
  std::unordered_map<std::string, std::string> templateVariables;
};

}  // namespace mcp::server
