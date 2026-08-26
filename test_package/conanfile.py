from conan import ConanFile
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout


class McpSdkTestPackage(ConanFile):
    settings = "os", "arch", "compiler", "build_type"
    generators = "CMakeDeps"

    def requirements(self):
        self.requires(self.tested_reference_str)
        # Mirror the downstream (och) consumer graph pins: exact versions
        # resolve the recipe's minimum-version ranges upward to the packages
        # already in the local cache, proving the ranges work against a
        # consumer that pins higher than the floors.
        self.requires("boost/1.90.0")
        self.requires("jsoncons/1.7.0")
        self.requires("openssl/3.4.6")

    def layout(self):
        cmake_layout(self)

    def generate(self):
        CMakeToolchain(self).generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def test(self):
        cmake = CMake(self)
        cmake.test()
