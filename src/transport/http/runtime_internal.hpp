#pragma once

#include <string>

#include "mcp/transport/http/header.hpp"

// Private to the HTTP runtime sources (http_client_runtime.cpp and http_server_runtime.cpp):
// helpers both the client and the server runtime use.

namespace mcp::transport::http::detail
{
template<typename HeaderFields>
auto toHeaderList(const HeaderFields &fields) -> http::HeaderList
{
  http::HeaderList headers;
  for (const auto &header : fields)
  {
    headers.push_back(http::Header {std::string(header.name_string()), std::string(header.value())});
  }

  return headers;
}
}  // namespace mcp::transport::http::detail
