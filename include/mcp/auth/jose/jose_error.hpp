#pragma once

#include <stdexcept>
#include <string>

#include <mcp/auth/jose/jose_error_code.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jose
{

/// Error raised by the JOSE primitives. Messages never contain key material, tokens or
/// token fragments.
class MCP_SDK_EXPORT JoseError : public std::runtime_error
{
public:
  JoseError(JoseErrorCode code, const std::string &message);

  [[nodiscard]] auto code() const noexcept -> JoseErrorCode;

private:
  JoseErrorCode code_;
};

}  // namespace mcp::auth::jose
