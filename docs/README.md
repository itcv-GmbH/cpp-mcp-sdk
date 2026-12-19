# MCP C++ SDK Documentation

Welcome to the documentation for the Model Context Protocol (MCP) C++ SDK. This folder contains detailed guides, API overviews, and policy documents to help you integrate and understand the SDK.

## Getting Started

If you want to get up and running quickly with runnable examples, start here:
- **[Quickstart: MCP Server](quickstart_server.md)** - Run stdio, Streamable HTTP, and dual-transport server examples.
- **[Quickstart: MCP Client](quickstart_client.md)** - Connect a client to an MCP server, handle OAuth flow, and use bidirectional APIs.

## Architecture & API Reference

- **[API Overview](api_overview.md)** - Comprehensive explanation of the SDK's module boundaries, runners, ownership model, and threading behavior.
- **[Concurrency and Lifetime](concurrency.md)** - The runtime and its executors, where application code runs, handler concurrency, blocking calls, what `stop()` and destruction guarantee, cancellation, process exit, and known limits.
- **[Migrating to 0.3](migration_0.3.md)** - What an application written against 0.2.5 has to check: concurrent handlers on stdio, deprecated thread-pool options, the removed `StdioServerRunner::startAsync()`, stop behaviour, auth helpers, and schema validator refusals.
- **[Extensions](extensions.md)** - The MCP extensions the SDK supports (Tasks, MCP Apps, Skills, Server Cards, OAuth Client Credentials, Enterprise-Managed Authorization), the built-in JWT verifier, how to enable each, and their limits.
- **[Dependencies](dependencies.md)** - Lists the required and optional libraries (e.g., Boost, jsoncons, OpenSSL, yaml-cpp) and their integration strategy via Conan 2.

## Policies & Security

- **[Security Notes and Defaults](security.md)** - Covers origin validation, token storage expectations, access token providers and issuer binding, bearer-token challenges and the JWT verifier, SSRF safeguards, URL validation, and runtime limits.
- **[Version Policy](version_policy.md)** - Explains `2026-07-28` stateless mode, revision selection, fallback mechanics, and legacy compatibility.
- **[Schema Pinning](schema_pinning.md)** - Details how the SDK embeds and validates against revision-pinned copies of the canonical MCP JSON Schema.

---

> **Note:** Complete runnable examples live in [`examples/`](../examples/README.md). The quickstarts walk through the core server and client examples; additional examples (extensions, `http_listen_example/`, `jwt_resource_server/`, `consumer_find_package/`, and `minimal_example.cpp`) are listed in [`examples/README.md`](../examples/README.md).
