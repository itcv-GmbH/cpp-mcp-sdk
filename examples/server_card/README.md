# server_card

Server Cards (`io.modelcontextprotocol/server-card`, beta): publish a card next to a Streamable HTTP endpoint and fetch it with the card client.

This example demonstrates:
- `ServerCardBuilder`: starts from the server identity that `server/discover` reports (name, version, title, description) and adds a website and one remote (`https://mcp.example.com/mcp`, protocol `2026-07-28`).
- `ServerCardPublisher::attach()`: builds one server with the runner's factory, refuses a card that contradicts it, and adds the `GET /mcp/server-card` route. The route answers before origin checks and authorization, with `application/mcp-server-card+json`, CORS headers, `Cache-Control` and a strong `ETag` (`304` on a matching `If-None-Match`).
- `ServerCardClient::fetch()`: fetches and validates the card and caches it by `Cache-Control`. A remote's `extensionsInfo` is trusted only when the card came over HTTPS from that remote's origin, so here it is not.

The publisher refuses a card that names loopback, private or internal hosts or carries credentials (`allowPrivateAddresses` lifts the address rule for local development). The client requires HTTPS and public addresses by default; this local demo sets `allowLoopbackHttp`, which admits plain `http` to loopback hosts only.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_server_card
```

## Run

```bash
./build/ci/examples/server_card/mcp_sdk_example_server_card
```

Output (the port varies):

```
[server] MCP endpoint http://127.0.0.1:52517/mcp
[server] card at http://127.0.0.1:52517/mcp/server-card (ETag "5747c8374187fcb1-353")
[client] com.example/weather 1.0.0: Forecasts for any city.
[client] remote https://mcp.example.com/mcp
[client] ETag "5747c8374187fcb1-353"
[client] extensionsInfo trusted: no (fetched over plain HTTP from another origin)
```
