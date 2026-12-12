#include "android_value_fixture.h"
#include "ogplay/runtime/jni/host_copy_payload_provider.h"
#include "boot_dex.h"
#include "container_traversal_fixture.h"
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/loader/apk.h"
#include "ogplay/runtime/database/database_runtime.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/network_runtime.h"
#include "ogplay/runtime/net/guest_network.h"
#include "../runtime/host_network_fixture.h"
#include "runtime/integration/guest_network_environment.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/hal/clock.h"
#include "interpreter_backends.h"

namespace {
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

std::optional<std::vector<std::uint8_t>> ReadLocalAngryBirdsDex() {
    const auto path = std::filesystem::path(OGPLAY_SOURCE_DIR) / ".local" / "games" / "com.rovio.angrybirds_2.3.0.apk";
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return std::nullopt;
    const std::vector<char> raw{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    std::vector<std::byte> apk(raw.size());
    std::memcpy(apk.data(), raw.data(), raw.size());
    const auto dex = ogplay::loader::ReadApkEntry(apk, ogplay::loader::ParseApkArchive(apk), "classes.dex");
    std::vector<std::uint8_t> result(dex.size());
    std::memcpy(result.data(), dex.data(), dex.size());
    return result;
}

std::vector<std::byte> MakeStoredZip(const std::string_view name, const std::span<const std::byte> payload) {
    const auto append16 = [](std::vector<std::byte>& bytes, std::uint16_t value) {
        for (unsigned shift = 0; shift < 16; shift += 8)
            bytes.push_back(static_cast<std::byte>(value >> shift));
    };
    const auto append32 = [](std::vector<std::byte>& bytes, std::uint32_t value) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<std::byte>(value >> shift));
    };
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : payload) {
        crc ^= std::to_integer<std::uint8_t>(byte);
        for (unsigned bit = 0; bit < 8; ++bit) {
            const auto mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0xedb88320U & mask);
        }
    }
    crc = ~crc;
    const auto append_name = [&](std::vector<std::byte>& bytes) {
        for (const auto value : name) {
            bytes.push_back(static_cast<std::byte>(value));
        }
    };
    std::vector<std::byte> bytes;
    append32(bytes, 0x04034b50U);
    append16(bytes, 20);
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 0);
    append32(bytes, crc);
    append32(bytes, static_cast<std::uint32_t>(payload.size()));
    append32(bytes, static_cast<std::uint32_t>(payload.size()));
    append16(bytes, static_cast<std::uint16_t>(name.size()));
    append16(bytes, 0);
    append_name(bytes);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    const auto central_offset = static_cast<std::uint32_t>(bytes.size());
    append32(bytes, 0x02014b50U);
    append16(bytes, 20);
    append16(bytes, 20);
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 0);
    append32(bytes, crc);
    append32(bytes, static_cast<std::uint32_t>(payload.size()));
    append32(bytes, static_cast<std::uint32_t>(payload.size()));
    append16(bytes, static_cast<std::uint16_t>(name.size()));
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 0);
    append32(bytes, 0);
    append32(bytes, 0);
    append_name(bytes);
    const auto central_size = static_cast<std::uint32_t>(bytes.size()) - central_offset;
    append32(bytes, 0x06054b50U);
    append16(bytes, 0);
    append16(bytes, 0);
    append16(bytes, 1);
    append16(bytes, 1);
    append32(bytes, central_size);
    append32(bytes, central_offset);
    append16(bytes, 0);
    return bytes;
}

void SingleBootJar(DexVmAndroidContext& context, std::vector<std::byte> bytes) {
    BootClasspathJar jar;
    jar.guest_path = "/system/framework/ogplay.jar";
    jar.bytes = ogplay::test::OwnedMapping(std::move(bytes));
    jar.archive = ogplay::loader::ParseApkArchive(jar.bytes.bytes);
    context.boot_classpath = {std::move(jar)};
}

// The production SQLiteGlobal reads StatFs("/data") before opening a database.
// A bare in-memory VFS has no quota volume; mount a real test-owned sandbox.
struct SqliteSandboxRoot final {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("ogplay-sqlite-" + std::to_string(ogplay::hal::Clock::SteadyTimestampNs()));

    SqliteSandboxRoot() { std::filesystem::create_directories(path); }

    ~SqliteSandboxRoot() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

struct NetworkSqliteVm final {
    ogplay::base::CapabilityLedger ledger;
    ogplay::base::Logger logger;
    SqliteSandboxRoot sandbox_root;
    std::unique_ptr<SandboxStore> sandbox;
    VirtualFileSystem vfs;
    DexVmIoVfsAdapter io_file_system{vfs};
    std::shared_ptr<DexVmAndroidContext> context{std::make_shared<DexVmAndroidContext>()};
    // The process socket stack, offline unless a test switches it.
    std::unique_ptr<net::GuestNetworkStack> network;
    std::unique_ptr<ogplay::test::container_traversal::AndroidTestRuntime> runtime;
    JavaObjectModel& model;
    DexClassLinker& linker;
    Interpreter& vm;
    VmThreadRuntime& threads;
    std::int32_t helper_create_calls{};
    std::int32_t helper_upgrade_calls{};
    std::int32_t helper_old_version{};
    std::int32_t helper_new_version{};
    bool helper_create_throws{};
    std::shared_ptr<database::Connection> thread_connection;
    std::atomic<bool> thread_query_entered{};
    std::atomic<bool> thread_query_interrupted{};

    explicit NetworkSqliteVm(const InterpreterBackend backend = InterpreterBackend::threaded,
                             std::vector<std::uint8_t> app_dex = {}, std::string package_name = "test.game",
                             const bool sealed_classpath = false)
        : runtime([&] {
              static_cast<void>(sealed_classpath);
              ogplay::test::BindBootDexArchive(*context);
              context->package_name = package_name;
              context->vfs = &vfs;
              network = std::make_unique<net::GuestNetworkStack>(vfs, net::GuestNetworkConfig{});
              context->network = network.get();
              auto catalog = AndroidIntrinsicCatalog(context);
              auto helper = IntrinsicClassBuilder::Class("Ltest/SqliteOpenHelperFixture;",
                                                         "Landroid/database/sqlite/SQLiteOpenHelper;");
              helper.OverrideMethod(
                  "onCreate", "(Landroid/database/sqlite/SQLiteDatabase;)V", [this](IntrinsicContext&) {
                      ++helper_create_calls;
                      if (helper_create_throws) {
                          REQUIRE(context->sqlite_connections.size() == 1);
                          const auto database = context->sqlite_connections.begin()->second;
                          database->Execute("CREATE TABLE callback_partial(value INTEGER)");
                          throw VmJavaThrow{"Ljava/lang/RuntimeException;", "injected onCreate failure"};
                      }
                      return VmValue::Void();
                  });
              helper.OverrideMethod("onUpgrade", "(Landroid/database/sqlite/SQLiteDatabase;II)V",
                                    [this](IntrinsicContext& call) {
                                        ++helper_upgrade_calls;
                                        helper_old_version = call.arguments[1].AsInt();
                                        helper_new_version = call.arguments[2].AsInt();
                                        return VmValue::Void();
                                    });
              auto sqlite_worker = IntrinsicClassBuilder::Class("Ltest/SqliteWorker;", "Ljava/lang/Thread;");
              sqlite_worker.OverrideMethod("run", "()V", [this](IntrinsicContext&) {
                  thread_query_entered = true;
                  std::this_thread::yield();
                  try {
                      static_cast<void>(thread_connection->Query("WITH RECURSIVE n(x) AS (VALUES(0) UNION ALL SELECT "
                                                                 "x+1 FROM n WHERE x<100000000) SELECT sum(x) FROM n"));
                  } catch (const std::runtime_error&) {
                      thread_query_interrupted = true;
                  }
                  return VmValue::Void();
              });
              std::vector<IntrinsicClassDecl> test_catalog;
              test_catalog.push_back(std::move(helper).Build());
              test_catalog.push_back(std::move(sqlite_worker).Build());
              catalog.insert(catalog.end(), test_catalog.begin(), test_catalog.end());
              if (app_dex.empty()) app_dex = ogplay::test::native_library::ReadDexFixture("application.dex");
              return std::make_unique<ogplay::test::container_traversal::AndroidTestRuntime>(
                  context, ledger, logger, std::move(catalog), std::move(app_dex),
                  InterpreterConfig{.backend = backend}, &vfs);
          }()),
          model(runtime->bridge->Model()), linker(runtime->bridge->Linker()), vm(runtime->bridge->Vm()),
          threads(runtime->bridge->Threads()) {
        vm.IO().SetFileSystem(&io_file_system);
        vm.SetLogger(&logger);
        vm.Monitors().SetTimeSource([] { return std::int64_t{1000}; });
        sandbox =
            SandboxStore::Open(sandbox_root.path / context->package_name, context->package_name, context->package_name);
        const std::vector<std::string> roots{"/data/data/" + context->package_name, "/sdcard"};
        vfs.AttachSandbox(*sandbox, roots);
        REQUIRE(vfs.StatVfs("/data").values[0] > 0);
        vfs.CreateDirectory("/data/data/" + context->package_name + "/databases");
    }

    ~NetworkSqliteVm() { ReleaseAndroidDatabaseResources(context); }

    // Replaces the process socket stack, as a session in another mode would have it.
    void UseNetwork(const net::NetworkMode mode, ogplay::hal::HostNetwork* host = nullptr) {
        network = std::make_unique<net::GuestNetworkStack>(vfs, net::GuestNetworkConfig{.mode = mode, .host = host});
        context->network = network.get();
        vm.Network().Configure(network.get());
    }

    VmObjectRef New(const char* descriptor, const char* constructor = "()V", std::vector<VmValue> arguments = {}) {
        const auto object = vm.NewIntrinsicInstance(descriptor);
        const auto method = linker.FindDirectMethod(linker.ResolveDescriptor(descriptor), "<init>", constructor);
        REQUIRE(method.has_value());
        arguments.insert(arguments.begin(), VmValue::Ref(object));
        const auto outcome = vm.Call(*method, arguments);
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return object;
    }

    VmValue Static(const char* owner, const char* name, const char* descriptor, std::vector<VmValue> arguments = {}) {
        const auto method = linker.FindDirectMethod(linker.ResolveDescriptor(owner), name, descriptor);
        REQUIRE(method.has_value());
        const auto outcome = vm.Call(*method, arguments);
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return outcome.value;
    }

    VmCallOutcome StaticOutcome(const char* owner, const char* name, const char* descriptor,
                                std::vector<VmValue> arguments = {}) {
        const auto method = linker.FindDirectMethod(linker.ResolveDescriptor(owner), name, descriptor);
        REQUIRE(method.has_value());
        return vm.Call(*method, arguments);
    }

    VmValue On(VmObjectRef receiver, const char* name, const char* descriptor, std::vector<VmValue> arguments = {}) {
        const auto outcome = OnOutcome(receiver, name, descriptor, std::move(arguments));
        auto detail = (outcome.exception_class.IsValid() ? linker.Class(outcome.exception_class).descriptor + ": "
                                                         : std::string{}) +
                      outcome.exception_message;
        if (outcome.exception.IsValid()) {
            const auto cause_index =
                linker.FindVtableIndex(model.ObjectClass(outcome.exception), "getCause", "()Ljava/lang/Throwable;");
            if (cause_index.has_value()) {
                const std::array cause_arguments{VmValue::Ref(outcome.exception)};
                const auto cause =
                    vm.Call(linker.Class(model.ObjectClass(outcome.exception)).vtable[*cause_index], cause_arguments);
                if (!cause.exception.IsValid() && cause.value.ref.IsValid()) {
                    const auto cause_class = model.ObjectClass(cause.value.ref);
                    detail += " cause=" + linker.Class(cause_class).descriptor;
                    const auto message = vm.ThrowableMessage(cause.value.ref);
                    if (message.IsValid()) detail += ": " + vm.StringUtf8(message);
                }
            }
        }
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), detail);
        return outcome.value;
    }

    VmCallOutcome OnOutcome(VmObjectRef receiver, const char* name, const char* descriptor,
                            std::vector<VmValue> arguments = {}) {
        const auto owner = model.ObjectClass(receiver);
        const auto index = linker.FindVtableIndex(owner, name, descriptor);
        REQUIRE(index.has_value());
        arguments.insert(arguments.begin(), VmValue::Ref(receiver));
        return vm.Call(linker.Class(owner).vtable[*index], arguments);
    }

    VmObjectRef Strings(std::initializer_list<std::string_view> values) {
        const auto array =
            model.NewObjectArray(linker.ResolveDescriptor("[Ljava/lang/String;"),
                                 linker.ResolveDescriptor("Ljava/lang/String;"), static_cast<JniSize>(values.size()));
        std::int32_t index{};
        for (const auto value : values)
            model.SetObjectElement(array, index++, vm.NewStringUtf8(value));
        return array;
    }

    VmObjectRef NewHelper(const std::string_view name, const std::int32_t version) {
        const auto helper = vm.NewIntrinsicInstance("Ltest/SqliteOpenHelperFixture;");
        const auto constructor =
            linker.FindDirectMethod(linker.ResolveDescriptor("Landroid/database/sqlite/SQLiteOpenHelper;"), "<init>",
                                    "(Landroid/content/Context;Ljava/lang/String;Landroid/database/sqlite/"
                                    "SQLiteDatabase$CursorFactory;I)V");
        REQUIRE(constructor.has_value());
        const auto android_context = ogplay::test::MakeRomAppContext(vm, context);
        const std::array arguments{VmValue::Ref(helper), VmValue::Ref(android_context),
                                   VmValue::Ref(vm.NewStringUtf8(name)), VmValue::Ref(VmObjectRef{}),
                                   VmValue::Int(version)};
        const auto outcome = vm.Call(*constructor, arguments);
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return helper;
    }
};

std::vector<std::byte> ReadVfsFile(VirtualFileSystem& vfs, std::string_view path) {
    std::vector<std::byte> bytes(static_cast<std::size_t>(vfs.Stat(path).size));
    const auto descriptor = vfs.Open(path, {.read = true});
    std::size_t offset{};
    while (offset < bytes.size())
        offset += vfs.Read(descriptor, std::span(bytes).subspan(offset));
    vfs.Close(descriptor);
    return bytes;
}

void WriteVfsFile(VirtualFileSystem& vfs, std::string_view path, std::span<const std::byte> bytes) {
    const auto descriptor = vfs.Open(path, {.write = true, .create = true, .truncate = true});
    std::size_t offset{};
    while (offset < bytes.size())
        offset += vfs.Write(descriptor, bytes.subspan(offset));
    vfs.Flush(descriptor);
    vfs.Close(descriptor);
}

std::vector<std::byte> ReadHostFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    REQUIRE(input.good());
    const auto size = input.tellg();
    REQUIRE(size >= 0);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    input.seekg(0);
    input.read(reinterpret_cast<char*>(bytes.data()), size);
    REQUIRE(input.good());
    return bytes;
}

void WriteHostFile(const std::filesystem::path& path, const std::span<const std::byte> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}
}  // namespace

TEST_CASE("DVM-186 SQLite VFS opens and closes an empty database") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/empty.db");
    CHECK(connection->IsOpen());
    CHECK(connection->UserVersion() == 0);
    connection->Execute("CREATE TABLE probe (id INTEGER PRIMARY KEY, value TEXT)");
    connection->Flush();
    connection->Execute("INSERT INTO probe VALUES (1, 'ok')");
    connection->Flush();
    connection->Execute("BEGIN IMMEDIATE");
    connection->Execute("INSERT INTO probe VALUES (2, 'rollback')");
    connection->Execute("ROLLBACK");
    connection->Execute("BEGIN IMMEDIATE");
    connection->Execute("INSERT INTO probe VALUES (3, 'commit')");
    connection->Execute("COMMIT");
    CHECK(std::get<std::int64_t>(connection->Query("SELECT count(*) FROM probe").rows.at(0).at(0)) == 2);
}

TEST_CASE("DVM-186 memory databases stay memory only and file escapes fail") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto memory = database::Connection::Open(vfs, ":memory:");
    memory->Execute("CREATE TABLE value_table(value INTEGER)");
    memory->Execute("INSERT INTO value_table VALUES(19)");
    CHECK(std::get<std::int64_t>(memory->Query("SELECT value FROM value_table").rows[0][0]) == 19);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat(":memory:")), VfsError);

    auto file = database::Connection::Open(vfs, "/data/scope.db");
    CHECK_THROWS_WITH_AS(file->Execute("ATTACH '/data/other.db' AS other"), doctest::Contains("not authorized"),
                         std::runtime_error);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/data/other.db")), VfsError);
    const auto original_mode = std::get<std::string>(file->Query("PRAGMA journal_mode").rows.at(0).at(0));
    CHECK(std::get<std::string>(file->Query("PRAGMA journal_mode=WAL").rows.at(0).at(0)) == original_mode);
    CHECK(std::get<std::string>(file->Query("PRAGMA journal_mode").rows.at(0).at(0)) == original_mode);
}

TEST_CASE("DVM-186 SQLite time comes from the injected process clock") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/time.db", {}, [] { return std::int64_t{0}; });
    CHECK(std::get<std::string>(connection->Query("SELECT datetime('now')").rows[0][0]) == "1970-01-01 00:00:00");
}

TEST_CASE("DVM-186 SQLite preserves values indexes and trigger effects") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/types.db");
    connection->Execute("CREATE TABLE typed(id INTEGER PRIMARY KEY, nullable, real_value REAL, "
                        "text_value TEXT, blob_value BLOB)");
    connection->Execute("CREATE INDEX typed_text ON typed(text_value)");
    connection->Execute("CREATE TABLE audit(inserted INTEGER)");
    connection->Execute("CREATE TRIGGER typed_insert AFTER INSERT ON typed BEGIN INSERT INTO "
                        "audit VALUES(new.id); END");
    const std::array<database::Value, 5> values{std::int64_t{7}, std::monostate{}, 3.25, std::string{"你好"},
                                                std::vector<std::byte>{std::byte{0}, std::byte{0xff}}};
    connection->Execute("INSERT INTO typed VALUES(?,?,?,?,?)", values);
    const auto result = connection->Query("SELECT nullable,real_value,text_value,blob_value FROM typed "
                                          "INDEXED BY typed_text WHERE text_value='你好'");
    REQUIRE(result.rows.size() == 1);
    CHECK(std::holds_alternative<std::monostate>(result.rows[0][0]));
    CHECK(std::get<double>(result.rows[0][1]) == doctest::Approx(3.25));
    CHECK(std::get<std::string>(result.rows[0][2]) == "你好");
    CHECK(std::get<std::vector<std::byte>>(result.rows[0][3]) == std::vector<std::byte>{std::byte{0}, std::byte{0xff}});
    CHECK(std::get<std::int64_t>(connection->Query("SELECT inserted FROM audit").rows[0][0]) == 7);
}

TEST_CASE("DVM-186 SQLite VFS journal and writer locks are real") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto first = database::Connection::Open(vfs, "/data/locks.db");
    first->Execute("CREATE TABLE values_table (value INTEGER)");
    auto second = database::Connection::Open(vfs, "/data/locks.db");
    first->Execute("BEGIN IMMEDIATE");
    first->Execute("INSERT INTO values_table VALUES (1)");
    CHECK(vfs.Stat("/data/locks.db-journal").size > 0);
    CHECK_THROWS(second->Execute("INSERT INTO values_table VALUES (2)"));
    first->Execute("ROLLBACK");
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/data/locks.db-journal")), VfsError);
    second->Execute("INSERT INTO values_table VALUES (3)");
    CHECK(std::get<std::int64_t>(second->Query("SELECT value FROM values_table").rows.at(0).at(0)) == 3);
}

TEST_CASE("DVM-186 SQLite busy timeout lets a waiting writer continue after commit") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto first = database::Connection::Open(vfs, "/data/busy.db");
    first->Execute("CREATE TABLE values_table (value INTEGER)");
    auto second = database::Connection::Open(vfs, "/data/busy.db");
    CHECK(std::get<std::int64_t>(first->Query("PRAGMA busy_timeout").rows.at(0).at(0)) == 2500);
    CHECK(std::get<std::int64_t>(second->Query("PRAGMA busy_timeout").rows.at(0).at(0)) == 2500);
    first->Execute("BEGIN IMMEDIATE");
    first->Execute("INSERT INTO values_table VALUES (1)");

    std::promise<void> started;
    auto ready = started.get_future();
    auto writer = std::async(std::launch::async, [&] {
        started.set_value();
        second->Execute("INSERT INTO values_table VALUES (2)");
    });
    ready.wait();
    CHECK(writer.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    first->Execute("COMMIT");
    CHECK_NOTHROW(writer.get());
    CHECK(std::get<std::int64_t>(second->Query("SELECT count(*) FROM values_table").rows.at(0).at(0)) == 2);
}

TEST_CASE("DVM-186 SQLite locks and journals share canonical VFS identity") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto first = database::Connection::Open(vfs, "/DATA/Alias.DB");
    first->Execute("CREATE TABLE values_table (value INTEGER)");
    auto second = database::Connection::Open(vfs, "/data/alias.db");
    first->Execute("BEGIN IMMEDIATE");
    first->Execute("INSERT INTO values_table VALUES (1)");
    CHECK(vfs.Stat("/data/alias.db-journal").size > 0);
    CHECK_THROWS_AS(second->Execute("BEGIN IMMEDIATE"), database::Error);
    first->Execute("ROLLBACK");
    second->Execute("BEGIN IMMEDIATE");
    second->Execute("ROLLBACK");
}

TEST_CASE("DVM-186 SQLite preserves empty blobs through both bind paths") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/blobs.db");
    connection->Execute("CREATE TABLE values_table (value BLOB NOT NULL)");
    const std::array<database::Value, 1> empty{std::vector<std::byte>{}};
    connection->Execute("INSERT INTO values_table VALUES (?)", empty);
    const auto statement = connection->Prepare("INSERT INTO values_table VALUES (?)");
    connection->Bind(statement, 1, std::vector<std::byte>{});
    connection->Execute(statement);
    connection->Finalize(statement);
    const auto result = connection->Query("SELECT typeof(value), length(value) FROM values_table");
    REQUIRE(result.rows.size() == 2);
    for (const auto& row : result.rows) {
        CHECK(std::get<std::string>(row[0]) == "blob");
        CHECK(std::get<std::int64_t>(row[1]) == 0);
    }
}

TEST_CASE("DVM-186 zero-byte databases reopen and initialize") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    const auto empty = vfs.Open("/data/empty.db", {.read = true, .write = true, .create = true});
    vfs.Close(empty);
    auto connection = database::Connection::Open(vfs, "/data/empty.db");
    connection->Execute("CREATE TABLE values_table (value INTEGER)");
    connection->Close();
    CHECK(vfs.Stat("/data/empty.db").size > 0);
}

TEST_CASE("DVM-186 SQLite open flags control creation and writes") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    CHECK_THROWS_AS(database::Connection::Open(vfs, "/data/missing.db", {}, {}, {}, {.create = false}),
                    database::Error);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/data/missing.db")), VfsError);
    auto writer = database::Connection::Open(vfs, "/data/existing.db");
    writer->Execute("CREATE TABLE values_table (value INTEGER)");
    writer->Close();
    auto reader =
        database::Connection::Open(vfs, "/data/existing.db", {}, {}, {}, {.read_only = true, .create = false});
    CHECK_THROWS_AS(reader->Execute("INSERT INTO values_table VALUES (1)"), database::Error);
    CHECK(std::get<std::int64_t>(reader->Query("SELECT count(*) FROM values_table").rows[0][0]) == 0);
}

TEST_CASE("DVM-186 API19 nativeOpen honors flags and maps open errors") {
    NetworkSqliteVm fixture;
    const auto open = [&](const std::string_view path, const int flags) {
        return fixture.StaticOutcome(
            "Landroid/database/sqlite/SQLiteConnection;", "nativeOpen", "(Ljava/lang/String;ILjava/lang/String;ZZ)I",
            {VmValue::Ref(fixture.vm.NewStringUtf8(path)), VmValue::Int(flags),
             VmValue::Ref(fixture.vm.NewStringUtf8("test")), VmValue::Int(0), VmValue::Int(0)});
    };
    const auto missing = open("/data/data/test.game/databases/missing.db", 0);
    REQUIRE(missing.exception.IsValid());
    CHECK(fixture.linker.Class(missing.exception_class).descriptor ==
          "Landroid/database/sqlite/SQLiteCantOpenDatabaseException;");
    CHECK_THROWS_AS(static_cast<void>(fixture.vfs.Stat("/data/data/test.game/databases/missing.db")), VfsError);
    const auto created = open("/data/data/test.game/databases/flags.db", 0x10000001);
    REQUIRE_FALSE(created.exception.IsValid());
    fixture.Static("Landroid/database/sqlite/SQLiteConnection;", "nativeClose", "(I)V",
                   {VmValue::Int(created.value.AsInt())});
    const auto readonly = open("/data/data/test.game/databases/flags.db", 1);
    REQUIRE_FALSE(readonly.exception.IsValid());
    fixture.Static("Landroid/database/sqlite/SQLiteConnection;", "nativeClose", "(I)V",
                   {VmValue::Int(readonly.value.AsInt())});
}

TEST_CASE("DVM-186 prepared statement tokens bind reset cancel and close") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/statements.db");
    connection->Execute("CREATE TABLE values_table (value INTEGER, text TEXT)");
    const auto insert = connection->Prepare("INSERT INTO values_table VALUES (?, ?)");
    CHECK(connection->ParameterCount(insert) == 2);
    CHECK(connection->IsReadOnly(insert) == false);
    connection->Bind(insert, 1, std::int64_t{7});
    connection->Bind(insert, 2, std::string{"first"});
    connection->Execute(insert);
    connection->Reset(insert);
    connection->Bind(insert, 1, std::int64_t{9});
    connection->Bind(insert, 2, std::string{"second"});
    connection->Execute(insert);
    connection->Finalize(insert);
    CHECK_THROWS(connection->Finalize(insert));

    const auto query = connection->Prepare("SELECT value, text FROM values_table ORDER BY value");
    CHECK(connection->IsReadOnly(query));
    CHECK(connection->ColumnCount(query) == 2);
    CHECK(connection->ColumnName(query, 1) == "text");
    const auto result = connection->Query(query);
    CHECK(result.rows.size() == 2);
    connection->Finalize(query);

    std::atomic<bool> cancelled{};
    std::thread worker([&] {
        try {
            static_cast<void>(connection->Query("WITH RECURSIVE n(x) AS (VALUES(0) UNION ALL SELECT x+1 FROM n "
                                                "WHERE x<100000000) SELECT sum(x) FROM n"));
        } catch (const std::runtime_error&) {
            cancelled = true;
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    connection->Cancel();
    worker.join();
    CHECK(cancelled);
    connection->Close();
    CHECK_FALSE(connection->IsOpen());
    CHECK_THROWS(static_cast<void>(connection->Prepare("SELECT 1")));
}

TEST_CASE("DVM-186 CursorWindow enforces payload capacity and stale tokens") {
    NetworkSqliteVm fixture;
    const auto token = fixture
                           .Static("Landroid/database/CursorWindow;", "nativeCreate", "(Ljava/lang/String;I)I",
                                   {VmValue::Ref(fixture.vm.NewStringUtf8("budget")), VmValue::Int(64)})
                           .AsInt();
    CHECK(fixture
              .Static("Landroid/database/CursorWindow;", "nativeSetNumColumns", "(II)Z",
                      {VmValue::Int(token), VmValue::Int(1)})
              .AsInt() == 1);
    CHECK(fixture.Static("Landroid/database/CursorWindow;", "nativeAllocRow", "(I)Z", {VmValue::Int(token)}).AsInt() ==
          1);
    CHECK(fixture
              .Static("Landroid/database/CursorWindow;", "nativePutString", "(ILjava/lang/String;II)Z",
                      {VmValue::Int(token), VmValue::Ref(fixture.vm.NewStringUtf8(std::string(40, 'a'))),
                       VmValue::Int(0), VmValue::Int(0)})
              .AsInt() == 1);
    const auto buffer = fixture.New("Landroid/database/CharArrayBuffer;", "(I)V", {VmValue::Int(1)});
    fixture.Static("Landroid/database/CursorWindow;", "nativeCopyStringToBuffer",
                   "(IIILandroid/database/CharArrayBuffer;)V",
                   {VmValue::Int(token), VmValue::Int(0), VmValue::Int(0), VmValue::Ref(buffer)});
    const auto buffer_class = fixture.model.ObjectClass(buffer);
    const auto data_field = fixture.linker.FindFieldRecursive(buffer_class, "data", "[C");
    const auto size_field = fixture.linker.FindFieldRecursive(buffer_class, "sizeCopied", "I");
    REQUIRE(data_field.has_value());
    REQUIRE(size_field.has_value());
    const auto buffer_slots = fixture.model.InstanceSlots(buffer);
    const auto chars = VmObjectRef(buffer_slots[fixture.linker.Field(*data_field).slot].bits);
    CHECK(fixture.model.ArrayLength(chars) == 40);
    CHECK(fixture.model.GetPrimitiveElement(chars, 0) == 'a');
    CHECK(buffer_slots[fixture.linker.Field(*size_field).slot].bits == 40);
    CHECK(fixture
              .Static("Landroid/database/CursorWindow;", "nativePutString", "(ILjava/lang/String;II)Z",
                      {VmValue::Int(token), VmValue::Ref(fixture.vm.NewStringUtf8(std::string(60, 'b'))),
                       VmValue::Int(0), VmValue::Int(0)})
              .AsInt() == 0);
    CHECK(fixture.Static("Landroid/database/CursorWindow;", "nativeAllocRow", "(I)Z", {VmValue::Int(token)}).AsInt() ==
          0);
    fixture.Static("Landroid/database/CursorWindow;", "nativeFreeLastRow", "(I)V", {VmValue::Int(token)});
    CHECK(fixture.Static("Landroid/database/CursorWindow;", "nativeAllocRow", "(I)Z", {VmValue::Int(token)}).AsInt() ==
          1);
    fixture.Static("Landroid/database/CursorWindow;", "nativeDispose", "(I)V", {VmValue::Int(token)});
    CHECK(fixture.StaticOutcome("Landroid/database/CursorWindow;", "nativeGetNumRows", "(I)I", {VmValue::Int(token)})
              .exception.IsValid());
}

TEST_CASE("CursorWindow numeric getters follow API19 type conversions") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm fixture(backend);
        const auto database =
            fixture
                .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                        "(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)"
                        "Landroid/database/sqlite/SQLiteDatabase;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8(":memory:")), VmValue::Ref(VmObjectRef{})})
                .ref;

        struct Sample {
            const char* sql;
            std::int64_t integer;
            double real;
        };

        // API19 android_database_CursorWindow.cpp uses strtoll(base 0), strtod and direct numeric casts.
        const Sample samples[] = {
            {"NULL", 0, 0.0},           {"''", 0, 0.0},
            {"'not-a-number'", 0, 0.0}, {"'010'", 8, 10.0},
            {"'0x10'", 16, 16.0},       {"'  -42suffix'", -42, -42.0},
            {"'12.75'", 12, 12.75},     {"'9223372036854775808'", 9223372036854775807LL, 9223372036854775808.0},
            {"19", 19, 19.0},           {"-12.75", -12, -12.75}};
        const auto query = [&](const std::string& sql) {
            const auto cursor =
                fixture
                    .On(database, "rawQuery", "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/Cursor;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8(sql)), VmValue::Ref(VmObjectRef{})})
                    .ref;
            REQUIRE(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
            return cursor;
        };
        for (const auto& sample : samples) {
            CAPTURE(sample.sql);
            const auto cursor = query(std::string("SELECT ") + sample.sql);
            CHECK(fixture.On(cursor, "getLong", "(I)J", {VmValue::Int(0)}).AsLong() == sample.integer);
            CHECK(fixture.On(cursor, "getDouble", "(I)D", {VmValue::Int(0)}).AsDouble() == sample.real);
            fixture.On(cursor, "close", "()V");
        }
        const auto blob = query("SELECT x'31'");
        for (const auto& [name, descriptor] : {std::pair{"getLong", "(I)J"}, std::pair{"getDouble", "(I)D"}}) {
            const auto outcome = fixture.OnOutcome(blob, name, descriptor, {VmValue::Int(0)});
            REQUIRE(outcome.exception.IsValid());
            CHECK(fixture.linker.Class(outcome.exception_class).descriptor ==
                  "Landroid/database/sqlite/SQLiteException;");
        }
        fixture.On(blob, "close", "()V");
        fixture.On(database, "close", "()V");
    }
}

TEST_CASE("DVM-186 CursorWindow streams required rows within its budget") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/window.db");
    connection->Execute("CREATE TABLE values_table (value TEXT)");
    for (int index = 0; index < 8; ++index)
        connection->Execute("INSERT INTO values_table VALUES (?)",
                            std::array<database::Value, 1>{std::string(20, static_cast<char>('a' + index))});
    const auto query = connection->Prepare("SELECT value FROM values_table ORDER BY rowid");
    const auto partial = connection->QueryWindow(query, 0, 5, false, 80);
    CHECK(partial.start_position == 4);
    CHECK(partial.total_rows == 7);
    REQUIRE(partial.rows.size() == 2);
    CHECK(std::get<std::string>(partial.rows[1][0]) == std::string(20, 'f'));
    const auto counted = connection->QueryWindow(query, 0, 5, true, 80);
    CHECK(counted.start_position == 4);
    CHECK(counted.total_rows == 8);
    REQUIRE(counted.rows.size() == 2);
    const auto oversized = connection->QueryWindow(query, 0, 0, true, 16);
    CHECK(oversized.total_rows == 8);
    CHECK(oversized.rows.empty());
    connection->Finalize(query);
}

TEST_CASE("DVM-186 hot rollback journal recovers a crash snapshot") {
    std::vector<std::byte> database_image;
    std::vector<std::byte> journal_image;
    {
        VirtualFileSystem crashed;
        crashed.CreateDirectory("/data");
        auto connection = database::Connection::Open(crashed, "/data/recover.db");
        connection->Execute("CREATE TABLE values_table (value INTEGER)");
        connection->Execute("INSERT INTO values_table VALUES (1)");
        connection->Execute("BEGIN IMMEDIATE");
        connection->Execute("UPDATE values_table SET value=2");
        database_image = ReadVfsFile(crashed, "/data/recover.db");
        journal_image = ReadVfsFile(crashed, "/data/recover.db-journal");
        CHECK_FALSE(journal_image.empty());
    }

    VirtualFileSystem recovered;
    recovered.CreateDirectory("/data");
    WriteVfsFile(recovered, "/data/recover.db", database_image);
    WriteVfsFile(recovered, "/data/recover.db-journal", journal_image);
    auto connection = database::Connection::Open(recovered, "/data/recover.db");
    CHECK(std::get<std::int64_t>(connection->Query("SELECT value FROM values_table").rows[0][0]) == 1);
    CHECK(recovered.Stat("/data/recover.db-journal").size == journal_image.size());
}

TEST_CASE("DVM-186 ENOSPC aborts a write without committing partial state") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    std::atomic<bool> full{};
    auto connection = database::Connection::Open(
        vfs, "/data/full.db",
        [&full](const database::IoOperation operation, const std::string_view) -> std::optional<int> {
            if (full && operation == database::IoOperation::write) return 28;
            return std::nullopt;
        });
    connection->Execute("CREATE TABLE values_table (value TEXT)");
    full = true;
    CHECK_THROWS_WITH_AS(connection->Execute("INSERT INTO values_table VALUES ('not-committed')"),
                         doctest::Contains("database or disk is full"), std::runtime_error);
    full = false;
    CHECK(std::get<std::int64_t>(connection->Query("SELECT count(*) FROM values_table").rows[0][0]) == 0);
    CHECK(std::get<std::string>(connection->Query("PRAGMA integrity_check").rows[0][0]) == "ok");
}

TEST_CASE("DVM-186 interrupted commit leaves a hot journal that rolls back") {
    VirtualFileSystem live;
    live.CreateDirectory("/data");
    std::atomic<bool> armed{};
    std::vector<std::byte> database_image;
    std::vector<std::byte> journal_image;
    auto connection = database::Connection::Open(
        live, "/data/interrupted.db",
        [&](const database::IoOperation operation, const std::string_view path) -> std::optional<int> {
            if (armed && operation == database::IoOperation::sync && path == "/data/interrupted.db") {
                database_image = ReadVfsFile(live, "/data/interrupted.db");
                journal_image = ReadVfsFile(live, "/data/interrupted.db-journal");
                armed = false;
                return 5;
            }
            return std::nullopt;
        });
    connection->Execute("CREATE TABLE values_table (value INTEGER)");
    connection->Execute("INSERT INTO values_table VALUES (1)");
    connection->Execute("BEGIN IMMEDIATE");
    connection->Execute("UPDATE values_table SET value=2");
    armed = true;
    CHECK_THROWS(connection->Execute("COMMIT"));
    REQUIRE_FALSE(database_image.empty());
    REQUIRE_FALSE(journal_image.empty());

    VirtualFileSystem recovered;
    recovered.CreateDirectory("/data");
    WriteVfsFile(recovered, "/data/interrupted.db", database_image);
    WriteVfsFile(recovered, "/data/interrupted.db-journal", journal_image);
    auto reopened = database::Connection::Open(recovered, "/data/interrupted.db");
    CHECK(std::get<std::int64_t>(reopened->Query("SELECT value FROM values_table").rows[0][0]) == 1);
    CHECK(std::get<std::string>(reopened->Query("PRAGMA integrity_check").rows[0][0]) == "ok");
    CHECK_THROWS_AS(static_cast<void>(recovered.Stat("/data/interrupted.db-journal")), VfsError);
}

TEST_CASE("DVM-186 independent sqlite tool interoperates in both directions") {
    const std::filesystem::path sqlite = R"(D:\01_software\android-sdk\platform-tools\sqlite3.exe)";
    if (!std::filesystem::exists(sqlite)) {
        MESSAGE("independent Android SDK sqlite3.exe is unavailable");
        return;
    }
    const auto root =
        std::filesystem::temp_directory_path() /
        ("ogplay-sqlite-interop-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    const auto cleanup = std::unique_ptr<void, std::function<void(void*)>>(reinterpret_cast<void*>(1), [&root](void*) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    });
    const auto host = root / "host.db";
    const auto output = root / "result.txt";
    const auto command = [&](const std::filesystem::path& database, const std::string_view sql,
                             const bool capture = false) {
        auto text = sqlite.string() + " \"" + database.string() + "\" \"" + std::string(sql) + "\"";
        if (capture) text += " > \"" + output.string() + "\"";
        return std::system(text.c_str());
    };

    REQUIRE(command(host, "CREATE TABLE interop(id INTEGER PRIMARY KEY, text TEXT, "
                          "payload BLOB, number INTEGER); INSERT INTO interop VALUES"
                          "(1,CAST(X'E4BDA0E5A5BD' AS TEXT),X'0001FF',"
                          "9223372036854775807);") == 0);
    VirtualFileSystem imported;
    imported.CreateDirectory("/data");
    WriteVfsFile(imported, "/data/interop.db", ReadHostFile(host));
    auto from_tool = database::Connection::Open(imported, "/data/interop.db");
    const auto first = from_tool->Query("SELECT text,payload,number FROM interop WHERE id=1");
    CHECK(std::get<std::string>(first.rows[0][0]) == "你好");
    CHECK(std::get<std::vector<std::byte>>(first.rows[0][1]) ==
          std::vector<std::byte>{std::byte{0}, std::byte{1}, std::byte{255}});
    CHECK(std::get<std::int64_t>(first.rows[0][2]) == 9223372036854775807LL);
    const std::array<database::Value, 3> inserted{
        std::string{"ogplay"}, std::vector<std::byte>{std::byte{0xaa}, std::byte{0x55}}, std::int64_t{-7}};
    from_tool->Execute("INSERT INTO interop(text,payload,number) VALUES(?,?,?)", inserted);
    from_tool->Close();
    WriteHostFile(host, ReadVfsFile(imported, "/data/interop.db"));
    REQUIRE(command(host,
                    "SELECT integrity_check FROM pragma_integrity_check; SELECT "
                    "text,hex(payload),number FROM interop WHERE id=2;",
                    true) == 0);
    const auto result_bytes = ReadHostFile(output);
    const std::string result(reinterpret_cast<const char*>(result_bytes.data()), result_bytes.size());
    CHECK(result.find("ok") != std::string::npos);
    CHECK(result.find("ogplay|AA55|-7") != std::string::npos);

    VirtualFileSystem created;
    created.CreateDirectory("/data");
    auto by_ogplay = database::Connection::Open(created, "/data/reverse.db");
    by_ogplay->Execute("CREATE TABLE reverse_path(value TEXT)");
    by_ogplay->Execute("INSERT INTO reverse_path VALUES('before')");
    by_ogplay->Close();
    const auto reverse_host = root / "reverse.db";
    WriteHostFile(reverse_host, ReadVfsFile(created, "/data/reverse.db"));
    REQUIRE(command(reverse_host, "UPDATE reverse_path SET value='after'; PRAGMA "
                                  "integrity_check;") == 0);
    VirtualFileSystem round_trip;
    round_trip.CreateDirectory("/data");
    WriteVfsFile(round_trip, "/data/reverse.db", ReadHostFile(reverse_host));
    auto reopened = database::Connection::Open(round_trip, "/data/reverse.db");
    CHECK(std::get<std::string>(reopened->Query("SELECT value FROM reverse_path").rows[0][0]) == "after");
    CHECK(std::get<std::string>(reopened->Query("PRAGMA integrity_check").rows[0][0]) == "ok");

    VirtualFileSystem crashed;
    crashed.CreateDirectory("/data");
    std::atomic<bool> capture_hot{};
    std::vector<std::byte> crash_database;
    std::vector<std::byte> crash_journal;
    auto crashing = database::Connection::Open(
        crashed, "/data/crash.db",
        [&](const database::IoOperation operation, const std::string_view path) -> std::optional<int> {
            if (capture_hot && operation == database::IoOperation::sync && path == "/data/crash.db") {
                crash_database = ReadVfsFile(crashed, "/data/crash.db");
                crash_journal = ReadVfsFile(crashed, "/data/crash.db-journal");
                capture_hot = false;
                return 5;
            }
            return std::nullopt;
        });
    crashing->Execute("CREATE TABLE crash_value(value INTEGER)");
    crashing->Execute("INSERT INTO crash_value VALUES(1)");
    crashing->Execute("BEGIN IMMEDIATE");
    crashing->Execute("UPDATE crash_value SET value=2");
    capture_hot = true;
    CHECK_THROWS(crashing->Execute("COMMIT"));
    REQUIRE_FALSE(crash_database.empty());
    REQUIRE_FALSE(crash_journal.empty());
    const auto crash_host = root / "crash.db";
    const auto crash_host_journal = root / "crash.db-journal";
    WriteHostFile(crash_host, crash_database);
    WriteHostFile(crash_host_journal, crash_journal);
    REQUIRE(command(crash_host, "SELECT value FROM crash_value; PRAGMA integrity_check;", true) == 0);
    const auto recovered_bytes = ReadHostFile(output);
    const std::string recovered_text(reinterpret_cast<const char*>(recovered_bytes.data()), recovered_bytes.size());
    CHECK(recovered_text.find("1") != std::string::npos);
    CHECK(recovered_text.find("ok") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(crash_host_journal));
}

TEST_CASE("DVM-186 close cancels active work and teardown is idempotent") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    auto connection = database::Connection::Open(vfs, "/data/close-race.db");
    auto context = std::make_shared<DexVmAndroidContext>();
    context->sqlite_connections.emplace(1U, connection);
    std::atomic<bool> entered{};
    std::atomic<bool> interrupted{};
    std::thread worker([&] {
        entered = true;
        try {
            static_cast<void>(connection->Query("WITH RECURSIVE n(x) AS (VALUES(0) UNION ALL SELECT x+1 FROM n "
                                                "WHERE x<100000000) SELECT sum(x) FROM n"));
        } catch (const std::runtime_error&) {
            interrupted = true;
        }
    });
    while (!entered)
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ReleaseAndroidDatabaseResources(context);
    worker.join();
    CHECK(interrupted);
    CHECK_FALSE(connection->IsOpen());
    CHECK(context->sqlite_connections.empty());
    CHECK_NOTHROW(ReleaseAndroidDatabaseResources(context));
    CHECK_NOTHROW(connection->Close());
}

TEST_CASE("DVM-194 SQLiteGlobal reads framework-res configuration") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm fixture(backend);
        const auto owner = fixture.linker.ResolveDescriptor("Landroid/database/sqlite/SQLiteGlobal;");
        const auto config = [&](const char* method, const char* signature) {
            const auto id = fixture.linker.FindDirectMethod(owner, method, signature);
            REQUIRE(id.has_value());
            CHECK(fixture.linker.Method(*id).kind == MethodKind::interpreted);
            REQUIRE(fixture.linker.Method(*id).code.has_value());
            return fixture.Static("Landroid/database/sqlite/SQLiteGlobal;", method, signature);
        };
        CHECK(fixture.vm.StringUtf8(config("getDefaultJournalMode", "()Ljava/lang/String;").ref) == "PERSIST");
        CHECK(fixture.vm.StringUtf8(config("getDefaultSyncMode", "()Ljava/lang/String;").ref) == "FULL");
        CHECK(fixture.vm.StringUtf8(config("getWALSyncMode", "()Ljava/lang/String;").ref) == "FULL");
        CHECK(config("getWALConnectionPoolSize", "()I").AsInt() == 4);
        CHECK(config("getJournalSizeLimit", "()I").AsInt() == 524288);
        CHECK(config("getWALAutoCheckpoint", "()I").AsInt() == 100);
        const auto resources =
            fixture.Static("Landroid/content/res/Resources;", "getSystem", "()Landroid/content/res/Resources;").ref;
        const auto resource_root = fixture.vm.ProtectReferences(std::array{resources});

        // The original CursorWindow clinit must consume the reviewed size too.
        const auto window = fixture.New("Landroid/database/CursorWindow;", "(Ljava/lang/String;)V",
                                        {VmValue::Ref(fixture.vm.NewStringUtf8("reviewed-size"))});
        fixture.On(window, "close", "()V");
        const auto missing = fixture.linker.ResolveDescriptor("Landroid/content/res/Resources$NotFoundException;");
        for (const auto id : {0x0104ffff})
            CHECK(fixture.OnOutcome(resources, "getString", "(I)Ljava/lang/String;", {VmValue::Int(id)})
                      .exception_class == missing);
        for (const auto id : {0x010effff})
            CHECK(fixture.OnOutcome(resources, "getInteger", "(I)I", {VmValue::Int(id)}).exception_class == missing);
    }
}

TEST_CASE("DVM-186 original database path runs on both interpreters") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm fixture(backend);
        auto database =
            fixture
                .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                        "(Ljava/lang/String;Landroid/database/sqlite/"
                        "SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/"
                        "SQLiteDatabase;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8("/data/data/test.game/databases/backends.db")),
                         VmValue::Ref(VmObjectRef{})})
                .ref;
        fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
                   {VmValue::Ref(fixture.vm.NewStringUtf8("CREATE TABLE backend_value(value INTEGER)"))});
        fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
                   {VmValue::Ref(fixture.vm.NewStringUtf8("INSERT INTO backend_value VALUES(19)"))});
        fixture.On(database, "close", "()V");
        database = fixture
                       .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                               "(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)"
                               "Landroid/database/sqlite/SQLiteDatabase;",
                               {VmValue::Ref(fixture.vm.NewStringUtf8("/data/data/test.game/databases/backends.db")),
                                VmValue::Ref(VmObjectRef{})})
                       .ref;
        const auto journal =
            fixture
                .On(database, "rawQuery", "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/Cursor;",
                    {VmValue::Ref(fixture.vm.NewStringUtf8("PRAGMA journal_mode")), VmValue::Ref(VmObjectRef{})})
                .ref;
        REQUIRE(fixture.On(journal, "moveToFirst", "()Z").AsInt() == 1);
        CHECK(fixture.vm.StringUtf8(fixture.On(journal, "getString", "(I)Ljava/lang/String;", {VmValue::Int(0)}).ref) ==
              "persist");
        fixture.On(journal, "close", "()V");
        const auto cursor = fixture
                                .On(database, "rawQuery",
                                    "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/"
                                    "Cursor;",
                                    {VmValue::Ref(fixture.vm.NewStringUtf8("SELECT value FROM backend_value")),
                                     VmValue::Ref(VmObjectRef{})})
                                .ref;
        CHECK(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
        CHECK(fixture.On(cursor, "getLong", "(I)J", {VmValue::Int(0)}).AsLong() == 19);
        fixture.On(cursor, "close", "()V");
        fixture.On(database, "close", "()V");
    }
}

TEST_CASE("DVM-186 real guest thread query is cancelled by teardown") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm fixture(backend);
        fixture.thread_connection =
            database::Connection::Open(fixture.vfs, "/data/data/test.game/databases/thread-close.db");
        fixture.context->sqlite_connections.emplace(77U, fixture.thread_connection);
        const auto worker = fixture.vm.NewIntrinsicInstance("Ltest/SqliteWorker;");
        fixture.threads.Start(worker, "sqlite-worker", fixture.threads.AllocateThreadId());
        while (!fixture.thread_query_entered)
            std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ReleaseAndroidDatabaseResources(fixture.context);
        fixture.threads.Join(worker);
        CHECK(fixture.thread_query_interrupted);
        CHECK_FALSE(fixture.thread_connection->IsOpen());
        CHECK(fixture.context->sqlite_connections.empty());
    }
}

TEST_CASE("DVM-186 GC marking competes safely with connection close") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm fixture(backend);
        const auto database =
            fixture
                .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                        "(Ljava/lang/String;Landroid/database/sqlite/"
                        "SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/"
                        "SQLiteDatabase;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8("/data/data/test.game/databases/gc-close.db")),
                         VmValue::Ref(VmObjectRef{})})
                .ref;
        REQUIRE(fixture.context->sqlite_connections.size() == 1);
        const auto connection = fixture.context->sqlite_connections.begin()->second;
        fixture.vm.SetGcIntegration({{}, {}, [database](const VmRootVisitor& visit) { visit(database); }});
        std::atomic<bool> entered{};
        std::atomic<bool> interrupted{};
        std::thread query([&] {
            entered = true;
            try {
                static_cast<void>(connection->Query("WITH RECURSIVE n(x) AS (VALUES(0) UNION ALL SELECT x+1 FROM n "
                                                    "WHERE x<100000000) SELECT sum(x) FROM n"));
            } catch (const std::runtime_error&) {
                interrupted = true;
            }
        });
        while (!entered)
            std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::thread closer([&] { connection->Close(); });
        const auto marked = fixture.vm.MarkReachable();
        closer.join();
        query.join();
        CHECK(marked.IsMarked(database));
        CHECK(interrupted);
        CHECK_FALSE(connection->IsOpen());
        CHECK_NOTHROW(ReleaseAndroidDatabaseResources(fixture.context));
    }
}

TEST_CASE("DVM-152 API 19 InetAddress owns address state and uses bounded DNS") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        NetworkSqliteVm fixture(backend);

        const auto ipv4 =
            fixture
                .Static("Ljava/net/InetAddress;", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8("192.0.2.9"))})
                .ref;
        CHECK(fixture.linker.Class(fixture.model.ObjectClass(ipv4)).descriptor == "Ljava/net/Inet4Address;");
        CHECK(fixture.vm.StringUtf8(fixture.On(ipv4, "getHostAddress", "()Ljava/lang/String;").ref) == "192.0.2.9");
        const auto endpoint = fixture.New("Ljava/net/InetSocketAddress;", "(Ljava/net/InetAddress;I)V",
                                          {VmValue::Ref(ipv4), VmValue::Int(8080)});
        const auto endpoint_roots = fixture.vm.ProtectReferences(std::array{ipv4, endpoint});
        static_cast<void>(fixture.vm.CollectGarbage("dvm152_endpoint_fields"));
        CHECK(fixture.On(endpoint, "getAddress", "()Ljava/net/InetAddress;").ref == ipv4);
        CHECK(fixture.On(endpoint, "getPort", "()I").AsInt() == 8080);

        const auto ipv6 =
            fixture
                .Static("Ljava/net/InetAddress;", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8("2001:db8::1"))})
                .ref;
        CHECK(fixture.linker.Class(fixture.model.ObjectClass(ipv6)).descriptor == "Ljava/net/Inet6Address;");
        CHECK(fixture.vm.StringUtf8(fixture.On(ipv6, "getHostAddress", "()Ljava/lang/String;").ref) == "2001:db8::1");

        ogplay::test::host_network::RedirectHostNetwork host({"game.test"});
        fixture.UseNetwork(net::NetworkMode::online, &host);
        const auto posix = fixture.New("Llibcore/io/Posix;");
        const auto hints = fixture.New("Llibcore/io/StructAddrinfo;");
        const auto addresses = fixture
                                   .On(posix, "getaddrinfo",
                                       "(Ljava/lang/String;Llibcore/io/StructAddrinfo;)[Ljava/net/"
                                       "InetAddress;",
                                       {VmValue::Ref(fixture.vm.NewStringUtf8("game.test")), VmValue::Ref(hints)})
                                   .ref;
        REQUIRE(fixture.model.ArrayLength(addresses) == 1);
        const auto resolved = fixture.model.GetObjectElement(addresses, 0);
        CHECK(host.Resolutions() == 1);
        CHECK(fixture.vm.StringUtf8(fixture.On(resolved, "getHostAddress", "()Ljava/lang/String;").ref) ==
              "203.0.113.10");
        CHECK(fixture.vm.StringUtf8(fixture.On(resolved, "getHostName", "()Ljava/lang/String;").ref) == "game.test");

        // Offline lookups fail like bionic's proxied getaddrinfo: EAI_NODATA.
        fixture.UseNetwork(net::NetworkMode::disabled);
        const auto offline =
            fixture.StaticOutcome("Ljava/net/InetAddress;", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;",
                                  {VmValue::Ref(fixture.vm.NewStringUtf8("game.test"))});
        REQUIRE(offline.exception.IsValid());
        CHECK(fixture.linker.Class(offline.exception_class).descriptor == "Ljava/net/UnknownHostException;");
        CHECK(offline.exception_message.find("No address associated with hostname") != std::string::npos);
        CHECK(host.Resolutions() == 1);
    }
}

TEST_CASE("DVM-153 API 19 URI parses creates normalizes and resolves in BootDex") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        NetworkSqliteVm fixture(backend);
        const auto input =
            fixture.vm.NewStringUtf8("http://chillingo-terms.chillingocloud.com/a/../getLatest?q=x%20y#f");
        const auto uri =
            fixture.Static("Ljava/net/URI;", "create", "(Ljava/lang/String;)Ljava/net/URI;", {VmValue::Ref(input)}).ref;
        CHECK(fixture.vm.StringUtf8(fixture.On(uri, "getHost", "()Ljava/lang/String;").ref) ==
              "chillingo-terms.chillingocloud.com");
        CHECK(fixture.vm.StringUtf8(fixture.On(uri, "getPath", "()Ljava/lang/String;").ref) == "/a/../getLatest");
        CHECK(fixture.vm.StringUtf8(fixture.On(uri, "getQuery", "()Ljava/lang/String;").ref) == "q=x y");
        const auto normalized = fixture.On(uri, "normalize", "()Ljava/net/URI;").ref;
        CHECK(fixture.vm.StringUtf8(fixture.On(normalized, "toString", "()Ljava/lang/String;").ref) ==
              "http://chillingo-terms.chillingocloud.com/getLatest?q=x%20y#f");
        const auto resolved = fixture
                                  .On(normalized, "resolve", "(Ljava/lang/String;)Ljava/net/URI;",
                                      {VmValue::Ref(fixture.vm.NewStringUtf8("terms.json"))})
                                  .ref;
        CHECK(fixture.vm.StringUtf8(fixture.On(resolved, "toString", "()Ljava/lang/String;").ref) ==
              "http://chillingo-terms.chillingocloud.com/terms.json");
        CHECK(fixture.On(uri, "equals", "(Ljava/lang/Object;)Z", {VmValue::Ref(uri)}).AsInt() == 1);

        const auto invalid = fixture.StaticOutcome("Ljava/net/URI;", "create", "(Ljava/lang/String;)Ljava/net/URI;",
                                                   {VmValue::Ref(fixture.vm.NewStringUtf8("http://bad host/"))});
        REQUIRE(invalid.exception.IsValid());
        CHECK(fixture.linker.Class(invalid.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
    }
}

TEST_CASE("ProxySelector is the API 19 direct selector") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        NetworkSqliteVm fixture(backend);
        const auto selector =
            fixture.Static("Ljava/net/ProxySelector;", "getDefault", "()Ljava/net/ProxySelector;").ref;
        REQUIRE(selector.IsValid());
        const auto uri = fixture
                             .Static("Ljava/net/URI;", "create", "(Ljava/lang/String;)Ljava/net/URI;",
                                     {VmValue::Ref(fixture.vm.NewStringUtf8("http://game.test/"))})
                             .ref;
        const auto proxies =
            fixture.On(selector, "select", "(Ljava/net/URI;)Ljava/util/List;", {VmValue::Ref(uri)}).ref;
        REQUIRE(fixture.On(proxies, "size", "()I").AsInt() == 1);
        const auto proxy = fixture.On(proxies, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
        const auto type = fixture.On(proxy, "type", "()Ljava/net/Proxy$Type;").ref;
        CHECK(fixture.vm.StringUtf8(fixture.On(type, "name", "()Ljava/lang/String;").ref) == "DIRECT");
    }
}

TEST_CASE("DVM-88 ROM URL form codecs use API 19 charset behavior") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        NetworkSqliteVm fixture(backend);
        const auto utf8 = fixture.vm.NewStringUtf8("UTF-8");
        const std::u16string clear{u'a', u' ', u'b', u'+', u'c', u'/', 0x00e9U, 0xd83dU, 0xde00U};
        const auto input = fixture.model.NewString(clear);
        const auto encoded =
            fixture
                .Static("Ljava/net/URLEncoder;", "encode", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(input), VmValue::Ref(utf8)})
                .ref;
        CHECK(fixture.vm.StringUtf8(encoded) == "a+b%2Bc%2F%C3%A9%F0%9F%98%80");

        const auto decoded =
            fixture
                .Static("Ljava/net/URLDecoder;", "decode", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(encoded), VmValue::Ref(utf8)})
                .ref;
        CHECK(fixture.model.StringValue(decoded) == clear);

        const auto default_encoded =
            fixture
                .Static("Ljava/net/URLEncoder;", "encode", "(Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8("x y"))})
                .ref;
        CHECK(fixture.vm.StringUtf8(default_encoded) == "x+y");
        const auto default_decoded =
            fixture
                .Static("Ljava/net/URLDecoder;", "decode", "(Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(default_encoded)})
                .ref;
        CHECK(fixture.vm.StringUtf8(default_decoded) == "x y");

        const auto unchanged = fixture.vm.NewStringUtf8("plain");
        CHECK(fixture
                  .Static("Ljava/net/URLDecoder;", "decode", "(Ljava/lang/String;)Ljava/lang/String;",
                          {VmValue::Ref(unchanged)})
                  .ref == unchanged);

        const auto invalid = fixture.StaticOutcome(
            "Ljava/net/URLDecoder;", "decode", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
            {VmValue::Ref(fixture.vm.NewStringUtf8("bad%2")), VmValue::Ref(utf8)});
        REQUIRE(invalid.exception.IsValid());
        CHECK(fixture.linker.Class(invalid.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");

        for (const auto owner : {"Ljava/net/URLEncoder;", "Ljava/net/URLDecoder;"}) {
            const auto cls = fixture.linker.ResolveDescriptor(owner);
            const auto method = fixture.linker.FindDirectMethod(
                cls, owner == std::string_view("Ljava/net/URLEncoder;") ? "encode" : "decode",
                "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
            REQUIRE(method.has_value());
            CHECK(fixture.linker.Method(*method).kind != MethodKind::intrinsic);
        }
        const auto encode = [&](const std::string& text, const std::string& charset) {
            return fixture
                .Static("Ljava/net/URLEncoder;", "encode", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8(text)), VmValue::Ref(fixture.vm.NewStringUtf8(charset))})
                .ref;
        };
        const auto decode = [&](VmObjectRef text, VmObjectRef charset) {
            return fixture
                .Static("Ljava/net/URLDecoder;", "decode", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(text), VmValue::Ref(charset)})
                .ref;
        };
        const auto latin1 = fixture.vm.NewStringUtf8("ISO-8859-1");
        const auto latin_encoded = encode("é +", "ISO-8859-1");
        CHECK(fixture.vm.StringUtf8(latin_encoded) == "%E9+%2B");
        CHECK(fixture.vm.StringUtf8(decode(latin_encoded, latin1)) == "é +");
        // UriCodec encodes each escaped run separately. API19 NativeConverter opens ICU51
        // MIME UTF-16, whose default encoder writes a native-endian BOM on these LE hosts.
        const auto utf16_encoded = encode("é +", "UTF-16");
        CHECK(fixture.vm.StringUtf8(utf16_encoded) == "%FF%FE%E9%00+%FF%FE%2B%00");
        CHECK(fixture.vm.StringUtf8(decode(utf16_encoded, fixture.vm.NewStringUtf8("UTF-16"))) == "é +");
        const auto unicode_default = fixture
                                         .Static("Ljava/net/URLEncoder;", "encode",
                                                 "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(input)})
                                         .ref;
        CHECK(fixture.vm.StringUtf8(unicode_default) == "a+b%2Bc%2F%C3%A9%F0%9F%98%80");
        const auto charset =
            fixture.Static("Ljava/nio/charset/Charset;", "defaultCharset", "()Ljava/nio/charset/Charset;").ref;
        const auto charset_name = fixture.On(charset, "name", "()Ljava/lang/String;").ref;
        const auto default_unicode =
            fixture
                .Static("Ljava/net/URLDecoder;", "decode", "(Ljava/lang/String;)Ljava/lang/String;",
                        {VmValue::Ref(unicode_default)})
                .ref;
        CHECK(fixture.model.StringValue(default_unicode) ==
              fixture.model.StringValue(decode(unicode_default, charset_name)));
        for (const auto owner : {"Ljava/net/URLEncoder;", "Ljava/net/URLDecoder;"}) {
            const auto unsupported = fixture.StaticOutcome(
                owner, owner == std::string_view("Ljava/net/URLEncoder;") ? "encode" : "decode",
                "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                {VmValue::Ref(input), VmValue::Ref(fixture.vm.NewStringUtf8("x-OGPlay-unknown"))});
            REQUIRE(unsupported.exception.IsValid());
            CHECK(fixture.linker.Class(unsupported.exception_class).descriptor ==
                  "Ljava/nio/charset/UnsupportedCharsetException;");
        }
    }
}

TEST_CASE("DVM-88 URL parsing is value-only and offline failure starts at I/O") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        ogplay::test::host_network::RedirectHostNetwork host({"example.com"});
        NetworkSqliteVm fixture(backend);
        const auto url = fixture.New(
            "Ljava/net/URL;", "(Ljava/lang/String;)V",
            {VmValue::Ref(fixture.vm.NewStringUtf8("  HTTPS://user:pass@example.com:8443/a%20b?q=1#frag  "))});
        const auto text = [&](const char* name) {
            return fixture.vm.StringUtf8(fixture.On(url, name, "()Ljava/lang/String;").ref);
        };
        CHECK(text("getProtocol") == "https");
        CHECK(text("getAuthority") == "user:pass@example.com:8443");
        CHECK(text("getUserInfo") == "user:pass");
        CHECK(text("getHost") == "example.com");
        CHECK(fixture.On(url, "getPort", "()I").AsInt() == 8443);
        CHECK(fixture.On(url, "getDefaultPort", "()I").AsInt() == 443);
        CHECK(text("getPath") == "/a%20b");
        CHECK(text("getQuery") == "q=1");
        CHECK(text("getFile") == "/a%20b?q=1");
        CHECK(text("getRef") == "frag");
        CHECK(text("toExternalForm") == "https://user:pass@example.com:8443/a%20b?q=1#frag");
        CHECK(text("toString") == "https://user:pass@example.com:8443/a%20b?q=1#frag");

        const auto file_url = fixture.New("Ljava/net/URL;", "(Ljava/lang/String;)V",
                                          {VmValue::Ref(fixture.vm.NewStringUtf8("file:///data/save.dat"))});
        CHECK(fixture.vm.StringUtf8(fixture.On(file_url, "getAuthority", "()Ljava/lang/String;").ref).empty());
        CHECK(fixture.vm.StringUtf8(fixture.On(file_url, "toString", "()Ljava/lang/String;").ref) ==
              "file:///data/save.dat");
        CHECK(fixture.On(file_url, "getDefaultPort", "()I").AsInt() == -1);
        const auto file_io = fixture.OnOutcome(file_url, "openStream", "()Ljava/io/InputStream;");
        REQUIRE(file_io.exception.IsValid());
        CHECK(fixture.linker.Class(file_io.exception_class).descriptor == "Ljava/io/IOException;");

        // URL.java component constructors delegate to the five-argument form;
        // fixURL(false) preserves protocol/host, brackets IPv6 and splits #/?.
        constexpr auto five = "(Ljava/lang/String;Ljava/lang/String;ILjava/lang/String;Ljava/net/URLStreamHandler;)V";
        for (const auto count : {3, 4, 5}) {
            std::vector<VmValue> arguments{VmValue::Ref(fixture.vm.NewStringUtf8("http")),
                                           VmValue::Ref(fixture.vm.NewStringUtf8("::1"))};
            if (count != 3) arguments.push_back(VmValue::Int(8080));
            arguments.push_back(VmValue::Ref(fixture.vm.NewStringUtf8("relative?q=1#frag")));
            if (count == 5) arguments.push_back(VmValue::Ref(VmObjectRef{}));
            const auto signature = count == 3   ? "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V"
                                   : count == 4 ? "(Ljava/lang/String;Ljava/lang/String;ILjava/lang/String;)V"
                                                : five;
            const auto component = fixture.New("Ljava/net/URL;", signature, arguments);
            const auto component_text = [&](const char* name) {
                return fixture.vm.StringUtf8(fixture.On(component, name, "()Ljava/lang/String;").ref);
            };
            CHECK(component_text("getHost") == "[::1]");
            CHECK(component_text("getFile") == "/relative?q=1");
            CHECK(component_text("getPath") == "/relative");
            CHECK(component_text("getQuery") == "q=1");
            CHECK(component_text("getRef") == "frag");
            CHECK(fixture.On(component, "getPort", "()I").AsInt() == (count == 3 ? -1 : 8080));
            CHECK(component_text("toExternalForm") ==
                  (count == 3 ? "http://[::1]/relative?q=1#frag" : "http://[::1]:8080/relative?q=1#frag"));
        }
        const auto component_ctor =
            fixture.linker.FindDirectMethod(fixture.linker.ResolveDescriptor("Ljava/net/URL;"), "<init>", five);
        REQUIRE(component_ctor);
        const auto construct_component = [&](VmObjectRef protocol, int port, VmObjectRef handler) {
            const auto object = fixture.vm.NewIntrinsicInstance("Ljava/net/URL;");
            return fixture.vm.Call(*component_ctor, std::array{VmValue::Ref(object), VmValue::Ref(protocol),
                                                               VmValue::Ref(VmObjectRef{}), VmValue::Int(port),
                                                               VmValue::Ref(fixture.vm.NewStringUtf8("/file#fragment")),
                                                               VmValue::Ref(handler)});
        };
        const auto assert_exception = [&](const VmCallOutcome& result, const char* expected) {
            REQUIRE(result.exception.IsValid());
            CHECK(fixture.linker.Class(result.exception_class).descriptor == expected);
        };
        assert_exception(construct_component(VmObjectRef{}, -2, VmObjectRef{}), "Ljava/net/MalformedURLException;");
        assert_exception(construct_component(VmObjectRef{}, -1, VmObjectRef{}), "Ljava/lang/NullPointerException;");
        const auto handler = fixture.vm.NewIntrinsicInstance("Ljava/net/URLStreamHandler;");
        assert_exception(construct_component(fixture.vm.NewStringUtf8("http"), -1, handler),
                         "Ljava/net/MalformedURLException;");
        const auto ledger = fixture.ledger.Unimplemented();
        CHECK(std::any_of(ledger.begin(), ledger.end(),
                          [](const auto& hit) { return hit.id == "dexvm.url.custom_handler"; }));

        const auto offline = fixture.OnOutcome(url, "openConnection", "()Ljava/net/URLConnection;");
        REQUIRE_FALSE(offline.exception.IsValid());
        REQUIRE(offline.value.ref.IsValid());
        // API 19 HttpsHandler: the okhttp connection classes from the boot classpath.
        CHECK(fixture.linker.Class(fixture.model.ObjectClass(offline.value.ref)).descriptor ==
              "Lcom/android/okhttp/internal/http/HttpsURLConnectionImpl;");
        CHECK(fixture.On(offline.value.ref, "getURL", "()Ljava/net/URL;").ref == url);
        fixture.On(offline.value.ref, "disconnect", "()V");
        fixture.On(offline.value.ref, "disconnect", "()V");

        fixture.UseNetwork(net::NetworkMode::online, &host);
        const auto enabled_connection = fixture.OnOutcome(url, "openConnection", "()Ljava/net/URLConnection;");
        REQUIRE_FALSE(enabled_connection.exception.IsValid());
        REQUIRE(enabled_connection.value.ref.IsValid());
        CHECK(fixture.On(enabled_connection.value.ref, "getURL", "()Ljava/net/URL;").ref == url);
        CHECK(host.Resolutions() == 0);  // Opening a connection does not perform I/O.

        const auto url_class = fixture.linker.ResolveDescriptor("Ljava/net/URL;");
        const auto constructor = fixture.linker.FindDirectMethod(url_class, "<init>", "(Ljava/lang/String;)V");
        REQUIRE(constructor.has_value());
        const auto malformed_url = fixture.vm.NewIntrinsicInstance("Ljava/net/URL;");
        const auto malformed = fixture.vm.Call(
            *constructor, std::array{VmValue::Ref(malformed_url), VmValue::Ref(fixture.vm.NewStringUtf8("not a URL"))});
        REQUIRE(malformed.exception.IsValid());
        CHECK(fixture.linker.Class(malformed.exception_class).descriptor == "Ljava/net/MalformedURLException;");
    }
}

TEST_CASE("DVM-88 ROM sockets connect through the guest stack in process") {
    NetworkSqliteVm fixture;
    // new ServerSocket(0, 4, 127.0.0.1): API 19 PlainSocketImpl over libcore.io.Posix.
    const auto loopback =
        fixture
            .Static("Ljava/net/InetAddress;", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;",
                    {VmValue::Ref(fixture.vm.NewStringUtf8("127.0.0.1"))})
            .ref;
    const auto loopback_root = fixture.vm.ProtectReferences(std::array{loopback});
    const auto server = fixture.New("Ljava/net/ServerSocket;", "(IILjava/net/InetAddress;)V",
                                    {VmValue::Int(0), VmValue::Int(4), VmValue::Ref(loopback)});
    const auto server_root = fixture.vm.ProtectReferences(std::array{server});
    const auto port = fixture.On(server, "getLocalPort", "()I").AsInt();
    CHECK(port >= 32768);
    const auto factory = fixture.Static("Ljavax/net/SocketFactory;", "getDefault", "()Ljavax/net/SocketFactory;").ref;
    const auto client = fixture
                            .On(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                {VmValue::Ref(fixture.vm.NewStringUtf8("127.0.0.1")), VmValue::Int(port)})
                            .ref;
    const auto client_root = fixture.vm.ProtectReferences(std::array{client});
    CHECK(fixture.linker.Class(fixture.model.ObjectClass(client)).descriptor == "Ljava/net/Socket;");
    CHECK(fixture.On(client, "isConnected", "()Z").AsInt() == 1);
    const auto accepted = fixture.On(server, "accept", "()Ljava/net/Socket;").ref;
    const auto accepted_root = fixture.vm.ProtectReferences(std::array{accepted});
    const auto output = fixture.On(client, "getOutputStream", "()Ljava/io/OutputStream;").ref;
    fixture.On(output, "write", "(I)V", {VmValue::Int('Z')});
    const auto input = fixture.On(accepted, "getInputStream", "()Ljava/io/InputStream;").ref;
    CHECK(fixture.On(input, "read", "()I").AsInt() == 'Z');
    CHECK(fixture.On(accepted, "getPort", "()I").AsInt() == fixture.On(client, "getLocalPort", "()I").AsInt());
    // SO_TIMEOUT: a read without data fails with SocketTimeoutException.
    fixture.On(accepted, "setSoTimeout", "(I)V", {VmValue::Int(20)});
    const auto timed_out = fixture.OnOutcome(input, "read", "()I");
    REQUIRE(timed_out.exception.IsValid());
    CHECK(fixture.linker.Class(timed_out.exception_class).descriptor == "Ljava/net/SocketTimeoutException;");
    fixture.On(client, "close", "()V");
    CHECK(fixture.On(input, "read", "()I").AsInt() == -1);
    fixture.On(accepted, "close", "()V");
    fixture.On(server, "close", "()V");

    // Offline: a public address is unreachable.
    const auto unreachable =
        fixture.OnOutcome(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                          {VmValue::Ref(fixture.vm.NewStringUtf8("93.184.216.34")), VmValue::Int(80)});
    REQUIRE(unreachable.exception.IsValid());
    CHECK(fixture.linker.IsAssignable(fixture.linker.ResolveDescriptor("Ljava/net/SocketException;"),
                                      unreachable.exception_class));
    CHECK(unreachable.exception_message.find("ENETUNREACH") != std::string::npos);
}

TEST_CASE("DVM-88 ContentValues SQLite query persists through guest VFS") {
    NetworkSqliteVm fixture;
    const auto path = fixture.vm.NewStringUtf8("/data/data/test.game/databases/save.db");
    auto database = fixture
                        .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                                "(Ljava/lang/String;Landroid/database/sqlite/"
                                "SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/"
                                "SQLiteDatabase;",
                                {VmValue::Ref(path), VmValue::Ref(VmObjectRef(0))})
                        .ref;
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("CREATE TABLE saves (name TEXT, score INTEGER)"))});

    const auto values = fixture.New("Landroid/content/ContentValues;");
    fixture.On(values, "put", "(Ljava/lang/String;Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("name")), VmValue::Ref(fixture.vm.NewStringUtf8("slot-a"))});
    const auto score = fixture.New("Ljava/lang/Integer;", "(I)V", {VmValue::Int(42)});
    fixture.On(values, "put", "(Ljava/lang/String;Ljava/lang/Integer;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("score")), VmValue::Ref(score)});
    CHECK(fixture
              .On(database, "insert",
                  "(Ljava/lang/String;Ljava/lang/String;Landroid/content/"
                  "ContentValues;)J",
                  {VmValue::Ref(fixture.vm.NewStringUtf8("saves")), VmValue::Ref(VmObjectRef(0)), VmValue::Ref(values)})
              .AsLong() == 1);

    fixture.On(database, "close", "()V");
    const auto database_path = "/data/data/test.game/databases/save.db";
    const auto info = fixture.vfs.Stat(database_path);
    CHECK(info.size > 6);
    CHECK(info.writable);
    const auto image = fixture.vfs.Open(database_path, {.read = true});
    std::array<std::byte, 16> header{};
    CHECK(fixture.vfs.Read(image, header) == header.size());
    fixture.vfs.Close(image);
    CHECK(std::string_view(reinterpret_cast<const char*>(header.data()), header.size()) ==
          std::string_view("SQLite format 3\0", 16));

    database = fixture
                   .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                           "(Ljava/lang/String;Landroid/database/sqlite/"
                           "SQLiteDatabase$CursorFactory;)Landroid/database/"
                           "sqlite/SQLiteDatabase;",
                           {VmValue::Ref(path), VmValue::Ref(VmObjectRef(0))})
                   .ref;

    const auto cursor =
        fixture
            .On(database, "query",
                "(Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;[Ljava/"
                "lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/"
                "String;)Landroid/database/Cursor;",
                {VmValue::Ref(fixture.vm.NewStringUtf8("saves")), VmValue::Ref(fixture.Strings({"name", "score"})),
                 VmValue::Ref(fixture.vm.NewStringUtf8("name=?")), VmValue::Ref(fixture.Strings({"slot-a"})),
                 VmValue::Ref(VmObjectRef(0)), VmValue::Ref(VmObjectRef(0)), VmValue::Ref(VmObjectRef(0))})
            .ref;
    CHECK(fixture.On(cursor, "getCount", "()I").AsInt() == 1);
    CHECK(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
    CHECK(fixture.vm.StringUtf8(fixture.On(cursor, "getString", "(I)Ljava/lang/String;", {VmValue::Int(0)}).ref) ==
          "slot-a");
    CHECK(fixture.On(cursor, "getInt", "(I)I", {VmValue::Int(1)}).AsInt() == 42);

    const auto helper = fixture.NewHelper("helper.db", 1);
    const auto helper_database =
        fixture.On(helper, "getWritableDatabase", "()Landroid/database/sqlite/SQLiteDatabase;").ref;
    fixture.vm.SetGcIntegration({{}, {}, [helper](const VmRootVisitor& visit) { visit(helper); }});
    const auto marked = fixture.vm.MarkReachable();
    CHECK(marked.IsMarked(helper));
    CHECK(marked.IsMarked(helper_database));
}

TEST_CASE("DVM-186 real SQLite rawQuery constraints and transactions") {
    NetworkSqliteVm fixture;
    const auto database = fixture
                              .Static("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                                      "(Ljava/lang/String;Landroid/database/sqlite/"
                                      "SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/"
                                      "SQLiteDatabase;",
                                      {VmValue::Ref(fixture.vm.NewStringUtf8("/data/data/test.game/databases/real.db")),
                                       VmValue::Ref(VmObjectRef{})})
                              .ref;
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("CREATE TABLE values_table (id INTEGER PRIMARY KEY, "
                                                      "text_value TEXT UNIQUE, wide INTEGER)"))});
    fixture.On(database, "beginTransaction", "()V");
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("INSERT INTO values_table VALUES (1, 'rollback', "
                                                      "9223372036854775807)"))});
    fixture.On(database, "endTransaction", "()V");
    auto cursor = fixture
                      .On(database, "rawQuery",
                          "(Ljava/lang/String;[Ljava/lang/String;)Landroid/"
                          "database/Cursor;",
                          {VmValue::Ref(fixture.vm.NewStringUtf8("SELECT count(*) AS count FROM values_table")),
                           VmValue::Ref(VmObjectRef{})})
                      .ref;
    CHECK(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
    CHECK(fixture.On(cursor, "getLong", "(I)J", {VmValue::Int(0)}).AsLong() == 0);
    fixture.On(database, "beginTransaction", "()V");
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("INSERT INTO values_table VALUES (2, "
                                                      "'commit', 9223372036854775807)"))});
    fixture.On(database, "setTransactionSuccessful", "()V");
    fixture.On(database, "endTransaction", "()V");
    cursor = fixture
                 .On(database, "rawQuery",
                     "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/"
                     "Cursor;",
                     {VmValue::Ref(fixture.vm.NewStringUtf8("SELECT text_value, wide FROM values_table WHERE id=?")),
                      VmValue::Ref(fixture.Strings({"2"}))})
                 .ref;
    CHECK(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
    CHECK(fixture.vm.StringUtf8(fixture.On(cursor, "getString", "(I)Ljava/lang/String;", {VmValue::Int(0)}).ref) ==
          "commit");
    CHECK(fixture.On(cursor, "getLong", "(I)J", {VmValue::Int(1)}).AsLong() == 9223372036854775807LL);
    fixture.On(database, "beginTransaction", "()V");
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("INSERT INTO values_table VALUES (4, 'outer-rollback', 4)"))});
    fixture.On(database, "beginTransaction", "()V");
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("INSERT INTO values_table VALUES (5, 'inner-success', 5)"))});
    fixture.On(database, "setTransactionSuccessful", "()V");
    fixture.On(database, "endTransaction", "()V");
    fixture.On(database, "endTransaction", "()V");
    cursor = fixture
                 .On(database, "rawQuery",
                     "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/"
                     "Cursor;",
                     {VmValue::Ref(fixture.vm.NewStringUtf8("SELECT count(*) FROM values_table")),
                      VmValue::Ref(VmObjectRef{})})
                 .ref;
    CHECK(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
    CHECK(fixture.On(cursor, "getLong", "(I)J", {VmValue::Int(0)}).AsLong() == 1);
    const auto constraint =
        fixture.OnOutcome(database, "execSQL", "(Ljava/lang/String;)V",
                          {VmValue::Ref(fixture.vm.NewStringUtf8("INSERT INTO values_table VALUES (3, 'commit', 1)"))});
    CHECK(constraint.exception.IsValid());
    CHECK(fixture.linker.Class(constraint.exception_class).descriptor ==
          "Landroid/database/sqlite/SQLiteConstraintException;");
}

TEST_CASE("DVM-186 real APK cookie storage handles empty expired and valid databases") {
    const auto app_dex = ReadLocalAngryBirdsDex();
    if (!app_dex.has_value()) {
        MESSAGE("local Angry Birds 2.3.0 APK is unavailable; real APK matrix skipped");
        return;
    }
    const auto run = [&](const std::optional<std::int64_t> expiration) {
        NetworkSqliteVm fixture(InterpreterBackend::switch_dispatch, *app_dex, "com.rovio.angrybirds");
        constexpr std::string_view path = "/data/data/com.rovio.angrybirds/databases/cookiedb";
        if (expiration.has_value()) {
            auto database = database::Connection::Open(fixture.vfs, std::string(path));
            database->Execute("CREATE TABLE cookie (name TEXT PRIMARY KEY, "
                              "cookie_content TEXT, expires INTEGER)");
            database->SetUserVersion(2);
            const std::array<database::Value, 3> values{std::string(*expiration == 0 ? "expired" : "valid"),
                                                        std::string("{\"name\":\"valid\",\"value\":\"v\","
                                                                    "\"maxage\":3600}"),
                                                        *expiration};
            database->Execute("INSERT INTO cookie VALUES (?, ?, ?)", values);
            database->Close();
        }
        const auto android_context = ogplay::test::MakeRomAppContext(fixture.vm, fixture.context);
        const auto logger =
            fixture.Static("Lcom/burstly/lib/util/LoggerExt;", "getInstance", "()Lcom/burstly/lib/util/LoggerExt;").ref;
        fixture.On(logger, "setLogLevel", "(I)V", {VmValue::Int(7)});
        const auto storage = fixture.New("Lcom/burstly/lib/network/beans/cookie/SQLiteCookieStorage;",
                                         "(Landroid/content/Context;)V", {VmValue::Ref(android_context)});
        const auto manager_field =
            fixture.linker.FindFieldRecursive(fixture.model.ObjectClass(storage), "mCookieDatabase",
                                              "Lcom/burstly/lib/network/beans/cookie/"
                                              "SQLiteCookieStorage$CookiePersistanceManager;");
        REQUIRE(manager_field.has_value());
        const auto manager = VmObjectRef{static_cast<std::uint32_t>(
            fixture.model.InstanceSlots(storage)[fixture.linker.Field(*manager_field).slot].bits)};
        const auto saved = fixture.On(manager, "getSavedCookies", "()Ljava/util/List;").ref;
        const auto saved_count = fixture.On(saved, "size", "()I").AsInt();
        const auto valid_path = expiration.value_or(0) > 0;
        std::int32_t count{-1};
        if (!valid_path) {
            const auto outcome = fixture.OnOutcome(storage, "getValidCookies", "()Ljava/util/Collection;");
            REQUIRE_FALSE(outcome.exception.IsValid());
            count = fixture.On(outcome.value.ref, "size", "()I").AsInt();
        }
        auto rows = static_cast<std::size_t>(saved_count);
        if (!valid_path) {
            auto database = database::Connection::Open(fixture.vfs, std::string(path));
            rows = database->Query("SELECT name FROM cookie").rows.size();
            CHECK(database->UserVersion() == 2);
            database->Close();
        }
        return std::tuple{saved_count, count, rows};
    };

    CHECK(run(std::nullopt) == std::tuple{0, 0, std::size_t{0}});
    CHECK(run(std::int64_t{0}) == std::tuple{1, 0, std::size_t{0}});
    CHECK(run(std::int64_t{4'102'444'800'000LL}) == std::tuple{1, -1, std::size_t{1}});
}

TEST_CASE("DVM-186 helper callback failure rolls back schema and version") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm fixture(backend);
        fixture.helper_create_throws = true;
        const auto helper = fixture.NewHelper("callback-failure.db", 1);
        const auto outcome =
            fixture.OnOutcome(helper, "getWritableDatabase", "()Landroid/database/sqlite/SQLiteDatabase;");
        REQUIRE(outcome.exception.IsValid());
        CHECK(fixture.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/RuntimeException;");
        auto database = database::Connection::Open(fixture.vfs, "/data/data/test.game/databases/callback-failure.db");
        CHECK(database->UserVersion() == 0);
        CHECK(std::get<std::int64_t>(database
                                         ->Query("SELECT count(*) FROM sqlite_master "
                                                 "WHERE name='callback_partial'")
                                         .rows[0][0]) == 0);
    }
}

TEST_CASE("DVM-88 SQLiteOpenHelper dispatches create and upgrade by version") {
    NetworkSqliteVm fixture;
    const auto user_version = [&fixture](const VmObjectRef database) {
        const auto cursor =
            fixture
                .On(database, "rawQuery",
                    "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/"
                    "Cursor;",
                    {VmValue::Ref(fixture.vm.NewStringUtf8("PRAGMA user_version")), VmValue::Ref(VmObjectRef{})})
                .ref;
        CHECK(fixture.On(cursor, "moveToFirst", "()Z").AsInt() == 1);
        const auto version = fixture.On(cursor, "getInt", "(I)I", {VmValue::Int(0)}).AsInt();
        fixture.On(cursor, "close", "()V");
        return version;
    };
    const auto first = fixture.NewHelper("lifecycle.db", 1);
    const auto database = fixture.On(first, "getWritableDatabase", "()Landroid/database/sqlite/SQLiteDatabase;").ref;
    CHECK(fixture.helper_create_calls == 1);
    CHECK(user_version(database) == 1);
    static_cast<void>(fixture.On(first, "close", "()V"));

    const auto second = fixture.NewHelper("lifecycle.db", 2);
    const auto upgraded = fixture.On(second, "getWritableDatabase", "()Landroid/database/sqlite/SQLiteDatabase;").ref;
    CHECK(upgraded != database);
    CHECK(fixture.helper_create_calls == 1);
    CHECK(fixture.helper_upgrade_calls == 1);
    CHECK(fixture.helper_old_version == 1);
    CHECK(fixture.helper_new_version == 2);
    CHECK(user_version(upgraded) == 2);
}

TEST_CASE("DVM-186 database open maps non-missing VFS failures") {
    NetworkSqliteVm fixture;
    const auto outcome =
        fixture.StaticOutcome("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                              "(Ljava/lang/String;Landroid/database/sqlite/"
                              "SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;",
                              {VmValue::Ref(fixture.vm.NewStringUtf8("/data")), VmValue::Ref(VmObjectRef{})});
    CHECK(outcome.exception.IsValid());
    CHECK(fixture.linker.Class(outcome.exception_class).descriptor ==
          "Landroid/database/sqlite/SQLiteDiskIOException;");
}

TEST_CASE("DVM-186 corrupt database logs deletes and rebuilds") {
    NetworkSqliteVm fixture;
    constexpr std::string_view path = "/data/data/test.game/databases/corrupt.db";
    const std::array garbage{std::byte{'n'}, std::byte{'o'}, std::byte{'t'}, std::byte{'-'}, std::byte{'s'},
                             std::byte{'q'}, std::byte{'l'}, std::byte{'i'}, std::byte{'t'}, std::byte{'e'}};
    WriteVfsFile(fixture.vfs, path, garbage);
    const auto path_string = fixture.vm.NewStringUtf8(path);
    const auto first = fixture.StaticOutcome("Landroid/database/sqlite/SQLiteDatabase;", "openOrCreateDatabase",
                                             "(Ljava/lang/String;Landroid/database/sqlite/"
                                             "SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;",
                                             {VmValue::Ref(path_string), VmValue::Ref(VmObjectRef{})});
    REQUIRE_FALSE(first.exception.IsValid());

    const auto records = fixture.logger.Snapshot(ogplay::base::LogLevel::info, "runtime.dexvm.guest");
    const auto event = std::ranges::find_if(
        records, [](const auto& record) { return record.message.starts_with("EventLog tag=75004 payload=string("); });
    REQUIRE(event != records.end());
    CHECK(event->message.find("corrupt.db") != std::string::npos);

    const auto database = first.value.ref;
    fixture.On(database, "execSQL", "(Ljava/lang/String;)V",
               {VmValue::Ref(fixture.vm.NewStringUtf8("CREATE TABLE rebuilt(value INTEGER)"))});
    fixture.On(database, "close", "()V");
    const auto image = ReadVfsFile(fixture.vfs, path);
    REQUIRE(image.size() >= 16);
    CHECK(std::string_view(reinterpret_cast<const char*>(image.data()), 16) ==
          std::string_view("SQLite format 3\0", 16));
}

TEST_CASE("DVM-88 stage catalog keeps NIO GLES AudioTrack and data paths linkable") {
    NetworkSqliteVm fixture;
    for (const auto descriptor : {"Ljava/nio/ByteBuffer;", "Landroid/opengl/GLES20;", "Landroid/media/AudioTrack;",
                                  "Ljava/net/Socket;", "Landroid/database/sqlite/SQLiteDatabase;"}) {
        CHECK(fixture.linker.FindClass(descriptor).has_value());
    }
}

TEST_CASE("Sealed classpath URLs read registered ZIP entries with parent first and API19 ZIP semantics") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        for (const auto boot_present : {false, true}) {
            NetworkSqliteVm fixture(backend, {}, "test.game", true);
            const std::string name = "java/lang/config %!?# +.properties";
            const std::string contents = "version=2.0.5\nplatform=android\n";
            const std::string boot_contents = "version=boot\n";
            auto& context = *fixture.context;
            context.package_resource_path = "/data/app/test.game-1.apk";
            context.apk_bytes = ogplay::test::OwnedMapping(MakeStoredZip(name, std::as_bytes(std::span(contents))));
            context.archive = ogplay::loader::ParseApkArchive(context.apk_bytes.bytes);
            context.boot_classpath.clear();
            if (boot_present) SingleBootJar(context, MakeStoredZip(name, std::as_bytes(std::span(boot_contents))));
            // ROM DexPathList reads the actual ZIP in VFS; merely changing the
            // old facade's resource callback no longer supplies a Java zip element.
            auto sealed = std::make_shared<std::vector<std::byte>>(context.apk_bytes.bytes.begin(),
                                                                   context.apk_bytes.bytes.end());
            context.sealed_apk_bytes = ogplay::test::OwnedMapping(sealed);
            fixture.vfs.PutFile(context.package_resource_path, *sealed, false);
            const auto loader =
                fixture.New("Ldalvik/system/PathClassLoader;", "(Ljava/lang/String;Ljava/lang/ClassLoader;)V",
                            {VmValue::Ref(fixture.vm.NewStringUtf8(context.package_resource_path)),
                             VmValue::Ref(fixture.vm.ClassLoaders().BootstrapLoader())});
            const auto url = fixture
                                 .On(loader, "getResource", "(Ljava/lang/String;)Ljava/net/URL;",
                                     {VmValue::Ref(fixture.vm.NewStringUtf8(name))})
                                 .ref;
            REQUIRE(url.IsValid());
            const auto form = fixture.vm.StringUtf8(fixture.On(url, "toExternalForm", "()Ljava/lang/String;").ref);
            CHECK(form == std::string("jar:file:") +
                              (boot_present ? "/system/framework/ogplay.jar" : "/data/app/test.game-1.apk") +
                              // ROM DexPathList.Element/JarHandler keep all entry characters raw.
                              "!/java/lang/config %!?# +.properties");
            const auto boot = fixture.vm.ClassLoaders().BootstrapLoader();
            CHECK(fixture
                      .On(boot, "getResource", "(Ljava/lang/String;)Ljava/net/URL;",
                          {VmValue::Ref(fixture.vm.NewStringUtf8(name))})
                      .ref.IsValid() == boot_present);
            const auto stream = fixture.On(url, "openStream", "()Ljava/io/InputStream;").ref;
            const auto properties = fixture.New("Ljava/util/Properties;");
            fixture.On(properties, "load", "(Ljava/io/InputStream;)V", {VmValue::Ref(stream)});
            CHECK(fixture.vm.StringUtf8(fixture
                                            .On(properties, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;",
                                                {VmValue::Ref(fixture.vm.NewStringUtf8("version"))})
                                            .ref) == (boot_present ? "boot" : "2.0.5"));
            fixture.On(stream, "close", "()V");
            // ROM ZipFile.getInputStream (STORED) returns RAFStream without a
            // CRC comparison; loader/MODULE.md has the same contract. Preserve
            // corruption coverage by checking the exact changed payload, rather
            // than demanding a non-ROM CRC exception from URL.openStream.
            const auto original =
                boot_present ? context.boot_classpath.front().bytes.bytes : std::span<const std::byte>(*sealed);
            std::vector<std::byte> bytes(original.begin(), original.end());
            bytes[30 + name.size()] ^= std::byte{1};
            if (boot_present)
                context.boot_classpath.front().bytes = ogplay::test::OwnedMapping(std::move(bytes));
            else
                *sealed = std::move(bytes);
            auto expected_changed = boot_present ? boot_contents : contents;
            expected_changed[0] = static_cast<char>(expected_changed[0] ^ 1);
            const auto read_text = [&](VmObjectRef input) {
                std::string value;
                for (;;) {
                    const auto next = fixture.On(input, "read", "()I").AsInt();
                    if (next == -1) break;
                    value.push_back(static_cast<char>(next));
                }
                fixture.On(input, "close", "()V");
                return value;
            };
            const auto changed = fixture.OnOutcome(url, "openStream", "()Ljava/io/InputStream;");
            REQUIRE_FALSE(changed.exception.IsValid());
            REQUIRE(changed.value.ref.IsValid());
            CHECK(read_text(changed.value.ref) == expected_changed);
            const auto changed_again =
                fixture
                    .On(loader, "getResourceAsStream", "(Ljava/lang/String;)Ljava/io/InputStream;",
                        {VmValue::Ref(fixture.vm.NewStringUtf8(name))})
                    .ref;
            REQUIRE(changed_again.IsValid());
            CHECK(read_text(changed_again) == expected_changed);
        }
    }
}

TEST_CASE("DVM164 offline HTTP objects configure and disconnect after failed I/O") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        ogplay::test::host_network::RedirectHostNetwork host({"game.test"});
        NetworkSqliteVm fixture(backend);
        const auto url = fixture.New("Ljava/net/URL;", "(Ljava/lang/String;)V",
                                     {VmValue::Ref(fixture.vm.NewStringUtf8("http://game.test/resource"))});
        const auto io_exception = fixture.linker.ResolveDescriptor("Ljava/io/IOException;");
        for (const auto* operation : {"connect", "getResponseCode", "getInputStream"}) {
            const auto connection = fixture.On(url, "openConnection", "()Ljava/net/URLConnection;").ref;
            REQUIRE(connection.IsValid());
            fixture.On(connection, "setRequestMethod", "(Ljava/lang/String;)V",
                       {VmValue::Ref(fixture.vm.NewStringUtf8("GET"))});
            fixture.On(
                connection, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V",
                {VmValue::Ref(fixture.vm.NewStringUtf8("X-Test")), VmValue::Ref(fixture.vm.NewStringUtf8("offline"))});
            fixture.On(connection, "setConnectTimeout", "(I)V", {VmValue::Int(100)});
            fixture.On(connection, "setReadTimeout", "(I)V", {VmValue::Int(200)});
            CHECK(fixture.On(connection, "getConnectTimeout", "()I").AsInt() == 100);
            CHECK(fixture.On(connection, "getReadTimeout", "()I").AsInt() == 200);
            fixture.On(connection, "disconnect", "()V");
            const auto* descriptor = std::string_view(operation) == "getResponseCode"  ? "()I"
                                     : std::string_view(operation) == "getInputStream" ? "()Ljava/io/InputStream;"
                                                                                       : "()V";
            const auto failure = fixture.OnOutcome(connection, operation, descriptor);
            REQUIRE(failure.exception.IsValid());
            CAPTURE(fixture.linker.Class(failure.exception_class).descriptor);
            CAPTURE(failure.exception_message);
            CHECK(fixture.linker.IsAssignable(io_exception, failure.exception_class));
            CHECK(failure.exception_message.find("Unable to resolve host") != std::string::npos);
            fixture.On(connection, "disconnect", "()V");
            fixture.On(connection, "disconnect", "()V");
            CHECK(host.Resolutions() == 0);  // The offline stack never asks the host resolver.
        }
    }
}

TEST_CASE("DVM-265 DEX DatagramPacket setData owns length") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        ogplay::test::android_value::AndroidValueVm f(backend, {}, false, "rom_java_replacement.dex");
        const auto array = f.Bytes("abcd");
        const auto roots = f.vm.ProtectReferences(std::array{array});
        CHECK(f.Static("Ltest/RomJavaReplacement;", "packet", "([B)I", {VmValue::Ref(array)}).AsInt() == 2);
        CHECK(f.linker.Class(f.linker.ResolveDescriptor("Ljava/net/DatagramPacket;")).is_boot_dex);
    }
}

TEST_CASE("DVM-265 ROM DatagramSocket exchanges loopback packets in process") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm f(backend);
        const auto receiver = f.New("Ljava/net/DatagramSocket;", "(I)V", {VmValue::Int(9000)});
        const auto sender = f.New("Ljava/net/DatagramSocket;");
        const auto sockets = f.vm.ProtectReferences(std::array{receiver, sender});
        const auto address =
            f.Static("Ljava/net/InetAddress;", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;",
                     {VmValue::Ref(f.vm.NewStringUtf8("127.0.0.1"))})
                .ref;
        const auto address_root = f.vm.ProtectReferences(std::array{address});
        const auto make_bytes = [&](const std::string& text) {
            const auto array = f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte,
                                                         static_cast<JniSize>(text.size()));
            f.model.WriteByteRegion(array, 0, std::as_bytes(std::span{text.data(), text.size()}));
            return array;
        };
        const auto payload = make_bytes("abcd");
        const auto payload_root = f.vm.ProtectReferences(std::array{payload});
        const auto packet =
            f.New("Ljava/net/DatagramPacket;", "([BIILjava/net/InetAddress;I)V",
                  {VmValue::Ref(payload), VmValue::Int(1), VmValue::Int(2), VmValue::Ref(address), VmValue::Int(9000)});
        const auto packet_root = f.vm.ProtectReferences(std::array{packet});
        f.On(sender, "send", "(Ljava/net/DatagramPacket;)V", {VmValue::Ref(packet)});
        const auto buffer = make_bytes("xxxx");
        const auto buffer_root = f.vm.ProtectReferences(std::array{buffer});
        const auto incoming =
            f.New("Ljava/net/DatagramPacket;", "([BII)V", {VmValue::Ref(buffer), VmValue::Int(1), VmValue::Int(3)});
        const auto incoming_root = f.vm.ProtectReferences(std::array{incoming});
        f.On(receiver, "receive", "(Ljava/net/DatagramPacket;)V", {VmValue::Ref(incoming)});
        const auto received = f.model.ReadByteRegion(buffer, 0, 4);
        CHECK(std::string(reinterpret_cast<const char*>(received.data()), 4) == "xbcx");
        CHECK(f.On(incoming, "getLength", "()I").AsInt() == 2);
        CHECK(f.On(incoming, "getPort", "()I").AsInt() == f.On(sender, "getLocalPort", "()I").AsInt());
        const auto source = f.On(incoming, "getAddress", "()Ljava/net/InetAddress;").ref;
        CHECK(f.vm.StringUtf8(f.On(source, "getHostAddress", "()Ljava/lang/String;").ref) == "127.0.0.1");
        f.On(sender, "close", "()V");
        f.On(receiver, "close", "()V");
    }
}

TEST_CASE("Posix datagram bytes accept direct ByteBuffer slices") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm f(backend);
        const auto posix = f.New("Llibcore/io/Posix;");
        const auto fd =
            f.On(posix, "socket", "(III)Ljava/io/FileDescriptor;", {VmValue::Int(10), VmValue::Int(2), VmValue::Int(0)})
                .ref;
        const auto io = f.vm.ProtectReferences(std::array{posix, fd});
        const auto address =
            f.Static("Ljava/net/InetAddress;", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;",
                     {VmValue::Ref(f.vm.NewStringUtf8("127.0.0.1"))})
                .ref;
        const auto address_root = f.vm.ProtectReferences(std::array{address});
        f.On(posix, "bind", "(Ljava/io/FileDescriptor;Ljava/net/InetAddress;I)V",
             {VmValue::Ref(fd), VmValue::Ref(address), VmValue::Int(9001)});
        const auto direct =
            f.Static("Ljava/nio/ByteBuffer;", "allocateDirect", "(I)Ljava/nio/ByteBuffer;", {VmValue::Int(6)}).ref;
        const auto root = f.vm.ProtectReferences(std::array{direct});
        f.On(direct, "put", "(IB)Ljava/nio/ByteBuffer;", {VmValue::Int(2), VmValue::Int('a')});
        f.On(direct, "put", "(IB)Ljava/nio/ByteBuffer;", {VmValue::Int(3), VmValue::Int('b')});
        f.On(direct, "position", "(I)Ljava/nio/Buffer;", {VmValue::Int(2)});
        f.On(direct, "limit", "(I)Ljava/nio/Buffer;", {VmValue::Int(4)});
        CHECK(f.On(posix, "sendto", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;ILjava/net/InetAddress;I)I",
                   {VmValue::Ref(fd), VmValue::Ref(direct), VmValue::Int(0), VmValue::Ref(address), VmValue::Int(9001)})
                  .AsInt() == 2);
        // API 19 Posix.sendto/recvfrom leave the position to IoBridge.
        CHECK(f.On(direct, "position", "()I").AsInt() == 2);
        f.On(direct, "put", "(IB)Ljava/nio/ByteBuffer;", {VmValue::Int(2), VmValue::Int('x')});
        f.On(direct, "put", "(IB)Ljava/nio/ByteBuffer;", {VmValue::Int(3), VmValue::Int('y')});
        f.On(direct, "position", "(I)Ljava/nio/Buffer;", {VmValue::Int(2)});
        const auto source = f.New("Ljava/net/InetSocketAddress;");
        const auto source_root = f.vm.ProtectReferences(std::array{source});
        CHECK(f.On(posix, "recvfrom", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;ILjava/net/InetSocketAddress;)I",
                   {VmValue::Ref(fd), VmValue::Ref(direct), VmValue::Int(0), VmValue::Ref(source)})
                  .AsInt() == 2);
        CHECK(f.On(direct, "position", "()I").AsInt() == 2);
        CHECK(f.On(direct, "get", "(I)B", {VmValue::Int(2)}).AsInt() == 'a');
        CHECK(f.On(direct, "get", "(I)B", {VmValue::Int(3)}).AsInt() == 'b');
        CHECK(f.On(source, "getPort", "()I").AsInt() == 9001);
        f.On(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
    }
}

TEST_CASE("DVM-343 ROM network interfaces enumerate the offline kernel view") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm f(backend, {}, "test.game", true);
        const auto file =
            f.New("Ljava/io/File;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("/sys/class/net"))});
        const auto names = f.On(file, "list", "()[Ljava/lang/String;").ref;
        REQUIRE(names.IsValid());
        REQUIRE(f.model.ArrayLength(names) == 1);
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(names, 0)) == "lo");
        const auto enumeration =
            f.Static("Ljava/net/NetworkInterface;", "getNetworkInterfaces", "()Ljava/util/Enumeration;").ref;
        REQUIRE(f.On(enumeration, "hasMoreElements", "()Z").AsInt() == 1);
        const auto lo = f.On(enumeration, "nextElement", "()Ljava/lang/Object;").ref;
        CHECK(f.On(enumeration, "hasMoreElements", "()Z").AsInt() == 0);
        CHECK(f.vm.StringUtf8(f.On(lo, "getName", "()Ljava/lang/String;").ref) == "lo");
        CHECK(f.On(lo, "getIndex", "()I").AsInt() == 1);
        CHECK(f.On(lo, "isUp", "()Z").AsInt() == 1);
        CHECK(f.On(lo, "isLoopback", "()Z").AsInt() == 1);
        CHECK_FALSE(f.On(lo, "getHardwareAddress", "()[B").ref.IsValid());
        CHECK(f.On(lo, "getMTU", "()I").AsInt() == 16436);
        const auto addresses = f.On(lo, "getInetAddresses", "()Ljava/util/Enumeration;").ref;
        std::vector<std::vector<std::byte>> actual;
        while (f.On(addresses, "hasMoreElements", "()Z").AsInt()) {
            const auto address = f.On(addresses, "nextElement", "()Ljava/lang/Object;").ref;
            CHECK(f.On(address, "isLoopbackAddress", "()Z").AsInt() == 1);
            const auto bytes = f.On(address, "getAddress", "()[B").ref;
            actual.push_back(f.model.ReadByteRegion(bytes, 0, f.model.ArrayLength(bytes)));
        }
        std::vector<std::byte> ipv6(16);
        ipv6.back() = std::byte{1};
        const std::vector<std::byte> ipv4{std::byte{127}, std::byte{0}, std::byte{0}, std::byte{1}};
        REQUIRE(actual.size() == 2);
        CHECK(std::find(actual.begin(), actual.end(), ipv4) != actual.end());
        CHECK(std::find(actual.begin(), actual.end(), ipv6) != actual.end());
        const auto interface_addresses = f.On(lo, "getInterfaceAddresses", "()Ljava/util/List;").ref;
        CHECK(f.On(interface_addresses, "size", "()I").AsInt() == 2);
        for (int i = 0; i < 2; ++i) {
            const auto entry = f.On(interface_addresses, "get", "(I)Ljava/lang/Object;", {VmValue::Int(i)}).ref;
            const auto address = f.On(entry, "getAddress", "()Ljava/net/InetAddress;").ref;
            const auto bytes = f.On(address, "getAddress", "()[B").ref;
            const bool v4 = f.model.ArrayLength(bytes) == 4;
            CHECK(f.On(entry, "getNetworkPrefixLength", "()S").AsInt() == (v4 ? 8 : 128));
            CHECK_FALSE(f.On(entry, "getBroadcast", "()Ljava/net/InetAddress;").ref.IsValid());
        }
        for (const auto* name : {"lo", "wlan0"}) {
            const auto found =
                f.Static("Ljava/net/NetworkInterface;", "getByName", "(Ljava/lang/String;)Ljava/net/NetworkInterface;",
                         {VmValue::Ref(f.vm.NewStringUtf8(name))})
                    .ref;
            CHECK(found.IsValid() == (std::string_view(name) == "lo"));
        }
    }
}

TEST_CASE("DVM-343 interface queries answer on guest sockets with Posix errno and close semantics") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        NetworkSqliteVm f(backend, {}, "test.game", true);
        const auto posix = f.New("Llibcore/io/Posix;");
        const auto errno_is = [&](const VmCallOutcome& outcome, const int expected) {
            REQUIRE(outcome.exception.IsValid());
            CHECK(f.linker.Class(outcome.exception_class).descriptor == "Llibcore/io/ErrnoException;");
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(outcome.exception), "errno", "I");
            REQUIRE(field.has_value());
            CHECK(static_cast<int>(f.model.InstanceSlots(outcome.exception)[f.linker.Field(*field).slot].bits) ==
                  expected);
        };
        // AF_INET6 datagrams with protocol 1 (ICMP) and an unknown family.
        errno_is(f.OnOutcome(posix, "socket", "(III)Ljava/io/FileDescriptor;",
                             {VmValue::Int(10), VmValue::Int(2), VmValue::Int(1)}),
                 93);
        errno_is(f.OnOutcome(posix, "socket", "(III)Ljava/io/FileDescriptor;",
                             {VmValue::Int(17), VmValue::Int(3), VmValue::Int(0)}),
                 97);
        for (const auto domain : {2, 10}) {
            const auto fd = f.On(posix, "socket", "(III)Ljava/io/FileDescriptor;",
                                 {VmValue::Int(domain), VmValue::Int(2), VmValue::Int(0)})
                                .ref;
            const auto fd_root = f.vm.ProtectReferences(std::array{fd});
            const auto ioctl = [&](VmObjectRef descriptor, int cmd, const char* name) {
                return f.OnOutcome(
                    posix, "ioctlInetAddress", "(Ljava/io/FileDescriptor;ILjava/lang/String;)Ljava/net/InetAddress;",
                    {VmValue::Ref(descriptor), VmValue::Int(cmd), VmValue::Ref(f.vm.NewStringUtf8(name))});
            };
            errno_is(ioctl(fd, 0x8915, "wlan0"), 19);
            errno_is(ioctl(fd, 0, "lo"), 38);
            const auto address = ioctl(fd, 0x8915, "lo");
            REQUIRE_FALSE(address.exception.IsValid());
            CHECK(f.vm.StringUtf8(f.On(address.value.ref, "getHostAddress", "()Ljava/lang/String;").ref) ==
                  "127.0.0.1");
            const auto copy =
                f.On(posix, "dup", "(Ljava/io/FileDescriptor;)Ljava/io/FileDescriptor;", {VmValue::Ref(fd)}).ref;
            const auto copy_root = f.vm.ProtectReferences(std::array{copy});
            f.On(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(copy)});
            f.On(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
            // libcore Posix.close clears the descriptor first; closing again is EBADF.
            errno_is(f.OnOutcome(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)}), 9);
            errno_is(ioctl(fd, 0x8915, "lo"), 38);
        }
        f.context->offline_connectivity.reset();
        const auto fd =
            f.On(posix, "socket", "(III)Ljava/io/FileDescriptor;", {VmValue::Int(2), VmValue::Int(2), VmValue::Int(0)})
                .ref;
        const auto unavailable = f.OnOutcome(
            posix, "ioctlInetAddress", "(Ljava/io/FileDescriptor;ILjava/lang/String;)Ljava/net/InetAddress;",
            {VmValue::Ref(fd), VmValue::Int(0x8915), VmValue::Ref(f.vm.NewStringUtf8("lo"))});
        REQUIRE(unavailable.exception.IsValid());
        CHECK(f.linker.Class(unavailable.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
    }
}

TEST_CASE("DVM-343 interface publication is readonly and rolls back every collision") {
    const std::array paths{"/sys/class/net/lo/ifindex", "/sys/class/net/lo/flags", "/sys/class/net/lo/mtu",
                           "/sys/class/net/lo/address", "/proc/net/if_inet6"};
    for (const auto* conflict : paths) {
        VirtualFileSystem vfs;
        const std::array original{std::byte{'x'}};
        vfs.PutFile(conflict, original, false);
        GuestNetworkEnvironment environment(AndroidOfflineConnectivity{});
        CHECK_THROWS_AS(environment.Publish(vfs), VfsError);
        for (const auto* path : paths) {
            if (std::string_view(path) != conflict) CHECK_THROWS_AS(static_cast<void>(vfs.Stat(path)), VfsError);
        }
        const auto fd = vfs.Open(conflict, {.read = true});
        std::array<std::byte, 2> bytes{};
        REQUIRE(vfs.Read(fd, bytes) == 1);
        CHECK(bytes[0] == std::byte{'x'});
        vfs.Close(fd);
    }
    VirtualFileSystem vfs;
    {
        GuestNetworkEnvironment environment(AndroidOfflineConnectivity{});
        environment.Publish(vfs);
        const auto fd = vfs.Open("/proc/net/if_inet6", {.read = true});
        std::array<std::byte, 128> bytes{};
        const auto count = vfs.Read(fd, bytes);
        CHECK(std::string(reinterpret_cast<const char*>(bytes.data()), count) ==
              "00000000000000000000000000000001 01 80 10 80       lo\n");
        vfs.Close(fd);
        for (const auto* path : paths)
            CHECK_THROWS_AS(static_cast<void>(vfs.Open(path, {.write = true})), VfsError);
    }
    CHECK(vfs.ListDirectory("/sys/class/net").empty());
}
