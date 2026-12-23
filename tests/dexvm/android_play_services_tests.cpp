#include <doctest/doctest.h>

#include <array>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "android_value_fixture.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "runtime/integration/dexvm_android/shared.h"
#include "../interpreter_backends.h"

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;
using ogplay::runtime::android_intrinsics::CallAndroidMethod;

namespace {

constexpr auto kGmsPackage = "com.google.android.gms";
constexpr auto kBroker = "com.google.android.gms.common.internal.IGmsServiceBroker";
constexpr auto kLocation = "com.google.android.gms.location.internal.IGoogleLocationManagerService";
constexpr auto kTransactSignature = "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z";

// What a Play services client library sees: the connected service and the transactions sent to its callback Binder.
struct GmsClientState final {
    VmObjectRef delivered;
    std::string connected_class;
    int callback_code{-1};
    std::function<void(Interpreter&, VmObjectRef data)> on_callback;
};

std::vector<IntrinsicClassDecl> GmsClientClasses(GmsClientState& state) {
    auto connection = IntrinsicClassBuilder::Class("Ltest/GmsConnection;", "Ljava/lang/Object;",
                                                   {"Landroid/content/ServiceConnection;"});
    connection.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    connection.VirtualMethod(
        "onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V", [&](IntrinsicContext& call) {
            state.delivered = call.arguments[1].ref;
            state.connected_class = call.vm.StringUtf8(
                CallAndroidMethod(call.vm, call.arguments[0].ref, "getClassName", "()Ljava/lang/String;").ref);
            return VmValue::Void();
        });
    connection.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V",
                             [](IntrinsicContext&) { return VmValue::Void(); });
    auto callbacks = IntrinsicClassBuilder::Class("Ltest/GmsCallbacks;", "Landroid/os/Binder;");
    callbacks.Constructor("()V", [](IntrinsicContext& call) {
        const auto init = call.vm.Linker().FindDirectMethod(call.vm.Linker().ResolveDescriptor("Landroid/os/Binder;"),
                                                            "<init>", "()V");
        REQUIRE(init);
        CHECK_FALSE(call.vm.Call(*init, std::array{VmValue::Ref(call.receiver)}).exception.IsValid());
        return VmValue::Void();
    });
    callbacks.VirtualMethod("onTransact", kTransactSignature, [&](IntrinsicContext& call) {
        state.callback_code = call.arguments[0].AsInt();
        state.on_callback(call.vm, call.arguments[1].ref);
        return VmValue::Int(1);
    });
    std::vector<IntrinsicClassDecl> classes;
    classes.push_back(std::move(connection).Build());
    classes.push_back(std::move(callbacks).Build());
    return classes;
}

void EnforceInterface(Interpreter& vm, VmObjectRef data, const char* descriptor) {
    CallAndroidMethod(vm, data, "enforceInterface", "(Ljava/lang/String;)V",
                      {VmValue::Ref(vm.NewStringUtf8(descriptor))});
}

int ReadInt(Interpreter& vm, VmObjectRef data) {
    return CallAndroidMethod(vm, data, "readInt", "()I").AsInt();
}

VmObjectRef ReadBinder(Interpreter& vm, VmObjectRef data) {
    return CallAndroidMethod(vm, data, "readStrongBinder", "()Landroid/os/IBinder;").ref;
}

// Binds the way GmsClientSupervisor does and returns the broker.
VmObjectRef ConnectBroker(AndroidValueVm& f, GmsClientState& state, VmObjectRef base, VmObjectRef connection,
                          const char* action) {
    const auto intent =
        f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(action))});
    const auto intent_root = f.vm.ProtectReferences(std::array{intent});
    f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
         {VmValue::Ref(f.vm.NewStringUtf8(kGmsPackage))});
    const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
    const auto manager_root = f.vm.ProtectReferences(std::array{manager});
    const auto list = f.On(manager, "queryIntentServices", "(Landroid/content/Intent;I)Ljava/util/List;",
                           {VmValue::Ref(intent), VmValue::Int(0)})
                          .ref;
    CHECK(f.On(list, "size", "()I").AsInt() == 1);
    state.delivered = VmObjectRef{};
    // GmsClientSupervisor binds with AUTO_CREATE | ADJUST_WITH_ACTIVITY | 0x1000.
    REQUIRE(f.On(base, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                 {VmValue::Ref(intent), VmValue::Ref(connection), VmValue::Int(4225)})
                .AsInt() == 1);
    const auto error = DispatchFixtureMessages(f.vm, *f.context);
    REQUIRE_MESSAGE(!error, error.value_or(""));
    REQUIRE(state.delivered.IsValid());
    return state.delivered;
}

// Sends one transaction; `write` adds the arguments, `read` consumes the reply after its exception header.
void Transact(AndroidValueVm& f, VmObjectRef binder, const char* descriptor, int transaction,
              const std::function<void(VmObjectRef)>& write, const std::function<void(VmObjectRef)>& read = {}) {
    CAPTURE(transaction);
    const auto data = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
    const auto data_root = f.vm.ProtectReferences(std::array{data});
    const auto reply = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
    const auto reply_root = f.vm.ProtectReferences(std::array{reply});
    f.On(data, "writeInterfaceToken", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(descriptor))});
    write(data);
    CHECK(f.On(binder, "transact", kTransactSignature,
               {VmValue::Int(transaction), VmValue::Ref(data), VmValue::Ref(reply), VmValue::Int(0)})
              .AsInt() == 1);
    f.On(reply, "setDataPosition", "(I)V", {VmValue::Int(0)});
    f.On(reply, "readException", "()V");
    if (read) read(reply);
    CHECK(f.On(reply, "dataAvail", "()I").AsInt() == 0);
    f.On(data, "recycle", "()V");
    f.On(reply, "recycle", "()V");
}

void WriteBrokerRequest(AndroidValueVm& f, VmObjectRef data, VmObjectRef callbacks) {
    f.On(data, "writeStrongBinder", "(Landroid/os/IBinder;)V", {VmValue::Ref(callbacks)});
    f.On(data, "writeInt", "(I)V", {VmValue::Int(6111000)});
    f.On(data, "writeString", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("probe"))});
}

}  // namespace

TEST_CASE("Google Play sign-in services refuse connections with a resolvable SIGN_IN_REQUIRED") {
    struct PostInit {
        int status{-1};
        bool service{true};
        std::string target_package;
        int activity{};
    };

    for (const auto backend : ogplay::test::InterpreterBackends()) {
        GmsClientState state;
        PostInit post;
        state.on_callback = [&](Interpreter& vm, VmObjectRef data) {
            EnforceInterface(vm, data, "com.google.android.gms.common.internal.IGmsCallbacks");
            post.status = ReadInt(vm, data);
            post.service = ReadBinder(vm, data).IsValid();
            REQUIRE(ReadInt(vm, data) == 1);
            const auto bundle = CallAndroidMethod(vm, data, "readBundle", "()Landroid/os/Bundle;").ref;
            const auto bundle_root = vm.ProtectReferences(std::array{bundle});
            const auto pending =
                CallAndroidMethod(vm, bundle, "getParcelable", "(Ljava/lang/String;)Landroid/os/Parcelable;",
                                  {VmValue::Ref(vm.NewStringUtf8("pendingIntent"))})
                    .ref;
            REQUIRE(pending.IsValid());
            const auto pending_root = vm.ProtectReferences(std::array{pending});
            post.target_package =
                vm.StringUtf8(CallAndroidMethod(vm, pending, "getTargetPackage", "()Ljava/lang/String;").ref);
            post.activity = CallAndroidMethod(vm, pending, "isActivity", "()Z").AsInt();
            // Sending the account picker drops it like the user backing out.
            CallAndroidMethod(vm, pending, "send", "()V");
        };
        AndroidValueVm f(backend, GmsClientClasses(state));
        f.context->service_inventory_known = true;
        f.context->google_play = true;
        const auto base = f.New("Landroid/content/Context;");
        const auto connection = f.New("Ltest/GmsConnection;");
        const auto callbacks = f.New("Ltest/GmsCallbacks;");
        const auto roots = f.vm.ProtectReferences(std::array{base, connection, callbacks});
        for (const auto& [action, service_name] :
             {std::pair{"com.google.android.gms.games.service.START",
                        "com.google.android.gms.games.service.GamesAndroidService"},
              std::pair{"com.google.android.gms.plus.service.START", "com.google.android.gms.plus.service.PlusService"},
              std::pair{"com.google.android.gms.signin.service.START",
                        "com.google.android.gms.signin.service.SignInService"},
              std::pair{"com.google.android.gms.drive.ApiService.START", "com.google.android.gms.drive.api.ApiService"},
              std::pair{"com.google.android.gms.appstate.service.START",
                        "com.google.android.gms.appstate.service.AppStateAndroidService"}}) {
            const auto broker = ConnectBroker(f, state, base, connection, action);
            const auto broker_root = f.vm.ProtectReferences(std::array{broker});
            CHECK(state.connected_class == service_name);
            // Per-API broker calls of 2014 clients and getService (46) all start with the callbacks binder.
            for (const int transaction : {4, 46}) {
                post = {};
                state.callback_code = -1;
                Transact(f, broker, kBroker, transaction,
                         [&](VmObjectRef data) { WriteBrokerRequest(f, data, callbacks); });
                CHECK(state.callback_code == 1);
                CHECK(post.status == 4);
                CHECK_FALSE(post.service);
                CHECK(post.target_package == kGmsPackage);
                CHECK(post.activity == 1);
            }
            f.On(base, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
        }
    }
}

TEST_CASE("Google Play location connects and answers like a device with location turned off") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        GmsClientState state;
        AndroidValueVm f(backend, GmsClientClasses(state));
        f.context->service_inventory_known = true;
        f.context->google_play = true;
        const auto base = f.New("Landroid/content/Context;");
        const auto connection = f.New("Ltest/GmsConnection;");
        const auto callbacks = f.New("Ltest/GmsCallbacks;");
        const auto roots = f.vm.ProtectReferences(std::array{base, connection, callbacks});
        const auto broker = ConnectBroker(f, state, base, connection,
                                          "com.google.android.location.internal.GoogleLocationManagerService.START");
        const auto broker_root = f.vm.ProtectReferences(std::array{broker});
        CHECK(state.connected_class == "com.google.android.location.internal.GoogleLocationManagerService");

        VmObjectRef service;
        state.on_callback = [&](Interpreter& vm, VmObjectRef data) {
            EnforceInterface(vm, data, "com.google.android.gms.common.internal.IGmsCallbacks");
            CHECK(ReadInt(vm, data) == 0);
            service = ReadBinder(vm, data);
            CHECK(ReadInt(vm, data) == 0);
        };
        Transact(f, broker, kBroker, 46, [&](VmObjectRef data) { WriteBrokerRequest(f, data, callbacks); });
        REQUIRE(state.callback_code == 1);
        REQUIRE(service.IsValid());
        const auto service_root = f.vm.ProtectReferences(std::array{service});
        // GmsClient drops a connection whose service has another descriptor.
        CHECK(f.vm.StringUtf8(f.On(service, "getInterfaceDescriptor", "()Ljava/lang/String;").ref) == kLocation);

        const auto write_int = [&](VmObjectRef data, int value) {
            f.On(data, "writeInt", "(I)V", {VmValue::Int(value)});
        };
        const auto write_binder = [&](VmObjectRef data, VmObjectRef binder) {
            f.On(data, "writeStrongBinder", "(Landroid/os/IBinder;)V", {VmValue::Ref(binder)});
        };
        const auto write_string = [&](VmObjectRef data, const char* text) {
            f.On(data, "writeString", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(text))});
        };
        const auto position = [&](VmObjectRef data) { return f.On(data, "dataPosition", "()I").AsInt(); };
        // SafeParcelWriter object or field: header with a 32-bit size patched in after the content.
        const auto write_safe = [&](VmObjectRef data, int id, const std::function<void()>& content) {
            write_int(data, static_cast<int>(0xffff0000U | static_cast<unsigned>(id)));
            write_int(data, 0);
            const auto begin = position(data);
            content();
            const auto end = position(data);
            f.On(data, "setDataPosition", "(I)V", {VmValue::Int(begin - 4)});
            write_int(data, end - begin);
            f.On(data, "setDataPosition", "(I)V", {VmValue::Int(end)});
        };
        const auto write_geofence = [&](VmObjectRef data) {
            write_int(data, 1);
            write_safe(data, 0x4f45, [&] {
                write_int(data, 4 << 16 | 1000);
                write_int(data, 1);
            });
        };
        const auto null_reply = [&](VmObjectRef reply) { CHECK(f.On(reply, "readInt", "()I").AsInt() == 0); };

        state.callback_code = -1;
        for (const int transaction : {5, 6, 8, 9, 10, 11, 20, 52, 53})
            Transact(f, service, kLocation, transaction, [&](VmObjectRef data) { write_int(data, 0); });
        for (const int transaction : {7, 21, 34, 64})
            Transact(
                f, service, kLocation, transaction, [&](VmObjectRef data) { write_string(data, "probe"); }, null_reply);
        CHECK(state.callback_code == -1);

        // Geofence requests complete with GEOFENCE_NOT_AVAILABLE on the callback matching the request.
        int status = -1, present = -1;
        VmObjectRef returned_sender;
        state.on_callback = [&](Interpreter& vm, VmObjectRef data) {
            EnforceInterface(vm, data, "com.google.android.gms.location.internal.IGeofencerCallbacks");
            status = ReadInt(vm, data);
            present = ReadInt(vm, data);
            returned_sender = state.callback_code == 3 ? ReadBinder(vm, data) : VmObjectRef{};
        };
        const auto geofence = [&](int transaction, int callback, const std::function<void(VmObjectRef)>& write) {
            state.callback_code = status = present = -1;
            Transact(f, service, kLocation, transaction, write);
            CHECK(state.callback_code == callback);
            CHECK(status == 1000);
        };
        geofence(1, 1, [&](VmObjectRef data) {
            write_int(data, 2);
            write_geofence(data);
            write_geofence(data);
            write_int(data, 1);
            write_binder(data, callbacks);
            write_binder(data, callbacks);
            write_string(data, "probe");
        });
        CHECK(present == 0);
        geofence(57, 1, [&](VmObjectRef data) {
            write_geofence(data);
            write_int(data, 0);
            write_binder(data, callbacks);
        });
        CHECK(present == 0);
        geofence(2, 3, [&](VmObjectRef data) {
            write_int(data, 1);
            write_binder(data, callbacks);
            write_binder(data, callbacks);
            write_string(data, "probe");
        });
        CHECK(present == 1);
        CHECK(returned_sender == callbacks);
        geofence(3, 2, [&](VmObjectRef data) {
            write_int(data, 1);
            write_string(data, "fence");
            write_binder(data, callbacks);
            write_string(data, "probe");
        });
        CHECK(present == 0);

        // Newer clients complete the request only when the fused callback reports a SUCCESS Status.
        int remaining = -1;
        state.on_callback = [&](Interpreter& vm, VmObjectRef data) {
            EnforceInterface(vm, data, "com.google.android.gms.location.internal.IFusedLocationProviderCallback");
            CHECK(ReadInt(vm, data) == 1);
            const auto header = [&](int id) {
                const auto word = ReadInt(vm, data);
                CHECK((word & 0xffff) == id);
                return word >> 16;
            };
            const auto available = [&] { return CallAndroidMethod(vm, data, "dataAvail", "()I").AsInt(); };
            for (const int id : {0x4f45, 1, 0x4f45}) {
                const auto size = header(id);
                CHECK(size == available());
            }
            CHECK(header(1) == 4);
            status = ReadInt(vm, data);
            CHECK(header(1000) == 4);
            CHECK(ReadInt(vm, data) == 1);
            remaining = available();
        };
        for (const int transaction : {59, 67}) {
            state.callback_code = status = remaining = -1;
            Transact(f, service, kLocation, transaction, [&](VmObjectRef data) {
                if (transaction == 67) return write_binder(data, callbacks);
                write_int(data, 1);
                write_safe(data, 0x4f45, [&] {
                    write_int(data, 4 << 16 | 1);
                    write_int(data, 1);
                    write_safe(data, 3, [&] { write_binder(data, broker); });
                    write_safe(data, 6, [&] { write_binder(data, callbacks); });
                });
            });
            CHECK(state.callback_code == 1);
            CHECK(status == 0);
            CHECK(remaining == 0);
        }

        // Other transactions fail explicitly and are recorded.
        const auto data = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
        const auto reply = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
        const auto parcel_roots = f.vm.ProtectReferences(std::array{data, reply});
        f.On(data, "writeInterfaceToken", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(kLocation))});
        CHECK(f.OnOutcome(service, "transact", kTransactSignature,
                          {VmValue::Int(63), VmValue::Ref(data), VmValue::Ref(reply), VmValue::Int(0)})
                  .exception.IsValid());
        bool recorded = false;
        for (const auto& hit : f.ledger.Unimplemented())
            recorded = recorded || hit.id == "google_play.location.63";
        CHECK(recorded);
        f.On(base, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
    }
}

TEST_CASE("Google Play binding survives another thread releasing the service's last connection") {
    GmsClientState state;
    AndroidValueVm f(InterpreterBackend::threaded, GmsClientClasses(state));
    f.context->service_inventory_known = true;
    f.context->google_play = true;
    const auto base = f.New("Landroid/content/Context;");
    const std::array connections{f.New("Ltest/GmsConnection;"), f.New("Ltest/GmsConnection;")};
    const auto roots = f.vm.ProtectReferences(std::array{base, connections[0], connections[1]});
    constexpr auto kAction = "com.google.android.location.internal.GoogleLocationManagerService.START";
    auto& bindings = f.context->google_play_bindings;
    std::array<VmObjectRef, 2> dispatchers;
    for (std::size_t i = 0; i < connections.size(); ++i) {
        static_cast<void>(ConnectBroker(f, state, base, connections[i], kAction));
        REQUIRE(bindings.size() == 1);
        dispatchers[i] = bindings.begin()->second.connections.back();
    }
    const auto dispatcher_roots = f.vm.ProtectReferences(dispatchers);
    const auto intent =
        f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(kAction))});
    const auto intent_root = f.vm.ProtectReferences(std::array{intent});
    f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
         {VmValue::Ref(f.vm.NewStringUtf8(kGmsPackage))});
    const auto manager =
        f.Static("Landroid/app/ActivityManagerNative;", "getDefault", "()Landroid/app/IActivityManager;").ref;
    const auto manager_root = f.vm.ProtectReferences(std::array{manager});
    const auto bind = [&](const VmObjectRef dispatcher) {
        return f
            .On(manager, "bindService",
                "(Landroid/app/IApplicationThread;Landroid/os/IBinder;Landroid/content/Intent;Ljava/lang/String;"
                "Landroid/app/IServiceConnection;II)I",
                {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{}), VmValue::Ref(intent),
                 VmValue::Ref(VmObjectRef{}), VmValue::Ref(dispatcher), VmValue::Int(1), VmValue::Int(0)})
            .AsInt();
    };
    const auto unbind = [&](const VmObjectRef dispatcher) {
        return f.On(manager, "unbindService", "(Landroid/app/IServiceConnection;)Z", {VmValue::Ref(dispatcher)})
            .AsInt();
    };
    REQUIRE(unbind(dispatchers[1]) == 1);

    // The binding thread hands the VM lock over while it constructs Java objects. Release the other
    // connection at the first, second, ... handoff so every point of the bind is covered.
    auto& lock = f.vm.ExecutionLock();
    const auto worker_context = f.vm.CreateExecutionContext();
    for (int round = 0; round < 64; ++round) {
        CAPTURE(round);
        int released{};
        std::thread worker;
        int bound{};
        {
            const VmExecutionLockScope held(lock);
            worker = std::thread([&] {
                for (int skipped = 0; skipped < round % 16; ++skipped)
                    const VmExecutionLockScope handoff(lock);
                f.vm.RunInExecutionContext(worker_context, [&] { released = unbind(dispatchers[0]); });
            });
            while (!lock.HasWaiters())
                std::this_thread::yield();
            bound = bind(dispatchers[1]);
        }
        worker.join();
        CHECK(released == 1);
        CHECK(bound == 1);
        REQUIRE(bindings.size() == 1);
        CHECK(bindings.begin()->second.binder.IsValid());
        REQUIRE(bindings.begin()->second.connections == std::vector{dispatchers[1]});
        REQUIRE(bind(dispatchers[0]) == 1);
        REQUIRE(unbind(dispatchers[1]) == 1);
    }
    CHECK(unbind(dispatchers[0]) == 1);
    CHECK(bindings.empty());
}
