#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/gles/gles_transfer_state.h"

namespace ogplay::gles {
class AngleFrame;
struct EglContextTrace;
using GlesThunkId = std::uint16_t;
}

namespace ogplay::memory {
class AddressSpace;
}

namespace ogplay::base {
class Logger;
}

namespace ogplay::runtime {

// The context's complete list: compressed texture extensions come from its
// frozen capabilities, the others from the native extension string below.
[[nodiscard]] std::vector<std::string_view> GuestGlesExtensions(gles::AngleFrame& frame);
// Only the extensions that depend on the native extension string.
[[nodiscard]] std::vector<std::string_view> GuestGlesExtensions(std::string_view native_extensions);
void LogCompressedTextureCapabilities(gles::AngleFrame& frame, base::Logger* logger);
// The guest only sees GL_INVALID_ENUM; name the rejected format once per context.
void WarnUnpublishedCompressedTexture(gles::AngleFrame& frame, std::uint32_t format, base::Logger* logger);
[[nodiscard]] gles::EglContextTrace EglContextLogging(base::Logger* logger, std::string_view purpose) noexcept;

// GL_VENDOR / GL_RENDERER the guest reads (device preset); empty keeps ANGLE's value.
struct GuestGlIdentity final {
    std::string vendor, renderer;
};

// The guest-visible glGetString value for VENDOR, RENDERER, VERSION and
// SHADING_LANGUAGE_VERSION: identity strings replace the backend's, and the
// version strings drop ANGLE's " (ANGLE ...)" suffix while keeping the context
// version. Other names return the backend string unchanged.
[[nodiscard]] std::string GuestGlString(gles::AngleFrame& frame, std::uint32_t parameter,
                                        const GuestGlIdentity& identity);

class GuestGlContext;
class BufferMappingService;
class A32CallFrame;

class AndroidBoundaryGles final {
public:
    explicit AndroidBoundaryGles(memory::AddressSpace& address_space);
    AndroidBoundaryGles(memory::AddressSpace& address_space,
                        GuestGlContext& context);
    ~AndroidBoundaryGles();
    AndroidBoundaryGles(const AndroidBoundaryGles&) = delete;
    AndroidBoundaryGles& operator=(const AndroidBoundaryGles&) = delete;

    [[nodiscard]] std::optional<std::uint32_t> Dispatch(
        std::string_view symbol, const A32CallFrame& call,
        gles::AngleFrame* frame);
    [[nodiscard]] std::optional<std::uint32_t> Dispatch(
        gles::GlesThunkId function_id,
        const A32CallFrame& call, gles::AngleFrame* frame);
    [[nodiscard]] bool HasEnabledVertexAttribute() const noexcept;
    void SetBufferMappings(BufferMappingService& mappings) noexcept;
    void SetGuestGlIdentity(GuestGlIdentity identity);
    void SetVertexAttributeValue(std::uint32_t index,
                                 std::array<float, 4> value);
    [[nodiscard]] std::int32_t VertexAttributeParameter(
        std::uint32_t index, std::uint32_t parameter) const;
    [[nodiscard]] std::uint32_t VertexAttributePointerIdentity(
        std::uint32_t index) const;
    [[nodiscard]] gles::GlesTransferStateSnapshot TransferState() const noexcept;
    void RestoreNativeState(gles::AngleFrame& frame);
    void Reset() noexcept;

private:
    class Impl;
    std::unique_ptr<GuestGlContext> owned_context_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime
