#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUTPUT_DIR="${SCRIPT_DIR}"
# OpenSSL CLI: absolute path resolved by CMake (tests/CMakeLists.txt, which
# may point at the Conan tool-require package); defaults to PATH for manual
# runs.
OPENSSL="${1:-openssl}"

CNF="${SCRIPT_DIR}/tls-test.cnf"
CA_KEY="${OUTPUT_DIR}/tls-ca-key.pem"
CA_CERT="${OUTPUT_DIR}/tls-ca-cert.pem"
SERVER_KEY="${OUTPUT_DIR}/tls-localhost-key.pem"
SERVER_CSR="${OUTPUT_DIR}/tls-localhost.csr"
SERVER_CERT="${OUTPUT_DIR}/tls-localhost-cert.pem"

# Generate CA private key and certificate
"${OPENSSL}" genrsa -out "${CA_KEY}" 2048 2>/dev/null
"${OPENSSL}" req -config "${CNF}" -x509 -new -nodes -key "${CA_KEY}" -sha256 -days 3650 \
  -extensions v3_ca \
  -subj "/CN=mcp-test-ca/O=MCP SDK Tests" \
  -out "${CA_CERT}"

# Generate server private key and certificate
"${OPENSSL}" genrsa -out "${SERVER_KEY}" 2048 2>/dev/null
"${OPENSSL}" req -config "${CNF}" -new -key "${SERVER_KEY}" -out "${SERVER_CSR}" \
  -subj "/CN=localhost/O=MCP SDK Tests"

# Sign server certificate with CA
"${OPENSSL}" x509 -req -in "${SERVER_CSR}" -CA "${CA_CERT}" -CAkey "${CA_KEY}" \
  -CAcreateserial -out "${SERVER_CERT}" -days 825 -sha256 \
  -extfile "${CNF}" -extensions server

# Clean up intermediate files
rm -f "${SERVER_CSR}" "${OUTPUT_DIR}/tls-ca-cert.srl"

printf 'Generated test certificates:\n'
printf '  %s\n' "${CA_CERT}"
printf '  %s\n' "${SERVER_CERT}"
printf '  %s\n' "${SERVER_KEY}"
