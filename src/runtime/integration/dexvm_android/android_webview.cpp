#include "catalog.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/runtime/net/guest_network.h"

#include <array>
#include <cstring>
#include <map>

namespace ogplay::runtime::android_intrinsics {
Decl Declare_org_ogplay_webview_HostWebEngine_Natives(const Context& context) {
    struct Owners {
        bool registered{};
        std::map<std::uint32_t, std::unique_ptr<hal::WebContent>> views;
    };

    auto owners = std::make_shared<Owners>();
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/webview/HostWebEngine;");
    builder.MergesBootClass();
    const auto text = [](dx::IntrinsicContext& c, std::size_t n) {
        return c.arguments[n].ref.IsValid() ? c.vm.StringUtf8(c.arguments[n].ref) : std::string{};
    };
    const auto view = [owners](dx::IntrinsicContext& c) -> hal::WebContent& {
        const auto it = owners->views.find(c.receiver.Value());
        if (it == owners->views.end())
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "WebView engine destroyed"};
        return *it->second;
    };
    const auto bind = [&builder](const char* name, const char* signature, auto fn) {
        builder.DirectMethod(name, signature, fn, dx::kAccPrivate | dx::kAccNative);
    };
    bind("nativeCreate", "()Z", [owners, context](dx::IntrinsicContext& c) {
        if (!context->host_webview_enabled) return dx::VmValue::Int(0);
        if (!owners->registered) {
            c.vm.RegisterIntrinsicStateTable({"android.web-content",
                                              {},
                                              [owners](dx::VmObjectRef owner) { owners->views.erase(owner.Value()); },
                                              {}});
            owners->registered = true;
        }
        auto engine = hal::CreateWebContent(context->network && context->network->Mode() == net::NetworkMode::online);
        if (!engine) return dx::VmValue::Int(0);
        owners->views[c.receiver.Value()] = std::move(engine);
        return dx::VmValue::Int(1);
    });
    bind("nativeDestroy", "()V", [owners](dx::IntrinsicContext& c) {
        owners->views.erase(c.receiver.Value());
        return dx::VmValue::Void();
    });
    bind("nativeLoad", "(Ljava/lang/String;Ljava/lang/String;[B)V", [view, text](dx::IntrinsicContext& c) {
        std::optional<std::vector<std::byte>> post;
        if (c.arguments[2].ref.IsValid()) {
            auto bytes = c.vm.Model().PrimitiveArrayBytes(c.arguments[2].ref);
            post.emplace(bytes.begin(), bytes.end());
        }
        view(c).Load(text(c, 0), text(c, 1), std::move(post));
        return dx::VmValue::Void();
    });
    bind("nativeLoadData", "(Ljava/lang/String;[BLjava/lang/String;)V", [view, text](dx::IntrinsicContext& c) {
        auto data = c.vm.Model().PrimitiveArrayBytes(c.arguments[1].ref);
        view(c).LoadData(text(c, 0), std::vector<std::byte>(data.begin(), data.end()), text(c, 2), "UTF-8");
        return dx::VmValue::Void();
    });
    bind("nativeConfigure", "(IIFZZLjava/lang/String;Ljava/lang/String;)V", [view, text](dx::IntrinsicContext& c) {
        view(c).Configure(c.arguments[0].AsInt(), c.arguments[1].AsInt(), c.arguments[2].AsFloat(),
                          c.arguments[3].AsInt() != 0, c.arguments[4].AsInt() != 0, text(c, 5), text(c, 6));
        return dx::VmValue::Void();
    });
    bind("nativeScript", "(Ljava/lang/String;Ljava/lang/String;)V", [view, text](dx::IntrinsicContext& c) {
        view(c).Script(text(c, 0), text(c, 1));
        return dx::VmValue::Void();
    });
    bind("nativeStop", "()V", [view](dx::IntrinsicContext& c) {
        view(c).Stop();
        return dx::VmValue::Void();
    });
    bind("nativePointer", "(IFF)V", [view](dx::IntrinsicContext& c) {
        view(c).Pointer(c.arguments[0].AsInt(), c.arguments[1].AsFloat(), c.arguments[2].AsFloat());
        return dx::VmValue::Void();
    });
    bind("nativeFocus", "(Z)V", [view](dx::IntrinsicContext& c) {
        view(c).Focus(c.arguments[0].AsInt() != 0);
        return dx::VmValue::Void();
    });
    bind("nativeDecision", "(Ljava/lang/String;Z)V", [view, text](dx::IntrinsicContext& c) {
        view(c).NavigationDecision(text(c, 0), c.arguments[1].AsInt() != 0);
        return dx::VmValue::Void();
    });
    bind("nativeResource", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[B)V",
         [view, text](dx::IntrinsicContext& c) {
             std::optional<std::vector<std::byte>> bytes;
             if (c.arguments[3].ref.IsValid()) {
                 auto data = c.vm.Model().PrimitiveArrayBytes(c.arguments[3].ref);
                 bytes.emplace(data.begin(), data.end());
             }
             view(c).Resource(text(c, 0), text(c, 1), text(c, 2), std::move(bytes));
             return dx::VmValue::Void();
         });
    bind("nativePoll", "()[Ljava/lang/String;", [view](dx::IntrinsicContext& c) {
        hal::PumpWebContentEvents();
        auto event = view(c).Poll();
        if (!event) return dx::VmValue::Ref(dx::VmObjectRef{});
        const auto out = c.vm.Model().NewObjectArray(c.vm.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                     c.vm.Linker().ResolveDescriptor("Ljava/lang/String;"), 4);
        const std::array references{out};
        auto roots = c.vm.ProtectReferences(references);
        const std::string* values[] = {&event->type, &event->id, &event->value, &event->detail};
        for (JniSize i = 0; i < 4; ++i)
            c.vm.Model().SetObjectElement(out, i, c.vm.NewStringUtf8(*values[i]));
        return dx::VmValue::Ref(out);
    });
    bind("nativePixels", "()[I", [view](dx::IntrinsicContext& c) {
        auto frame = view(c).TakeFrame();
        if (!frame) return dx::VmValue::Ref(dx::VmObjectRef{});
        auto out = c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[I"), JniPrimitiveKind::integer,
                                                  static_cast<JniSize>(frame->argb.size() + 2));
        auto bytes = c.vm.Model().PrimitiveArrayBytes(out);
        std::memcpy(bytes.data(), &frame->width, 4);
        std::memcpy(bytes.data() + 4, &frame->height, 4);
        std::memcpy(bytes.data() + 8, frame->argb.data(), frame->argb.size() * 4);
        return dx::VmValue::Ref(out);
    });
    return std::move(builder).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
