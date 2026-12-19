# MCP Extensions

This page lists the official MCP extensions the SDK supports, how to turn each one on, and the limits of the implementation. The extension framework is described in SEP-2133 and SEP-3392; the specifications the SDK implements are vendored, byte-for-byte at a pinned commit, under `.docs/requirements/ext-specs/` (see [`MANIFEST.md`](../.docs/requirements/ext-specs/MANIFEST.md) for commits and SHA-256 digests).

## Every extension is off unless enabled

- A server advertises and serves an extension only after the application enables it (in its `ServerCapabilities`, through `SimpleServer::extension()`, or through the extension's own helper). Compiling a module into the SDK does not enable it.
- A client declares an extension only when the application asks it to (`Client::declareExtension()` or the extension's helper).
- A peer that did not negotiate an extension sees core behaviour only. An extension method the server has not enabled answers `-32601`.
- On `2026-07-28` the server reads the client's extension declarations from the current request's `_meta` only; nothing is carried over from earlier requests. On sessions that started with `initialize`, the declarations of `initialize` apply.
- Extension settings from a peer are validated on receipt: an invalid identifier or settings that are not a JSON object are dropped, and a `revision` the SDK does not know means the extension is not enabled (SEP-3392).

## Summary

| Extension | Identifier | Upstream stage | Pinned specification | Protocol revisions |
|---|---|---|---|---|
| [Tasks](#tasks) | `io.modelcontextprotocol/tasks` | Beta | ext-tasks `cc9aaac1` (v0.2.3), `specification/2026-07-28/tasks.md` | `2026-07-28`; `2025-11-25` sessions keep that revision's core tasks |
| [MCP Apps](#mcp-apps) | `io.modelcontextprotocol/ui` | Stable | ext-apps `298e884e`, `specification/2026-01-26/apps.mdx` | `2026-07-28` and `initialize`-based sessions |
| [Skills](#skills) | `io.modelcontextprotocol/skills` | Beta | ext-skills `c040fe23`, `specification/beta/skills.mdx` | `2026-07-28` and `initialize`-based sessions |
| [Server Cards](#server-cards) | `io.modelcontextprotocol/server-card` | Beta | ext-server-card `28db12c9` | not negotiated (an HTTP document) |
| [OAuth Client Credentials](#oauth-client-credentials) | `io.modelcontextprotocol/oauth-client-credentials` | Stable | ext-auth `2050149c`, `specification/stable/oauth-client-credentials/2026-07-28/` | any revision, Streamable HTTP only |
| [Enterprise-Managed Authorization](#enterprise-managed-authorization) | `io.modelcontextprotocol/enterprise-managed-authorization` | Stable | ext-auth `2050149c`, `specification/stable/enterprise-managed-authorization/2026-07-28/` (ID-JAG draft-04 profile) | any revision, Streamable HTTP only |
| [Events](#events) | `io.modelcontextprotocol/events` | n/a | not pinned | not implemented (deferred) |

The [built-in JWT access-token verifier](#built-in-jwt-access-token-verifier) is not an extension; it is listed here because the authorization extensions are usually deployed with it. The extension framework commit is modelcontextprotocol `d1671b88`. Upstream stages are those of the pinned commits (2026-12-02).

**Interoperability and conformance.** This page does not report test results. Which test proves which requirement is recorded in [`tests/extensions/registry/`](../tests/extensions/registry/) (format in [`tests/extensions/README.md`](../tests/extensions/README.md)); the cross-SDK and conformance lanes are described in [`tests/integration/README.md`](../tests/integration/README.md) and [`tests/conformance_official/README.md`](../tests/conformance_official/README.md), and their results come from the CI lanes.

Recorded deviations (plan section 9), each with its unlock:

- **Tasks client:** no released reference SDK serves the `2026-07-28` tasks extension, so the C++ tasks client is exercised only against this SDK's own server. Unlock: a Python or TypeScript release with a tasks server.
- **MCP Apps:** one cross-SDK direction may be limited to one transport because of the Python issue noted under [MCP Apps](#mcp-apps). Unlock: a Python release with the fix.
- **Server Cards:** no other SDK has released Server Cards, and the conformance scenario is in an open pull request (conformance #605), so there is no cross-SDK test. Unlock: that pull request merges or an SDK releases Server Cards.

## Tasks

A `tools/call` may be answered with a task handle instead of a result; the client polls the task with `tasks/get`, answers in-task input with `tasks/update`, and may cancel it with `tasks/cancel`. Example: [`examples/tasks_extension/`](../examples/tasks_extension/).

Server:

```cpp
mcp::server::ServerConfiguration configuration;
configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));  // or SimpleServer::extension(...)
// In a tool handler: run the work as a task when the request allows it.
return mcp::server::CallToolResult::runAsTask(
  [](mcp::server::ToolTaskContext &task) -> mcp::server::CallToolResult
  {
    const auto answers = task.requestInput(questions);  // input_required until tasks/update answers
    return mcp::server::CallToolResult::text("done");
  });
```

Client:

```cpp
client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
client->declareExtension(std::string(mcp::util::kTasksExtensionId));
mcp::client::ToolCallOutcome outcome = client->callToolOrTask("tool", arguments);
if (outcome.isTask())
{
  const mcp::util::Task finished = client->waitForTask(*outcome.task);  // polls at pollIntervalMs, capped by TaskWaitOptions
}
```

Behaviour and limits:

- The server never answers with a task unless the request declared the extension. Without the declaration the work runs inline (`ToolCallContext::taskCreationAllowed` is false) and `requestInput()` returns no answers.
- `ToolTaskContext` sets the status message, TTL and poll interval, asks for input, and observes cancellation (`isCancelled`, `waitForCancellation`, `onCancel`); cancellation is cooperative. `setStatusMessage()`, `setTtl()`, `setPollInterval()`, and `requestInput()` return `false` / `std::nullopt` without calling the task store if the owning `Server` has already been destroyed. `requestInput()` throws `ToolCallError` `-32602` when a key was used before in the same task, and `-32021` (with `requiredCapabilities` as a ClientCapabilities object) when the client did not declare the requested input kind; nothing is sent to the client then.
- A task ends `failed` only when the work throws `ToolCallError` (a JSON-RPC error). Any other exception, or a result with `isError`, ends it `completed`.
- Input needed before a task exists uses multi round-trip requests: the handler returns `inputRequired`, and the retried request returns `runAsTask`.
- `tasks/get` answers `-32602` for an unknown task, another caller's task, or a task whose TTL elapsed (`ToolTaskOptions::ttlMs`, else `ServerConfiguration::defaultTaskTtl`; unset means no expiry).
- `tasks/cancel` is an idempotent acknowledgement on `2026-07-28`, also for a task that already finished. `2025-11-25` sessions keep `-32602` for a terminal task.
- `tasks/update` applies only answers to input requests the task still has outstanding. The value of an outstanding key must be a valid `InputResponse`; otherwise the request gets `-32602` and nothing is applied. Keys that are not outstanding, including keys that were never issued, are ignored whatever their value. An update that applied nothing, or that answered the last outstanding request, notifies no subscriber (the status change once the task continues is reported instead).
- Streamable HTTP: the client sends `Mcp-Name: <taskId>` on `tasks/get`, `tasks/update` and `tasks/cancel`; the server refuses a missing or mismatched header with HTTP 400 and `-32020`.
- `notifications/tasks` are delivered on `subscriptions/listen` streams (`Client::listenTasks`) whenever the extension is enabled. The acknowledgement lists only the caller's own tasks. A subscription without the declaration is refused with `-32021`. Notifications emitted between acknowledgment queuing and stream activation are buffered in FIFO order (capped at 4096 messages per subscription; overflowing terminates the subscription with a JSON-RPC internal error and closes the HTTP SSE stream, even if `SubscriptionRegistry::close()`, `closeAll()`, or `Server::stop()` runs before activation drains it). A subscription belongs to its request stream and its caller: another caller's `notifications/cancelled` does not end it, and on a shared stateless HTTP server neither does one from an anonymous caller (closing the stream does). Over Streamable HTTP `ClientSubscription::cancel()` closes the stream, and the server ends the subscription as soon as the stream's reader goes away. Subscriptions over stdio are not covered by tests.
- Live streams are bounded. The server keeps at most `RuntimeLimits::maxSseBufferedBytes` (4 MiB, never less than one message of `maxMessageSizeBytes`) and `maxSseBufferedMessages` (1024 events; zero sets no event limit) unread per stream; a reader that falls further behind has its stream closed and its subscription ended. The notifications a request emits while it is handled are held under the same limits. A live stream also ends after `maxSseStreamDuration` (30 minutes). On the client, concurrent active `subscriptions/listen` streams are capped at `Client::kDefaultMaxConcurrentSubscriptions` (default `64`, configurable via `Client::setMaxConcurrentSubscriptions()` / `maxConcurrentSubscriptions()`), and `ClientSubscription::cancel()` frees its cap slot immediately. The client stops reading while it holds `maxSseBufferedBytes` unread, so TCP flow control slows the server down. A pushed message that fails schema validation makes the client's live receive throw, which ends the subscription.
- `tasks/list` and `tasks/result` do not exist for `2026-07-28` peers, and `execution` is omitted from their `tools/list`. `2025-11-25` sessions keep `tasks/list`, `tasks/result` and `execution`.
- Task messages and results are validated against the vendored ext-tasks `schema.json`, which is embedded in the library.
- `Client::waitForTask()` and `mrtr::makeInputFetcher()` enforce declared client capabilities (`elicitation.form`, `elicitation.url`, `sampling`, `sampling.tools`, `roots`), `http://`/`https://` URL-mode elicitation validation (no userinfo, whitespace, or control characters), form-mode `requestedSchema` and `content` validation (flat primitives plus untitled/titled multi-select enums and finite fractional numbers; `$ref`/`$defs`/unsupported keywords and uncompilable schemas are refused before user handlers run), and sampling request (`CreateMessageRequest`) and result validation before invoking callbacks or sending `tasks/update`. Direct MRTR callers can pass explicit `ClientCapabilityKinds` (including `samplingTools`) to `mrtr::makeInputFetcher(handlers, declaredCapabilities, context)`.
- `InMemoryTaskStore` isolates tasks by exact `authContext` equality (`storedTask.authContext == callerAuthContext`): authenticated callers cannot access anonymous (`std::nullopt`) tasks and anonymous callers cannot access authenticated tasks; anonymous-to-anonymous access (such as stdio) remains supported.
- `TaskReceiver` tracks monotonic per-task store revisions (`TaskRecordResult::revision` and `TaskInputUpdateResult::revision`, populated by `InMemoryTaskStore`) to deliver sub-second metadata updates without regressing to stale states; custom `TaskStore` implementations may populate `revision` for exact ordering or leave it `0` for full-field fingerprint and sticky-terminal fallback.
- `TaskHandle` serializes (`toJson`/`fromJson`) with the input keys already answered, so polling can resume after a restart without answering a key twice.
- `waitForTask()` sleeps the task's `pollIntervalMs` between polls, at most `TaskWaitOptions::maxPollInterval` (1 minute) and never past `timeout`; the last poll happens at the deadline.

## MCP Apps

A server ships an HTML UI (`ui://` resource, MIME type `text/html;profile=mcp-app`) and links tools to it; a host that declared Apps support may render it. Example: [`examples/apps_extension/`](../examples/apps_extension/).

Server (`#include <mcp/ext/apps/all.hpp>`; it is not part of `<mcp/ext/all.hpp>`):

```cpp
namespace apps = mcp::ext::apps;
apps::enableApps(configuration.capabilities);           // or apps::enableApps(simpleServer)
auto server = mcp::server::Server::create(std::move(configuration));
apps::registerUiResource(*server, uiResource);          // ui:// URI, exactly one of text or blob
apps::registerAppTool(*server, tool, apps::ToolUiLink {"ui://weather/dashboard"}, handler);
// Or apps::linkTool(*server, tool, link) followed by server->registerTool(tool, handler).
// In the handler: apps::clientSupportsApps(context.requestContext)
```

Client:

```cpp
mcp::ext::apps::declareAppsSupport(*client);            // {"mimeTypes": ["text/html;profile=mcp-app"]}
const auto uiUri = mcp::ext::apps::resolveToolUiResourceUri(tool);
```

Behaviour and limits:

- Protocol revisions: on `2026-07-28` the declaration travels in every request's `_meta`; on `initialize`-based sessions it travels in `initialize`. The Apps specification does not say which core revisions it applies to; the SDK applies the stable `2026-01-26` revision (`apps::kStableRevision`) to both (the newer draft revision is vendored for reference only). `ExtensionRegistry` pre-registers the `io.modelcontextprotocol/ui` descriptor with `knownRevisions = {"2026-01-26"}` (without enabling Apps), so peer declarations carrying `"revision": "2026-01-26"` are kept while unknown or non-string revisions remain dropped.
- Registration refuses a URI failing `apps::isUiResourceUri()` (requires lowercase `ui://`, non-empty authority other than `.` or `..`, RFC 3986 characters without whitespace, control bytes, backslashes, or malformed percent-escapes, and no raw or percent-decoded `..` path segments), another MIME type, both or neither of `text` and `blob`, a non-base64 `blob`, or any CSP origin list containing an entry failing `apps::isValidCspDomain()` (empty, `;`, `,`, whitespace, control characters, or quotes; `UiResourceMeta::toJson()` and `registerUiResource()` throw `std::invalid_argument`).
- Every tool's UI links must be readable when the server starts: `_meta.ui.resourceUri` and the deprecated flat `ui/resourceUri` key, each when present, must be a valid `ui://` string that a registered resource or resource template serves. `Server::start()` throws otherwise, so the stdio runner's `run()` throws before reading input and the Streamable HTTP runner's `start()` throws before it accepts connections. All three `enableApps()` overloads (`ServerCapabilities&`, `SimpleServer&`, `Server&`) register the process-wide check in core (`Server::setExtensionStartValidator()`), so every server that advertises Apps runs it, also one that writes `_meta.ui` itself and uses only core `registerTool()`. `enableApps(SimpleServer&)`, `enableApps(Server&)`, `registerUiResource()`, `linkTool()` and `registerAppTool()` install it on their server as well. Unchecked are only servers that use none of these helpers and either do not advertise Apps or name it in capabilities written by hand while no `enableApps()` call ran in the process; call `apps::requireReadableUiLinks(*server)` there (or `apps::enableApps(*server)`, which throws `std::invalid_argument` when the server does not advertise Apps).
- `tools/list` is the same for every client; branch inside the handler with `clientSupportsApps()`. Clients without Apps support therefore also see app-only tools. A linked tool must return content: an empty result is turned into an error result that says so. Multi round-trip `inputRequired` results pass through, and so does a `runAsTask` answer: the result its work returns gets the same content rule (an empty one completes the task with an `isError` result).
- `clientSupportsApps()` is true only when the client's `mimeTypes` contains exactly `text/html;profile=mcp-app`. It reads only the client's declaration and does not require the server to advertise Apps.
- `linkTool(server, definition, link)` writes only `resourceUri` and `visibility` under `_meta.ui` (the stable schema allows no others), so draft additions such as `preload` cannot be emitted. The deprecated flat `_meta["ui/resourceUri"]` key is written only when `ToolUiLink::emitDeprecatedResourceUriKey` is set.
- `resolveToolUiResourceUri()` reads the nested key first and the flat key only when the nested one is absent; an invalid nested value does not fall back.
- Parsing a peer's `_meta.ui` fails closed: a malformed `visibility` makes the tool visible to no one, a CSP list with a wrong type or an entry failing `apps::isValidCspDomain()` is dropped (the host's restrictive default applies; by contrast, `UiResourceMeta::toJson()` and `registerUiResource()` throw `std::invalid_argument`), and a permission counts only when its value is an object.
- Only static UI resources get the registration checks. HTML generated per read goes through the core `registerResource()` without the MIME and `text`/`blob` checks. HTML validity is never checked.
- Rendering, sandboxing, CSP enforcement and the `ui/*` messages between view and host belong to the host application, not to the SDK.
- Upstream: the Python `mcp` 2.2.0 and 2.3.0 clients drop `capabilities.extensions` from a legacy `initialize` result (python-sdk #3776, fixed on `main` only), so such a client cannot see the Apps advertisement on an `initialize`-based session.

## Skills

A server publishes skills (directories holding a `SKILL.md`, with supporting files) through `skills/list`, `skills/get`, `resources/read` and optionally `resources/directory/read`. Example: [`examples/skills_extension/`](../examples/skills_extension/).

Build: compiled only with `MCP_SDK_ENABLE_SKILLS=ON` (Conan `with_skills`, on by default). It needs yaml-cpp, and OpenSSL for SHA-256, so it requires `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`; configuring Skills on with TLS or auth off is an error that names the fix. With Skills off no Skills code or header is built or installed, and `MCP_SDK_ENABLE_SKILLS` is defined to `0` for consumers.

Server (`#include <mcp/ext/skills/all.hpp>`):

```cpp
namespace skills = mcp::ext::skills;
skills::SkillCatalogOptions catalogOptions;
catalogOptions.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;  // the transport's limit, see below
skills::SkillCatalog catalog(std::move(catalogOptions));
catalog.addDirectory("skills");                          // or addFiles(), addDynamicSkill()
const skills::SkillsServer skillsServer(std::move(catalog), skills::SkillsServerOptions {});
skillsServer.attach(simpleServer);                       // Server: skillsServer.declare(capabilities) before create, then attach(*server)
runnerOptions.transportOptions.http.limits.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;
```

Client:

```cpp
httpOptions.limits.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;  // before client->connectHttp(httpOptions)
static_cast<void>(client->discover());                   // or initialize() on a legacy session
const skills::SkillsClient host(client, "my-label");      // the host's own label for this server
const skills::SkillListPage listing = host.listAllSkills();
for (const skills::RemoteSkill &skill : listing.skills)
{
  const skills::SkillFileContent file = host.readSkillFile(skill, "SKILL.md");  // size, digest and frontmatter verified
}
// listing.problems: entries left out (invalid, or a URI listed more than once); tell the user
```

Behaviour and limits:

- Protocol revisions: on `2026-07-28` results carry `resultType`, `ttlMs` and `cacheScope`. The specification requires `2026-07-28`; the SDK also serves `initialize`-based sessions, where the extension is advertised in the `initialize` result's `capabilities.extensions` and results have the bare shape of the TypeScript SDK 2.4.0 (`{skills, nextCursor?}`, `{skill}`, `{resources, nextCursor?}`).
- A client declaration is not required (the specification defines only the server's advertisement). `SkillsClient` calls nothing, and throws `SkillsUnsupportedError`, unless the server advertised the extension; `readDirectory()` also needs `directoryRead: true`.
- The client never prefetches: listing and getting read no file, and `readSkillFile()` reads only files listed in the held manifest (an unlisted file is refused before any request). It returns content only after size, SHA-256 digest and, for the skill's `SKILL.md`, frontmatter match; otherwise it throws `SkillVerificationError`. Skills are keyed by (host label, URI). The client sends `resources/read` directly, so the client's result cache is never used and every read is verified. `SkillsClient` accepts `SkillsClientOptions` with per-dynamic-skill hard caps (`maxDynamicSkillFiles` default `512`, `maxDynamicSkillBytes` default `16 MiB`; exceeding either throws `SkillVerificationError` with `kSize`, and zero refuses every dynamic read); for a `"dynamic"` skill only the frontmatter can be checked (`verified` is false). `readDirectory()` rejects entries with unsafe URIs or names or outside the requested directory (direct children only).
- `listSkills()` and `listAllSkills()` validate every entry. An invalid entry, and every copy of a URI listed more than once (across pages too), is left out of `skills` and reported in `problems` (`SkillEntryProblem`: index, URI, message); the other entries are returned. A host must not load those entries and should tell the user.
- Message size: every file travels whole in one `resources/read` response, and the SDK's transports refuse a message above their `limits.maxMessageSizeBytes`, by default 1 MiB. Hosts must support skills of up to 16 MiB, which can need 24 MiB on the wire (`kRequiredMaxMessageSizeBytes`: base64 for non-UTF-8 files, JSON escapes for text). Configure the client's transport (`HttpClientOptions::limits`, `StdioClientOptions::limits`), the server's transport (`StreamableHttpServerOptions::http.limits`, `StdioServerOptions::limits`) and `SkillCatalogOptions::maxMessageSizeBytes` to at least that value. With the 1 MiB default a binary file above about 750 KiB cannot be read: over Streamable HTTP the call fails with `-32603`, over stdio the response is dropped and the call ends only at its `RequestOptions::timeout`, so set one.
- The catalog estimates, while it hashes, the size of each file's `resources/read` response and each skill's `skills/get` response, and reports through `onWarning` every one above its `maxMessageSizeBytes` (the estimate is at most 512 bytes high). `skills/list` and `resources/directory/read` pages end before they would exceed it, so a page can hold fewer than `pageSize` entries (always at least one). Files of dynamic skills are generated per read and not checked.
- Registration is strict: a skill with any problem throws `std::invalid_argument` and nothing is registered (the TypeScript SDK skips the skill and warns instead). Names starting with `.` are skipped; symlinks (also symlinked directories) and special files inside a skill are refused; the frontmatter `name` must equal the directory name. `SkillCatalogOptions::maxDirectoryFiles` (default `8192`) and `maxDirectoryBytes` (default `256 MiB`) are hard caps on `addDirectory()` (exceeding either fails `addDirectory()` with `std::invalid_argument` without registering any skill; zero allows zero). A skill above 512 files or 16 MiB is registered and reported through `SkillCatalogOptions::onWarning`. `onWarning` (after registration) and the callbacks of a `DynamicSkill` may be called concurrently from request threads and must be thread-safe; without `onWarning` warnings go to standard error.
- Frontmatter is parsed with yaml-cpp using YAML 1.2 core-schema typing, as the TypeScript SDK and the conformance suite do: an integral float becomes an integer (`1.0` becomes `1`), `.inf` and `.nan` are refused, and `yes`, `no`, `on` and `off` stay strings. Registration (`SkillMarkdown::parse`) refuses anchors, aliases, tags, duplicate or non-string keys, a second document, NUL bytes, invalid UTF-8 and nesting deeper than 32 levels. The client reads a server's `SKILL.md` with `SkillMarkdown::parseRemote`, which also accepts the core-schema tags (`!!str`, `!!int`, `!!float`, `!!bool`, `!!null`, `!!map`, `!!seq`, `!`); other tags, anchors and aliases stay refused.
- Skill paths, manifest resource URIs, and dynamic skill request paths undergo single-pass canonical percent-decoded validation: valid UTF-8, no empty, `.` or `..` segments, no `\`, `:` or NUL, no trailing dots or spaces, and no Windows reserved device names. Invalid requests to a dynamic skill are answered as unknown resources (`-32602` on `2026-07-28`) without calling `readFile` or `listDirectory`; dynamic `readDirectory()` also enforces a canonical `SKILL.md` guard, and names `listDirectory` returns that are not safe path segments are left out.
- Files on disk are walked, read, and re-hashed on every read through bounded no-follow descriptors/handles (pinned root fd with `openat(..., O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)` on POSIX, clearing `O_NONBLOCK` after `S_ISREG`; absolute roots and non-delete-shared pinned directory handles with final-path verification on Windows) so symlink/reparse-point TOCTOU escapes, FIFO hangs, and reads past a file's registered size are prevented; a file that changed since registration is answered with `-32603`. A dynamic skill's frontmatter is fixed when it is added.
- Only skill roots and directories inside a skill are directory resources; a prefix such as `skill://acme` answers `-32602`.
- Approval of skills, origin labelling and caching policy belong to the host application.

## Server Cards

A server publishes a card describing itself at `<endpoint>/server-card`, and optionally an AI Catalog at `/.well-known/ai-catalog.json`. Clients fetch and validate cards. Example: [`examples/server_card/`](../examples/server_card/).

Server (`#include <mcp/ext/server_card/all.hpp>`):

```cpp
namespace card = mcp::ext::server_card;
const card::ServerCardPublisher publisher(card::ServerCardBuilder(serverInfo).remote(remote).build());
publisher.attach(runnerOptions, serverFactory);          // before constructing the StreamableHttpServerRunner
```

Client:

```cpp
card::ServerCardClient cards;
const card::RetrievedServerCard retrieved = cards.fetch(card::ServerCardClient::serverCardUrl(endpointUrl));
```

Behaviour and limits:

- Not negotiated: the card is served over HTTP whatever revision a client later uses. A remote's `supportedProtocolVersions` must be a subset of the versions `server/discover` reports.
- The card route answers before origin checks and authorization, with `application/mcp-server-card+json`, the CORS headers (`Access-Control-Allow-Origin: *`, methods `GET`, headers `Content-Type, If-None-Match`, exposed `ETag`), `Cache-Control` (default `public, max-age=3600`) and a strong `ETag`; a matching `If-None-Match` gets `304`, and `OPTIONS` gets `204`.
- The ETag is an FNV-1a 64-bit hash of the body plus its length, not SHA-256 (OpenSSL is present only in TLS or auth builds). It changes whenever the bytes change.
- `attach()` builds one server with the runner's factory, checks the card against it and throws without adding the route when they contradict each other, so a runner never starts with a contradicting card. A `SimpleServer` used as factory is sealed by that build. The check follows conformance PR #605: the name counts only when the server's own name is reverse-DNS, title and description only when both sides set them. The transport check of that PR is not done.
- The publisher refuses a card that discloses credentials or internal topology: user information in URLs, credential query parameters (also in URLs that start with a template or have a templated port), literal secret values or defaults (also of the variables a credential header refers to), literal Authorization, Cookie or API-key headers, private or loopback IP addresses, and `localhost`, `.local`, `.internal`, `.home.arpa` and single-label hosts, with or without a trailing dot (`allowPrivateAddresses` lifts the address rules for local development). It does not look inside `_meta` or `extensionsInfo`.
- `ServerCard::parse()` caps documents at `kMaxServerCardDocumentBytes` (1 MiB) and JSON nesting depth at `kMaxServerCardJsonNestingDepth` (64, shared with `discoverCatalog()`). `websiteUrl` and `repository.url` require `http`/`https`, and `icons[].src` requires `http`/`https` or base64-encoded `data:image/*`. Header names in a card must be RFC 9110 tokens (`fromJson`, `parse` and the builder refuse others). `resolveRemote()` also refuses the hop-by-hop and framing headers Connection, Keep-Alive, Proxy-Connection, TE, Trailer, Transfer-Encoding, Upgrade, Content-Length and Host, in any letter case.
- `resolveRemote()` expands URL templates per URI component: templates declare a literal `http://`/`https://` scheme or start with a leading base-URL variable (such as `{baseUrl}` or `{baseUrl}/mcp`), which requires `https://` unless `RemoteInputValues::allowLoopbackHttp` opts in for loopback hosts (`localhost`, `127.0.0.0/8`, `[::1]`). Whole-host placeholders (`https://{host}/mcp`) accept multi-label ASCII DNS host names, partial or literal-adjacent host variables stay single ASCII DNS labels, and variable-free literal hosts also accept canonical dotted-quad IPv4. Path and query variables are RFC 3986 percent-encoded. Fragments, userinfo, backslashes, unexpanded placeholders, raw or percent-encoded dot segments, malformed or variable-spliced `%` escapes, literal `%2f`/`%5c` in paths, empty values collapsing a non-empty path segment, numeric/`inet_aton` IPv4 host forms, and trailing DNS dots are refused across caller values and card `default`/`value`/`choices` alike. `discoverDomain()` accepts bare DNS host names only.
- The AI Catalog is emitted with `specVersion` `"0.9"`; when reading, major version `0` and `"1.0"` from older producers are accepted. Catalog entry URLs must be absolute, and the catalog itself is not cached. `discoverCatalog()` fetches at most `ServerCardClientOptions::maxCatalogEntryFetches` (16) `url` entries, failed fetches included; later ones come back in `unresolved` without a request (with 0, every `url` entry does), and `fetchCatalogEntry()` fetches one of them under the same policy.
- The client requires HTTPS and refuses private addresses by default (`DiscoverySecurityPolicy`). `allowLoopbackHttp` admits plain `http` to a loopback host and exempts loopback hosts from the private-address block only when the top-level card or catalog URL is itself a loopback host (also on redirects; redirecting from loopback to another host is still refused). The built-in fetcher resolves DNS once per hop at connect time through `HttpClientOptions::dnsResolver` and `addressFilter` (connecting to any allowed address of a dual-homed host and refusing hosts with no allowed addresses; custom fetchers retain strict pre-flight DNS checks) and enforces `DiscoverySecurityPolicy::requestTimeout` (default `30 s`, redirects included) and `maxDocumentBytes` (default 1 MiB; 0 accepts no body). Cards are cached by `Cache-Control` and revalidated with `If-None-Match` (combining multiple `Cache-Control` headers, updating `max-age`/`no-cache` per RFC 9111 §4.3.4, evicting on stored or revalidation `no-store`, refetching unconditionally on mismatched `304` `ETag` without corrupting the stored entry, guarding against concurrent eviction or newer `200` overwrites, and deducting `Age` and request delay when computing freshness); the cache holds at most `maxCachedCards` (64) cards and evicts the least recently used (0 turns caching off).
- A remote's `extensionsInfo` is trusted (`trustedExtensionsInfo()`) only when the card came over HTTPS from the expanded remote origin (`extensionsInfoTrust()`), without a cross-origin redirect, and not from an inline catalog entry. It never means the server supports an extension; runtime values from `server/discover` win over the card (`reconcileWithDiscover()`).

## OAuth Client Credentials

Machine-to-machine access with credentials pre-registered at the MCP server's authorization server: no browser and no dynamic client registration. Example: [`examples/oauth_client_credentials/`](../examples/oauth_client_credentials/). Requires `MCP_SDK_ENABLE_AUTH=ON` (and TLS for `https` servers); with auth off the token requests throw the "disabled" `OAuthClientError`.

Client:

```cpp
mcp::auth::OAuthResourceAuthorizationOptions options;
options.mcpEndpointUrl = "https://mcp.example.com/mcp";
options.client.clientId = "my-client";
options.client.issuer = "https://as.example.com";        // required for a client secret
options.client.clientSecret = secret;                    // or options.client.assertionSigner (private_key_jwt)
auto provider = std::make_shared<mcp::auth::OAuthClientCredentialsProvider>(std::move(options));
mcp::auth::connectOAuthClientCredentials(*client, provider);  // connects over HTTP and declares the extension
```

Server: `mcp::auth::advertiseOAuthClientCredentialsExtension(configuration.capabilities)` advertises the extension; the resource server side is the SDK's bearer-token authorization (`OAuthServerAuthorizationOptions`, for example with the [JWT verifier](#built-in-jwt-access-token-verifier)). The SDK does not implement an authorization server.

Behaviour and limits:

- Streamable HTTP only; the provider works at the HTTP layer, so the protocol revision does not matter. The declaration travels in `_meta` on `2026-07-28` and in `initialize` otherwise.
- The first MCP request goes out without a token; its `401` starts discovery (the `resource_metadata` challenge or the well-known fallbacks, protected resource metadata, then authorization server metadata with an exact issuer match). Every later `401` repeats discovery. Tokens are cached, refreshed `refreshMargin` (30 s) before expiry and re-acquired once after a `401`.
- Deadlines: each request of the built-in token executor gives up after `tokenRequestTimeout` (30 s) and stops reading a response at 1 MiB; the built-in discovery fetcher gives up after `discoverySecurityPolicy.requestTimeout` (30 s) per document and throws `AuthorizationDiscoveryError` (`kNetworkFailure`); the MCP transport's connect gives up after `HttpClientOptions::connectTimeout` (30 s). DNS lookups are bounded only by the system resolver.
- Client authentication is chosen from `token_endpoint_auth_methods_supported`: `private_key_jwt` (RS256 or ES256 assertion, `aud` is the issuer, no `client_id` in the body), `client_secret_basic` or `client_secret_post`. `ClientAuthenticationMethod::kNone` is always rejected even when a secret or assertion signer is configured. `private_key_jwt` requires the server to list the signer's algorithm in `token_endpoint_auth_signing_alg_values_supported`, including when `private_key_jwt` is selected explicitly.
- Every token request carries `resource`; `scope` comes from the options, else the `401` challenge, else the protected resource metadata. Oversized and non-positive token or assertion lifetimes clamp safely to clock limits without overflow.
- A client secret needs `client.issuer`, the authorization server it is registered with: without it the provider throws `OAuthClientError` (`kInvalidInput`) at construction and sends nothing, unless `bindCredentialsOnFirstDiscovery` is set, which binds the secret to the first usable authorization server the protected resource lists. Use that opt-in only with a trusted resource or a test harness that cannot announce the issuer. An assertion-signer (`private_key_jwt`) client may leave `client.issuer` empty and binds to the first usable listed server. `OAuthClientCredentialsProvider` never falls back to a second listed authorization server (whereas direct unpinned `discoverAuthorizationMetadata()` tries usable listed servers in order unless `AuthorizationDiscoveryRequest::allowAuthorizationServerFallback = false`). Once bound, a resource that names another authorization server makes the request fail, and the credentials are not sent there.
- `grant_types_supported` is not checked (as in the Python SDK). A `403 insufficient_scope` is returned to the caller without a step-up attempt.
- `connectOAuthClientCredentials()` refuses a different `endpointUrl`, a static `bearerToken` or a second provider. When a provider is set, `HttpClientRuntime` never sends a static `bearerToken`.
- The client scopes its private result cache by the provider's `authorizationContext()`, which changes with every new token (after a `401`, a `rebind()` or when the token is due for renewal) and with the issuer. Built-in providers override `AccessTokenProvider::accessTokenWithContext()` to pair each token and context atomically; for custom providers that do not override it, the client fails closed and skips private-cache storage when a concurrent `401` rotation overlaps the read.
- Token endpoints enforce `OAuthHttpSecurityPolicy::allowPrivateAndLocalAddresses = false` (set `true` for private-network authorization servers) and unconditionally refuse cross-origin redirects regardless of `requireSameOriginRedirects`. Plain `http` endpoints are refused unless `allowLoopbackHttp` is set on `discoverySecurityPolicy` and `tokenEndpointSecurityPolicy`, which admits `localhost`, `127.0.0.0/8` and `[::1]` and exempts them from the private-address block on both discovery and token endpoints. Both opt-ins are ignored unless `mcpEndpointUrl` is itself a loopback host, so a remote resource cannot use them to reach local ports or receive credentials over plain HTTP.

## Enterprise-Managed Authorization

The user's enterprise IdP vouches for the client: the application obtains an identity assertion by its own single sign-on, the SDK exchanges it at the IdP for an ID-JAG (RFC 8693) and presents the ID-JAG to the MCP server's authorization server with the jwt-bearer grant (RFC 7523). Example: [`examples/enterprise_managed_authorization/`](../examples/enterprise_managed_authorization/). Requires `MCP_SDK_ENABLE_AUTH=ON`.

Client:

```cpp
mcp::auth::EnterpriseManagedAuthorizationOptions options;
options.resourceAuthorization.mcpEndpointUrl = "https://mcp.example.com/mcp";
options.resourceAuthorization.client.clientId = "my-client";
options.resourceAuthorization.client.issuer = "https://as.example.com";  // required for a client secret
options.resourceAuthorization.client.clientSecret = secret;
options.identityProvider.issuer = "https://idp.example.com";
options.identityProvider.tokenEndpoint = "https://idp.example.com/oauth2/token";
options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"none"};  // public IdP client; else set identityProviderClient.clientSecret
options.identityProviderClient.clientId = "my-idp-client";
options.identityAssertion = [] { return mcp::auth::EnterpriseIdentityAssertion {idToken, mcp::auth::EnterpriseSubjectTokenType::kIdToken}; };
mcp::auth::connectEnterpriseManagedAuthorization(*client, std::make_shared<mcp::auth::EnterpriseManagedAuthorizationProvider>(std::move(options)));
```

Server: `mcp::auth::advertiseEnterpriseManagedAuthorizationExtension(configuration.capabilities)`.

Behaviour and limits:

- Streamable HTTP only, any protocol revision. Discovery, issuer binding (including the `client.issuer` requirement for a client secret), token-endpoint SSRF/redirect rules, deadlines and the loopback opt-in work as for client credentials, except that unpinned multi-issuer fallback across `authorization_servers` is enabled for portable Client ID Metadata Document clients (`https://` `clientId` URL with a non-root path, no client secret, and `bindCredentialsOnFirstDiscovery = false`); pinned, secret-bearing, or already-bound providers never fall back.
- The SDK performs no single sign-on and no IdP discovery: the application configures the IdP's issuer and token endpoint and supplies the assertion (ID Token, SAML 2.0 assertion or IdP refresh token) through the callback, which is called each time a new ID-JAG is needed. Before calling `identityAssertion` or contacting the IdP, the provider validates the resource authorization server's `token_endpoint` (URL, HTTPS, and `OAuthHttpSecurityPolicy` host/address rules) and client authentication method. The assertion is sent only to the IdP token endpoint.
- The token exchange sends `requested_token_type` ID-JAG, `audience` = the authorization server's issuer, `resource` always and `scope` when known. The answer must carry `issued_token_type` ID-JAG and `token_type` `N_A`.
- The jwt-bearer request sends `assertion` and `resource` but not `scope` (draft-04 §4.4 defines only `assertion`; the ID-JAG carries the scope). No authorization endpoint is ever used. `authorization_grant_profiles_supported` is advisory and never required.
- When the access token expires the ID-JAG is presented again while its `expires_in` allows (or when no lifetime was given); oversized and non-positive token or ID-JAG lifetimes clamp safely without overflow. A refused ID-JAG triggers exactly one fresh exchange. Refresh tokens are never used.
- Failures are `EnterpriseAuthorizationError` with a `reason()` (`kIdentityAssertionUnavailable`, `kInvalidTokenExchangeResponse`, `kTokenExchangeRejected`, `kInvalidTarget`, `kAccessDenied`, `kInvalidGrant`, `kAccessTokenRequestRejected`). A `403 insufficient_scope` is returned without a step-up attempt.

## Built-in JWT access-token verifier

`mcp::auth::jwt::AccessTokenVerifier` implements `OAuthTokenVerifier` (and `OAuthAsyncTokenVerifier`) for resource servers that receive JWT access tokens. It is opt-in: install it as `OAuthServerAuthorizationOptions::tokenVerifier`; application verifiers keep working unchanged. Requires `MCP_SDK_ENABLE_AUTH=ON` (with auth off constructors and key/parsing operations throw `OAuthClientError`, while `verificationFailureName()` stays `noexcept` and returns the full `snake_case` names, and `AccessTokenVerifier::verify()`/`verifyToken()`/`verifyTokenAsync()` and `KeySet::size()`/`empty()` do not throw). Example: [`examples/jwt_resource_server/`](../examples/jwt_resource_server/).

```cpp
mcp::auth::jwt::JwksCacheOptions keys;
keys.jwksUri = "https://as.example.com/jwks";
// keys.refreshExecutor = ...;                           // optional: run key retrievals on your own pool
mcp::auth::jwt::AccessTokenVerifierOptions verifier;
verifier.issuer = "https://as.example.com";              // compared exactly
verifier.keys = std::make_shared<const mcp::auth::jwt::JwksCache>(keys);
mcp::auth::OAuthServerAuthorizationOptions authorization;
authorization.tokenVerifier = std::make_shared<mcp::auth::jwt::AccessTokenVerifier>(verifier);
// No tokenVerificationExecutor needed: a request whose key must be fetched is parked, not blocked.
authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";  // the accepted "aud"
authorization.protectedResourceMetadata.authorizationServers = {"https://as.example.com"};
```

Behaviour and limits:

- Checks: three-segment compact JWS with strict base64url, UTF-8 JSON objects without duplicate member names, a length cap (16 KiB); `alg` RS256 or ES256 only (`none` and HMAC cannot be configured), no `crit`, `jku`/`x5u`/`jwk`/`x5c` never followed; JWE and nested JWTs refused; RSA keys of at least 2048 bits; `iss` exact; `aud` one of `audiences` or, when that is empty, the protected resource identifier; `exp` required (`now < exp`), `nbf` when present, one `leeway` for both (default 0); `AccessTokenClaims` clamps out-of-range `NumericDate` values (`exp`, `nbf`, `iat`) to `std::chrono::system_clock::time_point` limits; `sub` required in every mode (the principal key needs it); scopes from the space-delimited `scope` claim.
- `AccessTokenProfile::kJwt` (default) does not check `typ`, so it does not satisfy RFC 9068 §4 and gives no cross-JWT-type protection. `kRfc9068` also requires `typ` `at+jwt` or `application/at+jwt` and the `client_id`, `iat` and `jti` claims.
- `ScopeClaimRequirement::kNotCarried` treats a token without a `scope` claim as holding the required scopes; a token that carries one is still checked.
- `RequestContext::authContext` (the task isolation key) is a SHA-256 over issuer and subject. `subjectAuthorizer` can refuse a principal.
- JWKS: fetched from the configured `jwksUri` (it is not discovered from authorization server metadata) through the discovery fetcher, HTTPS with certificate verification, same-origin redirects only, no private addresses. `JwksCache` rejects `jwksUri` values containing `#fragment` at construction with `std::invalid_argument`. Refreshed after `refreshInterval` (600 s); a fetch is attempted at most once per `minimumFetchInterval` (30 s), which also bounds refetches for unknown `kid` values; documents above 64 KiB or 64 keys are refused, and the size limit applies while the body is read. Keys that share a `kid` with another key of the same type are dropped.
- Each retrieval is bounded by `fetchTimeout` (10 s): the GET's deadline (a custom fetcher receives it as `DiscoveryHttpRequest::timeout` and has to honour it), and the longest a blocking lookup waits for a retrieval in flight. A retrieval that fails or runs past it, or a clock that throws, keeps the cached set and the outage rule below applies; no failure leaves the cache waiting.
- JWKS outage rule: while the endpoint is unreachable, tokens signed by a key already in the cache keep verifying until the cached set is `maximumAge` (3600 s) old, measured from its last successful retrieval. A token whose key is not cached is refused, and past `maximumAge` every token is refused until a retrieval succeeds.
- Plain `http` for `jwksUri` is accepted only for a loopback host (`localhost`, `127.0.0.0/8`, `[::1]`) with `securityPolicy.allowLoopbackHttp`; `JwksCache` narrows `allowLoopbackHttp` to loopback `jwks_uri` hosts so a remote JWKS endpoint cannot redirect to plain loopback HTTP, and `securityPolicy.requireHttps = false` does not admit plain `http`. Use this only for an authorization server on the same machine.
- Threads with `StreamableHttpServerRunner` (or any `HttpServerRuntime` wired with `setDeferrableRequestHandler`): the token is checked on the handler thread that handles the request, and that thread never waits for the network. A request that needs a key retrieval first is parked: its connection stays open, no thread waits for it, and the request continues when the retrieval has ended (with the runner on a handler thread; on a standalone `HttpServerRuntime` without a hop, `HttpServerRuntime::setGuardedSecondPassHop()`, on the connection's I/O strand). That is the case for an empty cache, an unfamiliar `kid` and a set past `maximumAge`, and without a `refreshExecutor` also for the one request that finds the set past `refreshInterval` (the set is refreshed before it is used). With a `refreshExecutor`, a set past `refreshInterval` whose key is still cached answers at once and is refreshed in the background. Retrievals run on `JwksCacheOptions::refreshExecutor`, or without one on the blocking executor of `JwksCacheOptions::runtime` (one at a time). The cache starts no thread; its destructor ends a retrieval of the built-in fetcher in flight and waits for none.
- A parked request waits at most `HttpServerOptions::deferredRequestTimeout` (30 s; the retrieval's own `fetchTimeout` normally ends the wait first) and is then answered `503`. Parked requests count against `limits.maxConnections` but hold no thread.
- With `tokenVerificationExecutor` set, verification runs on that executor instead, including a key retrieval when the cache has no `refreshExecutor`; the request is parked until the task has run.
- `StreamableHttpServer::handleRequest()` and `AccessTokenVerifier::verify()`/`verifyToken()` cannot park anything: they wait on the calling thread for a retrieval, at most `fetchTimeout`.
- Diagnostics (`AccessTokenVerifierOptions::diagnostics`) name the failure and claim, never the token or claim values.

## Events

`io.modelcontextprotocol/events` is **not implemented (deferred)**. The SDK neither advertises nor serves `events/*`. It will be reconsidered when a reference SDK (the Python `mcp` package or the TypeScript SDK) releases it.

## Writing your own extension

The framework the official extensions use is public (`#include <mcp/ext/all.hpp>`):

- `ExtensionRegistry` (`Server::extensionRegistry()`, `Client::extensionRegistry()`) binds methods to an extension id with an `ExtensionDescriptor`: known `revision` values, methods, `Mcp-Name` header sources (`McpNameMapping`) and extra `resultType` values (`ResultTypeMapping`). It starts with the built-in `io.modelcontextprotocol/ui` descriptor (`apps::kStableRevision = "2026-01-26"`) as well as the tasks binding, without enabling either extension. A descriptor cannot bind a core method or notification (`std::invalid_argument`). Registering a descriptor does not enable anything; advertising (`ServerCapabilities::setExtension`) or declaring (`Client::declareExtension`) does. A bound method of an extension the server does not advertise answers `-32601`, also when its `Mcp-Name` header is wrong. `Mcp-Name` is required only when the request carries the mapped `params` member; a header that is sent must match it.
- In a handler, `ext::clientDeclaresExtension(context, id)` and `ext::clientExtensionSettings(context, id)` give the caller's declaration (current request on `2026-07-28`, `initialize` otherwise), `RequestContext::requestMeta` the raw request `_meta`, and `ext::makeMissingExtensionError(id)` the `-32021` error with `data.requiredCapabilities.extensions[id]`.
- `Client::serverExtensions()`, `serverSupportsExtension(id)` and `serverExtensionSettings(id)` read the server's advertisement after `server/discover` or `initialize`. An extension `resultType` is accepted only when it is registered for the method, the client declared the extension and the server advertised it. `callTool()` returns such a result raw in `structuredContent`; other typed calls cannot, so use `sendRequest()` plus `validateResultType()`.
- `StreamableHttpServer::addRoute()` or `StreamableHttpServerRunnerOptions::routes` serve extra `GET` routes next to the MCP endpoint (Server Cards use this); `OPTIONS` on a route answers `204` with `Allow: GET, OPTIONS`.
- On stateless Streamable HTTP, notifications a handler sends are written with its response (the response switches from JSON to SSE when there are any); they are not streamed while the handler runs. A `2026-07-28` response stream never carries a server request: `Server::sendRequest()` answers `-32600` for a `2026-07-28` request context, and sampling, elicitation and roots travel as `InputRequiredResult` input requests instead. `subscriptions/listen` streams are the exception to the batching and deliver live.
