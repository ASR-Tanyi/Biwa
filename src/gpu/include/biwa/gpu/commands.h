// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/block_linear.h"

// What the GPU runs (docs/design/06-gpu-nvn-vulkan.md, "Commands"): objects, and lists of commands
// that name them. The runtime records a list when NVN records commands, resolving what the game
// names (an NVNtexture, a GPU address) to these objects at record time; a list holds its objects by
// reference count, so a texture or pool the game finalises after recording lives on until the last
// list that names it is gone. Lists themselves are immutable once recorded.

namespace biwa::gpu {

// What a device keeps for an object (its image or buffer), made the first time the object is used
// and freed with it.
class Backing {
   public:
    Backing() = default;
    virtual ~Backing() = default;
    Backing(const Backing&) = delete;
    Backing& operator=(const Backing&) = delete;
    Backing(Backing&&) = delete;
    Backing& operator=(Backing&&) = delete;
};

// A texture's format. 4 bytes a texel: R, G, B, A in memory order (sRGB-encoded colour in
// kRgba8Srgb; shaders read and write linear values), kR11G11B10Float's unsigned floats packed in
// one 32-bit word, R in the low 11 bits, G in the next 11, B in the top 10, or depth and stencil
// (kDepth24Stencil8). 2 bytes a texel: R, G (kRg8Unorm), or R, G, B packed in a 16-bit word, R in
// the low 5 bits, G in the next 6, B in the top 5 (kB5G6R5Unorm, Vulkan's name from the top). 1 byte a texel: R
// (kR8Unorm). Or blocks of 4 x 4 texels compressed as BC1 to BC7 (Vulkan's BC formats of the same names). Or blocks of
// ASTC, 16 bytes each, of their storage's block size (`BlockLinear::block` texels across, `BlockDown` down: 4 x 4 to 12
// x 12), linear or sRGB-encoded (kAstcUnorm, kAstcSrgb), which the device samples decoded to RGBA8. Or one, two or four
// channels of 8 or 16 bits, signed normalized (Snorm), unsigned normalized (Unorm) or half floats (Float), R first; two
// 32-bit floats (kRg32Float); or R, G and B in 10 bits each from the lowest, A in the top 2 (kRgb10A2Unorm).
enum class Format : std::uint8_t {
    kRgba8Unorm,
    kRgba8Srgb,
    kR11G11B10Float,
    kDepth24Stencil8,
    kBc1RgbaSrgb,
    kBc4Unorm,
    kBc5Snorm,
    kR8Unorm,
    kR32Float,
    kRgba32Float,
    kBc7Unorm,
    kBc7Srgb,
    kBc1RgbUnorm,
    kBc1RgbaUnorm,
    kBc2Unorm,
    kBc3Unorm,
    kBc1RgbSrgb,
    kBc2Srgb,
    kBc3Srgb,
    kBc4Snorm,
    kBc5Unorm,
    kBc6hSfloat,
    kBc6hUfloat,
    kRg8Unorm,
    kB5G6R5Unorm,
    kAstcUnorm,
    kAstcSrgb,
    kR8Snorm,
    kRg8Snorm,
    kRgba8Snorm,
    kR16Unorm,
    kRg16Unorm,
    kRgba16Unorm,
    kR16Float,
    kRg16Float,
    kRgba16Float,
    kRg32Float,
    kRgb10A2Unorm,
};

// A texel's bytes in a format of single texels; 0 for a compressed format.
constexpr std::uint32_t TexelBytes(Format format) {
    switch (format) {
        case Format::kR8Unorm:
        case Format::kR8Snorm:
            return 1;
        case Format::kRg8Unorm:
        case Format::kB5G6R5Unorm:
        case Format::kRg8Snorm:
        case Format::kR16Unorm:
        case Format::kR16Float:
            return 2;
        case Format::kRgba16Unorm:
        case Format::kRgba16Float:
        case Format::kRg32Float:
            return 8;
        case Format::kRgba32Float:
            return 16;
        case Format::kBc1RgbaSrgb:
        case Format::kBc4Unorm:
        case Format::kBc5Snorm:
        case Format::kBc7Unorm:
        case Format::kBc7Srgb:
        case Format::kBc1RgbUnorm:
        case Format::kBc1RgbaUnorm:
        case Format::kBc2Unorm:
        case Format::kBc3Unorm:
        case Format::kBc1RgbSrgb:
        case Format::kBc2Srgb:
        case Format::kBc3Srgb:
        case Format::kBc4Snorm:
        case Format::kBc5Unorm:
        case Format::kBc6hSfloat:
        case Format::kBc6hUfloat:
        case Format::kAstcUnorm:
        case Format::kAstcSrgb:
            return 0;
        case Format::kRgba8Unorm:
        case Format::kRgba8Srgb:
        case Format::kR11G11B10Float:
        case Format::kDepth24Stencil8:
        case Format::kR32Float:
        case Format::kRgba8Snorm:
        case Format::kRg16Unorm:
        case Format::kRg16Float:
        case Format::kRgb10A2Unorm:
            break;
    }
    return 4;
}

struct TextureDesc {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    Format format = Format::kRgba8Unorm;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;  // a multiple of 6, square, can be seen as cubes
    // A 3D texture's slices at level 0 (its layers are 1; it is seen only as 3D); 0 for a 2D one.
    std::uint32_t depth = 0;
    // Shaders may store to it as an image (BindImage), where its format allows that on the device;
    // a texture that may be is kept in the GENERAL layout for shaders, sampled or stored to.
    bool storage = false;
    // How many samples a texel has: 1, or 2, 4 or 8 for a multisampled 2D texture of one level, a
    // render target only the GPU writes. Its samples are read by resolving it (BlitTexture) into a
    // texture of one sample a texel; shaders do not sample it yet.
    std::uint32_t samples = 1;
};

class Pool;
// Where a texture's texels start out: block-linear in a pool, as the game's GPU reads them.
struct TextureStorage {
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    BlockLinear layout{};  // its width, height, levels and layers the texture's
    // A linear (pitch) texture's bytes from one row of blocks to the next: its texels are rows of
    // the layout's width that far apart (one level, one layer), not block-linear. 0: block-linear.
    std::uint32_t pitch = 0;
};

// A texture: a render target, or a texture shaders sample. Its texels are the GPU's once the GPU
// writes it (drawing, clearing, blitting into it); until then they are its storage's, uploaded
// (untiled) whenever a draw samples it and its storage's bytes changed.
class Texture {
   public:
    explicit Texture(TextureDesc desc) : desc_(desc) {}
    Texture(TextureDesc desc, TextureStorage storage) : desc_(desc), storage_(std::move(storage)) {}
    [[nodiscard]] const TextureDesc& desc() const { return desc_; }
    [[nodiscard]] const std::optional<TextureStorage>& storage() const { return storage_; }

    std::unique_ptr<Backing> backing;  // the device's; only the device touches it

   private:
    TextureDesc desc_;
    std::optional<TextureStorage> storage_;
};

enum class ViewType : std::uint8_t {
    k2D,
    k2DArray,
    k3D,
    kCube,
    kCubeArray,
};
enum class Swizzle : std::uint8_t {
    kZero,
    kOne,
    kR,
    kG,
    kB,
    kA,
};
// What a shader sees of a texture: some of its levels and layers, as one type, components
// swizzled.
struct ViewDesc {
    ViewType type = ViewType::k2D;
    std::uint32_t base_level = 0;
    std::uint32_t levels = 0;  // 0: all from the base level
    std::uint32_t base_layer = 0;
    std::uint32_t layers = 1;
    std::array<Swizzle, 4> swizzle{Swizzle::kR, Swizzle::kG, Swizzle::kB, Swizzle::kA};
    bool stencil = false;  // a depth-stencil texture's stencil, not its depth
    auto operator<=>(const ViewDesc&) const = default;
};
enum class Filter : std::uint8_t {
    kNearest,
    kLinear,
};
enum class Wrap : std::uint8_t {
    kRepeat,
    kMirroredRepeat,
    kClampToEdge,
    kClampToBorder,
    kMirrorClampToEdge,
};
enum class CompareOp : std::uint8_t {
    kNever,
    kLess,
    kEqual,
    kLessOrEqual,
    kGreater,
    kNotEqual,
    kGreaterOrEqual,
    kAlways,
};
struct SamplerDesc {
    Filter min = Filter::kLinear;
    Filter mag = Filter::kLinear;
    std::optional<Filter> mip{};  // none: level base_level only
    std::array<Wrap, 3> wrap{Wrap::kRepeat, Wrap::kRepeat, Wrap::kRepeat};
    float min_lod = 0.0F;
    float max_lod = 1000.0F;
    float lod_bias = 0.0F;
    float anisotropy = 1.0F;  // the most; 1: off (and where the device does not filter so)
    std::array<float, 4> border{};
    // A shadow sampler's: it compares a reference with the depth texture's (reference op texel),
    // for shaders that sample so (StageTexture::depth).
    std::optional<CompareOp> compare{};
    auto operator<=>(const SamplerDesc&) const = default;
};

// Whether the game's CPU reaches a memory pool, as it said when it made the pool. One it does not
// reach holds what the game put there before.
enum class CpuAccess : std::uint8_t {
    kNone,
    kReadWrite,
};

// A memory pool: the game's memory, which the GPU reads and writes through a buffer of its own.
// GPU addresses inside it resolve to (pool, offset).
class Pool {
   public:
    explicit Pool(std::span<std::byte> storage, CpuAccess cpu_access = CpuAccess::kReadWrite)
        : storage_(storage), cpu_access_(cpu_access) {}
    // A pool of `size` zero bytes of its own (the device's, as the frames it presents). One written
    // by nothing but UpdateBuffer commands (`update_only`) is constants the device follows as it
    // records them: its storage holds what the last command recorded left there, draws and
    // dispatches read copies of it as it was for each (as uniform buffers; nothing else may name
    // it), and it has no buffer of its own to update between them.
    explicit Pool(std::size_t size, bool update_only = false)
        : owned_(size), storage_(owned_), update_only_(update_only) {}
    [[nodiscard]] std::span<std::byte> storage() const { return storage_; }
    [[nodiscard]] bool update_only() const { return update_only_; }
    [[nodiscard]] CpuAccess cpu_access() const { return cpu_access_; }

    // Whether `size` bytes at `offset` stay as they are: in a pool the CPU does not reach, unless
    // something writes to it all the same. What does says so with Written (the device for commands
    // that write to a pool; NVN's own writes of texels, and a flush, which says the game wrote),
    // and from then on those bytes, in whole 4 KiB pages, may change at any time: the GPU's writes
    // come later than the submission that makes them. Not to be called while a submission that
    // names the pool is made.
    void Written(std::uint64_t offset, std::uint64_t size);
    [[nodiscard]] bool Constant(std::uint64_t offset, std::uint64_t size) const;

    std::unique_ptr<Backing> backing;  // the device's; only the device touches it

   private:
    std::vector<std::byte> owned_;
    std::span<std::byte> storage_;
    bool update_only_ = false;
    CpuAccess cpu_access_ = CpuAccess::kReadWrite;
    std::vector<bool> written_;  // the pages Written, in a pool the CPU does not reach; empty before any
};

enum class Stage : std::uint8_t {
    kVertex,
    kFragment,
    kCompute,
};
inline constexpr std::uint32_t kStages = 3;
inline constexpr std::uint32_t kGraphicsStages = 2;
inline constexpr std::uint32_t kUniformBuffersPerStage = 14;
inline constexpr std::uint32_t kTexturesPerStage = 32;
inline constexpr std::uint32_t kImagesPerStage = 8;
inline constexpr std::uint32_t kVertexAttributes = 16;
inline constexpr std::uint32_t kVertexStreams = 16;
// How a vertex attribute reaches the vertex shader: as floats, or as signed or unsigned integers; or
// not at all, where the draw has none at its location, which then reads as (0, 0, 0, 1).
enum class InputKind : std::uint8_t {
    kFloat,
    kSignedInt,
    kUnsignedInt,
    kNone,
};
// Each vertex attribute location's kind, as a draw's vertex input gives them.
using InputKinds = std::array<InputKind, kVertexAttributes>;

// Biwa's own shaders, built into the executable as SPIR-V (src/gpu/shaders/), which programs use
// until the game's shaders are translated (docs/design/07-shaders.md).
enum class Shader : std::uint8_t {
    kCornerTriangle = 1,  // vertex: the triangle (-1, -1), (1, -1), (-1, 1), from the vertex index
    kUniformColor = 2,    // fragment: the vec4 of the uniform buffer at fragment index 0
};

// The stage `shader` is for, or none when it names none of Biwa's shaders.
[[nodiscard]] std::optional<Stage> StageOf(Shader shader);

// A uniform buffer a translated stage reads at `binding` of descriptor set 0: the one bound at
// `index` of its stage (BindUniformBuffer).
struct StageUniform {
    std::uint32_t index = 0;
    std::uint32_t binding = 0;
};
// Constants a translated stage carries with it, read at `binding` as a uniform buffer: `size` bytes
// of a pool from `offset`.
struct StageConstants {
    std::uint32_t binding = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};
// A texture a translated stage samples at `binding` (a combined image sampler): the one bound at
// `index` of its stage (BindTexture), which must be seen as `type`; or (`image`) the image bound at
// `index` (BindImage), seen through its view with a sampler of the defaults, as a game's shader
// queries an image's size through its handle.
struct StageTexture {
    std::uint32_t index = 0;
    std::uint32_t binding = 0;
    ViewType type = ViewType::k2D;
    bool image = false;
    // It compares a reference with a depth texture's depth, with a sampler that compares so.
    bool depth = false;
    // It samples unsigned integers (a depth-stencil texture's stencil, through a view of it), and
    // gets their bits: a program's variant for such a texture (Program::Retranslate).
    bool integer = false;
};
// A storage buffer a translated stage reads (and writes, if `written`) at `binding`: the one bound at
// `index` of its stage (BindStorageBuffer); or (`uniform`) the uniform buffer bound at `index`
// (BindUniformBuffer), read as a storage buffer, as a game's compute shaders read the uniform
// buffers past their constant buffers.
struct StageStorage {
    std::uint32_t index = 0;
    std::uint32_t binding = 0;
    bool written = false;
    bool uniform = false;
};
// An image a translated stage stores to (if `written`) at `binding` (a storage image of no format of
// its own, which the device must write without one): the one bound at `index` of its stage
// (BindImage), which must be seen as `type`.
struct StageImage {
    std::uint32_t index = 0;
    std::uint32_t binding = 0;
    ViewType type = ViewType::k2D;
    bool written = false;
};
// A stage translated to SPIR-V (biwa::shader), and what it reads.
struct TranslatedStage {
    std::vector<std::uint32_t> spirv{};
    std::vector<StageUniform> uniforms{};
    std::vector<StageStorage> storage{};
    std::vector<StageTexture> textures{};
    std::vector<StageImage> images{};
    std::vector<StageConstants> constants{};
    std::vector<std::uint32_t> inputs{};  // a vertex stage's: the vertex attribute locations it reads
};

// What a translated program is translated again for, where a draw or dispatch needs other than its
// first translation (which reads every vertex attribute and samples every texture as floats): the
// kinds of the vertex attributes a vertex stage reads, and each stage's textures (by index,
// ascending) sampled as unsigned integers; and the alpha test its fragment stage makes, which Vulkan
// does not have. A compute program's stage is the first.
struct ProgramVariant {
    // The fragments kept: those whose first colour output's alpha compares so with the reference (a
    // float's bits, so that variants have an order).
    struct AlphaTest {
        CompareOp compare = CompareOp::kAlways;
        std::uint32_t reference = 0;
        auto operator<=>(const AlphaTest&) const = default;
    };
    InputKinds inputs{};
    std::array<std::vector<std::uint32_t>, kGraphicsStages> integer_textures{};
    std::optional<AlphaTest> alpha_test{};
    auto operator<=>(const ProgramVariant&) const = default;
};

// A program: a vertex and a fragment shader, Biwa's own or translated; or a translated compute
// shader, which dispatches run.
class Program {
   public:
    // A translated program's stages' SPIR-V again for a variant, in its stages' order.
    using Retranslate = std::function<Result<std::vector<std::vector<std::uint32_t>>>(const ProgramVariant&)>;

    Program(Shader vertex, Shader fragment) : vertex_(vertex), fragment_(fragment) {}
    Program(TranslatedStage vertex, TranslatedStage fragment, Retranslate retranslate = {})
        : translated_{{std::move(vertex), std::move(fragment)}}, retranslate_(std::move(retranslate)) {}
    explicit Program(TranslatedStage compute, Retranslate retranslate = {})
        : compute_(std::move(compute)), retranslate_(std::move(retranslate)) {}
    // The compute shader, if it is a compute program.
    [[nodiscard]] const std::optional<TranslatedStage>& compute() const { return compute_; }
    // Biwa's own shaders, if it uses them.
    [[nodiscard]] std::optional<Shader> vertex() const { return vertex_; }
    [[nodiscard]] std::optional<Shader> fragment() const { return fragment_; }
    // The translated stages, vertex then fragment, if it has them.
    [[nodiscard]] const std::optional<std::array<TranslatedStage, kGraphicsStages>>& translated() const {
        return translated_;
    }
    // How the translated program is translated again for a variant, if it can be.
    [[nodiscard]] const Retranslate& retranslate() const { return retranslate_; }

    std::unique_ptr<Backing> backing;  // the device's; only the device touches it

   private:
    std::optional<Shader> vertex_;
    std::optional<Shader> fragment_;
    std::optional<std::array<TranslatedStage, kGraphicsStages>> translated_;
    std::optional<TranslatedStage> compute_;
    Retranslate retranslate_;
};

struct CommandList;

// The colour targets later commands render to.
struct SetRenderTargets {
    std::vector<std::shared_ptr<Texture>> colors{};
    std::shared_ptr<Texture> depth_stencil{};  // or none; a depth-stencil format's
};
// Clears colour target `index` (`mask`: the channels, red in bit 0).
struct ClearColor {
    std::uint32_t index = 0;
    std::array<float, 4> color{};
    std::uint32_t mask = 0;
};
// Clears the depth-stencil target: its depth (when `write_depth`), and its stencil where
// `stencil_mask` has bits (all of them or none, so far).
struct ClearDepthStencil {
    float depth = 1.0F;
    bool write_depth = true;
    std::uint32_t stencil = 0;
    std::uint32_t stencil_mask = 0xFF;
};
// Writes `data` (copied at record time) into a pool, in the GPU's order.
struct UpdateBuffer {
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::vector<std::byte> data{};
};
// Copies a rectangle of a texture into a pool, its rows `row_length` texels apart (0: packed one
// after another; 4 bytes a texel for RGBA8), from its first row or, `bottom_up`, from its last; the
// GPU's bytes (the rows', not what lies between them) reach the game's memory once the submission
// is done.
struct CopyTextureToBuffer {
    std::shared_ptr<Texture> texture{};
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    bool bottom_up = false;
    std::uint32_t row_length = 0;
    std::uint32_t level = 0;  // the texture's level and layer the rectangle is in
    std::uint32_t layer = 0;
};
// Copies texels from a pool, its rows `row_length` texels apart (0: packed), into a rectangle of a
// texture, whose texels are the GPU's from then on.
struct CopyBufferToTexture {
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::uint32_t row_length = 0;
    std::shared_ptr<Texture> texture{};
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t level = 0;  // the texture's level and layer the rectangle is in
    std::uint32_t layer = 0;
};
// Sets every texel of a texture to a colour, whatever the render targets are.
struct ClearTexture {
    std::shared_ptr<Texture> texture{};
    std::array<float, 4> color{};
};
// A rectangle of a texture, in texels from its first.
struct Rect {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};
// Copies a rectangle of one texture into a rectangle of another, scaling it (sampling the
// nearest texel, or filtering linearly) and converting between their formats; each rectangle is
// in a level and layer of its texture. Mirrored in y, the source's rows land in the opposite order.
// A multisampled source is resolved instead, whole, into a texture of its size and format and one
// sample a texel: its colour averaged, its depth and stencil its first sample's.
struct BlitTexture {
    std::shared_ptr<Texture> source{};
    Rect from{};
    std::shared_ptr<Texture> destination{};
    Rect to{};
    bool linear = false;
    std::uint32_t from_level = 0;
    std::uint32_t from_layer = 0;
    std::uint32_t to_level = 0;
    std::uint32_t to_layer = 0;
    bool mirror_y = false;
};
// Orders everything before it before everything after it.
struct Barrier {};
// The program later draws use.
// The program later draws run, or for a compute program, later dispatches.
struct BindProgram {
    std::shared_ptr<Program> program{};
};
inline constexpr std::uint32_t kStorageBuffersPerStage = 16;
// The storage buffer at `index` of `stage`: `size` bytes of a pool from `offset`, which draws and
// dispatches read and write as they run.
struct BindStorageBuffer {
    Stage stage = Stage::kVertex;
    std::uint32_t index = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};
// Runs the bound compute program's workgroups: x by y by z of them.
struct Dispatch {
    std::uint32_t x = 1;
    std::uint32_t y = 1;
    std::uint32_t z = 1;
};
// The texture later draws' stage `stage` samples at `index`: a view of it, and a sampler (none:
// unbound).
struct BindTexture {
    Stage stage = Stage::kVertex;
    std::uint32_t index = 0;
    std::shared_ptr<Texture> texture{};
    ViewDesc view{};
    SamplerDesc sampler{};
};
// The image shaders of `stage` store to at `index`: one level of a texture whose desc says it
// may be (TextureDesc::storage), as `view` sees it (one level; its swizzle is not used). Its texels
// are the GPU's once a shader writes them.
struct BindImage {
    Stage stage = Stage::kVertex;
    std::uint32_t index = 0;
    std::shared_ptr<Texture> texture{};
    ViewDesc view{};
};
// The uniform buffer at `index` of `stage`: `size` bytes of a pool from `offset`, read when draws
// run.
struct BindUniformBuffer {
    Stage stage = Stage::kVertex;
    std::uint32_t index = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};
// Rectangles in the render targets, in texels from their first.
struct SetViewport {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};
// Blending of a colour target: Vulkan's factors and operations (no dual-source factors yet), the
// colour's and alpha's each.
enum class BlendFactor : std::uint8_t {
    kZero,
    kOne,
    kSrcColor,
    kOneMinusSrcColor,
    kDstColor,
    kOneMinusDstColor,
    kSrcAlpha,
    kOneMinusSrcAlpha,
    kDstAlpha,
    kOneMinusDstAlpha,
    kConstantColor,
    kOneMinusConstantColor,
    kConstantAlpha,
    kOneMinusConstantAlpha,
    kSrcAlphaSaturate,
};
enum class BlendOp : std::uint8_t { kAdd, kSubtract, kReverseSubtract, kMin, kMax };
struct BlendFunction {
    BlendFactor src_color = BlendFactor::kOne;
    BlendFactor dst_color = BlendFactor::kZero;
    BlendOp color = BlendOp::kAdd;
    BlendFactor src_alpha = BlendFactor::kOne;
    BlendFactor dst_alpha = BlendFactor::kZero;
    BlendOp alpha = BlendOp::kAdd;
    auto operator<=>(const BlendFunction&) const = default;
};
inline constexpr std::uint32_t kColorTargets = 8;
// The bitwise operations of a drawn colour with the target's (Vulkan's, in its order).
enum class LogicOp : std::uint8_t {
    kClear,
    kAnd,
    kAndReverse,
    kCopy,
    kAndInverted,
    kNoOp,
    kXor,
    kOr,
    kNor,
    kEquivalent,
    kInvert,
    kOrReverse,
    kCopyInverted,
    kOrInverted,
    kNand,
    kSet,
};
// What NVN's colour state sets for later draws: the colour targets they blend into (bit i, target
// i); the bitwise operation that takes blending's place, if any (on the targets of normalized
// formats that are not sRGB; the others take the colour as drawn); and the alpha test, which keeps
// the fragments whose first colour output's alpha compares so with the reference (kAlways: no test).
struct SetColorState {
    std::uint32_t blended = 0;
    std::optional<LogicOp> logic_op{};
    CompareOp alpha_test = CompareOp::kAlways;
};
// What later draws into multisampled targets do with a fragment's samples: which are drawn to (bit i,
// sample i), and whether the fragment's alpha leaves out some of them (alpha to coverage). Neither
// does anything to targets of one sample a texel, as in NVN and OpenGL.
struct SetSampleMask {
    std::uint32_t mask = 0xFFFF'FFFF;
};
struct SetAlphaToCoverage {
    bool enable = false;
};
// What the alpha test compares with.
struct SetAlphaReference {
    float reference = 0.0F;
};
// The channels later draws write of each colour target: 4 bits each, red in the lowest.
struct SetChannelMasks {
    static constexpr std::uint8_t kAll = 0xF;
    std::array<std::uint8_t, kColorTargets> masks = {kAll, kAll, kAll, kAll, kAll, kAll, kAll, kAll};
};
// How later draws blend into colour target `target`, as NVN's blend state sets it.
struct SetBlendFunction {
    std::uint32_t target = 0;
    BlendFunction function{};
};
// The constant colour the constant factors take, RGBA.
struct SetBlendColor {
    std::array<float, 4> color{};
};

// The depth test later draws make against the depth-stencil target, and whether they write depth
// (only with the test on, as in NVN and OpenGL).
struct SetDepthState {
    bool test = false;
    bool write = true;
    CompareOp compare = CompareOp::kLess;
};
// The stencil test later draws make against the depth-stencil target's stencil, for front and back
// faces each: the compare and the operations on failing it, passing it but failing the depth test,
// and passing both (Vulkan's, in its order).
enum class StencilOp : std::uint8_t {
    kKeep,
    kZero,
    kReplace,
    kIncrementAndClamp,
    kDecrementAndClamp,
    kInvert,
    kIncrementAndWrap,
    kDecrementAndWrap,
};
struct StencilFace {
    CompareOp compare = CompareOp::kAlways;
    StencilOp fail = StencilOp::kKeep;
    StencilOp depth_fail = StencilOp::kKeep;
    StencilOp pass = StencilOp::kKeep;
    auto operator<=>(const StencilFace&) const = default;
};
struct SetStencilState {
    bool test = false;
    StencilFace front{};
    StencilFace back{};
    auto operator<=>(const SetStencilState&) const = default;
};
// One of the stencil test's values for front faces, back faces or both: the mask the compare reads
// through, the mask its writes go through, or the reference value (0xFF, 0xFF and 0 at first).
struct SetStencilValue {
    enum class Which : std::uint8_t { kCompareMask, kWriteMask, kReference };
    Which which = Which::kCompareMask;
    bool front = true;
    bool back = true;
    std::uint32_t value = 0;
};
// Which faces are culled, and which face is the front one, as NVN gives them: counter-clockwise in
// window coordinates of the lower-left origin, GL's (the viewport is used as the game gives it, so
// such a triangle lands on the same rows, where Vulkan's framebuffer coordinates count it clockwise).
enum class CullFace : std::uint8_t { kNone, kFront, kBack, kFrontAndBack };
struct SetCullState {
    CullFace cull = CullFace::kNone;
    bool front_counter_clockwise = true;
    bool offset = false;        // whether filled polygons' depths are offset, as SetDepthBias says
    bool offset_lines = false;  // whether lines' are
};
// Whether depths are clamped to the depth range instead of primitives being clipped at the near
// and far planes (needs the device's depthClamp).
struct SetDepthClamp {
    bool clamp = false;
};
// How far filled polygons' depths are offset, where SetCullState offsets them (GL's polygon offset):
// `constant` times the depth target's smallest step plus `slope` times the polygon's depth slope,
// clamped to `clamp` (0 for no clamp; needs the device's depthBiasClamp).
struct SetDepthBias {
    float constant = 0.0F;
    float slope = 0.0F;
    float clamp = 0.0F;
};
// The depths the viewport maps the near and far planes to, each in [0, 1].
struct SetDepthRange {
    float min_depth = 0.0F;  // the near plane's
    float max_depth = 1.0F;  // the far plane's
};
struct SetScissor {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};
// The formats vertex attributes are read in. Most reach the shader as floats: 32-bit floats, 16-bit
// floats, or normalized integers (UNORM to [0, 1], SNORM to [-1, 1]); kRgb10A2Snorm packs R, G, B
// and A in a 32-bit word from its low bits: 10, 10, 10 and 2 bits (Vulkan's A2B10G10R10). The
// unsigned integer ones (Uint) reach it as unsigned integers.
enum class VertexFormat : std::uint8_t {
    kFloat1,
    kFloat2,
    kFloat3,
    kFloat4,
    kRgba8Unorm,
    kRg8Unorm,
    kRg16Float,
    kRg16Unorm,
    kRg16Snorm,
    kRgba8Snorm,
    kRgba16Float,
    kRgba16Unorm,
    kRgb10A2Snorm,
    kR8Uint,
    kRg8Uint,
    kRgba8Uint,
    kRg8Snorm,
    kR32Uint,
    kRg32Uint,
    kRgb32Uint,
    kRgba32Uint,
};
constexpr InputKind InputKindOf(VertexFormat format) {
    switch (format) {
        case VertexFormat::kR8Uint:
        case VertexFormat::kRg8Uint:
        case VertexFormat::kRgba8Uint:
        case VertexFormat::kR32Uint:
        case VertexFormat::kRg32Uint:
        case VertexFormat::kRgb32Uint:
        case VertexFormat::kRgba32Uint:
            return InputKind::kUnsignedInt;
        default:
            return InputKind::kFloat;
    }
}
// A vertex attribute: the shader's location, read `offset` bytes into each vertex of a stream.
struct VertexAttribute {
    std::uint32_t location = 0;
    std::uint32_t stream = 0;
    std::uint32_t offset = 0;
    VertexFormat format = VertexFormat::kFloat4;
    auto operator<=>(const VertexAttribute&) const = default;
};
// A vertex stream: vertices `stride` bytes apart.
struct VertexStream {
    std::uint32_t stride = 0;
    // 0: a vertex each `stride` bytes; 1: an instance each (instanced draws). Others are refused.
    std::uint32_t divisor = 0;
    auto operator<=>(const VertexStream&) const = default;
};
// The vertex attributes later draws read, and the streams they read them from, by index.
struct SetVertexAttributes {
    std::vector<VertexAttribute> attributes{};
};
struct SetVertexStreams {
    std::vector<VertexStream> streams{};
};
// The vertex buffer of stream `stream`: `size` bytes of a pool from `offset`.
struct BindVertexBuffer {
    std::uint32_t stream = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};
// What a draw's vertices make: triangles (separate, a strip or a fan) or lines (separate or a strip).
enum class Primitive : std::uint8_t {
    kTriangles,
    kTriangleStrip,
    kTriangleFan,
    kLines,
    kLineStrip,
};
// Draws `count` vertices from `first`, `instances` times, the instances numbered from
// `first_instance` (which per-instance streams start at; shaders see instance IDs from 0).
struct Draw {
    Primitive primitive = Primitive::kTriangles;
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t instances = 1;
    std::uint32_t first_instance = 0;
};
enum class IndexType : std::uint8_t {
    kU8,
    kU16,
    kU32,
};
// Draws the vertices `count` indices name, read from a pool from `offset`, each plus `base_vertex`,
// `instances` times from `first_instance`, as Draw does.
struct DrawIndexed {
    Primitive primitive = Primitive::kTriangles;
    IndexType type = IndexType::kU32;
    std::uint32_t count = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::int32_t base_vertex = 0;
    std::uint32_t instances = 1;
    std::uint32_t first_instance = 0;
};
// Draws as DrawIndexed does what a pool holds at `arguments` when the GPU gets there (written by the
// game or by the GPU): five 32-bit words, the count of indices, the instances, the first index (after
// `offset`), the base vertex (signed) and the first instance. Its indices may run to the pool's end.
struct DrawIndexedIndirect {
    Primitive primitive = Primitive::kTriangles;
    IndexType type = IndexType::kU32;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::shared_ptr<Pool> arguments_pool{};
    std::uint64_t arguments = 0;
};
inline constexpr std::uint64_t kIndirectDrawBytes = 20;
// Runs another list here.
struct Call {
    std::shared_ptr<const CommandList> list{};
};

using Command = std::variant<SetRenderTargets, ClearColor, ClearDepthStencil, UpdateBuffer, CopyTextureToBuffer,
                             CopyBufferToTexture, ClearTexture, BlitTexture, Barrier, BindProgram, BindUniformBuffer,
                             BindStorageBuffer, BindTexture, BindImage, SetViewport, SetDepthRange, SetDepthState,
                             SetStencilState, SetStencilValue, SetCullState, SetDepthBias, SetDepthClamp, SetColorState,
                             SetAlphaReference, SetSampleMask, SetAlphaToCoverage, SetChannelMasks, SetBlendFunction,
                             SetBlendColor, SetScissor, SetVertexAttributes, SetVertexStreams, BindVertexBuffer, Draw,
                             DrawIndexed, DrawIndexedIndirect, Dispatch, Call>;

struct CommandList {
    std::vector<Command> commands{};
};

}  // namespace biwa::gpu
