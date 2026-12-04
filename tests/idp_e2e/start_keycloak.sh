#!/usr/bin/env bash
# Starts the Keycloak the idp_e2e tests use, in Docker, on a loopback port, and waits until
# it answers. The container is named mcp-sdk-idp-e2e-keycloak; remove it with
#   docker rm -f mcp-sdk-idp-e2e-keycloak
# Usage: start_keycloak.sh [port]   (default 8080)
set -euo pipefail

# Keep in step with .gitlab-ci.yml and .github/workflows/ci.yml.
image="quay.io/keycloak/keycloak:26.8.2"
name="mcp-sdk-idp-e2e-keycloak"
port="${1:-8080}"

docker rm -f "${name}" >/dev/null 2>&1 || true
# identity-assertion-jwt: experimental, lets Keycloak accept an ID-JAG (jwt-bearer grant).
docker run -d --name "${name}" -p "127.0.0.1:${port}:8080" \
  -e KC_BOOTSTRAP_ADMIN_USERNAME=admin -e KC_BOOTSTRAP_ADMIN_PASSWORD=admin \
  -e JAVA_OPTS_KC_HEAP="-Xms128m -Xmx512m" \
  "${image}" start-dev --features=identity-assertion-jwt >/dev/null

python3 "$(dirname "$0")/keycloak_e2e.py" wait-ready --keycloak-url "http://127.0.0.1:${port}"
echo "Keycloak is ready at http://127.0.0.1:${port} (admin/admin)"
