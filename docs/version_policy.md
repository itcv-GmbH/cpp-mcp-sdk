# MCP Version Policy

This SDK tracks MCP protocol revisions as date strings (`YYYY-MM-DD`).

## Supported revisions in this codebase

Defined in `include/mcp/sdk/version.hpp`:

- `2026-07-28` (`kLatestProtocolVersion`): stateless protocol core
- `2025-11-25`, `2025-06-18`, `2025-03-26`, and `2024-11-05`: legacy initialize/session interoperability

## Revision selection

### Stateless (`2026-07-28`)

Set `ClientProtocolMode::kStateless`, or set `ClientInitializeConfiguration::protocolVersion` to `2026-07-28`. The client skips `initialize`, sends protocol/capability/identity metadata on every request, and probes `server/discover` once in `start()` (or before its first operation, with concurrent high-level operations waiting on that single probe). It selects the newest mutually supported revision and falls back to the legacy lifecycle when a running peer answers as non-modern. If `server/discover` returns `-32022` (`UnsupportedProtocolVersion`) naming a mutually supported revision, the client retries `server/discover` once with that revision; a failed probe keeps no retry version, and a confirmed modern peer with no mutual version stays stateless (`discover()` throws `UnsupportedProtocolVersionError`) rather than falling back to legacy. Calling `Client::discover()` directly on a legacy-mode client sends `server/discover` as a modern `2026-07-28` request, switches to stateless mode on success, and restores the legacy HTTP header state on failure. Calling `setProtocolMode(kStateless)`, applying a stateless configuration, or falling back to legacy resets the probe version to `2026-07-28`. Calls made before `start()` or after `stop()` fail with transport errors without falling back to legacy mode, and authorization failures (`401`/`403` or token-provider exceptions) likewise leave the mode unresolved rather than falling back.

Streamable HTTP requests carry `MCP-Protocol-Version`, `Mcp-Method`, and (for `tools/call`, `resources/read`, `prompts/get`, and mapped extension methods) `Mcp-Name`; modern traffic does not use `Mcp-Session-Id`. Servers dispatch each request independently. Duplicate `MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name`, or `Mcp-Param-*` headers, and comma-joined `MCP-Protocol-Version` or `Mcp-Method` values, are rejected with HTTP `400` and JSON-RPC `-32020` (`HeaderMismatch`).

### Legacy (`2025-11-25` and earlier)

Legacy mode retains the `initialize` / `notifications/initialized` lifecycle and, for Streamable HTTP, protocol-level session handling. `SessionOptions.supportedProtocolVersions` defaults to:

- `2025-11-25`
- `2025-06-18`
- `2025-03-26`
- `2024-11-05`

If the server returns a revision the client does not support, initialization fails with a lifecycle error. When a legacy HTTP request has neither a protocol header nor session state, request validation falls back to `2025-03-26`. Duplicate `MCP-Protocol-Version` headers on legacy requests (and in `validateServerRequest()`) are rejected with HTTP `400`.

## Upgrade strategy

Use a staged compatibility window when adding or removing protocol revisions.

1. Add new revision constants and validation coverage first.
2. Run both client and server with overlapping supported version lists.
3. Prefer the newest revision by ordering/configuring supported lists appropriately.
4. Monitor negotiated versions in integration tests before removing old revisions.
5. Remove a legacy revision only after all known counterparts negotiate newer versions.

## Recommended configuration patterns

Stateless latest mode:

```cpp
auto client = mcp::client::Client::create();
client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
```

Legacy compatibility mode:

```cpp
mcp::lifecycle::session::SessionOptions options;
options.supportedProtocolVersions = {
  "2025-11-25",
  "2025-06-18",
  "2025-03-26",
  "2024-11-05",
};
auto client = mcp::client::Client::create(std::move(options));
```

Keep HTTP server supported-version policy aligned with the client/session compatibility policy.
