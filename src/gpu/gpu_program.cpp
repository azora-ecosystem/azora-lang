// Checking a GPU source's declarations (see gpu_program.h).
#include "gpu/gpu_program.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "gpu/gpu_emitter.h"
#include "gpu/gpu_intrinsics.h"
#include "gpu/gpu_module.h"
#include "gpu/gpu_stdlib.h"

#include <algorithm>
#include <functional>
#include <set>

namespace azora {

// ── Targets, stages, sites ──

const char* gpuExtension(GpuTarget target) {
    switch (target) {
        case GpuTarget::METAL: return "metallib";
        case GpuTarget::VULKAN: return "spv";
        case GpuTarget::DIRECTX: return "dxil";
    }
    AZORA_UNREACHABLE();
}

const char* gpuDefaultProfile(GpuTarget target) {
    switch (target) {
        case GpuTarget::METAL: return "macosx";
        case GpuTarget::VULKAN: return "vulkan1.2";
        case GpuTarget::DIRECTX: return "6.0";
    }
    AZORA_UNREACHABLE();
}

namespace {

const char* targetName(GpuTarget target) {
    switch (target) {
        case GpuTarget::METAL: return "METAL";
        case GpuTarget::VULKAN: return "VULKAN";
        case GpuTarget::DIRECTX: return "DIRECTX";
    }
    AZORA_UNREACHABLE();
}

/** Whether [a] and [b] are equal unit by unit, ignoring case as each unit's upper and lower case decide. */
bool equalsIgnoringCase(const std::string& a, const std::string& b) {
    std::u16string x = units(a);
    std::u16string y = units(b);
    if (x.size() != y.size()) return false;
    for (size_t i = 0; i < x.size(); i++) {
        if (x[i] == y[i]) continue;
        if (uppercaseChar(x[i]) == uppercaseChar(y[i])) continue;
        if (lowercaseChar(x[i]) == lowercaseChar(y[i])) continue;
        return false;
    }
    return true;
}

}  // namespace

std::optional<GpuTarget> gpuTargetFromArgument(const std::string& argument) {
    std::string extension = startsWith(argument, ".") ? argument.substr(1) : argument;
    for (GpuTarget target : {GpuTarget::METAL, GpuTarget::VULKAN, GpuTarget::DIRECTX}) {
        if (extension == gpuExtension(target) || equalsIgnoringCase(targetName(target), argument)) return target;
    }
    return std::nullopt;
}

const char* gpuStageAnnotation(GpuStage stage) {
    switch (stage) {
        case GpuStage::VERTEX: return "Vertex";
        case GpuStage::FRAGMENT: return "Fragment";
        case GpuStage::COMPUTE: return "Compute";
    }
    AZORA_UNREACHABLE();
}

const char* gpuGlslStage(GpuStage stage) {
    switch (stage) {
        case GpuStage::VERTEX: return "vert";
        case GpuStage::FRAGMENT: return "frag";
        case GpuStage::COMPUTE: return "comp";
    }
    AZORA_UNREACHABLE();
}

const char* gpuShaderModelPrefix(GpuStage stage) {
    switch (stage) {
        case GpuStage::VERTEX: return "vs";
        case GpuStage::FRAGMENT: return "ps";
        case GpuStage::COMPUTE: return "cs";
    }
    AZORA_UNREACHABLE();
}

void GpuSite::fail(const std::string& message) const { failGpu(file + ":" + std::to_string(line) + ": " + message); }

void failGpu(const std::string& message) { failWith(FailureKind::GpuCompile, message); }

// ── Types ──

const char* gpuSourceName(GpuScalar scalar) {
    switch (scalar) {
        case GpuScalar::BOOL: return "Bool";
        case GpuScalar::INT: return "Int";
        case GpuScalar::UINT: return "UInt";
        case GpuScalar::FLOAT: return "Float";
        case GpuScalar::UNIT: return "Unit";
    }
    AZORA_UNREACHABLE();
}

const char* gpuShaderName(GpuScalar scalar) {
    switch (scalar) {
        case GpuScalar::BOOL: return "bool";
        case GpuScalar::INT: return "int";
        case GpuScalar::UINT: return "uint";
        case GpuScalar::FLOAT: return "float";
        case GpuScalar::UNIT: return "void";
    }
    AZORA_UNREACHABLE();
}

int gpuShapeCoordinates(GpuTextureShape shape) {
    switch (shape) {
        case GpuTextureShape::PLANE: return 2;
        case GpuTextureShape::VOLUME: return 3;
        case GpuTextureShape::CUBE: return 3;
        case GpuTextureShape::LAYERS: return 2;
    }
    AZORA_UNREACHABLE();
}

const char* gpuShapeMetal(GpuTextureShape shape) {
    switch (shape) {
        case GpuTextureShape::PLANE: return "texture2d";
        case GpuTextureShape::VOLUME: return "texture3d";
        case GpuTextureShape::CUBE: return "texturecube";
        case GpuTextureShape::LAYERS: return "texture2d_array";
    }
    AZORA_UNREACHABLE();
}

const char* gpuShapeGlsl(GpuTextureShape shape) {
    switch (shape) {
        case GpuTextureShape::PLANE: return "2D";
        case GpuTextureShape::VOLUME: return "3D";
        case GpuTextureShape::CUBE: return "Cube";
        case GpuTextureShape::LAYERS: return "2DArray";
    }
    AZORA_UNREACHABLE();
}

const char* gpuShapeHlsl(GpuTextureShape shape) {
    switch (shape) {
        case GpuTextureShape::PLANE: return "Texture2D";
        case GpuTextureShape::VOLUME: return "Texture3D";
        case GpuTextureShape::CUBE: return "TextureCube";
        case GpuTextureShape::LAYERS: return "Texture2DArray";
    }
    AZORA_UNREACHABLE();
}

GpuType GpuType::numeric(GpuScalar scalar, int32_t width) {
    GpuType t;
    t.kind = Kind::Numeric;
    t.scalar = scalar;
    t.width = width;
    return t;
}

GpuType GpuType::matrix(int32_t size) {
    GpuType t;
    t.kind = Kind::Matrix;
    t.size = size;
    return t;
}

GpuType GpuType::fixedArray(const GpuType& element, int32_t size) {
    GpuType t;
    t.kind = Kind::FixedArray;
    t.element = std::make_shared<const GpuType>(element);
    t.size = size;
    return t;
}

GpuType GpuType::texture(const std::string& name, GpuTextureShape shape, GpuTextureAccess access) {
    GpuType t;
    t.kind = Kind::Texture;
    t.name = name;
    t.shape = shape;
    t.access = access;
    return t;
}

GpuType GpuType::sampler(bool comparison) {
    GpuType t;
    t.kind = Kind::Sampler;
    t.comparison = comparison;
    return t;
}

GpuType GpuType::atomic(GpuScalar scalar) {
    GpuType t;
    t.kind = Kind::Atomic;
    t.scalar = scalar;
    return t;
}

GpuType GpuType::named(const std::string& name) {
    GpuType t;
    t.kind = Kind::Named;
    t.name = name;
    return t;
}

bool GpuType::operator==(const GpuType& other) const {
    if (kind != other.kind) return false;
    switch (kind) {
        case Kind::Numeric: return scalar == other.scalar && width == other.width;
        case Kind::Matrix: return size == other.size;
        case Kind::FixedArray: return *element == *other.element && size == other.size;
        case Kind::Texture: return name == other.name && shape == other.shape && access == other.access;
        case Kind::Sampler: return comparison == other.comparison;
        case Kind::Atomic: return scalar == other.scalar;
        case Kind::Named: return name == other.name;
    }
    AZORA_UNREACHABLE();
}

std::string GpuType::text() const {
    switch (kind) {
        case Kind::Numeric: return std::string(gpuSourceName(scalar)) + (width > 1 ? std::to_string(width) : "");
        case Kind::Matrix: return "Float" + std::to_string(size) + "x" + std::to_string(size);
        case Kind::FixedArray: return "Array<" + element->text() + ", " + std::to_string(size) + ">";
        case Kind::Texture: return name;
        case Kind::Sampler: return comparison ? "CompareSampler" : "Sampler";
        case Kind::Atomic: return std::string("Atomic") + gpuSourceName(scalar);
        case Kind::Named: return name;
    }
    AZORA_UNREACHABLE();
}

GpuType gpuBool() { return GpuType::numeric(GpuScalar::BOOL); }
GpuType gpuInt() { return GpuType::numeric(GpuScalar::INT); }
GpuType gpuUInt() { return GpuType::numeric(GpuScalar::UINT); }
GpuType gpuFloat() { return GpuType::numeric(GpuScalar::FLOAT); }
GpuType gpuUnit() { return GpuType::numeric(GpuScalar::UNIT); }
GpuType gpuFloat4() { return GpuType::numeric(GpuScalar::FLOAT, 4); }
GpuType gpuUInt3() { return GpuType::numeric(GpuScalar::UINT, 3); }

const GpuBuiltinInfo& gpuBuiltinInfo(GpuBuiltin builtin) {
    static const GpuBuiltinInfo infos[] = {
        {"VertexIndex", GpuStage::VERTEX, gpuUInt(), "gl_VertexIndex", "SV_VertexID", "vertex_id"},
        {"InstanceIndex", GpuStage::VERTEX, gpuUInt(), "gl_InstanceIndex", "SV_InstanceID", "instance_id"},
        {"GlobalInvocationId", GpuStage::COMPUTE, gpuUInt3(), "gl_GlobalInvocationID", "SV_DispatchThreadID", "thread_position_in_grid"},
        {"LocalInvocationId", GpuStage::COMPUTE, gpuUInt3(), "gl_LocalInvocationID", "SV_GroupThreadID", "thread_position_in_threadgroup"},
        {"WorkgroupId", GpuStage::COMPUTE, gpuUInt3(), "gl_WorkGroupID", "SV_GroupID", "threadgroup_position_in_grid"},
        {"LocalInvocationIndex", GpuStage::COMPUTE, gpuUInt(), "gl_LocalInvocationIndex", "SV_GroupIndex", "thread_index_in_threadgroup"},
        {"Position", GpuStage::FRAGMENT, gpuFloat4(), "gl_FragCoord", "SV_Position", "position"},
        {"FrontFacing", GpuStage::FRAGMENT, gpuBool(), "gl_FrontFacing", "SV_IsFrontFace", "front_facing"},
    };
    return infos[(int)builtin];
}

const std::vector<GpuBuiltin>& gpuBuiltins() {
    static const std::vector<GpuBuiltin> all = {
        GpuBuiltin::VERTEX_INDEX, GpuBuiltin::INSTANCE_INDEX, GpuBuiltin::GLOBAL_ID, GpuBuiltin::LOCAL_ID,
        GpuBuiltin::GROUP_ID, GpuBuiltin::LOCAL_INDEX, GpuBuiltin::POSITION, GpuBuiltin::FRONT_FACING,
    };
    return all;
}

GpuPort GpuPort::location(int32_t index) {
    GpuPort p;
    p.kind = Kind::Location;
    p.index = index;
    return p;
}

GpuPort GpuPort::storage(std::optional<int32_t> binding, bool writable, bool constant) {
    GpuPort p;
    p.kind = Kind::Storage;
    p.binding = binding;
    p.writable = writable;
    p.constant = constant;
    return p;
}

GpuPort GpuPort::uniform(std::optional<int32_t> binding) {
    GpuPort p;
    p.kind = Kind::Uniform;
    p.binding = binding;
    return p;
}

GpuPort GpuPort::textureSlot(std::optional<int32_t> binding, const std::string& format) {
    GpuPort p;
    p.kind = Kind::Texture;
    p.binding = binding;
    p.format = format;
    return p;
}

GpuPort GpuPort::samplerSlot(std::optional<int32_t> binding) {
    GpuPort p;
    p.kind = Kind::SamplerSlot;
    p.binding = binding;
    return p;
}

GpuPort GpuPort::workgroup() {
    GpuPort p;
    p.kind = Kind::Workgroup;
    return p;
}

GpuPort GpuPort::stageInput() {
    GpuPort p;
    p.kind = Kind::StageInput;
    return p;
}

GpuPort GpuPort::builtinPort(GpuBuiltin builtin) {
    GpuPort p;
    p.kind = Kind::Builtin;
    p.builtin = builtin;
    return p;
}

const OrderedMap<std::string, std::string>& gpuTextureFormats() {
    static const OrderedMap<std::string, std::string> formats = [] {
        OrderedMap<std::string, std::string> m;
        m.set("Rgba32Float", "rgba32f");
        m.set("Rgba16Float", "rgba16f");
        m.set("Rgba8Unorm", "rgba8");
        m.set("Rg32Float", "rg32f");
        m.set("Rg16Float", "rg16f");
        m.set("Rg8Unorm", "rg8");
        m.set("R32Float", "r32f");
        m.set("R16Float", "r16f");
        return m;
    }();
    return formats;
}

std::string GpuCase::field(size_t indexInPayload) const {
    return "p" + std::to_string(index) + "_" + std::to_string(indexInPayload);
}

std::vector<GpuType> GpuAggregate::dependencies() const {
    std::vector<GpuType> out;
    for (const GpuField& field : fields) out.push_back(field.type);
    for (const GpuCase& c : cases) {
        for (const GpuType& type : c.payload) out.push_back(type);
    }
    return out;
}

std::optional<GpuResource> GpuParameter::resource() const {
    if (port) {
        switch (port->kind) {
            case GpuPort::Kind::Storage:
                if (port->writable) return GpuResource::STORAGE;
                if (port->constant) return GpuResource::CONSTANT;
                return GpuResource::READ_STORAGE;
            case GpuPort::Kind::Uniform: return GpuResource::UNIFORM;
            case GpuPort::Kind::Texture: return GpuResource::TEXTURE;
            case GpuPort::Kind::SamplerSlot: return GpuResource::SAMPLER;
            case GpuPort::Kind::Workgroup: return GpuResource::WORKGROUP;
            default: break;
        }
    }
    if (type.is(GpuType::Kind::Texture)) return GpuResource::TEXTURE;
    if (type.is(GpuType::Kind::Sampler)) return GpuResource::SAMPLER;
    return std::nullopt;
}

std::string GpuFunction::displayName() const { return owner ? owner->name + "." + decl.name : decl.name; }

std::string GpuFunction::symbol() const {
    if (owner) return "az_m_" + gpuName(owner->name) + "_" + gpuName(decl.name);
    return "az_f_" + gpuName(decl.name);
}

std::string gpuName(const std::string& name) {
    std::u16string u = units(name);
    std::string out = std::to_string(u.size());
    out += '_';
    static const char* digits = "0123456789abcdef";
    for (char16_t c : u) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out += (char)c;
        } else {
            std::string hex;
            unsigned value = c;
            do {
                hex.insert(hex.begin(), digits[value % 16]);
                value /= 16;
            } while (value != 0);
            out += '_';
            out += hex;
            out += '_';
        }
    }
    return out;
}

std::vector<ImportSpec> gpuImportLeaves(const TopLevelUseImport& use) {
    std::vector<ImportSpec> leaves;
    std::function<void(const ImportSpec&)> collect = [&](const ImportSpec& spec) {
        if (spec.selector.kind == SelectorKind::Group) {
            for (const ImportSpec& member : spec.selector.members) collect(member);
        } else {
            leaves.push_back(spec);
        }
    };
    for (const ImportSpec& spec : use.specs) collect(spec);
    return leaves;
}

// ── The program ──

namespace {

const OrderedMap<std::string, GpuType>& primitiveTypes() {
    static const OrderedMap<std::string, GpuType> types = [] {
        OrderedMap<std::string, GpuType> m;
        for (GpuScalar scalar : {GpuScalar::BOOL, GpuScalar::INT, GpuScalar::UINT, GpuScalar::FLOAT, GpuScalar::UNIT}) {
            int widths = scalar == GpuScalar::UNIT ? 1 : 4;
            for (int width = 1; width <= widths; width++) {
                GpuType t = GpuType::numeric(scalar, width);
                m.set(t.text(), t);
            }
        }
        for (int size = 2; size <= 4; size++) {
            GpuType t = GpuType::matrix(size);
            m.set(t.text(), t);
        }
        struct Texture {
            const char* name;
            GpuTextureShape shape;
            GpuTextureAccess access;
        };
        for (const Texture& t : std::initializer_list<Texture>{
                 {"Texture2D", GpuTextureShape::PLANE, GpuTextureAccess::SAMPLE},
                 {"Texture3D", GpuTextureShape::VOLUME, GpuTextureAccess::SAMPLE},
                 {"TextureCube", GpuTextureShape::CUBE, GpuTextureAccess::SAMPLE},
                 {"Texture2DArray", GpuTextureShape::LAYERS, GpuTextureAccess::SAMPLE},
                 {"DepthTexture2D", GpuTextureShape::PLANE, GpuTextureAccess::DEPTH},
                 {"DepthTexture2DArray", GpuTextureShape::LAYERS, GpuTextureAccess::DEPTH},
                 {"WriteTexture2D", GpuTextureShape::PLANE, GpuTextureAccess::WRITE},
                 {"WriteTexture3D", GpuTextureShape::VOLUME, GpuTextureAccess::WRITE},
                 {"ReadWriteTexture2D", GpuTextureShape::PLANE, GpuTextureAccess::READ_WRITE},
                 {"ReadWriteTexture3D", GpuTextureShape::VOLUME, GpuTextureAccess::READ_WRITE},
             }) {
            m.set(t.name, GpuType::texture(t.name, t.shape, t.access));
        }
        m.set("Sampler", GpuType::sampler(false));
        m.set("CompareSampler", GpuType::sampler(true));
        m.set("AtomicUInt", GpuType::atomic(GpuScalar::UINT));
        m.set("AtomicInt", GpuType::atomic(GpuScalar::INT));
        return m;
    }();
    return types;
}

bool cpuOnlyToken(TokenType type) {
    switch (type) {
        case TokenType::DEEPINLINE:
        case TokenType::MACRO:
        case TokenType::ASYNC:
        case TokenType::AWAIT:
        case TokenType::DELAY:
        case TokenType::BRIDGE:
        case TokenType::ALLOC:
        case TokenType::PURGE:
        case TokenType::SCOPE: return true;
        default: return false;
    }
}

bool interfaceType(const GpuType& type) {
    return type.is(GpuType::Kind::Numeric) &&
           (type.scalar == GpuScalar::INT || type.scalar == GpuScalar::UINT || type.scalar == GpuScalar::FLOAT);
}

/** The part of a kind's dump name after its category: `Lambda` for `Expr.Lambda`. */
std::string simpleName(const char* dumpName) { return substringAfterLast(dumpName, "."); }

void checkAttribute(const Annotation& attribute, const GpuSite& site) {
    site.require(!attribute.qualifier && attribute.namedArgs.empty(), "GPU attributes use positional arguments");
}

std::vector<int32_t> integers(const Annotation& attribute, size_t count, const GpuSite& site) {
    site.require(attribute.args.size() == count,
                 "@" + attribute.name + " requires " + std::to_string(count) + " integer argument(s)");
    std::vector<int32_t> values;
    for (const Expr& argument : attribute.args) {
        const ExprIntLiteral* literal = as<ExprIntLiteral>(argument);
        if (!literal || literal->magnitude || literal->value < 0 || literal->value > INT32_MAX) {
            site.fail("@" + attribute.name + " requires nonnegative 32-bit integers");
        }
        values.push_back((int32_t)literal->value);
    }
    return values;
}

void distinct(const std::vector<std::string>& names, const GpuSite& site, const std::string& description) {
    std::set<std::string> seen;
    for (const std::string& name : names) {
        if (!seen.insert(name).second) site.fail("duplicate " + description + " '" + name + "'");
    }
}

void validateWorkgroup(const std::vector<int32_t>& dimensions, const GpuSite& site) {
    // Shader Model 6 compute limits also bound the shared stage interface.
    int64_t x = dimensions[0];
    int64_t y = dimensions[1];
    int64_t z = dimensions[2];
    site.require(x >= 1 && x <= 1024 && y >= 1 && y <= 1024 && z >= 1 && z <= 64 && x * y * z <= 1024,
                 "workgroup dimensions exceed the compute profile limit");
}

/** Whether [name] is an ASCII identifier: a letter or `_`, then letters, digits and `_`. */
bool externalEntryName(const std::string& name) {
    if (name.empty()) return false;
    auto start = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    if (!start(name[0])) return false;
    for (char c : name) {
        if (!start(c) && !(c >= '0' && c <= '9')) return false;
    }
    return true;
}

/** The root of a path: a drive (`C:/`), a share (`//host/share`), `/`, or nothing. */
std::string pathRoot(const std::string& path) {
    if (path.size() >= 3 && ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')) && path[1] == ':' &&
        path[2] == '/') {
        return path.substr(0, 3);
    }
    if (startsWith(path, "//")) {
        size_t host = 2;
        size_t hostEnd = path.find('/', host);
        if (hostEnd != std::string::npos && hostEnd > host) {
            size_t share = hostEnd + 1;
            size_t shareEnd = path.find('/', share);
            if (shareEnd == std::string::npos) shareEnd = path.size();
            if (shareEnd > share) return path.substr(0, shareEnd);
        }
    }
    return startsWith(path, "/") ? "/" : "";
}

std::string trimTrailingSlashes(const std::string& path) {
    size_t end = path.size();
    while (end > 0 && path[end - 1] == '/') end--;
    return path.substr(0, end);
}

/** The directory holding [path]; its root when it has no other. */
std::string pathParent(const std::string& path) {
    std::string root = pathRoot(path);
    std::string trimmed = trimTrailingSlashes(path);
    size_t slash = trimmed.rfind('/');
    std::string parent = slash == std::string::npos ? "" : trimmed.substr(0, slash);
    return parent.size() <= root.size() ? root : parent;
}

std::string pathName(const std::string& path) { return substringAfterLast(trimTrailingSlashes(path), "/"); }

bool isSpaceUnit(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\x0B' || c == '\f' || c == '\r'; }

/** Whether a line starts at [i]: the text's start, or after \n, \r, U+0085, U+2028 or U+2029. */
bool lineStart(const std::string& s, size_t i) {
    if (i == 0) return true;
    char previous = s[i - 1];
    if (previous == '\n' || previous == '\r') return true;
    if (i >= 2 && (unsigned char)s[i - 2] == 0xC2 && (unsigned char)previous == 0x85) return true;
    if (i >= 3 && (unsigned char)s[i - 3] == 0xE2 && (unsigned char)s[i - 2] == 0x80 &&
        ((unsigned char)previous == 0xA8 || (unsigned char)previous == 0xA9)) {
        return true;
    }
    return false;
}

/**
 * The first `^\s*module\s+([A-Za-z_][A-Za-z0-9_.]*)` of [source], with `^` at
 * every line start: the module an `.azgpu` file declares.
 */
std::optional<std::string> azgpuHeader(const std::string& source) {
    auto wordStart = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    auto word = [&](char c) { return wordStart(c) || (c >= '0' && c <= '9') || c == '.'; };
    for (size_t start = 0; start <= source.size(); start++) {
        if (!lineStart(source, start)) continue;
        size_t i = start;
        while (i < source.size() && isSpaceUnit(source[i])) i++;
        if (source.compare(i, 6, "module") != 0) continue;
        i += 6;
        size_t spaces = i;
        while (i < source.size() && isSpaceUnit(source[i])) i++;
        if (i == spaces || i >= source.size() || !wordStart(source[i])) continue;
        size_t nameStart = i;
        while (i < source.size() && word(source[i])) i++;
        return source.substr(nameStart, i - nameStart);
    }
    return std::nullopt;
}

/** The entries of [directory] as full paths, sorted; empty when it cannot be listed. */
std::vector<std::string> listPaths(const std::string& directory) {
    std::vector<std::string> paths;
    std::string base = trimTrailingSlashes(directory);
    for (const std::string& name : listDirectory(directory)) paths.push_back(base + "/" + name);
    std::sort(paths.begin(), paths.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    return paths;
}

const std::string* bundledModule(const std::string& module) {
    for (const GpuStdlibModule& bundled : gpuStdlibBundle()) {
        if (bundled.module == module) return &bundled.source;
    }
    return nullptr;
}

}  // namespace

GpuProgram::GpuProgram(Arena& arena, const std::string& source, const std::string& file, std::vector<std::string> importPaths)
    : arena(arena), file(file), importPaths(std::move(importPaths)), root{file, 1} {
    units.set(file, parse(source, file));
    OrderedSet<std::string> visiting;
    loadImports(file, visiting);
    for (const auto& [path, unit] : units) {
        for (const TopLevel& item : unit.items) {
            if (const TopLevelPack* pack = as<TopLevelPack>(item)) declareType(pack->name, item, path, pack->line);
            else if (const TopLevelEnum* e = as<TopLevelEnum>(item)) declareType(e->name, item, path, e->line);
            else if (const TopLevelSlot* slot = as<TopLevelSlot>(item)) declareType(slot->name, item, path, slot->line);
        }
    }
    for (const auto& [name, declaration] : aggregateDeclarations) {
        auto aggregate = std::make_shared<GpuAggregate>(makeAggregate(declaration.first, declaration.second));
        aggregates.set(aggregate->name, aggregate);
    }
    for (const auto& [path, unit] : units) {
        for (const TopLevel& item : unit.items) {
            switch (item.kind()) {
                case TopLevelKind::Pack:
                case TopLevelKind::Enum:
                case TopLevelKind::Slot:
                case TopLevelKind::UseImport: break;
                case TopLevelKind::Func: {
                    const FuncDecl& declaration = cast<TopLevelFunc>(item).decl;
                    size_t separator = declaration.name.find("__");
                    if (separator == std::string::npos || separator == 0) {
                        registerFunction(declaration, path, nullptr);
                    } else {
                        // The parser lifts static impl methods into qualified top-level functions.
                        const GpuAggregate* owner = findAggregate(declaration.name.substr(0, separator));
                        if (!owner) GpuSite{path, declaration.line}.fail("GPU static function requires a declared type");
                        FuncDecl member = declaration;
                        member.name = declaration.name.substr(separator + 2);
                        registerFunction(member, path, owner);
                    }
                    break;
                }
                case TopLevelKind::Impl: {
                    const TopLevelImpl& impl = cast<TopLevelImpl>(item);
                    GpuSite site{path, impl.line};
                    site.require(!impl.traitName && impl.typeParams.empty() && !impl.isExtension && !impl.isBridge &&
                                     impl.annotations.empty() && !impl.scopePrefix,
                                 "only inherent, non-generic impl blocks are available on the GPU");
                    const GpuAggregate* owner = findAggregate(impl.typeName);
                    if (!owner) site.fail("unknown type '" + impl.typeName + "'");
                    for (const FuncDecl& method : impl.methods) registerFunction(method, path, owner);
                    break;
                }
                case TopLevelKind::FinDecl: registerConstant(cast<TopLevelFinDecl>(item), path); break;
                case TopLevelKind::InlineFin: {
                    const TopLevelInlineFin& inlineFin = cast<TopLevelInlineFin>(item);
                    TopLevelFinDecl declaration;
                    declaration.name = inlineFin.name;
                    declaration.type = inlineFin.type;
                    declaration.initializer = inlineFin.initializer;
                    declaration.line = inlineFin.line;
                    declaration.column = inlineFin.column;
                    registerConstant(declaration, path);
                    break;
                }
                default: {
                    if (const TopLevelVarDecl* var = as<TopLevelVarDecl>(item)) {
                        GpuSite{path, var->line}.fail("global var is unavailable on the GPU");
                    }
                    GpuSite{path, 1}.fail(simpleName(kindName(item.kind())) + " is unavailable on the GPU");
                }
            }
        }
    }
    for (const auto& [name, constant] : constants) {
        GpuSite{constant.file, constant.decl.line}.require(!functions.contains(name), "duplicate declaration '" + name + "'");
    }
}

void GpuProgram::registerConstant(const TopLevelFinDecl& item, const std::string& path) {
    GpuSite site{path, item.line};
    site.require(!item.threadlocal && item.annotations.empty(), "unsupported global fin modifier");
    site.require(!constants.contains(item.name) && !samplers.contains(item.name) && !isType(item.name),
                 "duplicate declaration '" + item.name + "'");
    std::optional<GpuStaticSampler> sampler = staticSampler(item, site);
    if (sampler) samplers.set(item.name, *sampler);
    else constants.set(item.name, GpuConstant{item, path});
}

void GpuProgram::loadImports(const std::string& path, OrderedSet<std::string>& visiting) {
    std::vector<TopLevel> items = units.get(path)->items;
    visiting.add(path);
    for (const TopLevel& item : items) {
        const TopLevelUseImport* use = as<TopLevelUseImport>(item);
        if (!use) continue;
        GpuSite site{path, use->line};
        site.require(!use->exported && !use->condition, "unsupported import modifier");
        for (const ImportSpec& spec : gpuImportLeaves(*use)) {
            site.require(!spec.alias && spec.without.empty(), "import a GPU module by its full name");
            const std::string* bundled = bundledModule(spec.path);
            std::string libraryPath;
            if (bundled) {
                libraryPath = replaceAll(spec.path, ".", "/") + ".az";
            } else {
                const std::string* local = localModules().get(spec.path);
                if (!local) site.fail("unknown GPU module '" + spec.path + "'");
                libraryPath = *local;
            }
            site.require(!visiting.contains(libraryPath), "cyclic import '" + spec.path + "'");
            if (!units.contains(libraryPath)) {
                std::string text;
                if (bundled) {
                    text = *bundled;
                } else {
                    std::optional<std::string> read = readFile(libraryPath);
                    if (!read) site.fail("cannot read '" + libraryPath + "'");
                    text = *read;
                }
                Program library = parse(text, libraryPath);
                site.require(library.moduleName == spec.path, "module '" + spec.path + "' has a mismatched header");
                units.set(libraryPath, std::move(library));
                loadImports(libraryPath, visiting);
            }
        }
    }
    visiting.remove(path);
}

const OrderedMap<std::string, std::string>& GpuProgram::localModules() {
    if (modules) return *modules;
    OrderedMap<std::string, std::string> found;
    const std::string& sourcePath = file;
    std::optional<std::string> canonicalSource = canonicalPath(sourcePath);
    std::vector<std::string> roots;
    auto addRoot = [&](const std::string& root) {
        for (const std::string& known : roots) {
            if (known == root) return;
        }
        roots.push_back(root);
    };
    std::string parent = pathParent(sourcePath);
    addRoot(parent.empty() ? "." : parent);
    for (const std::string& path : importPaths) addRoot(path);
    if (std::optional<std::string> searchPath = envVar("AZORA_GPU_PATH")) {
        for (const std::string& folder : split(*searchPath, ":")) {
            if (!isBlank(folder)) addRoot(folder);
        }
    }
    std::function<void(const std::string&, int)> visit = [&](const std::string& directory, int depth) {
        if (depth > 8) return;
        for (const std::string& entry : listPaths(directory)) {
            std::string name = pathName(entry);
            if (startsWith(name, ".") || name == "build") continue;
            std::optional<std::string> kind = entryKind(entry);
            if (kind && *kind == "Directory") {
                visit(entry, depth + 1);
            } else if ((endsWith(name, ".az") || endsWith(name, ".azgpu")) && entry != sourcePath &&
                       (!canonicalSource || canonicalPath(entry) != canonicalSource)) {
                std::optional<std::string> source = readFile(entry);
                if (!source) continue;
                std::optional<std::string> module = endsWith(name, ".azgpu") ? azgpuHeader(*source) : GpuModule::moduleName(*source);
                if (!module) continue;
                const std::string* known = found.get(*module);
                if (known && *known != entry && canonicalPath(*known) != canonicalPath(entry)) {
                    root.fail("GPU module '" + *module + "' is declared by both '" + *known + "' and '" + entry + "'");
                }
                if (!known) found.set(*module, entry);
            }
        }
    };
    for (const std::string& folder : roots) visit(folder, 0);
    modules = std::move(found);
    return *modules;
}

void GpuProgram::declareType(const std::string& name, const TopLevel& item, const std::string& path, int32_t line) {
    GpuSite site{path, line};
    site.require(!isType(name), "duplicate type '" + name + "'");
    aggregateDeclarations.set(name, {item, site});
}

GpuType GpuProgram::type(const TypeRef& ref, const GpuSite& site, bool allowUnit) const {
    const TypeRefNamed* named = as<TypeRefNamed>(ref);
    if (!named) site.fail("GPU types must be concrete value types");
    site.require(!named->variadic && !named->qualifier && named->valueArgs.empty(), "GPU types cannot have qualifiers");
    if (named->name == "Array") {
        // Array<Element, Size>: a fixed array.
        site.require(named->args.size() == 2, "a GPU array is Array<Element, Size>");
        GpuType element = type(named->args[0], site);
        const TypeRefConst* constant = as<TypeRefConst>(named->args[1]);
        if (!constant) site.fail("a GPU array's size is an integer literal");
        int64_t size = constant->value;
        site.require(size >= 1 && size <= 65536, "a GPU array holds 1 to 65536 values");
        site.require(!element.is(GpuType::Kind::FixedArray) && !element.is(GpuType::Kind::Texture) &&
                         !element.is(GpuType::Kind::Sampler),
                     "a GPU array holds values, not arrays or resources");
        return GpuType::fixedArray(element, (int32_t)size);
    }
    site.require(named->args.empty(), "GPU types cannot have generic arguments");
    std::optional<GpuType> found = findType(named->name);
    if (!found) site.fail("unknown GPU type '" + named->name + "'");
    site.require(allowUnit || !(*found == gpuUnit()), "Unit is only valid as a function result");
    return *found;
}

std::optional<GpuType> GpuProgram::findType(const std::string& name) const {
    if (const GpuType* primitive = primitiveTypes().get(name)) return *primitive;
    if (aggregateDeclarations.contains(name)) return GpuType::named(name);
    return std::nullopt;
}

const GpuAggregate& GpuProgram::aggregate(const std::string& name) const {
    const GpuAggregate* found = findAggregate(name);
    if (!found) failWith(FailureKind::NoSuchElement, "Key " + name + " is missing in the map.");
    return *found;
}

const GpuAggregate* GpuProgram::findAggregate(const std::string& name) const {
    const std::shared_ptr<GpuAggregate>* found = aggregates.get(name);
    return found ? found->get() : nullptr;
}

GpuAggregate GpuProgram::makeAggregate(const TopLevel& item, const GpuSite& site) {
    if (const TopLevelPack* pack = as<TopLevelPack>(item)) {
        site.require(pack->typeParams.empty() && !pack->whereClause && !pack->isBridge && !pack->isUnion &&
                         pack->annotations.empty() && pack->fieldTemplates.empty(),
                     "unsupported pack modifier");
        std::vector<std::string> names;
        for (const PackField& field : pack->fields) names.push_back(field.name);
        distinct(names, site, "field");
        GpuAggregate aggregate{pack->name, site, {}, {}, false};
        for (const PackField& field : pack->fields) {
            site.require(!field.default_ && !field.isUnsafe && field.repeats.empty() && !field.condition &&
                             field.visibility == Visibility{},
                         "unsupported field modifier for '" + field.name + "'");
            GpuType fieldType = type(field.type, site);
            site.require(valueType(fieldType), "field '" + field.name + "' must hold a value, not a resource");
            aggregate.fields.push_back(GpuField{field.name, fieldType, field.mutable_, port(field.annotations, site)});
        }
        return aggregate;
    }
    if (const TopLevelEnum* e = as<TopLevelEnum>(item)) {
        bool plainCases = true;
        for (const std::vector<Annotation>& annotations : e->variantAnnotations) plainCases = plainCases && annotations.empty();
        site.require(e->typeParams.empty() && !e->whereClause && !e->valueType && e->annotations.empty() && plainCases,
                     "unsupported enum modifier");
        site.require(!e->variants.empty(), "enum '" + e->name + "' needs a case");
        distinct(e->variants, site, "case");
        GpuAggregate aggregate{e->name, site, {}, {}, false};
        for (size_t i = 0; i < e->variants.size(); i++) aggregate.cases.push_back(GpuCase{e->variants[i], (int32_t)i, {}});
        return aggregate;
    }
    if (const TopLevelSlot* slot = as<TopLevelSlot>(item)) {
        site.require(slot->typeParams.empty() && !slot->whereClause && !slot->isError && slot->annotations.empty(),
                     "unsupported variant enum modifier");
        site.require(!slot->variants.empty(), "variant enum '" + slot->name + "' needs a case");
        std::vector<std::string> names;
        for (const SlotVariant& variant : slot->variants) names.push_back(variant.name);
        distinct(names, site, "case");
        GpuAggregate aggregate{slot->name, site, {}, {}, true};
        for (size_t i = 0; i < slot->variants.size(); i++) {
            GpuCase c{slot->variants[i].name, (int32_t)i, {}};
            for (const TypeRef& ref : slot->variants[i].payloadTypes) {
                GpuType payload = type(ref, site);
                site.require(payload.is(GpuType::Kind::Numeric) || payload.is(GpuType::Kind::Matrix) ||
                                 payload.is(GpuType::Kind::Named),
                             "a variant payload holds a scalar, vector, matrix or pack");
                c.payload.push_back(payload);
            }
            aggregate.cases.push_back(std::move(c));
        }
        return aggregate;
    }
    fail("unexpected aggregate");
}

void GpuProgram::registerFunction(const FuncDecl& decl, const std::string& path, const GpuAggregate* owner) {
    GpuSite site{path, decl.line};
    site.require(decl.typeParams.empty() && !decl.whereClause && !decl.isInline && !decl.isDeepInline && !decl.isTask &&
                     !decl.isReactive && !decl.isVirtual && !decl.isOverride && !decl.isUnsafe && !decl.extensionReceiver &&
                     decl.contextualParams == 0 && decl.memberCallStyle == MemberCallStyle::NORMAL &&
                     decl.visibility == Visibility{},
                 "unsupported function modifier for '" + decl.name + "'");
    site.require(owner != nullptr || !gpuIntrinsicNames().contains(decl.name), "'" + decl.name + "' is a GPU built-in function");
    const Annotation* stageAnnotation = decl.annotations.size() == 1 ? &decl.annotations[0] : nullptr;
    if (stageAnnotation) checkAttribute(*stageAnnotation, site);
    std::optional<GpuStage> stage;
    if (stageAnnotation) {
        for (GpuStage candidate : {GpuStage::VERTEX, GpuStage::FRAGMENT, GpuStage::COMPUTE}) {
            if (gpuStageAnnotation(candidate) == stageAnnotation->name) {
                stage = candidate;
                break;
            }
        }
        if (!stage) site.fail("unknown GPU stage @" + stageAnnotation->name);
    }
    site.require(decl.annotations.size() <= 1 && (!stage || (owner == nullptr && path == file)),
                 "only top-level shader functions may declare a GPU stage");
    std::vector<int32_t> workgroup;
    if (stage == GpuStage::COMPUTE) {
        workgroup = integers(*stageAnnotation, 3, site);
        validateWorkgroup(workgroup, site);
    } else if (stageAnnotation) {
        integers(*stageAnnotation, 0, site);
    }
    std::vector<std::string> names;
    for (const Param& parameter : decl.params) names.push_back(parameter.name);
    if (owner != nullptr && decl.declaresReceiver) names.push_back(decl.receiverName);
    distinct(names, site, "parameter");
    std::vector<GpuParameter> parameters;
    for (const Param& parameter : decl.params) {
        site.require(!parameter.defaultValue && parameter.modifier == ParamModifier::NONE && !parameter.variadic &&
                         !parameter.returnsOwnership,
                     "unsupported parameter modifier for '" + parameter.name + "'");
        GpuType parameterType = type(parameter.type, site);
        std::optional<GpuPort> parameterPort = port(parameter.annotations, site);
        // A fragment entry may take the vertex stage's whole output pack.
        if (!parameterPort && stage == GpuStage::FRAGMENT && parameterType.is(GpuType::Kind::Named)) {
            const GpuAggregate* pack = findAggregate(parameterType.name);
            bool ported = false;
            if (pack) {
                for (const GpuField& field : pack->fields) ported = ported || field.port.has_value();
            }
            if (pack && !pack->tagged && !pack->plainEnum() && ported) parameterPort = GpuPort::stageInput();
        }
        parameters.push_back(GpuParameter{parameter.name, parameterType, parameterPort});
    }
    GpuType result = decl.returnType.isExplicit() ? type(decl.returnType.ref, site, true) : gpuUnit();
    site.require(result == gpuUnit() || (valueType(result) && !result.is(GpuType::Kind::FixedArray)),
                 "a GPU function returns a scalar, vector, matrix, pack or enum");
    std::optional<GpuPort> resultPort;
    if (stage == GpuStage::VERTEX && result == gpuFloat4()) resultPort = GpuPort::builtinPort(GpuBuiltin::POSITION);
    if (stage == GpuStage::FRAGMENT && result == gpuFloat4()) resultPort = GpuPort::location(0);
    auto function = std::make_shared<GpuFunction>(
        GpuFunction{decl, path, owner, std::move(parameters), result, stage, std::move(workgroup), resultPort});
    if (!stage) {
        validateHelper(*function);
    } else {
        site.require(externalEntryName(decl.name), "GPU entry points require an ASCII identifier");
        validateInterface(*function);
    }
    std::string displayName = function->displayName();
    site.require(!functions.contains(displayName) && (owner != nullptr || !isType(decl.name)),
                 "duplicate function '" + displayName + "'");
    functions.set(displayName, function);
}

void GpuProgram::validateHelper(const GpuFunction& function) const {
    GpuSite site = function.site();
    for (const GpuParameter& parameter : function.parameters) {
        if (!parameter.port) {
            site.require((valueType(parameter.type) && !parameter.type.is(GpuType::Kind::FixedArray)) ||
                             parameter.type.is(GpuType::Kind::Texture) || parameter.type.is(GpuType::Kind::Sampler),
                         "parameter '" + parameter.name + "' cannot take " + parameter.type.text());
            continue;
        }
        const GpuPort& port = *parameter.port;
        switch (port.kind) {
            case GpuPort::Kind::Storage:
                site.require(!port.binding && storageElement(parameter.type, port.writable),
                             "a function's @Storage parameter names no binding and holds a storable element");
                break;
            case GpuPort::Kind::Uniform:
                site.require(!port.binding && uniformType(parameter.type),
                             "a function's @Uniform parameter names no binding and holds a pack, matrix or number");
                break;
            case GpuPort::Kind::Workgroup:
                site.require(parameter.type.is(GpuType::Kind::FixedArray), "@Workgroup holds an Array");
                break;
            default: site.fail("only entry points take bound or built-in GPU inputs ('" + parameter.name + "')");
        }
    }
}

void GpuProgram::validateInterface(const GpuFunction& function) const {
    GpuSite site = function.site();
    GpuStage stage = *function.stage;
    std::set<int32_t> locations;
    std::set<int32_t> buffers;
    std::set<int32_t> textures;
    std::set<int32_t> samplerSlots;
    std::set<GpuBuiltin> builtins;
    for (const GpuParameter& parameter : function.parameters) {
        if (!parameter.port) site.fail("entry parameter '" + parameter.name + "' needs a GPU interface attribute");
        const GpuPort& port = *parameter.port;
        switch (port.kind) {
            case GpuPort::Kind::Builtin: {
                const GpuBuiltinInfo& info = gpuBuiltinInfo(port.builtin);
                site.require(info.stage == stage && parameter.type == info.type && builtins.insert(port.builtin).second,
                             std::string("@") + info.annotation + " requires " + info.type.text() + " and is unique to " +
                                 gpuStageAnnotation(info.stage) + " inputs");
                break;
            }
            case GpuPort::Kind::Location:
                site.require(stage != GpuStage::COMPUTE && interfaceType(parameter.type) && locations.insert(port.index).second,
                             "input @Location requires a unique graphics location and a numeric scalar or vector");
                break;
            case GpuPort::Kind::Storage:
                site.require(port.binding && storageElement(parameter.type, port.writable) && buffers.insert(*port.binding).second,
                             "storage requires a unique buffer binding and a storable element");
                break;
            case GpuPort::Kind::Uniform:
                site.require(port.binding && uniformType(parameter.type) && buffers.insert(*port.binding).second,
                             "@Uniform requires a unique buffer binding and a pack, matrix or number");
                break;
            case GpuPort::Kind::Texture:
                site.require(port.binding && parameter.type.is(GpuType::Kind::Texture) && textures.insert(*port.binding).second,
                             "@Texture requires a unique texture binding and a texture type");
                break;
            case GpuPort::Kind::SamplerSlot:
                site.require(port.binding && parameter.type.is(GpuType::Kind::Sampler) && samplerSlots.insert(*port.binding).second,
                             "@Sampler requires a unique sampler binding and a sampler type");
                break;
            case GpuPort::Kind::Workgroup:
                site.require(stage == GpuStage::COMPUTE && parameter.type.is(GpuType::Kind::FixedArray),
                             "@Workgroup arrays belong to compute entry points");
                break;
            case GpuPort::Kind::StageInput: {
                const GpuAggregate& pack = aggregate(parameter.type.name);
                site.require(!pack.fields.empty(), "the fragment input pack needs fields");
                for (const GpuField& field : pack.fields) {
                    if (field.port && field.port->kind == GpuPort::Kind::Location) {
                        site.require(interfaceType(field.type) && locations.insert(field.port->index).second,
                                     "fragment input field '" + field.name + "' needs a unique @Location and a numeric scalar or vector");
                    } else if (field.port && field.port->isBuiltin(GpuBuiltin::POSITION)) {
                        site.require(field.type == gpuFloat4() && builtins.insert(GpuBuiltin::POSITION).second,
                                     "the fragment's @Position is a single Float4");
                    } else {
                        site.fail("fragment input field '" + field.name + "' needs @Location or @Position");
                    }
                }
                break;
            }
        }
    }
    if (stage == GpuStage::COMPUTE) {
        site.require(function.result == gpuUnit(), "compute entry points return Unit");
        return;
    }
    if (function.resultPort) return;
    const GpuAggregate* pack = function.result.is(GpuType::Kind::Named) ? findAggregate(function.result.name) : nullptr;
    if (!pack) site.fail("graphics entry points return Float4 or a pack with explicit output attributes");
    std::set<int32_t> outputs;
    bool hasPosition = false;
    site.require(!pack->fields.empty(), "graphics output pack must have fields");
    for (const GpuField& field : pack->fields) {
        if (field.port && field.port->kind == GpuPort::Kind::Location) {
            site.require(interfaceType(field.type) && outputs.insert(field.port->index).second,
                         "output @Location requires a unique location and a numeric scalar or vector");
        } else if (field.port && field.port->isBuiltin(GpuBuiltin::POSITION)) {
            site.require(stage == GpuStage::VERTEX && field.type == gpuFloat4() && !hasPosition,
                         "only vertex output may have a single @Position Float4");
            hasPosition = true;
        } else {
            site.fail("output field '" + field.name + "' needs @Location or @Position");
        }
    }
    site.require(stage != GpuStage::VERTEX || hasPosition, "vertex output requires @Position");
}

std::vector<const GpuFunction*> GpuProgram::entries() const {
    std::vector<const GpuFunction*> out;
    for (const auto& [name, function] : functions) {
        if (function->stage) out.push_back(function.get());
    }
    return out;
}

const GpuFunction& GpuProgram::selectEntry(const std::optional<std::string>& entry) const {
    std::vector<const GpuFunction*> all = entries();
    if (entry) {
        for (const GpuFunction* function : all) {
            if (function->decl.name == *entry) return *function;
        }
        root.fail("unknown GPU entry point '" + *entry + "'");
    }
    if (all.size() == 1) return *all[0];
    if (all.empty()) root.fail("add a @Vertex, @Fragment or @Compute entry point");
    std::string names;
    for (size_t i = 0; i < all.size(); i++) names += (i == 0 ? "" : ", ") + all[i]->decl.name;
    root.fail("select a GPU entry point with --entry (" + names + ")");
}

Program GpuProgram::parse(const std::string& source, const std::string& path) {
    GpuSite site{path, 1};
    try {
        std::vector<Token> tokens = Lexer(source).tokenize();
        for (const Token& token : tokens) {
            if (cpuOnlyToken(token.type)) GpuSite{path, token.line}.fail("'" + token.lexeme + "' is unavailable on the GPU");
        }
        Parser parser(arena, std::move(tokens), nullptr, nullptr, false, nullptr, false);
        Program program = parser.parse();
        const Annotation* execution = program.moduleAnnotations.size() == 1 ? &program.moduleAnnotations[0] : nullptr;
        bool gpu = false;
        if (execution && execution->name == "Execution" && !execution->qualifier && execution->namedArgs.empty() &&
            execution->args.size() == 1) {
            const ExprStringLiteral* literal = as<ExprStringLiteral>(execution->args[0]);
            gpu = literal && literal->value == "GPU";
        }
        site.require(!endsWith(path, ".az") || (gpu && program.moduleName), "GPU .az source requires @Execution(\"GPU\") on its module");
        site.require(!program.usesMacros && program.typeFunctions.empty() && program.typeMacroRules.empty() &&
                         program.scopes.empty() && program.scopeTypeNamespaces.empty() &&
                         (gpu || program.moduleAnnotations.empty()) && !program.exportCondition && !program.isExported &&
                         program.moduleVisibility == ModuleVisibility::PUBLIC,
                     "unsupported GPU module declaration or metaprogramming construct");
        return program;
    } catch (const CompileFailure& error) {
        if (error.kind == FailureKind::IllegalState || error.kind == FailureKind::IllegalArgument ||
            error.kind == FailureKind::NumberFormat) {
            failGpu(path + ": " + error.message);
        }
        throw;
    }
}

std::optional<GpuPort> GpuProgram::port(const std::vector<Annotation>& annotations, const GpuSite& site) const {
    if (annotations.empty()) return std::nullopt;
    if (annotations.size() != 1) site.fail("expected a single GPU interface attribute");
    const Annotation& attribute = annotations[0];
    checkAttribute(attribute, site);
    const std::string& name = attribute.name;
    if (name == "Location") return GpuPort::location(integers(attribute, 1, site)[0]);
    if (name == "Storage" || name == "ReadOnlyStorage" || name == "Constant") {
        return GpuPort::storage(binding(attribute, site), name == "Storage", name == "Constant");
    }
    if (name == "Uniform") return GpuPort::uniform(binding(attribute, site));
    if (name == "Sampler") return GpuPort::samplerSlot(binding(attribute, site));
    if (name == "Workgroup") {
        integers(attribute, 0, site);
        return GpuPort::workgroup();
    }
    if (name == "Texture") {
        site.require(attribute.args.size() >= 1 && attribute.args.size() <= 2, "@Texture takes a binding and an optional texel format");
        Annotation first = attribute;
        first.args.resize(1);
        int32_t slot = integers(first, 1, site)[0];
        std::string format = "rgba32f";
        if (attribute.args.size() > 1) {
            const Expr& argument = attribute.args[1];
            std::optional<std::string> formatName;
            if (const ExprIdentifier* identifier = as<ExprIdentifier>(argument)) formatName = identifier->name;
            else if (const ExprInferredMember* member = as<ExprInferredMember>(argument)) formatName = member->name;
            const std::string* known = formatName ? gpuTextureFormats().get(*formatName) : nullptr;
            if (!known) {
                std::string keys;
                bool first = true;
                for (const auto& [key, _] : gpuTextureFormats()) {
                    keys += (first ? "" : ", ") + key;
                    first = false;
                }
                site.fail("unknown texel format; use " + keys);
            }
            format = *known;
        }
        return GpuPort::textureSlot(slot, format);
    }
    for (GpuBuiltin builtin : gpuBuiltins()) {
        if (gpuBuiltinInfo(builtin).annotation == name) {
            integers(attribute, 0, site);
            return GpuPort::builtinPort(builtin);
        }
    }
    site.fail("unknown GPU interface attribute @" + name);
}

std::optional<int32_t> GpuProgram::binding(const Annotation& attribute, const GpuSite& site) const {
    site.require(attribute.args.size() <= 1, "@" + attribute.name + " takes at most a binding number");
    if (attribute.args.empty()) return std::nullopt;
    return integers(attribute, 1, site)[0];
}

std::optional<GpuStaticSampler> GpuProgram::staticSampler(const TopLevelFinDecl& item, const GpuSite& site) const {
    const ExprCall* call = as<ExprCall>(item.initializer);
    if (!call) return std::nullopt;
    if (call->callee != "Sampler" && call->callee != "CompareSampler") return std::nullopt;
    bool comparison = call->callee == "CompareSampler";
    std::vector<std::string> names;
    for (const Expr& argument : call->args) {
        const ExprInferredMember* member = as<ExprInferredMember>(argument);
        if (!member || member->ctorArgs) site.fail(call->callee + " takes cases such as .Linear");
        names.push_back(member->name);
    }
    site.require(names.size() >= 2 && names.size() <= 3, call->callee + " takes a filter, an address mode and " +
                                                             (comparison ? "a comparison" : "an optional mip filter"));
    auto oneOf = [](const std::string& value, std::initializer_list<const char*> options) {
        for (const char* option : options) {
            if (value == option) return true;
        }
        return false;
    };
    const std::string& filter = names[0];
    site.require(oneOf(filter, {"Nearest", "Linear"}), "the filter is .Nearest or .Linear");
    const std::string& address = names[1];
    site.require(oneOf(address, {"Repeat", "ClampToEdge", "MirroredRepeat", "ClampToZero"}),
                 "the address mode is .Repeat, .ClampToEdge, .MirroredRepeat or .ClampToZero");
    std::optional<std::string> third = names.size() > 2 ? std::optional<std::string>(names[2]) : std::nullopt;
    std::string mip = "None";
    if (!comparison) {
        mip = third.value_or("None");
        site.require(oneOf(mip, {"None", "Nearest", "Linear"}), "the mip filter is .None, .Nearest or .Linear");
    }
    std::string compare = "Never";
    if (comparison) {
        if (!third) site.fail("CompareSampler needs a comparison");
        compare = *third;
        site.require(oneOf(compare, {"Less", "LessEqual", "Greater", "GreaterEqual", "Equal", "Always", "Never"}),
                     "the comparison is .Less, .LessEqual, .Greater, .GreaterEqual, .Equal, .Always or .Never");
    }
    return GpuStaticSampler{item.name, comparison, filter, address, mip, compare, (int32_t)samplers.size()};
}

bool GpuProgram::valueType(const GpuType& type) const {
    switch (type.kind) {
        case GpuType::Kind::Numeric:
        case GpuType::Kind::Matrix:
        case GpuType::Kind::Named: return true;
        case GpuType::Kind::FixedArray: return valueType(*type.element);
        default: return false;
    }
}

bool GpuProgram::packType(const GpuType& type) const {
    if (!type.is(GpuType::Kind::Named)) return false;
    const GpuAggregate* aggregate = findAggregate(type.name);
    return aggregate && !aggregate->tagged && !aggregate->plainEnum();
}

bool GpuProgram::uniformType(const GpuType& type) const {
    return packType(type) || type.is(GpuType::Kind::Matrix) ||
           (type.is(GpuType::Kind::Numeric) && type.scalar != GpuScalar::BOOL && type.scalar != GpuScalar::UNIT);
}

bool GpuProgram::storageElement(const GpuType& type, bool writable) const {
    switch (type.kind) {
        case GpuType::Kind::Numeric: return type.scalar != GpuScalar::BOOL && type.scalar != GpuScalar::UNIT;
        case GpuType::Kind::Matrix: return true;
        case GpuType::Kind::Atomic: return writable;
        case GpuType::Kind::Named: return packType(type);
        default: return false;
    }
}

// ── The compiler ──

namespace GpuCompiler {

namespace {

void checkProgram(const GpuProgram& program) { GpuEmitter(program, GpuTarget::METAL).check(); }

}  // namespace

GpuShaderSource compile(const std::string& source, const std::string& file, GpuTarget target,
                        const std::optional<std::string>& entry, const std::vector<std::string>& importPaths) {
    Arena arena;
    GpuProgram program(arena, source, file, importPaths);
    const GpuFunction& selected = program.selectEntry(entry);
    checkProgram(program);
    return GpuEmitter(program, target).emit({&selected});
}

std::vector<GpuShaderSource> compileAll(const std::string& source, const std::string& file, GpuTarget target,
                                        const std::vector<std::string>& importPaths) {
    Arena arena;
    GpuProgram program(arena, source, file, importPaths);
    std::vector<const GpuFunction*> entries = program.entries();
    if (entries.empty()) GpuSite{file, 1}.fail("add a @Vertex, @Fragment or @Compute entry point");
    checkProgram(program);
    if (target == GpuTarget::METAL) return {GpuEmitter(program, target).emit(entries)};
    std::vector<GpuShaderSource> shaders;
    for (const GpuFunction* entry : entries) shaders.push_back(GpuEmitter(program, target).emit({entry}));
    return shaders;
}

void check(const std::string& source, const std::string& file, const std::vector<std::string>& importPaths) {
    Arena arena;
    GpuProgram program(arena, source, file, importPaths);
    checkProgram(program);
}

}  // namespace GpuCompiler

}  // namespace azora
