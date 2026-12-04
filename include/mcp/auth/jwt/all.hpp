#pragma once

// Umbrella header for the mcp/auth/jwt module (built-in JWT access-token verifier).

#include <mcp/auth/jwt/access_token_claims.hpp>
#include <mcp/auth/jwt/access_token_profile.hpp>
#include <mcp/auth/jwt/access_token_verifier.hpp>
#include <mcp/auth/jwt/access_token_verifier_options.hpp>
#include <mcp/auth/jwt/jwks_cache.hpp>
#include <mcp/auth/jwt/jwks_cache_options.hpp>
#include <mcp/auth/jwt/key_resolution.hpp>
#include <mcp/auth/jwt/key_resolution_status.hpp>
#include <mcp/auth/jwt/key_set.hpp>
#include <mcp/auth/jwt/scope_claim_requirement.hpp>
#include <mcp/auth/jwt/strict_json.hpp>
#include <mcp/auth/jwt/strict_json_status.hpp>
#include <mcp/auth/jwt/verification_failure.hpp>
#include <mcp/auth/jwt/verification_outcome.hpp>
