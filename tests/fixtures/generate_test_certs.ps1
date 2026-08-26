param(
    [string]$OutputDir = $PSScriptRoot,
    [string]$OpenSSLExe
)

$ErrorActionPreference = 'Stop'

$CNF = Join-Path $PSScriptRoot 'tls-test.cnf'
$CA_KEY = Join-Path $OutputDir 'tls-ca-key.pem'
$CA_CERT = Join-Path $OutputDir 'tls-ca-cert.pem'
$SERVER_KEY = Join-Path $OutputDir 'tls-localhost-key.pem'
$SERVER_CSR = Join-Path $OutputDir 'tls-localhost.csr'
$SERVER_CERT = Join-Path $OutputDir 'tls-localhost-cert.pem'

# OpenSSL CLI: absolute path resolved by CMake (tests/CMakeLists.txt, which
# may point at the Conan tool-require package); defaults to PATH for manual
# runs.
if ($OpenSSLExe) { $openssl = $OpenSSLExe } else { $openssl = (Get-Command openssl -ErrorAction Stop).Source }

# Generate CA private key and certificate
& $openssl genrsa -out $CA_KEY 2048 2>$null
& $openssl req -config $CNF -x509 -new -nodes -key $CA_KEY -sha256 -days 3650 `
  -extensions v3_ca `
  -subj '/CN=mcp-test-ca/O=MCP SDK Tests' `
  -out $CA_CERT

# Generate server private key and certificate
& $openssl genrsa -out $SERVER_KEY 2048 2>$null
& $openssl req -config $CNF -new -key $SERVER_KEY -out $SERVER_CSR `
  -subj '/CN=localhost/O=MCP SDK Tests'

# Sign server certificate with CA (SAN + server-auth EKU from the shared
# tls-test.cnf; no reliance on the CLI's compiled-in default config).
& $openssl x509 -req -in $SERVER_CSR -CA $CA_CERT -CAkey $CA_KEY `
  -CAcreateserial -out $SERVER_CERT -days 825 -sha256 `
  -extfile $CNF -extensions server

# Clean up intermediate files
Remove-Item -Path $SERVER_CSR -ErrorAction SilentlyContinue
Remove-Item -Path (Join-Path $OutputDir 'tls-ca-cert.srl') -ErrorAction SilentlyContinue

Write-Host 'Generated test certificates:'
Write-Host "  $CA_CERT"
Write-Host "  $SERVER_CERT"
Write-Host "  $SERVER_KEY"
