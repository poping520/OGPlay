#include "catalog.h"
#include "rom_input.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/webview/proxy.h"

#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <future>

namespace ogplay::runtime::android_intrinsics {
Decl Declare_org_ogplay_webview_HostWebEngine_Natives(const Context& context) {
    struct Owners {
        std::mutex mutex;
        std::shared_ptr<hal::WebContentStorage> storage;
        std::shared_ptr<webview::Proxy> proxy;
        std::map<std::uint32_t, std::shared_ptr<webview::ProxyView>> proxy_views;

        void Erase(std::uint32_t owner) {
            proxy_views.erase(owner);
            views.erase(owner);
            callbacks.erase(owner);
            // An environment's proxy arguments are immutable on Windows. The
            // shared store and proxy therefore live together until VM teardown.
        }

        struct Callback {
            dx::VmObjectRef runnable;
            std::uint64_t generation;
        };

        std::map<std::uint32_t, Callback> callbacks;
        std::uint64_t sequence{};
        bool registered{};
        std::map<std::uint32_t, std::shared_ptr<hal::WebContent>> views;
    };

    auto owners = std::make_shared<Owners>();
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/webview/HostWebEngine;");
    builder.MergesBootClass();
    const auto text = [](dx::IntrinsicContext& c, std::size_t n) {
        return c.arguments[n].ref.IsValid() ? c.vm.StringUtf8(c.arguments[n].ref) : std::string{};
    };
    const auto view = [owners](dx::IntrinsicContext& c) -> std::shared_ptr<hal::WebContent> {
        std::lock_guard lock(owners->mutex);
        const auto it = owners->views.find(c.receiver.Value());
        if (it == owners->views.end())
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "WebView engine destroyed"};
        return it->second;
    };
    const auto live_view = [owners](dx::IntrinsicContext& c) -> std::shared_ptr<hal::WebContent> {
        std::lock_guard lock(owners->mutex);
        const auto it = owners->views.find(c.receiver.Value());
        return it == owners->views.end() ? nullptr : it->second;
    };
    const auto storage = [owners, context]() {
        std::lock_guard lock(owners->mutex);
        if (context->host_webview_enabled && hal::WebContentProxySupported() && context->network && !owners->proxy)
            owners->proxy = std::make_shared<webview::Proxy>(*context->network);
        if (!owners->storage && context->host_webview_enabled)
            owners->storage =
                hal::CreateWebContentStorage(context->vfs ? context->vfs->SandboxDirectory().string() : "",
                                             owners->proxy ? owners->proxy->Configuration() : hal::WebContentProxy{});
        return owners->storage;
    };
    builder.StaticMethod(
        "nativeNetworkAvailable", "()Z",
        [context](dx::IntrinsicContext&) {
            return dx::VmValue::Int(context->network && context->network->Mode() == net::NetworkMode::online);
        },
        dx::kAccStatic | dx::kAccNative);
    builder.StaticMethod(
        "nativeStorage", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
        [storage, text](dx::IntrinsicContext& c) {
            const auto store = storage();
            if (!store) return dx::VmValue::Ref(dx::VmObjectRef{});
            auto promise = std::make_shared<std::promise<std::string>>();
            auto future = promise->get_future();
            store->Command(text(c, 0), text(c, 1), text(c, 2),
                           [promise](std::string result) { promise->set_value(std::move(result)); });
            auto& execution = c.vm.ExecutionLock();
            const auto depth = execution.ReleaseForBlocking();
            while (future.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
                if (c.vm.Threads().ShuttingDown()) {
                    execution.ReacquireAfterBlocking(depth);
                    throw dx::DexVmError(dx::DexVmErrorReason::thread_stopped, "WebView storage query cancelled");
                }
                hal::PumpWebContentEvents();  // Only pumps in a standalone main-thread VM fixture.
            }
            execution.ReacquireAfterBlocking(depth);
            return dx::VmValue::Ref(c.vm.NewStringUtf8(future.get()));
        },
        dx::kAccStatic | dx::kAccNative);
    const auto bind = [&builder](const char* name, const char* signature, auto fn) {
        builder.DirectMethod(name, signature, fn, dx::kAccPrivate | dx::kAccNative);
    };
    bind("nativeCreate", "(Ljava/lang/Runnable;Z)Z", [owners, context, storage](dx::IntrinsicContext& c) {
        if (!context->host_webview_enabled) return dx::VmValue::Int(0);
        auto data = storage();
        std::unique_lock lock(owners->mutex);
        if (c.arguments[1].AsInt())
            data = hal::CreateWebContentStorage({}, owners->proxy ? owners->proxy->Configuration()
                                                                  : hal::WebContentProxy{});
        if (!owners->registered) {
            c.vm.RegisterIntrinsicStateTable({"android.web-content",
                                              [owners](dx::VmObjectRef owner, const dx::VmRootVisitor& visit) {
                                                  std::lock_guard trace_lock(owners->mutex);
                                                  const auto it = owners->callbacks.find(owner.Value());
                                                  if (it != owners->callbacks.end()) visit(it->second.runnable);
                                              },
                                              [owners](dx::VmObjectRef owner) {
                                                  std::lock_guard sweep_lock(owners->mutex);
                                                  owners->Erase(owner.Value());
                                              },
                                              {},
                                              [owners](const dx::VmRootVisitor& visit) {
                                                  std::lock_guard owners_lock(owners->mutex);
                                                  const auto each = [&](const auto& states) {
                                                      for (const auto& [owner, state] : states)
                                                          visit(dx::VmObjectRef(owner));
                                                  };
                                                  each(owners->callbacks);
                                                  each(owners->views);
                                                  each(owners->proxy_views);
                                              }});
            context->dispatch_web_content_event = [weak = std::weak_ptr<Owners>(owners)](dx::Interpreter& vm,
                                                                                         std::uint64_t generation) {
                dx::VmObjectRef runnable;
                if (auto current = weak.lock()) {
                    std::lock_guard callback_lock(current->mutex);
                    for (const auto& [_, callback] : current->callbacks)
                        if (callback.generation == generation) {
                            runnable = callback.runnable;
                            break;
                        }
                }
                if (!runnable.IsValid())
                    return dx::VmCallOutcome{dx::VmValue::Void(), dx::VmObjectRef{}, dx::DexClassId{}, {}, {}};
                const auto type = vm.Model().ObjectClass(runnable);
                const auto index = vm.Linker().FindVtableIndex(type, "run", "()V");
                if (!index) throw std::logic_error("WebContent Runnable is not linked");
                return vm.Call(vm.Linker().Class(type).vtable[*index], std::array{dx::VmValue::Ref(runnable)});
            };
            context->stop_web_content = [weak = std::weak_ptr<Owners>(owners)] {
                if (auto current = weak.lock()) {
                    std::lock_guard lock(current->mutex);
                    for (auto& [_, channel] : current->proxy_views)
                        channel->Cancel();
                    current->proxy_views.clear();
                    current->proxy.reset();
                    current->views.clear();
                    current->storage.reset();
                    current->callbacks.clear();
                }
            };
            owners->registered = true;
        }
        if (hal::WebContentProxySupported() && context->network && !owners->proxy)
            owners->proxy = std::make_shared<webview::Proxy>(*context->network);
        const auto proxy = owners->proxy;
        lock.unlock();
        auto& execution = c.vm.ExecutionLock();
        const auto depth = execution.ReleaseForBlocking();
        std::unique_ptr<hal::WebContent> engine;
        try {
            engine = hal::CreateWebContent(context->network && context->network->Mode() == net::NetworkMode::online,
                                           data, proxy ? proxy->Configuration() : hal::WebContentProxy{});
        } catch (...) {
            execution.ReacquireAfterBlocking(depth);
            throw;
        }
        execution.ReacquireAfterBlocking(depth);
        lock.lock();
        if (!engine) {
#if defined(__ANDROID__)
            if (!data) RecordUiDegraded(c.vm, "WebView.temporaryProfileUnavailable");
#endif
            return dx::VmValue::Int(0);
        }
        const auto looper = RegisterCurrentRomLooper(c.vm, context);
        const auto runnable = c.arguments[0].ref;  // WeakReference-backed Runnable, never owns the engine.
        const auto generation = ++owners->sequence;
        owners->callbacks[c.receiver.Value()] = {runnable, generation};
        auto wake = [weak = std::weak_ptr<DexVmAndroidContext>(context), looper, generation] {
            const auto current = weak.lock();
            if (!current) return;
            {
                std::lock_guard scheduler_lock(current->scheduler_mutex);
                if (current->scheduler_shutdown || current->process_stopping) return;
                DexVmAndroidContext::ScheduledWork work;
                work.deadline_millis = current->UptimeMillis();
                work.sequence = current->next_scheduler_sequence++;
                work.kind = DexVmAndroidContext::ScheduledWorkKind::web_content_event;
                work.looper = looper;
                work.generation = generation;
                current->scheduled_work.push_back(work);
            }
            NotifyAndroidScheduler(*current);
        };
        engine->SetEventWake(wake);
        if (owners->proxy) {
            auto channel = owners->proxy->AddView();
            channel->SetWake(wake);
            owners->proxy_views[c.receiver.Value()] = std::move(channel);
        }
        owners->views[c.receiver.Value()] = std::move(engine);
        return dx::VmValue::Int(1);
    });
    bind("nativeDestroy", "()V", [owners](dx::IntrinsicContext& c) {
        std::lock_guard lock(owners->mutex);
        owners->Erase(c.receiver.Value());
        return dx::VmValue::Void();
    });
    const auto channel = [owners](dx::IntrinsicContext& c) -> std::shared_ptr<webview::ProxyView> {
        std::lock_guard lock(owners->mutex);
        auto found = owners->proxy_views.find(c.receiver.Value());
        return found == owners->proxy_views.end() ? nullptr : found->second;
    };
    bind("nativeLoad", "(Ljava/lang/String;Ljava/lang/String;[B)V", [view, text, channel](dx::IntrinsicContext& c) {
        if (auto route = channel(c)) route->SetMainUrl(text(c, 0), true);
        std::optional<std::vector<std::byte>> post;
        if (c.arguments[2].ref.IsValid()) {
            auto bytes = c.vm.Model().PrimitiveArrayBytes(c.arguments[2].ref);
            post.emplace(bytes.begin(), bytes.end());
        }
        view(c)->Load(text(c, 0), text(c, 1), std::move(post));
        return dx::VmValue::Void();
    });
    bind("nativeLoadData", "(Ljava/lang/String;[BLjava/lang/String;)V", [view, text, channel](dx::IntrinsicContext& c) {
        if (auto route = channel(c)) route->SetMainUrl(text(c, 0), true);
        auto data = c.vm.Model().PrimitiveArrayBytes(c.arguments[1].ref);
        view(c)->LoadData(text(c, 0), std::vector<std::byte>(data.begin(), data.end()), text(c, 2), "UTF-8");
        return dx::VmValue::Void();
    });
    bind("nativeConfigure", "(IIFZZLjava/lang/String;Ljava/lang/String;)V", [view, text](dx::IntrinsicContext& c) {
        view(c)->Configure(c.arguments[0].AsInt(), c.arguments[1].AsInt(), c.arguments[2].AsFloat(),
                           c.arguments[3].AsInt() != 0, c.arguments[4].AsInt() != 0, text(c, 5), text(c, 6));
        return dx::VmValue::Void();
    });
    bind("nativeScript", "(Ljava/lang/String;Ljava/lang/String;)V", [view, text](dx::IntrinsicContext& c) {
        view(c)->Script(text(c, 0), text(c, 1));
        return dx::VmValue::Void();
    });
    bind("nativeBackground", "(I)V", [view](dx::IntrinsicContext& c) {
        view(c)->Background(static_cast<std::uint32_t>(c.arguments[0].AsInt()));
        return dx::VmValue::Void();
    });
    bind("nativeAdoptWindow", "(Lorg/ogplay/webview/HostWebEngine;Ljava/lang/String;)V",
         [owners, view, text](dx::IntrinsicContext& c) {
             std::shared_ptr<hal::WebContent> opener;
             {
                 std::lock_guard lock(owners->mutex);
                 const auto it = owners->views.find(c.arguments[0].ref.Value());
                 if (it != owners->views.end()) opener = it->second;
             }
             if (opener) view(c)->AdoptWindow(*opener, text(c, 1));
             return dx::VmValue::Void();
         });
    bind("nativePause", "(Z)V", [view](dx::IntrinsicContext& c) {
        view(c)->Pause(c.arguments[0].AsInt() != 0);
        return dx::VmValue::Void();
    });
    bind("nativeDataCommand", "(Ljava/lang/String;Ljava/lang/String;)V",
         [view, text, channel](dx::IntrinsicContext& c) {
             if (text(c, 0) == "clearSsl") {
                 if (auto route = channel(c)) route->ClearSslPreferences();
             }
             view(c)->DataCommand(text(c, 0), text(c, 1));
             return dx::VmValue::Void();
         });
    bind("nativeSession", "()Ljava/lang/String;",
         [view](dx::IntrinsicContext& c) { return dx::VmValue::Ref(c.vm.NewStringUtf8(view(c)->SessionState())); });
    bind("nativeRestoreSession", "(Ljava/lang/String;)V", [view, text](dx::IntrinsicContext& c) {
        view(c)->RestoreSession(text(c, 0));
        return dx::VmValue::Void();
    });
    bind("nativeNavigate", "(I)V", [view](dx::IntrinsicContext& c) {
        view(c)->Navigate(c.arguments[0].AsInt());
        return dx::VmValue::Void();
    });
    bind("nativeReply", "(Ljava/lang/String;Ljava/lang/String;)V", [live_view, text, channel](dx::IntrinsicContext& c) {
        if (text(c, 0).starts_with("proxy:")) {
            if (auto route = channel(c)) {
                if (!c.arguments[1].ref.IsValid()) {
                    if (auto engine = live_view(c)) engine->DataCommand("proxySslCancel", "");
                }
                route->Reply(text(c, 0), c.arguments[1].ref.IsValid());
            }
            return dx::VmValue::Void();
        }
        const auto engine = live_view(c);
        if (!engine) return dx::VmValue::Void();
        engine->Reply(text(c, 0), c.arguments[1].ref.IsValid() ? std::optional{text(c, 1)} : std::nullopt);
        return dx::VmValue::Void();
    });
    bind("nativeStop", "()V", [view](dx::IntrinsicContext& c) {
        view(c)->Stop();
        return dx::VmValue::Void();
    });
    bind("nativeSupportsTouch", "()Z",
         [view](dx::IntrinsicContext& c) { return dx::VmValue::Int(view(c)->SupportsTouch()); });
    bind("nativeTouch", "(Landroid/view/MotionEvent;)V", [view, context](dx::IntrinsicContext& c) {
        const auto handle = WindowField(c.vm, c.arguments[0].ref, "mNativePtr", "I").bits;
        const auto motion = RomInput(context).motions->Find(static_cast<int>(handle));
        if (!motion) throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "invalid MotionEvent native handle"};
        hal::WebTouchPhase phase;
        switch (motion->action & 0xff) {
        case 0:
        case 5: phase = hal::WebTouchPhase::down; break;
        case 1:
        case 6: phase = hal::WebTouchPhase::up; break;
        case 2: phase = hal::WebTouchPhase::move; break;
        case 3: phase = hal::WebTouchPhase::cancel; break;
        default: return dx::VmValue::Void();
        }
        const auto engine = view(c);
        const auto send = [&](const auto& sample, hal::WebTouchPhase kind, std::size_t changed) {
            hal::WebTouchEvent event;
            event.phase = kind;
            event.changed_index = changed;
            event.elapsed_ms = (sample.event_time_ns - motion->down_time_ns) / 1'000'000;
            for (const auto& point : sample.pointers)
                event.points.push_back(
                    {point.id, point.axes[0] + motion->x_offset, point.axes[1] + motion->y_offset, point.axes[2]});
            engine->Touch(event);
        };
        for (const auto& sample : motion->history)
            send(sample, hal::WebTouchPhase::move, 0);
        send(*motion, phase, (motion->action >> 8) & 0xff);
        return dx::VmValue::Void();
    });
    bind("nativePointer", "(IFF)V", [view](dx::IntrinsicContext& c) {
        view(c)->Pointer(c.arguments[0].AsInt(), c.arguments[1].AsFloat(), c.arguments[2].AsFloat());
        return dx::VmValue::Void();
    });
    bind("nativeFocus", "(Z)V", [view](dx::IntrinsicContext& c) {
        view(c)->Focus(c.arguments[0].AsInt() != 0);
        return dx::VmValue::Void();
    });
    bind("nativeDecision", "(Ljava/lang/String;Z)V", [view, text](dx::IntrinsicContext& c) {
        view(c)->NavigationDecision(text(c, 0), c.arguments[1].AsInt() != 0);
        return dx::VmValue::Void();
    });
    bind("nativeResourceStream", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
         [channel, text](dx::IntrinsicContext& c) {
             if (auto route = channel(c))
                 route->Resource(text(c, 0), text(c, 1), text(c, 2), std::vector<std::byte>{}, true);
             return dx::VmValue::Void();
         });
    bind("nativeResource", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[B)V",
         [live_view, text, channel](dx::IntrinsicContext& c) {
             const auto engine = live_view(c);
             if (!engine) return dx::VmValue::Void();
             std::optional<std::vector<std::byte>> bytes;
             if (c.arguments[3].ref.IsValid()) {
                 auto data = c.vm.Model().PrimitiveArrayBytes(c.arguments[3].ref);
                 bytes.emplace(data.begin(), data.end());
             }
             if (text(c, 0).starts_with("proxy:")) {
                 if (auto route = channel(c)) route->Resource(text(c, 0), text(c, 1), text(c, 2), std::move(bytes));
             } else
                 engine->Resource(text(c, 0), text(c, 1), text(c, 2), std::move(bytes));
             return dx::VmValue::Void();
         });
    bind("nativePoll", "()[Ljava/lang/String;", [view, channel](dx::IntrinsicContext& c) {
        hal::PumpWebContentEvents();
        auto event = view(c)->Poll();
        if (auto route = channel(c)) {
            if (event && (event->type == "started" || (event->type == "navigation" && event->detail == "main")))
                route->SetMainUrl(event->value);
            if (!event) event = route->Poll();
        }
        if (!event) return dx::VmValue::Ref(dx::VmObjectRef{});
        if (event->type == "degraded")
            RecordUiDegraded(c.vm, event->value.starts_with("WebView.proxyRequestOwner") ? "WebView.proxyRequestOwner"
                                                                                         : event->value);
        const auto out = c.vm.Model().NewObjectArray(c.vm.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                     c.vm.Linker().ResolveDescriptor("Ljava/lang/String;"), 4);
        const std::array references{out};
        auto roots = c.vm.ProtectReferences(references);
        const std::string* values[] = {&event->type, &event->id, &event->value, &event->detail};
        for (JniSize i = 0; i < 4; ++i)
            c.vm.Model().SetObjectElement(out, i, c.vm.NewStringUtf8(*values[i]));
        return dx::VmValue::Ref(out);
    });
    bind("nativePixels", "([I)[I", [view](dx::IntrinsicContext& c) {
        auto frame = view(c)->TakeFrame();
        if (!frame) return dx::VmValue::Ref(dx::VmObjectRef{});
        auto out = c.arguments[0].ref;
        const auto size = static_cast<JniSize>(frame->argb.size() + 2);
        if (!out.IsValid() || c.vm.Model().PrimitiveArrayBytes(out).size() != (frame->argb.size() + 2) * 4)
            out =
                c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[I"), JniPrimitiveKind::integer, size);
        auto bytes = c.vm.Model().PrimitiveArrayBytes(out);
        std::memcpy(bytes.data(), &frame->width, 4);
        std::memcpy(bytes.data() + 4, &frame->height, 4);
        std::memcpy(bytes.data() + 8, frame->argb.data(), frame->argb.size() * 4);
        view(c)->RecycleFrame(std::move(*frame));
        return dx::VmValue::Ref(out);
    });
    return std::move(builder).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
