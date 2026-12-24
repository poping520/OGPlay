#pragma once
#include "ogplay/gles/external_texture.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>

#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/gles/compressed_texture_capabilities.h"

namespace ogplay::gles {

class GlesApiError final : public std::runtime_error {
public:
    GlesApiError(std::string_view operation, std::uint32_t code);
    [[nodiscard]] std::uint32_t Code() const noexcept;

private:
    std::uint32_t code_{};
};

struct AngleFrameInfo final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t clear_count{};
    std::uint64_t readback_count{};
    std::uint64_t shader_compile_count{};
    std::uint64_t program_link_count{};
};

struct AngleActiveVariable final {
    std::string name;
    std::int32_t size{};
    std::uint32_t type{};
};

struct AngleShaderPrecision final {
    std::array<std::int32_t, 2> range{};
    std::int32_t precision{};
};

struct AngleUniformValueCount final {
    std::int32_t location{};
    std::uint32_t value_count{};
};

class AngleFrame final {
    struct Dxt1Swizzles;

public:
    // Keep per-texture sampling state in the same share group as the native objects.
    struct ShareContext final {
        ShareContext(std::nullptr_t = nullptr) noexcept {}

        explicit ShareContext(const AngleFrame& frame) noexcept
            : handle(frame.NativeContext()), swizzles(frame.dxt1_swizzles_) {}

        [[nodiscard]] EglHandle Handle() const noexcept { return handle; }

    private:
        friend class AngleFrame;
        EglHandle handle{};
        std::shared_ptr<Dxt1Swizzles> swizzles;
    };
    [[nodiscard]] int ClientVersion() const noexcept { return lifecycle_.Info().client_version; }

    [[nodiscard]] EglDisplayMode DisplayMode() const noexcept { return lifecycle_.Info().display_mode; }

    [[nodiscard]] const std::optional<hal::GpuAdapterInfo>& HostDevice() const noexcept {
        return lifecycle_.Info().host_device;
    }
    [[nodiscard]] AngleBackend Backend() const noexcept { return lifecycle_.Info().backend; }
    [[nodiscard]] std::byte* MappedBufferPointer(std::uint32_t target);
    [[nodiscard]] std::byte* MappedBufferPointerOes(std::uint32_t target, std::uint32_t parameter);
    enum class PixelBufferOperation {
        image2d, sub2d, image3d, sub3d, read,
        compressed2d, compressed_sub2d, compressed3d, compressed_sub3d
    };
    void TransferPixelBuffer(PixelBufferOperation operation,
                             std::span<const std::uint32_t> arguments);
    ExternalTextureContext UseExternalTexture(const ExternalTextureCall& call);
    void BindEglImage(std::uint32_t target, std::uintptr_t image, bool renderbuffer);
    static AngleFrame CreateContext(std::shared_ptr<EglDisplayResources> display, int client_version,
                                    ShareContext share_context = {}, bool rgb = false,
                                    CompressedTexturePolicy textures = {});
    static AngleFrame CreateContext(std::shared_ptr<EglDisplayResources> display, int client_version,
                                    ShareContext share_context, EglColorFormat format,
                                    CompressedTexturePolicy textures = {}, std::uint32_t samples = 0);
    // Publishes the multisampled default framebuffer to the single-sample
    // draw surface. No-op for ordinary contexts or when not current.
    void ResolveMultisample();
    void BindSurfaces(std::shared_ptr<EglSurfaceResources> draw,
                      std::shared_ptr<EglSurfaceResources> read);
    static AngleFrame CreatePbuffer(AngleBackend backend, std::uint32_t width, std::uint32_t height,
                                    int client_version = 2, ShareContext share_context = {},
                                    CompressedTexturePolicy textures = {}, EglContextTrace trace = {},
                                    EglDisplayMode display_mode = EglDisplayMode::headless);

    ~AngleFrame();
    AngleFrame(const AngleFrame&) = delete;
    AngleFrame& operator=(const AngleFrame&) = delete;
    AngleFrame(AngleFrame&&) noexcept;
    AngleFrame& operator=(AngleFrame&&) noexcept;

    void BindCurrentOnCallingThread();
    void ReleaseCurrent();
    void MarkNotCurrent() noexcept { lifecycle_.MarkNotCurrent(); }
    [[nodiscard]] EglHandle NativeContext() const noexcept;
    [[nodiscard]] EglHandle NativeDisplay() const noexcept;
    [[nodiscard]] EglHandle NativeSurface() const noexcept;
    [[nodiscard]] bool IsCurrentOnCallingThread() const noexcept;

    void Viewport(std::int32_t x, std::int32_t y,
                  std::int32_t width, std::int32_t height);
    void Scissor(std::int32_t x, std::int32_t y,
                 std::int32_t width, std::int32_t height);
    void SetScissorEnabled(bool enabled);
    void ClearColor(float red, float green, float blue, float alpha);
    void ClearDepth(float depth);
    void Clear(std::uint32_t mask);
    [[nodiscard]] std::uint32_t CreateShader(std::uint32_t type);
    void ShaderSource(std::uint32_t shader, std::span<const std::string> sources);
    void CompileShader(std::uint32_t shader);
    [[nodiscard]] std::int32_t GetShaderParameter(std::uint32_t shader,
                                                   std::uint32_t parameter);
    void DeleteShader(std::uint32_t shader);
    [[nodiscard]] bool IsShader(std::uint32_t shader);
    [[nodiscard]] std::uint32_t CreateProgram();
    void AttachShader(std::uint32_t program, std::uint32_t shader);
    void DetachShader(std::uint32_t program, std::uint32_t shader);
    void BindAttribLocation(std::uint32_t program, std::uint32_t index,
                            const std::string& name);
    void LinkProgram(std::uint32_t program);
    void ValidateProgram(std::uint32_t program);
    [[nodiscard]] std::int32_t GetProgramParameter(std::uint32_t program,
                                                    std::uint32_t parameter);
    [[nodiscard]] AngleActiveVariable GetActiveAttribute(
        std::uint32_t program, std::uint32_t index);
    [[nodiscard]] AngleActiveVariable GetActiveUniform(
        std::uint32_t program, std::uint32_t index);
    [[nodiscard]] std::string GetProgramInfoLog(std::uint32_t program);
    [[nodiscard]] std::string GetShaderInfoLog(std::uint32_t shader);
    [[nodiscard]] std::vector<std::uint32_t> GetAttachedShaders(
        std::uint32_t program, std::size_t maximum_count);
    [[nodiscard]] AngleShaderPrecision GetShaderPrecisionFormat(
        std::uint32_t shader_type, std::uint32_t precision_type);
    [[nodiscard]] std::string GetShaderSource(std::uint32_t shader,
                                               std::size_t maximum_bytes);
    [[nodiscard]] std::vector<AngleUniformValueCount>
    DiscoverUniformValueCounts(std::uint32_t program);
    [[nodiscard]] std::uint32_t UniformQueryCount(std::uint32_t program, std::int32_t location);
    [[nodiscard]] std::int32_t GetAttribLocation(std::uint32_t program,
                                                  const std::string& name);
    [[nodiscard]] std::int32_t GetUniformLocation(std::uint32_t program,
                                                   const std::string& name);
    void UseProgram(std::uint32_t program);
    void DeleteProgram(std::uint32_t program);
    [[nodiscard]] bool IsProgram(std::uint32_t program);
    void ReleaseShaderCompiler();
    void ShaderBinary(std::span<const std::uint32_t> shaders,
                      std::uint32_t format, std::span<const std::byte> binary);
    [[nodiscard]] std::vector<std::uint32_t> GenerateBuffers(std::size_t count);
    void DeleteBuffers(std::span<const std::uint32_t> buffers);
    [[nodiscard]] std::vector<std::uint32_t> GeneratePrivateBuffers(std::size_t count, std::uint32_t target);
    void DeletePrivateBuffers(std::span<const std::uint32_t> buffers);
    void BindBuffer(std::uint32_t target, std::uint32_t buffer);
    void BufferData(std::uint32_t target, std::uint32_t byte_size,
                    std::optional<std::span<const std::byte>> data,
                    std::uint32_t usage);
    void BufferSubData(std::uint32_t target, std::int32_t offset,
                       std::span<const std::byte> data);
    // Reads the current bound buffer without changing bindings; bounded and
    // unmapped before returning. Never interprets offsets as host pointers.
    [[nodiscard]] std::vector<std::byte> ReadBufferRange(
        std::uint32_t target, std::uint32_t offset, std::uint64_t length);
    [[nodiscard]] std::int32_t GetBufferParameter(std::uint32_t target,
                                                   std::uint32_t parameter);
    [[nodiscard]] std::byte* MapBufferOes(std::uint32_t target,
                                          std::uint32_t access);
    [[nodiscard]] bool UnmapBufferOes(std::uint32_t target);
    [[nodiscard]] bool HasMappedBufferPointerOes(std::uint32_t target,
                                                 std::uint32_t parameter);
    [[nodiscard]] bool IsBuffer(std::uint32_t buffer);
    [[nodiscard]] std::vector<std::uint32_t> GenerateFramebuffers(
        std::size_t count);
    void DeleteFramebuffers(std::span<const std::uint32_t> framebuffers);
    void BindFramebuffer(std::uint32_t target, std::uint32_t framebuffer);
    [[nodiscard]] std::uint32_t CheckFramebufferStatus(std::uint32_t target);
    [[nodiscard]] bool IsFramebuffer(std::uint32_t framebuffer);
    [[nodiscard]] std::int32_t GetFramebufferAttachmentParameter(
        std::uint32_t target, std::uint32_t attachment,
        std::uint32_t parameter);
    [[nodiscard]] std::vector<std::uint32_t> GenerateRenderbuffers(
        std::size_t count);
    void DeleteRenderbuffers(std::span<const std::uint32_t> renderbuffers);
    void BindRenderbuffer(std::uint32_t target, std::uint32_t renderbuffer);
    [[nodiscard]] bool IsRenderbuffer(std::uint32_t renderbuffer);
    [[nodiscard]] std::int32_t GetRenderbufferParameter(
        std::uint32_t target, std::uint32_t parameter);
    void RenderbufferStorage(std::uint32_t target,
                             std::uint32_t internal_format,
                             std::int32_t width, std::int32_t height);
    void FramebufferTexture2D(std::uint32_t target,
                              std::uint32_t attachment,
                              std::uint32_t texture_target,
                              std::uint32_t texture, std::int32_t level);
    void FramebufferRenderbuffer(std::uint32_t target,
                                 std::uint32_t attachment,
                                 std::uint32_t renderbuffer_target,
                                 std::uint32_t renderbuffer);
    [[nodiscard]] std::vector<std::uint32_t> GenerateTextures(std::size_t count);
    void DeleteTextures(std::span<const std::uint32_t> textures);
    void ActiveTexture(std::uint32_t texture);
    void BindTexture(std::uint32_t target, std::uint32_t texture);
    void PixelStore(std::uint32_t parameter, std::int32_t value);
    void TextureParameter(std::uint32_t target, std::uint32_t parameter,
                          std::int32_t value);
    void TextureParameterFloat(std::uint32_t target,
                               std::uint32_t parameter, float value);
    void TextureImage2D(std::uint32_t target, std::int32_t level,
                        std::int32_t internal_format, std::int32_t width,
                        std::int32_t height, std::int32_t border,
                        std::uint32_t format, std::uint32_t type,
                        std::optional<std::span<const std::byte>> pixels);
    void CompressedTextureImage2D(std::uint32_t target, std::int32_t level,
                                  std::uint32_t internal_format,
                                  std::int32_t width, std::int32_t height,
                                  std::int32_t border,
                                  std::span<const std::byte> data);
    // Guest data == NULL: drivers allocate the level and leave its contents undefined.
    void AllocateCompressedTextureImage2D(std::uint32_t target, std::int32_t level, std::uint32_t internal_format,
                                          std::int32_t width, std::int32_t height, std::int32_t border,
                                          std::size_t image_size);
    void CopyTextureImage2D(std::uint32_t target, std::int32_t level,
                            std::uint32_t internal_format, std::int32_t x,
                            std::int32_t y, std::int32_t width,
                            std::int32_t height, std::int32_t border);
    void TextureSubImage2D(std::uint32_t target, std::int32_t level,
                           std::int32_t x_offset, std::int32_t y_offset,
                           std::int32_t width, std::int32_t height,
                           std::uint32_t format, std::uint32_t type,
                           std::span<const std::byte> pixels);
    void CompressedTextureSubImage2D(
        std::uint32_t target, std::int32_t level, std::int32_t x_offset,
        std::int32_t y_offset, std::int32_t width, std::int32_t height,
        std::uint32_t format, std::span<const std::byte> data);
    void CopyTextureSubImage2D(std::uint32_t target, std::int32_t level,
                               std::int32_t x_offset, std::int32_t y_offset,
                               std::int32_t x, std::int32_t y,
                               std::int32_t width, std::int32_t height);
    [[nodiscard]] std::int32_t GetTextureParameterInteger(
        std::uint32_t target, std::uint32_t parameter);
    [[nodiscard]] float GetTextureParameterFloat(std::uint32_t target,
                                                  std::uint32_t parameter);
    [[nodiscard]] bool IsTexture(std::uint32_t texture);
    void GenerateMipmap(std::uint32_t target);
    void SetVertexAttributeEnabled(std::uint32_t index, bool enabled);
    void VertexAttributePointer(std::uint32_t index, std::int32_t size,
                                std::uint32_t type, bool normalized,
                                std::int32_t stride, std::uint32_t offset);
    void Uniform1f(std::int32_t location, float value);
    void Uniform1i(std::int32_t location, std::int32_t value);
    void Uniform4f(std::int32_t location, float x, float y, float z, float w);
    void UniformFloats(std::int32_t location, std::int32_t count,
                       std::uint32_t components,
                       std::span<const float> values);
    void UniformIntegers(std::int32_t location, std::int32_t count,
                         std::uint32_t components,
                         std::span<const std::int32_t> values);
    void UniformMatrix3(std::int32_t location, std::int32_t count,
                        bool transpose, std::span<const float> values);
    void UniformMatrix2(std::int32_t location, std::int32_t count,
                        bool transpose, std::span<const float> values);
    void UniformMatrix4(std::int32_t location, std::int32_t count,
                        bool transpose, std::span<const float> values);
    [[nodiscard]] std::vector<float> GetUniformFloats(
        std::uint32_t program, std::int32_t location, std::size_t count);
    [[nodiscard]] std::vector<std::int32_t> GetUniformIntegers(
        std::uint32_t program, std::int32_t location, std::size_t count);
    [[nodiscard]] std::vector<float> GetVertexAttributeFloats(
        std::uint32_t index, std::uint32_t parameter, std::size_t count);
    [[nodiscard]] std::vector<std::int32_t> GetVertexAttributeIntegers(
        std::uint32_t index, std::uint32_t parameter, std::size_t count);
    void VertexAttribute4f(std::uint32_t index, float x, float y,
                           float z, float w);
    void SetCapability(std::uint32_t capability, bool enabled);
    void BlendColor(float red, float green, float blue, float alpha);
    void BlendEquation(std::uint32_t mode);
    void BlendEquationSeparate(std::uint32_t rgb, std::uint32_t alpha);
    void BlendFunction(std::uint32_t source, std::uint32_t destination);
    void BlendFunctionSeparate(std::uint32_t source_rgb,
                               std::uint32_t destination_rgb,
                               std::uint32_t source_alpha,
                               std::uint32_t destination_alpha);
    void ColorMask(bool red, bool green, bool blue, bool alpha);
    void ClearStencil(std::int32_t value);
    void CullFace(std::uint32_t mode);
    void DepthFunction(std::uint32_t function);
    void DepthMask(bool enabled);
    void DepthRange(float near_value, float far_value);
    void Finish();
    void FrontFace(std::uint32_t mode);
    void Hint(std::uint32_t target, std::uint32_t mode);
    void LineWidth(float width);
    void PolygonOffset(float factor, float units);
    void SampleCoverage(float value, bool invert);
    void StencilFunction(std::uint32_t function, std::int32_t reference,
                         std::uint32_t mask);
    void StencilFunctionSeparate(std::uint32_t face, std::uint32_t function,
                                 std::int32_t reference, std::uint32_t mask);
    void StencilMask(std::uint32_t mask);
    void StencilMaskSeparate(std::uint32_t face, std::uint32_t mask);
    void StencilOperation(std::uint32_t stencil_fail,
                          std::uint32_t depth_fail,
                          std::uint32_t depth_pass);
    void StencilOperationSeparate(std::uint32_t face,
                                  std::uint32_t stencil_fail,
                                  std::uint32_t depth_fail,
                                  std::uint32_t depth_pass);
    void Flush();
    void ValidateCompressedTextureFormat(std::uint32_t format);
    [[nodiscard]] const CompressedTextureCapabilities& TextureCapabilities();
    [[nodiscard]] std::vector<std::int32_t> CompressedTextureFormats();
    [[nodiscard]] std::vector<std::int32_t> GetIntegers(
        std::uint32_t parameter, std::size_t count);
    [[nodiscard]] std::vector<std::uint8_t> GetBooleans(
        std::uint32_t parameter, std::size_t count);
    [[nodiscard]] std::vector<float> GetFloats(std::uint32_t parameter,
                                               std::size_t count);
    [[nodiscard]] std::string GetString(std::uint32_t parameter);
    [[nodiscard]] std::uint32_t GetError();
    void DrawArrays(std::uint32_t mode, std::int32_t first,
                    std::int32_t count);
    void DrawElements(std::uint32_t mode, std::int32_t count,
                      std::uint32_t type, std::uint32_t offset);
    void ReadPixels(std::int32_t x, std::int32_t y,
                    std::int32_t width, std::int32_t height,
                    std::uint32_t format, std::uint32_t type,
                    std::span<std::byte> output);
    void ReadRgba8(std::vector<std::uint8_t>& output);

    // Read source for one presentation readback. An RGB565 default read
    // surface is first converted to a private RGBA8 framebuffer on the GPU
    // and bound for reading, so the RGBA8 read is a straight copy rather than
    // a per-pixel conversion on the CPU. Other sources are left as bound.
    // The scope restores the read binding; the context must stay current.
    class PresentationReadScope final {
    public:
        explicit PresentationReadScope(AngleFrame& frame);
        ~PresentationReadScope();
        PresentationReadScope(const PresentationReadScope&) = delete;
        PresentationReadScope& operator=(const PresentationReadScope&) = delete;

        [[nodiscard]] bool Converted() const noexcept { return converted_; }

    private:
        bool converted_{};
    };
    [[nodiscard]] std::uint32_t InvokeGles3Scalar(
        std::uint16_t function_id, std::span<const std::uint32_t> arguments);
    void InvokeGles3Names(std::uint16_t function_id,
                          std::span<std::uint32_t> names);
    void InvokeGles3Words(std::uint16_t function_id,
                          std::span<const std::uint32_t> arguments,
                          std::span<std::uint32_t> words);
    [[nodiscard]] std::string GetStringIndexed(std::uint32_t name,
                                                std::uint32_t index);
    [[nodiscard]] std::int32_t GetFragDataLocation(
        std::uint32_t program, std::string_view name);
    [[nodiscard]] std::uint32_t GetUniformBlockIndex(
        std::uint32_t program, std::string_view name);
    [[nodiscard]] std::size_t StateQueryCount(std::uint32_t pname);
    [[nodiscard]] std::vector<std::int64_t> GetGles3Integer64(
        std::uint16_t function_id, std::span<const std::uint32_t> arguments,
        std::size_t count);
    void InvokeGles3Bytes(std::uint16_t function_id,
                          std::span<const std::uint32_t> arguments,
                          std::span<const std::byte> bytes);
    [[nodiscard]] std::uintptr_t FenceSync(std::uint32_t condition,
                                            std::uint32_t flags);
    void DeleteSync(std::uintptr_t sync);
    [[nodiscard]] bool IsSync(std::uintptr_t sync);
    [[nodiscard]] std::uint32_t ClientWaitSync(std::uintptr_t sync,
                                                std::uint32_t flags,
                                                std::uint64_t timeout);
    void WaitSync(std::uintptr_t sync, std::uint32_t flags,
                  std::uint64_t timeout);
    [[nodiscard]] std::vector<std::int32_t> GetSyncValues(
        std::uintptr_t sync, std::uint32_t pname, std::int32_t buffer_size,
        std::int32_t& length);
    void InvokeGles3Offset(std::uint16_t function_id,
                           std::span<const std::uint32_t> arguments);
    [[nodiscard]] std::string GetActiveUniformBlockName(
        std::uint32_t program, std::uint32_t index, std::int32_t buffer_size);
    [[nodiscard]] std::vector<std::int32_t> GetActiveUniformValues(
        std::uint32_t program, std::span<const std::uint32_t> indices,
        std::uint32_t pname);
    [[nodiscard]] std::vector<std::byte> GetProgramBinary(
        std::uint32_t program, std::int32_t buffer_size,
        std::int32_t& length, std::uint32_t& format);
    [[nodiscard]] AngleActiveVariable GetTransformFeedbackVarying(
        std::uint32_t program, std::uint32_t index);
    [[nodiscard]] std::vector<std::uint32_t> GetUniformIndices(
        std::uint32_t program, std::span<const std::string> names);
    [[nodiscard]] std::vector<std::uint32_t> GetUniformUnsigned(
        std::uint32_t program, std::int32_t location, std::size_t count);
    void TransformFeedbackVaryings(std::uint32_t program,
        std::span<const std::string> names, std::uint32_t buffer_mode);
    void TextureImage3D(std::uint16_t function_id,
        std::span<const std::uint32_t> arguments,
        std::optional<std::span<const std::byte>> pixels);
    [[nodiscard]] std::byte* MapBufferRange(std::uint32_t target,
        std::int32_t offset, std::int32_t length, std::uint32_t access);
    [[nodiscard]] std::byte* MapBufferRangeCompat(std::uint32_t target,
        std::int32_t offset, std::int32_t length, std::uint32_t access);
    void FlushMappedBufferRangeCompat(std::uint32_t target,
        std::int32_t offset, std::int32_t length);
    [[nodiscard]] bool UnmapBuffer(std::uint32_t target);
    [[nodiscard]] std::uint32_t BoundBuffer(std::uint32_t target);
    [[nodiscard]] std::vector<std::uint8_t> ReadRgba8();
    [[nodiscard]] AngleFrameInfo Info() const noexcept;

private:
    AngleFrame(std::unique_ptr<EglApi> api, EglLifecycle lifecycle, std::uint32_t width, std::uint32_t height,
               CompressedTexturePolicy textures, const ShareContext& share);
    void DefineDxt1Level(std::uint32_t target, std::int32_t level, std::uint32_t format, bool storage = false);
    void UpdateTextureSwizzle(std::uint32_t target, std::uint32_t parameter, std::int32_t level = 0,
                              std::uint32_t format = 0, bool storage = false);
    [[nodiscard]] bool ReplacesAlpha(std::uint32_t target, std::uint32_t parameter) const;
    std::shared_ptr<Dxt1Swizzles> dxt1_swizzles_;

    struct Dxt1Levels {
        std::uint32_t rgb{}, rgba{};
    };

    struct Dxt1Texture {
        Dxt1Levels levels;
        std::unique_ptr<std::array<Dxt1Levels, 6>> faces;
        bool mixed{}, mixed_faces{};
        std::uint8_t alpha_mask{};
    };

    struct Dxt1DrawScope {
        struct Binding {
            std::uint32_t unit, target, name;
        };

        std::vector<Binding> bindings;
        std::uint32_t active{};
        std::array<std::uint32_t, 3> empty{};
        ~Dxt1DrawScope();
    };

    [[nodiscard]] std::unique_ptr<Dxt1DrawScope> CheckDxt1Samplers() const;
    void InitDxt1Swizzles(const ShareContext& share);
    void DeleteDxt1Levels(std::span<const std::uint32_t> names);
    std::array<Dxt1Texture, 3> default_dxt1_{};
    std::uint32_t highest_texture_unit_{};
    bool vulkan_bc1_rgba_{};
    [[nodiscard]] std::uint32_t NativeCompressedFormat(std::uint32_t format) const;
    [[nodiscard]] bool NeedsDxtDecode(std::uint32_t target, std::uint32_t format);
    void UploadDxt(std::uint32_t target, std::int32_t level, std::uint32_t format, std::int32_t width,
                   std::int32_t height, std::int32_t layers, std::int32_t border, std::span<const std::byte> bytes,
                   bool sub, std::int32_t x = 0, std::int32_t y = 0, std::int32_t z = 0);
    void RequireNoError(const char* operation) const;
    void BindPackedDefault(EglHandle draw_image, EglHandle read_image, EglHandle draw_depth, EglHandle read_depth);
    std::uint32_t ResolveFramebuffer(std::uint32_t target, std::uint32_t guest, bool create);
    std::int32_t GuestFramebufferBinding(std::int32_t native) const;
    bool IsDefaultFramebufferTarget(std::uint32_t target) const;

    std::unique_ptr<EglApi> api_;
    EglLifecycle lifecycle_;
    CompressedTexturePolicy texture_policy_;
    std::optional<CompressedTextureCapabilities> texture_capabilities_;
    std::uint32_t width_{};
    std::uint32_t height_{};
    std::uint64_t clear_count_{};
    std::uint64_t readback_count_{};
    std::uint64_t shader_compile_count_{};
    std::uint64_t program_link_count_{};
    void BindMultisampleDefault(const std::shared_ptr<EglSurfaceResources>& draw);
    void ResolveMultisampleForRead();
    bool ConvertPresentationSource();

    struct MultisampleTarget final {
        std::weak_ptr<EglSurfaceResources> surface;
        std::uint32_t framebuffer{};
    };

    // Guest framebuffer 0 is a private FBO, so framebuffer names are mapped.
    bool private_default_{};
    bool packed_default_{};
    std::uint32_t multisample_samples_{};
    EglColorFormat color_format_{EglColorFormat::rgba8888};
    std::int32_t depth_bits_{}, stencil_bits_{};
    std::vector<MultisampleTarget> multisample_targets_;
    std::uint32_t multisample_framebuffer_{};
    std::array<std::uint32_t,2> packed_framebuffers_{};
    std::array<std::uint32_t,2> guest_framebuffer_bindings_{};
    std::unordered_map<std::uint32_t,std::uint32_t> framebuffer_names_;
    std::uint32_t next_framebuffer_name_{1};
    // Private RGBA8 conversion target for RGB565 presentation readback.
    std::uint32_t presentation_framebuffer_{};
    std::uint32_t presentation_width_{}, presentation_height_{};
    bool presentation_conversion_unavailable_{};
};

}  // namespace ogplay::gles
