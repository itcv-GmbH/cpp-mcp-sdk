# Consumer `find_package()` Example

This example demonstrates how to consume the MCP C++ SDK in a standard CMake project, with the SDK resolved as a Conan 2 package through the consumer's own Conan toolchain.

It uses the standard CMake package discovery mechanism:

```cmake
find_package(mcp_sdk CONFIG REQUIRED)
target_link_libraries(<your-target> PRIVATE mcp::mcp_sdk)
```

## How it works

The `cpp-mcp-sdk` Conan package installs its own CMake configuration files
(`mcp_sdkConfig.cmake` + `mcp_sdkTargets.cmake`) under `lib/cmake/mcp_sdk`. The
consumer's `conan_toolchain.cmake` puts that directory on `CMAKE_PREFIX_PATH`, so
`find_package(mcp_sdk CONFIG)` resolves the package's own installed config, which
imports the `mcp::mcp_sdk` target and `find_dependency()`s Boost / jsoncons /
OpenSSL (and yaml-cpp for a static Skills build) itself. The `CMakeDeps` generator in the consumer graph provides those
dependency configs.

## Build

Run from the repository root. First make the package available — either build it
into your local Conan cache from this checkout:

```bash
conan create . --version=0.2.5 --build=missing
```

or resolve the published package from the itcv GmbH project-214 registry:

```bash
conan remote add gitlab-itcv https://gitlab.ordis.co.th/api/v4/projects/214/packages/conan
```

Then give the example a consumer recipe — create `examples/consumer_find_package/conanfile.txt`:

```ini
[requires]
cpp-mcp-sdk/[>=0.2 <0.3]

[generators]
CMakeDeps
CMakeToolchain
```

Install the consumer graph and build through the generated toolchain:

```bash
conan install examples/consumer_find_package --output-folder=examples/consumer_find_package/build --build=missing

cmake -S examples/consumer_find_package -B build-consumer -DCMAKE_TOOLCHAIN_FILE=examples/consumer_find_package/build/conan_toolchain.cmake
cmake --build build-consumer
```

Alternatively, the example's `CMakeLists.txt` also honors a plain
`-DCMAKE_PREFIX_PATH=<install-prefix>` pointing at an SDK install tree (for
example one produced by `cmake --install build/ci --prefix build/prefix`).
