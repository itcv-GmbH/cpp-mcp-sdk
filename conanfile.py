"""Conan 2 recipe for the MCP C++ SDK, maintained in-repo.

`conan create . --version X.Y.Z` builds directly from the repository
sources (exported via exports_sources); CI machines need no git checkout
and no credentials. The published package installs its own
mcp_sdkConfig.cmake + mcp_sdkTargets.cmake under lib/cmake/mcp_sdk, which
carry the real consumer target (mcp::mcp_sdk). Consumers therefore do:

    conan require: cpp-mcp-sdk/[>=0.2 <0.3]  (itcv GmbH project-214 registry)
    cmake:         find_package(mcp_sdk CONFIG REQUIRED)
                   target_link_libraries(app PRIVATE mcp::mcp_sdk)

and there are no CMakeDeps-generated targets for this package to collide
with (see package_info()).
"""

from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain

required_conan_version = ">=2.28"


class McpSdkConan(ConanFile):
    name = "cpp-mcp-sdk"
    description = "Model Context Protocol SDK for C++ (server + client)"
    license = "MIT"
    url = "https://github.com/itcv-GmbH/cpp-mcp-sdk"
    topics = ("mcp", "model-context-protocol", "ai", "agent")
    package_type = "library"
    settings = "os", "arch", "compiler", "build_type"
    options = {
        "shared": [True, False],
        "fPIC": [True, False],
        "with_tls": [True, False],
        "with_auth": [True, False],
        "with_legacy_http_sse_fallback": [True, False],
        "with_legacy_http_sse_server_compatibility": [True, False],
        # Skills extension (io.modelcontextprotocol/skills): needs yaml-cpp
        # for SKILL.md frontmatter and OpenSSL (SHA-256), so it requires
        # with_tls and with_auth (see validate()).
        "with_skills": [True, False],
        # Developer/CI builds: resolve the Catch2 test dependency and build
        # the ctest suite (MCP_SDK_BUILD_TESTS). Never enabled by the
        # published package (test_package runs the consumer contract instead).
        "with_tests": [True, False],
    }
    default_options = {
        "shared": False,
        "fPIC": True,
        "with_tls": True,
        "with_auth": True,
        "with_legacy_http_sse_fallback": False,
        "with_legacy_http_sse_server_compatibility": False,
        "with_skills": True,
        "with_tests": False,
        # Only build the Boost libraries this SDK actually uses (asio/beast
        # are header-only and always available): system, filesystem (needs
        # atomic), process (needs context, filesystem, system, date_time).
        # date_time is built by b2 as a Boost.Process dependency even when
        # unused and its package validation fails if disabled. These are
        # recipe-level defaults (lowest precedence): consumers and profiles
        # override them, and the values mirror the developer
        # conanfile.txt / downstream consumer graphs so a bare
        # `conan create` reuses the same cached boost binaries.
        "boost/*:without_charconv": True,
        "boost/*:without_chrono": True,
        "boost/*:without_cobalt": True,
        "boost/*:without_container": True,
        "boost/*:without_contract": True,
        "boost/*:without_coroutine": True,
        "boost/*:without_exception": True,
        "boost/*:without_fiber": True,
        "boost/*:without_graph": True,
        "boost/*:without_graph_parallel": True,
        "boost/*:without_iostreams": True,
        "boost/*:without_json": True,
        "boost/*:without_locale": True,
        "boost/*:without_log": True,
        "boost/*:without_math": True,
        "boost/*:without_mpi": True,
        "boost/*:without_nowide": True,
        "boost/*:without_program_options": True,
        "boost/*:without_python": True,
        "boost/*:without_random": True,
        "boost/*:without_regex": True,
        "boost/*:without_serialization": True,
        "boost/*:without_stacktrace": True,
        "boost/*:without_test": True,
        "boost/*:without_thread": True,
        "boost/*:without_timer": True,
        "boost/*:without_type_erasure": True,
        "boost/*:without_url": True,
        "boost/*:without_wave": True,
        "boost/*:zlib": False,
        "boost/*:bzip2": False,
        "boost/*:lzma": False,
        "boost/*:zstd": False,
    }

    # Sources live in this repository next to the recipe; export exactly
    # what the library build consumes (tests/examples are forced OFF in
    # generate(), so their folders are not shipped). Repo scratch files
    # (page_26.html, elementor_*.json, PLAN_*.md, .opencode-automation,
    # .mydocs, docs, vcpkg overlays) stay out of the cache export.
    exports_sources = (
        "CMakeLists.txt",
        "VERSION",
        "cmake/*",
        "src/*",
        "include/*",
        ".docs/requirements/mcp-spec-2025-11-25/schema/schema.json",
        ".docs/requirements/mcp-spec-2026-07-28/schema/schema.json",
        ".docs/requirements/ext-specs/ext-tasks/schema/2026-07-28/schema.json",
    )

    def requirements(self):
        if self.options.with_tests:
            # Developer/CI graph (`conan install . -o "&:with_tests=True"`):
            # exact pins (mirroring test_package) keep the dev build, the
            # package build, and the consumer contract on one cached
            # dependency set; ranges would float to newer center releases.
            self.requires("boost/1.90.0")
            self.requires("jsoncons/1.7.0")
            self.requires("openssl/3.4.6")
            if self.options.with_skills:
                self.requires("yaml-cpp/0.9.0")
            self.test_requires("catch2/3.15.3")
            # The ctest TLS fixtures are generated at build time by
            # tests/fixtures/generate_test_certs.{sh,ps1}. tests/CMakeLists.txt
            # resolves the `openssl` CLI via find_program REQUIRED, which
            # searches CMAKE_PROGRAM_PATH — where CMakeToolchain places the
            # bin dir of every tool_require — and hands the absolute path to
            # the script. Certificate generation therefore works on Linux,
            # macOS, and the Windows runners with no host-provided OpenSSL.
            self.tool_requires("openssl/3.4.6")
        else:
            # Published graph: minimum-version ranges — the consumer graph
            # always wins (an exact pin upstream resolves these to the
            # pinned version), so these are floors, not pins.
            # boost stays below 1.91.0: that recipe builds boost_regex/
            # boost_exception as Boost.Process dependencies even when the
            # without_* options disable them, then package_info() rejects
            # the package (conan-io/conan-center-index#28710), and no
            # prebuilt binary exists for it. Same exclusion och's own
            # graph documents.
            self.requires("boost/[>=1.83 <1.91]")
            self.requires("jsoncons/[>=1.7 <2]")
            self.requires("openssl/[>=3.4 <4]")
            if self.options.with_skills:
                # yaml-cpp is a 0.x library; the floor is the audited 0.9.0
                # and the ceiling stops before 1.0.
                self.requires("yaml-cpp/[>=0.9 <1]")

    def config_options(self):
        if self.settings.os == "Windows":
            self.options.rm_safe("fPIC")

    def configure(self):
        if self.options.shared:
            self.options.rm_safe("fPIC")

    def validate(self):
        # Skills hashes skill files with OpenSSL (SHA-256); an explicit
        # with_tls=False or with_auth=False is never overridden silently.
        if self.options.with_skills and not (self.options.with_tls and self.options.with_auth):
            raise ConanInvalidConfiguration(
                "with_skills=True requires with_tls=True and with_auth=True (OpenSSL provides "
                'SHA-256 for the Skills extension); add -o "&:with_skills=False" to build without Skills'
            )

    def package_id(self):
        # with_tests only toggles the in-tree ctest suite; the packaged
        # library is bit-identical either way (tests/examples are never
        # installed), so it must not fork package binaries.
        self.info.options.rm_safe("with_tests")

    def layout(self):
        # The SDK ships its own root CMakePresets.json; Conan's default
        # generators folder would collide with it during local
        # `conan install .`, so keep ours separate.
        self.folders.generators = "conan_generators"

    def generate(self):
        tc = CMakeToolchain(self)
        tc.variables["MCP_SDK_ENABLE_TLS"] = "ON" if self.options.with_tls else "OFF"
        tc.variables["MCP_SDK_ENABLE_AUTH"] = "ON" if self.options.with_auth else "OFF"
        tc.variables["MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK"] = (
            "ON" if self.options.with_legacy_http_sse_fallback else "OFF"
        )
        tc.variables["MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY"] = (
            "ON" if self.options.with_legacy_http_sse_server_compatibility else "OFF"
        )
        tc.variables["MCP_SDK_ENABLE_SKILLS"] = "ON" if self.options.with_skills else "OFF"
        tc.variables["MCP_SDK_BUILD_TESTS"] = "ON" if self.options.with_tests else "OFF"
        # Coverage instrumentation is a CI-only knob; it rides on a conf
        # (not an option) so it can never fork package binaries:
        #   conan install . -o "&:with_tests=True" -c user.cpp-mcp-sdk:coverage=ON
        tc.variables["MCP_SDK_COVERAGE"] = (
            "ON"
            if self.conf.get("user.cpp-mcp-sdk:coverage", default=False, check_type=bool)
            else "OFF"
        )
        # The SDK gates static/shared on its own BUILD_SHARED_LIBS option;
        # CMakeToolchain does not set it from the conan `shared` option.
        tc.variables["BUILD_SHARED_LIBS"] = "ON" if self.options.shared else "OFF"
        tc.variables["MCP_SDK_BUILD_EXAMPLES"] = "OFF"
        tc.variables["MCP_SDK_INTEGRATION_TESTS"] = "OFF"
        if not self.options.with_tests:
            # Package builds must not depend on a stray host clang-tidy (a
            # tidy whose default config enables no checks breaks the whole
            # build). Developer/CI graphs keep the CMake default: tidy runs
            # when installed.
            tc.variables["MCP_SDK_ENABLE_CLANG_TIDY"] = "OFF"
        tc.generate()
        # The SDK's own CMakeLists find_package()s boost/jsoncons/OpenSSL,
        # so the dependency configs must exist for this build.
        CMakeDeps(self).generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def package(self):
        cmake = CMake(self)
        cmake.install()

    def package_info(self):
        # The installed mcp_sdkConfig.cmake (lib/cmake/mcp_sdk) defines the
        # real consumer target mcp::mcp_sdk and find_dependency()s Boost/
        # jsoncons/OpenSSL (and yaml-cpp for a static Skills build) itself.
        # Declaring builddirs puts <root>/lib/cmake
        # on CMAKE_PREFIX_PATH via the consumer's conan_toolchain.cmake, so
        # find_package(mcp_sdk CONFIG) resolves the self-installed config;
        # CMakeDeps adds no targets for this package (libs empty, and its
        # generated cpp-mcp-sdk config file is never looked up).
        self.cpp_info.builddirs = ["lib/cmake"]
        self.cpp_info.includedirs = ["include"]
        self.cpp_info.libs = []
