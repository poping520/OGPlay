#pragma once

#include <cstdint>
#include <mutex>
#include <stdexcept>

#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/generated/gles1_catalog.h"
#include "ogplay/gles/generated/gles1_extensions_catalog.h"
#include "runtime/boundary/services/gles_api19.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/core/boundary_binding.h"
#include "runtime/boundary/modules/gles1/gles1_support.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/modules/gles1/gles1_fixed.h"
#include "runtime/boundary/modules/gles1/gles1_bounds_exports.h"
#include "runtime/boundary/services/graphics_boundary_context.h"

namespace ogplay::runtime {

class Gles1Module final {
public:
    Gles1Module(BoundaryCallServices& calls,
                GraphicsBoundaryContext& graphics,
                detail::AndroidBoundaryGles1State& core_state,
                detail::AndroidBoundaryGles1LegacyState& legacy_state,
                detail::AndroidBoundaryGles1DrawState& draw_state,
                gles::GlesDispatchTable& core_dispatch,
                gles::GlesDispatchTable& extension_dispatch) noexcept
        : calls_(calls), graphics_(graphics), core_state_(core_state),
          legacy_state_(legacy_state), draw_state_(draw_state),
          core_dispatch_(core_dispatch),
          extension_dispatch_(extension_dispatch) {}

    [[nodiscard]] BoundaryCallServices& CallServices() noexcept { return calls_; }

#define OGPLAY_DECLARE_GLES1_BOUNDS(name, id, count, method)                   \
    std::uint32_t method(const A32CallFrame& call);
    OGPLAY_GLES1_BOUNDS_EXPORTS(OGPLAY_DECLARE_GLES1_BOUNDS)
#undef OGPLAY_DECLARE_GLES1_BOUNDS

    template <gles::GlesApi Api, gles::GlesThunkId Id>
    std::uint32_t Invoke(const A32CallFrame& call) {
        if constexpr (Api == gles::GlesApi::gles1_extensions) {
            constexpr auto function = gles::generated::gles1_extensions::kFunctions[Id];
            constexpr auto alias = GlesCoreAlias(function.name, gles::generated::gles1::kFunctions);
            if constexpr (alias != kNoGlesAlias) {
                static_assert(function.abi_word_count == gles::generated::gles1::kFunctions[alias].abi_word_count);
                return Invoke<gles::GlesApi::gles1, alias>(call);
            } else if constexpr (Id >= 22U) {
                return Api19Extension(call, function.name);
            } else {
                return InvokeBound<Api, Id>(call);
            }
        } else {
            return InvokeBound<Api, Id>(call);
        }
    }

private:
    template <gles::GlesApi Api, gles::GlesThunkId Id>
    std::uint32_t InvokeBound(const A32CallFrame& call) {
        const GraphicsBoundaryContext::GlesExecutionScope execution(graphics_, call);
        graphics_.ActivateCurrentContext();
        constexpr bool draw_call = Api == gles::GlesApi::gles1 &&
                                   (Id == 35U || Id == 36U);
        const auto symbol = gles::DescribeGlesFunction(Api, Id).name;
        try {
            if (symbol == "glBindBuffer") GuardGuestBufferBinding(calls_, call, symbol, call.Argument(1));
            if (symbol == "glCompressedTexImage2D")
                WarnUnpublishedCompressedTexture(graphics_.RequireFrame(symbol), call.Argument(2), graphics_.logger);
            if constexpr (Api == gles::GlesApi::gles1 && Id == 51U)
                return InvokeBufferParameter(call, graphics_, calls_);
            if constexpr (Api == gles::GlesApi::gles1 && Id == 63U) {
                if (graphics_.CurrentFrame(symbol) == nullptr) return 0U;
            }
            if constexpr (draw_call) {
                if (graphics_.gl_context.SelectDrawRenderer(
                        draw_state_
                            .Array(detail::kGles1VertexArray, 0x84C0U).enabled,
                        graphics_.gles_dispatch.HasEnabledVertexAttribute()) ==
                    GuestGlRenderer::programmable) {
                    const auto result = graphics_.gles_dispatch.Dispatch(
                        Id == 35U ? 40U : 41U, call,
                        graphics_.CurrentFrame(symbol));
                    if (!result.has_value()) {
                        throw std::logic_error(
                            "selected programmable draw has no GLES2 handler");
                    }
                    graphics_.frames.RecordDraw();
                    return *result;
                }
            }
            auto& dispatch = Api == gles::GlesApi::gles1
                                 ? core_dispatch_ : extension_dispatch_;
            if constexpr (!draw_call) {
                return dispatch.Invoke(Id, call.Arguments(), call.ThreadId());
            }
            graphics_.gl_context.Native().BeginFixedDraw();
            try {
                auto& frame = graphics_.RequireFrame(symbol);
                if (frame.ClientVersion() >= 3) {
                    auto& state = graphics_.gl_context.Programmable();
                    if (state.fixed_vertex_array == 0U) {
                        std::array<std::uint32_t, 1> names{};
                        frame.InvokeGles3Names(34U, names); state.fixed_vertex_array = names[0];
                    }
                    const std::array args{state.fixed_vertex_array};
                    static_cast<void>(frame.InvokeGles3Scalar(6U, args));
                }
                const auto result = dispatch.Invoke(
                    Id, call.Arguments(), call.ThreadId());
                graphics_.gles_dispatch.RestoreNativeState(
                    graphics_.RequireFrame(symbol));
                graphics_.gl_context.Native().EndFixedDraw();
                return result;
            } catch (...) {
                try {
                    graphics_.gles_dispatch.RestoreNativeState(
                        graphics_.RequireFrame(symbol));
                    graphics_.gl_context.Native().EndFixedDraw();
                } catch (...) {
                    graphics_.gl_context.Native().Reset();
                }
                throw;
            }
        } catch (const gles::GlesApiError& error) {
            graphics_.SetGuestError(call, error.Code());
            return 0U;
        } catch (const std::invalid_argument&) {
            // A driver reports invalid enums through the per-context error
            // latch and keeps running; only host-side contract breaches stay
            // fatal here.
            graphics_.SetGuestError(call, 0x0500U);
            return 0U;
        }
    }

private:
    std::uint32_t Api19Extension(const A32CallFrame& call, std::string_view symbol);
    std::uint32_t InvokeBounds(const A32CallFrame& call, std::uint32_t array,
                               std::uint32_t client_texture,
                               std::int32_t size, std::uint32_t type,
                               std::int32_t stride, std::uint32_t pointer,
                               std::int32_t count,
                               std::string_view operation);

    BoundaryCallServices& calls_;
    GraphicsBoundaryContext& graphics_;
    detail::AndroidBoundaryGles1State& core_state_;
    detail::AndroidBoundaryGles1LegacyState& legacy_state_;
    detail::AndroidBoundaryGles1DrawState& draw_state_;
    gles::GlesDispatchTable& core_dispatch_;
    gles::GlesDispatchTable& extension_dispatch_;
};

}  // namespace ogplay::runtime
