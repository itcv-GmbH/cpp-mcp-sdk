#pragma once

#include <mcp/server/resource_read_handler.hpp>
#include <mcp/server/resource_template_definition.hpp>

namespace mcp::server
{

struct RegisteredResourceTemplate
{
  ResourceTemplateDefinition definition;
  ResourceReadHandler handler;
};

}  // namespace mcp::server
