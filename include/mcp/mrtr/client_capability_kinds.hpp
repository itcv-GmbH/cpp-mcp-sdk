#pragma once

#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * The client capability kinds a client may declare. A server MUST NOT send
 * input requests for kinds the client has not declared.
 */
struct ClientCapabilityKinds
{
  bool elicitationForm = false;
  bool elicitationUrl = false;
  bool sampling = false;
  bool roots = false;
  bool samplingTools = false;
};

}  // namespace mcp::mrtr
