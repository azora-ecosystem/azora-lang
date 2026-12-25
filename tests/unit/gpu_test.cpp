// The GPU compiler: what each backend's text says of a module, which entry it
// compiles, and the programs it refuses before any toolchain runs.
#include "unit.h"

#include "gpu/gpu_module.h"
#include "gpu/gpu_program.h"

using namespace azora;

namespace {

std::string refusal(const std::string& source, const std::string& file) {
    return unit::failureOf([&] { GpuCompiler::check(source, file); }).value_or("");
}

}  // namespace

TEST(taggedVariantsAndStorageLowerToEachBackend) {
    std::string shader = trimIndent(R"(
        /** Runs on the GPU. */
        @Execution("GPU")
        module gpuTests.storage

        import gpustdlib.math

        inline fin fixedValue: Float = 0.5

        variant enum Mode {
            Fixed(Float)
            Automatic
        }

        pack State {
            fin mode: Mode
        }

        impl State {
            func &.value(): Float {
                return when self.mode {
                    .Fixed(v) then saturate(v)
                    .Automatic then 0.0
                }
            }
        }

        @Compute(8, 4, 2)
        func write(id: @GlobalInvocationId UInt3, output: @Storage(3) Float) {
            fin mode: Mode = .Fixed(fixedValue)
            output[id.x] = State(mode).value()
        }
    )");
    GpuShaderSource metal = GpuCompiler::compile(shader, "storage.az", GpuTarget::METAL);
    GpuShaderSource vulkan = GpuCompiler::compile(shader, "storage.az", GpuTarget::VULKAN);
    GpuShaderSource dxil = GpuCompiler::compile(shader, "storage.az", GpuTarget::DIRECTX);
    EXPECT_EQ("write", vulkan.entry);
    EXPECT(vulkan.stage == GpuStage::COMPUTE);
    EXPECT_IN("[[buffer(3)]]", metal.text);
    EXPECT_IN("[[host_name(\"write\")]]", metal.text);
    EXPECT_IN("set = 0, binding = 3", vulkan.text);
    EXPECT_IN("local_size_x = 8, local_size_y = 4, local_size_z = 2", vulkan.text);
    EXPECT_IN("[numthreads(8, 4, 2)]", dxil.text);
    EXPECT_IN("register(u3, space0)", dxil.text);
    EXPECT_IN(".az_tag", vulkan.text);
}

TEST(aGpuSourceSaysSoBeforeItsModule) {
    EXPECT(GpuModule::isGpuSource("/** Runs on the GPU. */\n@Execution(\"GPU\")\nmodule gpuTests.storage\n"));
    EXPECT(!GpuModule::isGpuSource("// @Execution(\"GPU\")\nmodule test.cpu"));
    EXPECT(!GpuModule::isGpuSource("/* Header */\nmodule cpu\n/* Example:\n@Execution(\"GPU\")\nmodule gpu\n*/"));
    std::optional<std::string> message = unit::failureOf(
        [] { GpuCompiler::compile("@Compute(1, 1, 1)\nfunc invalid() {}", "unannotated.az", GpuTarget::METAL); });
    EXPECT_IN("@Execution", message.value_or(""));
}

TEST(selectingAnEntryControlsItsInterface) {
    std::string shader = trimIndent(R"(
        @Compute(1, 1, 1)
        func fill() {}
        @Vertex
        func draw(): Float4 { return Float4(1.0) }
    )");
    std::optional<std::string> message = unit::failureOf([&] { GpuCompiler::compile(shader, "multiple.azgpu", GpuTarget::VULKAN); });
    EXPECT_IN("--entry", message.value_or(""));
    GpuShaderSource vertex = GpuCompiler::compile(shader, "multiple.azgpu", GpuTarget::VULKAN, "draw");
    std::vector<GpuShaderSource> library = GpuCompiler::compileAll(shader, "multiple.azgpu", GpuTarget::METAL);
    EXPECT_EQ((size_t)1, library.size());
    EXPECT_EQ((std::vector<std::string>{"fill", "draw"}), library.at(0).entries);
    EXPECT(vertex.stage == GpuStage::VERTEX);
    EXPECT_IN("gl_Position", vertex.text);
    EXPECT_NOT_IN("local_size_x", vertex.text);
}

TEST(cpuFeaturesAndInvalidGpuProgramsAreRefused) {
    const std::pair<std::string, std::string> invalid[] = {
        {"async func f() {}", "unavailable on the GPU"},
        {"func<T> id(x: T): T { return x }", "unsupported function modifier"},
        {"func f(): Int { return f() }", "recursive GPU function"},
        {"func f(): Int { return 18446744073709551615 }", "outside the GPU range"},
        {"func f() {\n fin value = 1\n value = 2\n}", "writable"},
        {"import std.io", "unknown GPU module"},
        {"@Compute(1, 1, 1)\nfunc f(input: @ReadOnlyStorage(0) UInt) { input[0] = 1 }", "writable"},
        {"variant enum Choice {\n    One(Float)\n    Two\n}\nfunc f(value: Choice): Float {\n    return when value {\n        .One(x) then x\n    }\n}",
         "must return Float on every path"},
    };
    for (const auto& [source, expected] : invalid) {
        std::string message = refusal(source, "invalid.azgpu");
        EXPECT(startsWith(message, "invalid.azgpu:"));
        EXPECT_IN(expected, message);
    }
}
