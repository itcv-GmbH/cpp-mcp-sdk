# skills_extension

Skills over MCP (`io.modelcontextprotocol/skills`, beta): a server that publishes a skill directory, and a host that lists the skills and reads their files with verification.

Built only when the SDK is configured with `MCP_SDK_ENABLE_SKILLS=ON` (the default; it needs TLS and auth on).

This example demonstrates:
- `SkillCatalog::addDirectory()`: every directory below [`skills/`](skills/) that holds a `SKILL.md` becomes a skill (here `skill://git-workflow/SKILL.md`). Each file is hashed at registration; a skill with invalid frontmatter, a `name` that differs from its directory, or a path that leaves the tree is refused.
- `SkillsServer::attach()`: advertises the extension and serves `skills/list`, `skills/get`, `resources/read` of the skill files and, with `directoryRead`, `resources/directory/read`.
- `SkillsClient`: lists the skills, then reads `SKILL.md` and the first supporting file the skill lists (here `references/REVIEW.md`). A file is returned only after its size, SHA-256 digest and (for `SKILL.md`) frontmatter match the manifest the server listed; otherwise `SkillVerificationError` is thrown. Nothing is read before the host asks for it. Listing entries the host must not load (invalid, or a URI listed twice) are printed from `SkillListPage::problems`.
- Message size: each file travels whole in one `resources/read` response and a skill may hold 16 MiB, so both transports and `SkillCatalogOptions::maxMessageSizeBytes` are raised from the 1 MiB default to `kRequiredMaxMessageSizeBytes` (24 MiB).

Approval of skills, origin labelling in the UI and caching policy stay with the host application.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_skills_extension
```

## Run

Server and host run in one process over Streamable HTTP on `127.0.0.1`. The default skills directory is the sample next to this file; pass another directory as the first argument.

```bash
./build/ci/examples/skills_extension/mcp_sdk_example_skills_extension [skills-directory]
```

Output:

```
[host] skill skill://git-workflow/SKILL.md: Branch, commit and review conventions for this team. Use when preparing a change for review.
[host]   lists skill://git-workflow/SKILL.md (357 bytes, sha256:5ae9aaddf28c888586d3da11c151aa9fa7db4cd0508b9e07fc7e4966cb472986)
[host]   lists skill://git-workflow/references/REVIEW.md (135 bytes, sha256:735bce6c5a0a52904aa947d599102f9039f0cc28b51c0604afb593d8d211cb51)
[host] read SKILL.md, verified: yes, body 224 bytes
[host] read skill://git-workflow/references/REVIEW.md, verified: yes
[host] directory entry skill://git-workflow/SKILL.md
[host] directory entry skill://git-workflow/references (directory)
```
