#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../dexvm/android_value_fixture.h"
#include "host_network_fixture.h"
#include "runtime/integration/dexvm_android/catalog.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace {
using namespace ogplay;
using namespace runtime;
using namespace runtime::dexvm;
using ogplay::test::android_value::AndroidValueVm;
using V = VmValue;
using Ref = VmObjectRef;
using Server = ogplay::test::host_network::HostTcpServer;

struct Gate {
    std::atomic<bool> release{false}, stop{false};
};

std::string Payload() {
    std::string text(131072, '\0');
    for (std::size_t i = 0; i < text.size(); ++i)
        text[i] = static_cast<char>(i % 251);
    return text;
}

std::vector<IntrinsicClassDecl> Callbacks(std::vector<std::int64_t>& completed, int& changes) {
    auto receiver = IntrinsicClassBuilder::Class("Ltest/DownloadReceiver;", "Landroid/content/BroadcastReceiver;");
    receiver.Constructor("()V", [](IntrinsicContext& call) {
        const auto type = call.vm.Linker().ResolveDescriptor("Landroid/content/BroadcastReceiver;");
        const auto outcome =
            call.vm.Call(*call.vm.Linker().FindDirectMethod(type, "<init>", "()V"), std::array{V::Ref(call.receiver)});
        if (outcome.exception.IsValid()) call.vm.SetPendingException(outcome.exception);
        return V::Void();
    });
    receiver.OverrideMethod("onReceive", "(Landroid/content/Context;Landroid/content/Intent;)V",
                            [&](IntrinsicContext& call) {
                                const auto value = android_intrinsics::CallAndroidMethod(
                                    call.vm, call.arguments[1].ref, "getLongExtra", "(Ljava/lang/String;J)J",
                                    {V::Ref(call.vm.NewStringUtf8("extra_download_id")), V::Long(-1)});
                                completed.push_back(value.AsLong());
                                return V::Void();
                            });
    auto observer = IntrinsicClassBuilder::Class("Ltest/DownloadObserver;", "Landroid/database/ContentObserver;");
    observer.Constructor("()V", [](IntrinsicContext& call) {
        const auto type = call.vm.Linker().ResolveDescriptor("Landroid/database/ContentObserver;");
        const auto outcome = call.vm.Call(*call.vm.Linker().FindDirectMethod(type, "<init>", "(Landroid/os/Handler;)V"),
                                          std::array{V::Ref(call.receiver), V::Ref(Ref{})});
        if (outcome.exception.IsValid()) call.vm.SetPendingException(outcome.exception);
        return V::Void();
    });
    observer.OverrideMethod("onChange", "(ZLandroid/net/Uri;)V", [&](IntrinsicContext&) {
        ++changes;
        return V::Void();
    });
    return {std::move(receiver).Build(), std::move(observer).Build()};
}

struct DownloadsFixture {
    std::shared_ptr<Gate> gate = std::make_shared<Gate>();
    Server server{[g = gate](std::intptr_t socket) {
        std::string request;
        while (request.find("\r\n\r\n") == request.npos) {
            auto part = Server::ReceiveSome(socket);
            if (part.empty()) return;
            request += part;
        }
        if (request.starts_with("GET /missing ")) {
            Server::SendAll(socket, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (request.starts_with("GET /redirect ")) {
            Server::SendAll(
                socket, "HTTP/1.1 302 Found\r\nLocation: /chunked\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        const auto payload = Payload();
        if (request.starts_with("GET /chunked ")) {
            Server::SendAll(socket,
                            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: application/zip\r\n\r\n");
            Server::SendAll(socket, "10000\r\n" + payload.substr(0, 65536) + "\r\n10000\r\n" + payload.substr(65536) +
                                        "\r\n0\r\nX-Test: done\r\n\r\n");
            return;
        }
        Server::SendAll(
            socket,
            "HTTP/1.1 200 OK\r\nContent-Length: 131072\r\nContent-Type: application/zip\r\nETag: \"test\"\r\n\r\n");
        Server::SendAll(socket, payload.substr(0, 32768));
        while (!g->release && !g->stop)
            hal::SleepPreciseNs(1'000'000);
        if (!g->stop) Server::SendAll(socket, payload.substr(32768));
    }};
    ogplay::test::host_network::RedirectHostNetwork host{{"downloads.test"}};
    std::vector<std::int64_t> completed;
    int changes{};
    AndroidValueVm f{InterpreterBackend::threaded, Callbacks(completed, changes)};
    std::unique_ptr<net::GuestNetworkStack> network;
    Ref base, manager, resolver, receiver, observer;
    std::optional<Interpreter::RootScope> roots;

    explicit DownloadsFixture(bool online = true) {
        auto* vfs = f.context->vfs;
        REQUIRE(vfs != nullptr);
        network = std::make_unique<net::GuestNetworkStack>(
            *vfs, net::GuestNetworkConfig{.mode = online ? net::NetworkMode::online : net::NetworkMode::disabled,
                                          .host = &host,
                                          .logger = &f.logger});
        f.context->network = network.get();
        f.context->granted_permissions.insert("android.permission.INTERNET");
        f.context->granted_permissions.insert("android.permission.WRITE_EXTERNAL_STORAGE");
        base = f.New("Landroid/content/Context;");
        resolver = f.On(base, "getContentResolver", "()Landroid/content/ContentResolver;").ref;
        manager = f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {String("download")}).ref;
        REQUIRE(manager.IsValid());
        receiver = f.New("Ltest/DownloadReceiver;");
        observer = f.New("Ltest/DownloadObserver;");
        roots.emplace(f.vm.ProtectReferences(std::array{base, resolver, manager, receiver, observer}));
        const auto filter = f.New("Landroid/content/IntentFilter;", "(Ljava/lang/String;)V",
                                  {String("android.intent.action.DOWNLOAD_COMPLETE")});
        static_cast<void>(
            f.On(base, "registerReceiver",
                 "(Landroid/content/BroadcastReceiver;Landroid/content/IntentFilter;)Landroid/content/Intent;",
                 {V::Ref(receiver), V::Ref(filter)}));
        static_cast<void>(f.On(resolver, "registerContentObserver",
                               "(Landroid/net/Uri;ZLandroid/database/ContentObserver;)V",
                               {V::Ref(Uri("content://downloads/my_downloads")), V::Int(1), V::Ref(observer)}));
    }

    ~DownloadsFixture() {
        gate->stop = true;
        gate->release = true;
        android_intrinsics::StopLocalDownloads(*f.context);
        f.context->network = nullptr;
    }

    V String(const std::string& text) { return V::Ref(f.vm.NewStringUtf8(text)); }

    Ref Uri(const std::string& text) {
        return f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;", {String(text)}).ref;
    }

    Ref Request(const std::string& path = "/ok", const std::string& destination = "/sdcard/maps/map.zip") {
        const auto uri = Uri("http://downloads.test:" + std::to_string(server.Port()) + path);
        const auto request = f.New("Landroid/app/DownloadManager$Request;", "(Landroid/net/Uri;)V", {V::Ref(uri)});
        const auto root = f.vm.ProtectReferences(std::array{request});
        if (!destination.empty())
            static_cast<void>(f.On(request, "setDestinationUri",
                                   "(Landroid/net/Uri;)Landroid/app/DownloadManager$Request;",
                                   {V::Ref(Uri("file://" + destination))}));
        static_cast<void>(
            f.On(request, "setAllowedNetworkTypes", "(I)Landroid/app/DownloadManager$Request;", {V::Int(3)}));
        static_cast<void>(
            f.On(request, "setAllowedOverRoaming", "(Z)Landroid/app/DownloadManager$Request;", {V::Int(1)}));
        return request;
    }

    std::int64_t Enqueue(const std::string& path = "/ok", const std::string& destination = "/sdcard/maps/map.zip") {
        return f
            .On(manager, "enqueue", "(Landroid/app/DownloadManager$Request;)J", {V::Ref(Request(path, destination))})
            .AsLong();
    }

    struct Row {
        bool exists{};
        int status{}, reason{};
        std::int64_t current{}, total{};
    };

    Ref IdArray(std::int64_t id) {
        const auto array =
            f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[J"), JniPrimitiveKind::long_integer, 1);
        auto bytes = f.model.PrimitiveArrayBytes(array);
        for (unsigned i = 0; i < 8; ++i)
            bytes[i] = static_cast<std::byte>(static_cast<std::uint64_t>(id) >> (i * 8));
        return array;
    }

    Row Query(std::int64_t id) {
        const auto query = f.New("Landroid/app/DownloadManager$Query;");
        const auto query_root = f.vm.ProtectReferences(std::array{query});
        static_cast<void>(
            f.On(query, "setFilterById", "([J)Landroid/app/DownloadManager$Query;", {V::Ref(IdArray(id))}));
        const auto cursor =
            f.On(manager, "query", "(Landroid/app/DownloadManager$Query;)Landroid/database/Cursor;", {V::Ref(query)})
                .ref;
        REQUIRE(cursor.IsValid());
        const auto root = f.vm.ProtectReferences(std::array{cursor});
        Row row;
        if (f.On(cursor, "moveToFirst", "()Z").AsInt()) {
            row.exists = true;
            const auto value = [&](const char* name) {
                const auto i = f.On(cursor, "getColumnIndexOrThrow", "(Ljava/lang/String;)I", {String(name)}).AsInt();
                return f.On(cursor, "getLong", "(I)J", {V::Int(i)}).AsLong();
            };
            row.status = static_cast<int>(value("status"));
            row.reason = static_cast<int>(value("reason"));
            row.current = value("bytes_so_far");
            row.total = value("total_size");
        }
        static_cast<void>(f.On(cursor, "close", "()V"));
        return row;
    }

    void Pump() {
        android_intrinsics::PumpLocalDownloads(f.vm, f.context);
        const auto error = ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context);
        REQUIRE_MESSAGE(!error, error.value_or(""));
    }

    template <class Predicate>
    void Until(Predicate predicate) {
        for (int i = 0; i < 1000; ++i) {
            Pump();
            if (predicate()) return;
            hal::SleepPreciseNs(2'000'000);
        }
        FAIL("download condition timed out");
    }

    int Remove(std::int64_t id) { return f.On(manager, "remove", "([J)I", {V::Ref(IdArray(id))}).AsInt(); }

    std::string Open(std::int64_t id) {
        const auto pfd = f.On(manager, "openDownloadedFile", "(J)Landroid/os/ParcelFileDescriptor;", {V::Long(id)}).ref;
        REQUIRE(pfd.IsValid());
        const auto root = f.vm.ProtectReferences(std::array{pfd});
        const auto fd = f.On(pfd, "getFd", "()I").AsInt();
        std::string content;
        std::array<std::byte, 4096> bytes{};
        for (;;) {
            const auto n = f.context->vfs->Read(fd, bytes);
            if (!n) break;
            content.append(reinterpret_cast<const char*>(bytes.data()), n);
        }
        static_cast<void>(f.On(pfd, "close", "()V"));
        return content;
    }
};
}  // namespace

TEST_CASE("API19 downloads provider inherits optional ContentProvider defaults") {
    DownloadsFixture fixture(false);
    auto& f = fixture.f;
    const auto uri = fixture.Uri("content://downloads/my_downloads/1");
    const auto root = f.vm.ProtectReferences(std::array{uri});
    const auto resolver = fixture.resolver;
    constexpr auto transform = "(Landroid/net/Uri;)Landroid/net/Uri;";
    CHECK_FALSE(f.On(resolver, "canonicalize", transform, {V::Ref(uri)}).ref.IsValid());
    CHECK(f.On(resolver, "uncanonicalize", transform, {V::Ref(uri)}).ref == uri);
    CHECK_FALSE(f.On(resolver, "getStreamTypes", "(Landroid/net/Uri;Ljava/lang/String;)[Ljava/lang/String;",
                     {V::Ref(uri), fixture.String("*/*")})
                    .ref.IsValid());
    CHECK_FALSE(f.On(resolver, "call",
                     "(Landroid/net/Uri;Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;",
                     {V::Ref(uri), fixture.String("unknown"), V::Ref(Ref{}), V::Ref(Ref{})})
                    .ref.IsValid());
}

TEST_CASE("API19 downloads provider delegates bulk and mixed operations to ROM ContentProvider") {
    DownloadsFixture fixture(false);
    auto& f = fixture.f;
    const auto uri = fixture.Uri("content://downloads/my_downloads");
    const auto uri_root = f.vm.ProtectReferences(std::array{uri});
    const auto request = fixture.Request("/ok", "");
    const auto request_root = f.vm.ProtectReferences(std::array{request});
    const auto values = f.On(request, "toContentValues", "(Ljava/lang/String;)Landroid/content/ContentValues;",
                             {fixture.String(f.context->package_name)})
                            .ref;
    const auto values_root = f.vm.ProtectReferences(std::array{values});

    SUBCASE("bulk insert enforces the same grants as insert") {
        const auto rows = android_intrinsics::NewServiceArray(f.vm, "[Landroid/content/ContentValues;", 2);
        const auto root = f.vm.ProtectReferences(std::array{rows});
        f.model.SetObjectElement(rows, 0, values);
        f.model.SetObjectElement(rows, 1, values);
        constexpr auto bulk = "(Landroid/net/Uri;[Landroid/content/ContentValues;)I";
        f.context->granted_permissions.erase("android.permission.INTERNET");
        const auto denied = f.OnOutcome(fixture.resolver, "bulkInsert", bulk, {V::Ref(uri), V::Ref(rows)});
        REQUIRE(denied.exception.IsValid());
        CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
        f.context->granted_permissions.insert("android.permission.INTERNET");
        CHECK(f.On(fixture.resolver, "bulkInsert", bulk, {V::Ref(uri), V::Ref(rows)}).AsInt() == 2);
        CHECK(fixture.Query(1).exists);
        CHECK(fixture.Query(2).exists);
    }

    SUBCASE("selection back references and expected counts use preceding results") {
        const auto ops = f.New("Ljava/util/ArrayList;");
        const auto ops_root = f.vm.ProtectReferences(std::array{ops});
        const auto add = [&](const char* factory, int expected) {
            const auto builder =
                f.Static("Landroid/content/ContentProviderOperation;", factory,
                         "(Landroid/net/Uri;)Landroid/content/ContentProviderOperation$Builder;", {V::Ref(uri)})
                    .ref;
            const auto root = f.vm.ProtectReferences(std::array{builder});
            if (expected < 0) {
                f.On(builder, "withValues",
                     "(Landroid/content/ContentValues;)Landroid/content/ContentProviderOperation$Builder;",
                     {V::Ref(values)});
            } else {
                const auto args = android_intrinsics::NewServiceArray(f.vm, "[Ljava/lang/String;", 1);
                const auto args_root = f.vm.ProtectReferences(std::array{args});
                f.model.SetObjectElement(args, 0, fixture.String("0").ref);
                f.On(builder, "withSelection",
                     "(Ljava/lang/String;[Ljava/lang/String;)Landroid/content/ContentProviderOperation$Builder;",
                     {fixture.String("_id=?"), V::Ref(args)});
                f.On(builder, "withSelectionBackReference", "(II)Landroid/content/ContentProviderOperation$Builder;",
                     {V::Int(0), V::Int(0)});
                f.On(builder, "withExpectedCount", "(I)Landroid/content/ContentProviderOperation$Builder;",
                     {V::Int(expected)});
            }
            const auto op = f.On(builder, "build", "()Landroid/content/ContentProviderOperation;");
            f.On(ops, "add", "(Ljava/lang/Object;)Z", {op});
        };
        constexpr auto batch = "(Ljava/lang/String;Ljava/util/ArrayList;)[Landroid/content/ContentProviderResult;";
        add("newInsert", -1);
        add("newAssertQuery", 1);
        add("newDelete", 1);
        const auto results =
            f.On(fixture.resolver, "applyBatch", batch, {fixture.String("downloads"), V::Ref(ops)}).ref;
        REQUIRE(f.model.ArrayLength(results) == 3);
        CHECK_FALSE(fixture.Query(1).exists);
        add("newAssertQuery", 1);
        const auto failed =
            f.OnOutcome(fixture.resolver, "applyBatch", batch, {fixture.String("downloads"), V::Ref(ops)});
        REQUIRE(failed.exception.IsValid());
        CHECK(f.linker.Class(failed.exception_class).descriptor == "Landroid/content/OperationApplicationException;");
    }
}

TEST_CASE("API19 downloads provider streams progress completion broadcast and file bytes") {
    DownloadsFixture f;
    const auto id = f.Enqueue();
    REQUIRE(id > 0);
    f.Until([&] { return f.Query(id).current > 0; });
    const auto first = f.Query(id);
    CHECK(first.status == 2);
    CHECK(first.current > 0);
    CHECK(first.current < first.total);
    CHECK(first.total == 131072);
    CHECK(f.completed.empty());
    f.gate->release = true;
    f.Until([&] { return f.Query(id).status == 8; });
    f.Until([&] { return !f.completed.empty(); });
    CHECK(f.completed == std::vector<std::int64_t>{id});
    CHECK(f.changes > 0);
    const auto last = f.Query(id);
    CHECK(last.current > first.current);
    CHECK(last.current == last.total);
    CHECK(f.Open(id) == Payload());
    CHECK(f.Remove(id) == 1);
    CHECK_FALSE(f.Query(id).exists);
    CHECK_THROWS_AS(static_cast<void>(f.f.context->vfs->Stat("/sdcard/maps/map.zip")), VfsError);
}

TEST_CASE("API19 downloads provider translates HTTP 404 and follows redirect chunked bodies") {
    DownloadsFixture f;
    const auto missing = f.Enqueue("/missing");
    f.Until([&] { return f.Query(missing).status == 16; });
    CHECK(f.Query(missing).reason == 404);
    const auto redirected = f.Enqueue("/redirect", "/sdcard/maps/redirect.zip");
    f.Until([&] { return f.Query(redirected).status == 8; });
    CHECK(f.Open(redirected) == Payload());
    CHECK(f.server.Accepted() >= 3);
}

TEST_CASE("API19 downloads provider pauses offline and removes an active transfer") {
    SUBCASE("offline is waiting for network") {
        DownloadsFixture f(false);
        const auto id = f.Enqueue();
        f.Until([&] { return f.Query(id).status == 4; });
        CHECK(f.Query(id).reason == 2);
        CHECK(f.server.Accepted() == 0);
        CHECK(f.completed.empty());
    }
    SUBCASE("remove cancels and deletes partial files") {
        DownloadsFixture f;
        const auto id = f.Enqueue();
        f.Until([&] { return f.Query(id).current > 0; });
        CHECK(f.Remove(id) == 1);
        CHECK_FALSE(f.Query(id).exists);
        CHECK_THROWS_AS(static_cast<void>(f.f.context->vfs->Stat("/sdcard/maps/map.zip")), VfsError);
        const auto temp =
            "/data/data/" + f.f.context->package_name + "/cache/ogplay-downloads/" + std::to_string(id) + ".part";
        CHECK_THROWS_AS(static_cast<void>(f.f.context->vfs->Stat(temp)), VfsError);
        CHECK(f.completed.empty());
    }
}

TEST_CASE("API19 downloads provider checks the application INTERNET and storage grants") {
    DownloadsFixture f;
    f.f.context->granted_permissions.erase("android.permission.INTERNET");
    const auto request = f.Request();
    const auto root = f.f.vm.ProtectReferences(std::array{request});
    auto outcome = f.f.OnOutcome(f.manager, "enqueue", "(Landroid/app/DownloadManager$Request;)J", {V::Ref(request)});
    REQUIRE(outcome.exception.IsValid());
    CHECK(f.f.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/SecurityException;");
    CHECK(f.server.Accepted() == 0);
    f.f.context->granted_permissions.insert("android.permission.INTERNET");
    f.f.context->granted_permissions.erase("android.permission.WRITE_EXTERNAL_STORAGE");
    outcome = f.f.OnOutcome(f.manager, "enqueue", "(Landroid/app/DownloadManager$Request;)J", {V::Ref(request)});
    REQUIRE(outcome.exception.IsValid());
    CHECK(f.f.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/SecurityException;");
}

TEST_CASE("API19 downloads provider supports completed files status filters and restart") {
    DownloadsFixture f;
    for (const auto* path : {"/sdcard", "/sdcard/maps"}) {
        try {
            f.f.context->vfs->CreateDirectory(path);
        } catch (const VfsError& error) {
            REQUIRE(error.ErrorNumber() == 17);
        }
    }
    const auto payload = Payload();
    f.f.context->vfs->PutFile("/sdcard/maps/local.zip", std::as_bytes(std::span(payload.data(), payload.size())), true);
    const auto local =
        f.f.On(f.manager, "addCompletedDownload",
               "(Ljava/lang/String;Ljava/lang/String;ZLjava/lang/String;Ljava/lang/String;JZ)J",
               {f.String("Local map"), f.String("Imported"), V::Int(0), f.String("application/zip"),
                f.String("/sdcard/maps/local.zip"), V::Long(static_cast<std::int64_t>(payload.size())), V::Int(1)})
            .AsLong();
    CHECK(f.Query(local).status == 8);
    CHECK(f.Query(local).total == static_cast<std::int64_t>(payload.size()));
    CHECK(f.Open(local) == payload);
    const auto mime = f.f.On(f.resolver, "getType", "(Landroid/net/Uri;)Ljava/lang/String;",
                             {V::Ref(f.Uri("content://downloads/my_downloads/" + std::to_string(local)))})
                          .ref;
    CHECK(f.f.vm.StringUtf8(mime) == "application/zip");
    const auto query = f.f.New("Landroid/app/DownloadManager$Query;");
    const auto root = f.f.vm.ProtectReferences(std::array{query});
    static_cast<void>(f.f.On(query, "setFilterByStatus", "(I)Landroid/app/DownloadManager$Query;", {V::Int(8)}));
    static_cast<void>(f.f.On(query, "orderBy", "(Ljava/lang/String;I)Landroid/app/DownloadManager$Query;",
                             {f.String("total_size"), V::Int(1)}));
    const auto cursor =
        f.f.On(f.manager, "query", "(Landroid/app/DownloadManager$Query;)Landroid/database/Cursor;", {V::Ref(query)})
            .ref;
    CHECK(f.f.On(cursor, "getCount", "()I").AsInt() == 1);
    static_cast<void>(f.f.On(cursor, "close", "()V"));
    const auto remote = f.Enqueue("/chunked", "");
    f.Until([&] { return f.Query(remote).status == 8; });
    const auto before = f.server.Accepted();
    static_cast<void>(f.f.On(f.manager, "restartDownload", "([J)V", {V::Ref(f.IdArray(remote))}));
    f.Until([&] { return f.Query(remote).status == 8 && f.server.Accepted() > before; });
    CHECK(f.Open(remote) == payload);
    CHECK(f.Remove(local) == 1);
    CHECK_THROWS_AS(static_cast<void>(f.f.context->vfs->Stat("/sdcard/maps/local.zip")), VfsError);
}

TEST_CASE("API19 downloads provider follows simulated WiFi connectivity and network masks") {
    DownloadsFixture f;
    f.f.context->device_state.network.wifi_enabled = false;
    const auto id = f.Enqueue("/chunked");
    f.Until([&] { return f.Query(id).status == 4; });
    CHECK(f.Query(id).reason == 2);
    CHECK(f.server.Accepted() == 0);
    f.f.context->device_state.network.wifi_enabled = true;
    f.Until([&] { return f.Query(id).status == 8; });
    const auto request = f.Request("/chunked", "/sdcard/maps/mobile-only.zip");
    const auto root = f.f.vm.ProtectReferences(std::array{request});
    static_cast<void>(
        f.f.On(request, "setAllowedNetworkTypes", "(I)Landroid/app/DownloadManager$Request;", {V::Int(1)}));
    const auto mobile =
        f.f.On(f.manager, "enqueue", "(Landroid/app/DownloadManager$Request;)J", {V::Ref(request)}).AsLong();
    f.Until([&] { return f.Query(mobile).status == 4; });
    CHECK(f.Query(mobile).reason == 2);
}
