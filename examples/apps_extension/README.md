# apps_extension

MCP Apps (`io.modelcontextprotocol/ui`, stable revision `2026-01-26`): an HTML UI resource and a tool linked to it, with a text result for hosts that cannot render the UI.

This example demonstrates:
- Enabling the extension on the server (`mcp::ext::apps::enableApps`).
- `registerUiResource()`: a `ui://` resource with MIME type `text/html;profile=mcp-app` and `_meta.ui` settings (`prefersBorder` here; CSP, permissions and domain are also available).
- `registerAppTool()`: the tool's `_meta.ui.resourceUri` points at the resource. The same tool definition is listed for every client, and the handler always returns text content; it adds structured data only when `clientSupportsApps()` is true for the calling request.
- A host that declares Apps support (`declareAppsSupport`), finds the linked resource with `resolveToolUiResourceUri()` and reads it, next to a host that does not declare it and uses the text only.

The SDK does not render or sandbox the HTML; that is the host application's job.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_apps_extension
```

## Run

Server and both hosts run in one process over Streamable HTTP on `127.0.0.1`.

```bash
./build/ci/examples/apps_extension/mcp_sdk_example_apps_extension
```

Output:

```
[apps host] tool show_weather links ui://weather/dashboard
[apps host] UI resource ui://weather/dashboard (text/html;profile=mcp-app, 88 bytes)
[apps host] text: Sunny, 21 C in Berlin
[apps host] structured content: {"city":"Berlin","sky":"sunny","temperatureC":21}
[plain host] tool show_weather links ui://weather/dashboard
[plain host] text: Sunny, 21 C in Berlin
[plain host] structured content: none
```
