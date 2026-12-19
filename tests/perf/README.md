# Round-trip benchmark (`mcp_sdk_bench_roundtrip`)

Lane L9 of `.mydocs/plans/plan-concurrency-model.md`: the reference for rows CM-17 (throughput and median latency at
64 concurrent requests) and CM-15 (thread budget).

## Build and run

```sh
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BENCHMARKS=ON
cmake --build build/bench --target mcp_sdk_bench_roundtrip
build/bench/tests/mcp_sdk_bench_roundtrip --out bench-<sha>.json --commit <sha>
```

`ctest -L benchmark` runs it with `--quick` (200 requests per scenario), a smoke check, not a measurement.
Record baselines in a Release build on an otherwise idle machine.

| Flag | Meaning |
|------|---------|
| `--quick` | 200 measured requests per scenario |
| `--requests N` | N measured requests per scenario (default 5000 at concurrency 1, 20000 at 64) |
| `--only stdio\|http` | run one transport |
| `--out FILE` | write the JSON record (an existing file is never overwritten) |
| `--commit SHA` | commit stored in the record (default `unknown`) |

Exit code: 0 all scenarios completed without a failed request; 1 a request failed (JSON-RPC error, exception, wrong
result) or setup failed, and no record is written; 2 usage error; 3 a request got no response within 30 s (the
process exits without teardown).

## Scenarios

Transport x method x concurrency, 8 scenarios. Each uses one `mcp::client::Client` (legacy initialize, default options)
shared by N caller threads; every caller sends a request with `sendRequest`, waits for the response and checks it.

- `stdio`: the client spawns `tests/conformance/matrix_stdio_server.cpp` (a real `mcp::server::Server` behind
  `StdioServerRunner`); its `echo` tool answers `"echoed"`.
- `http`: an in-process `StreamableHttpServerRunner` on 127.0.0.1 (ephemeral port, default options) with an `echo` tool
  that returns its `text` argument.
- method `ping` or `tools/call` of `echo`; concurrency 1 or 64.

Each scenario runs a warm-up (max(concurrency, requests/10), at most 1000 requests), then the measured requests.

The HTTP transport opens one TCP connection per request today. macOS keeps the ephemeral port of each closed loopback
connection for 2 x `net.inet.tcp.msl` (30 s by default), so on macOS an HTTP scenario that opened more than 1000
connections is followed by a pause of that length before the next HTTP scenario (`http_time_wait_pause_seconds` in the
record). Without it a full run runs out of ephemeral ports (`-32603 Failed to send outbound request`, data
`Can't assign requested address`).

## Reading a record

```json
{
  "tool": "mcp_sdk_bench_roundtrip", "commit": "...", "compiler": "...", "build_type": "NDEBUG",
  "os": "Darwin 27.0.0 arm64", "hardware_concurrency": 16, "started_at": "2026-12-05T19:01:33Z", "quick": false,
  "runs": [{"transport": "http", "method": "ping", "concurrency": 64, "requests": 20000, "warmup_requests": 1000,
            "seconds": 3.4, "throughput_rps": 5882, "latency_ms": {"p50": 10.9, "p95": 11.9, "p99": 18.4, "max": 35.8},
            "peak_process_threads": 100}],
  "thread_budget": {"process_start": 1, "idle_client": 6, "...": 0, "deltas": {"idle_client": 5, "...": 0}},
  "teardown_seconds": {"stdio_client": 0.01, "http_client": 0.0, "http_runner": 2.0}
}
```

- `build_type`: `NDEBUG` or `assertions`, `+sanitizer` appended under ASan/TSan; the compile definition
  `MCP_BENCH_BUILD_TYPE` replaces the first part when set.
- `seconds`: wall time from the start of the measured phase until the last caller finished; `throughput_rps` =
  `requests / seconds`.
- `latency_ms`: nearest-rank percentiles over every measured request, from just before `sendRequest` until the
  response future is ready.
- `peak_process_threads`: highest process thread count sampled every 10 ms during the measured phase. It includes the
  `concurrency` caller threads and the idle client of the other transport.
- `thread_budget`: process thread counts (Linux `/proc/self/task`, macOS `task_threads()`, -1 elsewhere) at process
  start, with an idle unconnected `Client`, after destroying it, with the HTTP runner started and idle, after the HTTP
  client connected and initialized, after the stdio client connected and initialized, and after everything was stopped
  and destroyed. `deltas` gives each point minus the previous one; `idle_client`, `idle_client_destroyed` and
  `after_teardown` are relative to process start. A non-zero `after_teardown` delta means threads outlived their owner.
  Threads of the stdio server subprocess are not counted. `null` marks a point skipped by `--only`.
- `teardown_seconds`: wall time of `stop()` plus destruction per object.
- `background_errors`: reports received by the runner's and the HTTP client's `errorReporter`.

CM-17 compares `throughput_rps` and `latency_ms.p50` of the concurrency-64 runs against the baseline record of the same
machine and build type; more than 10 % worse is a regression.

# Schema validator fuzzer (`mcp_sdk_schema_fuzz`)

`mcp::schema::Validator` refuses, before jsoncons compiles them, the schemas whose compile or evaluation would recurse
without a bound, by reconstructing how jsoncons resolves references. The fuzzer checks that reconstruction against the
pinned jsoncons version: it generates schemas that mix identifiers, anchors, dynamic and recursive references,
unknown-keyword content, dialect changes, external documents, `$schema` values in the other spellings of a dialect
(without or with a trailing `#`, `https` for draft 7), member names with percent-encoded octets and references that
spell them byte for byte, references and `$recursiveAnchor` values of other JSON types, regular expressions with
thousands of nested groups or characters, and `const`, `enum` and `uniqueItems` comparisons of values nested up to 45
deep, and validates an instance against each on a thread with a 512 KiB stack. In a third of the cases the resolver
also serves documents for URIs on json-schema.org, half of them naming their own URI as their dialect. Run it after a
jsoncons upgrade, in a Release and an AddressSanitizer build.

```sh
cmake -S . -B build/fuzz -G Ninja -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_SCHEMA_FUZZ=ON
cmake --build build/fuzz --target mcp_sdk_schema_fuzz
mkdir -p fuzz-out && build/fuzz/tests/mcp_sdk_schema_fuzz run fuzz-out 1 300
```

`run <dir> <first-seed> <seconds>` evaluates one case per seed in worker processes, writes each case to
`<dir>/current.json` before evaluating it, and restarts a worker that crashed at the next seed. It prints the number of
schemas tried and of findings, and exits 0 only without findings: `crash_<seed>_<ending>.json` (a signal, or the exit
status of a sanitizer report), `hang_<seed>.json` (a case that took longer than `MCP_SCHEMA_FUZZ_HANG_MS`
milliseconds, 10000 by default) and `exception_<seed>.json` (an exception escaped the validator).
`MCP_SCHEMA_FUZZ_2020=1` restricts the root dialect to 2020-12 and draws more dynamic references and deep instances.
POSIX only; it is not a CTest test.

`replay <case.json>` evaluates one case the same way and prints the diagnostics. `schema_fuzz_minimize.py
<mcp_sdk_schema_fuzz> <case.json> <out.json>` reduces a crashing case; add the reduced schema to the bypass cases of
`tests/schema_validation_test.cpp`.
