#include "boot_dex.h"
#include "ogplay/runtime/syscall/syscall.h"
// java.io.File through the shared VFS (SBX-5, ADR-0020). Two things matter
// here: a Java save and a native read see one filesystem, and File.mkdirs
// reports the truth. The old handler returned true unconditionally without
// creating anything, so the mkdirs case below fails if that ever returns.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/loader/apk.h"
#include "ogplay/audio/encoded_music.h"
#include "ogplay/audio/java_sound_pool_mixer.h"
#include "ogplay/audio/pcm_mix.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

#include "file_vfs_fixture.h"
#include "interpreter_backends.h"

using namespace ogplay::test::file_vfs;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("ROM FileObserver retries missing directories, dispatches VFS events and stops while idle") {
    using Event = std::pair<int, std::optional<std::string>>;
    std::vector<Event> events;
    std::mutex mutex;
    std::condition_variable changed;
    auto observer = IntrinsicClassBuilder::Class("Ltest/Observer;", "Landroid/os/FileObserver;");
    observer.OverrideMethod("onEvent", "(ILjava/lang/String;)V", [&](IntrinsicContext& call) {
        const auto path = call.arguments[1].ref;
        std::optional<std::string> name;
        if (path.IsValid()) name = call.vm.StringUtf8(path);
        {
            std::scoped_lock lock(mutex);
            events.emplace_back(call.arguments[0].AsInt(), std::move(name));
        }
        changed.notify_all();
        return VmValue::Void();
    });
    const std::array catalog{std::move(observer).Build()};
    FileVm f(nullptr, true, {}, catalog);
    auto& vm = f.interpreter;
    VmObjectRef watch{};
    const auto create = 0x100, moved_from = 0x40, moved_to = 0x80, ignored = 0x8000;
    {
        VmExecutionLockScope lock(vm.ExecutionLock());
        watch = vm.NewIntrinsicInstance("Ltest/Observer;");
    }
    const auto root = vm.ProtectReferences(std::array{watch});
    {
        VmExecutionLockScope lock(vm.ExecutionLock());
        const auto type = f.linker.ResolveDescriptor("Landroid/os/FileObserver;");
        const auto init = f.linker.FindDirectMethod(type, "<init>", "(Ljava/lang/String;I)V");
        REQUIRE(init);
        const auto result = vm.Call(*init, std::array{VmValue::Ref(watch), VmValue::Ref(vm.NewStringUtf8("/watched")),
                                                      VmValue::Int(create | moved_from | moved_to)});
        REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
        f.CallOn(watch, "startWatching", "()V");
        f.vfs.CreateDirectory("/watched");
        f.CallOn(watch, "startWatching", "()V");
        f.vfs.PutFile("/watched/save", {}, true);
        f.vfs.Rename("/watched/save", "/watched/存档");
        f.CallOn(watch, "stopWatching", "()V");
        f.vfs.PutFile("/watched/after-stop", {}, true);
    }
    const std::vector<Event> expected{
        {create, "save"}, {moved_from, "save"}, {moved_to, "存档"}, {ignored, std::nullopt}};
    {
        std::unique_lock lock(mutex);
        CHECK(changed.wait_for(lock, std::chrono::seconds(5), [&] { return events.size() >= expected.size(); }));
    }
    vm.Threads().Shutdown();
    CHECK(events == expected);
}

TEST_CASE("ROM FileChannel maps an unaligned read-only VFS slice in the native mapping ledger") {
    FileVm f;
    constexpr auto page = kApi19MmapPageSize;
    const std::array payload{std::byte{0x12}, std::byte{0x34}, std::byte{0x56}};
    std::vector<std::byte> file(page + 3 + payload.size());
    std::ranges::copy(payload, file.begin() + page + 3);
    f.vfs.PutFile("/mapped-input", file, false);
    const auto input = f.interpreter.NewIntrinsicInstance("Ljava/io/FileInputStream;");
    const auto input_root = f.interpreter.ProtectReferences(std::array{input});
    f.CallOn(input, "<init>", "(Ljava/lang/String;)V", {VmValue::Ref(f.interpreter.NewStringUtf8("/mapped-input"))});
    const auto channel = f.CallOn(input, "getChannel", "()Ljava/nio/channels/FileChannel;").ref;
    const auto channel_root = f.interpreter.ProtectReferences(std::array{channel});
    const auto read_only = VmObjectRef{static_cast<std::uint32_t>(f.StaticField(
        "Ljava/nio/channels/FileChannel$MapMode;", "READ_ONLY", "Ljava/nio/channels/FileChannel$MapMode;"))};
    const auto os =
        VmObjectRef{static_cast<std::uint32_t>(f.StaticField("Llibcore/io/Libcore;", "os", "Llibcore/io/Os;"))};
    for (const int selector : {39, 40})
        CHECK(f.CallOn(os, "sysconf", "(I)J", {VmValue::Int(selector)}).AsLong() == page);

    const auto map = [&] {
        return f
            .CallOn(channel, "map", "(Ljava/nio/channels/FileChannel$MapMode;JJ)Ljava/nio/MappedByteBuffer;",
                    {VmValue::Ref(read_only), VmValue::Long(page + 3), VmValue::Long(payload.size())})
            .ref;
    };
    const auto buffer = map();
    const auto buffer_root = f.interpreter.ProtectReferences(std::array{buffer});
    for (std::size_t i = 0; i < payload.size(); ++i)
        CHECK(f.CallOn(buffer, "get", "(I)B", {VmValue::Int(static_cast<int>(i))}).AsInt() ==
              std::to_integer<int>(payload[i]));
    const auto address = f.interpreter.Buffers().Read(buffer, false).direct_address;
    REQUIRE(address);
    const auto base = address->Subtract(3);
    REQUIRE(base.IsAligned(page));
    f.CallOn(os, "msync", "(JJI)V", {VmValue::Long(base.Value()), VmValue::Long(page), VmValue::Int(4)});

    auto& process = f.runtime->session->Process();
    const auto native_msync = process.FindLibraryExport("libc.so", "msync");
    const auto native_mprotect = process.FindLibraryExport("libc.so", "mprotect");
    REQUIRE(native_msync);
    REQUIRE(native_mprotect);
    CHECK(process.Invoke({.target = *native_msync, .registers = {base.Value(), page, 4}}).return_value == 0);
    CHECK(process.Invoke({.target = *native_mprotect, .registers = {base.Value(), page, 3}}).return_value ==
          UINT32_MAX);
    f.CallOn(buffer, "free", "()V");
    CHECK(process.Invoke({.target = *native_msync, .registers = {base.Value(), page, 4}}).return_value == UINT32_MAX);

    const auto remapped = map();
    const auto remapped_root = f.interpreter.ProtectReferences(std::array{remapped});
    CHECK(f.interpreter.Buffers().Read(remapped, false).direct_address == address);
    f.CallOn(remapped, "free", "()V");
    f.CallOn(input, "close", "()V");
}

TEST_CASE("ROM FileChannel maps READ_ONLY from RandomAccessFile rw and sees channel writes immediately") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm f(nullptr, true, {.backend = backend});
        f.vfs.PutFile("/mapped-rw", std::vector<std::byte>(8192, std::byte{0x12}), true);
        const auto file = f.interpreter.NewIntrinsicInstance("Ljava/io/RandomAccessFile;");
        const auto file_root = f.interpreter.ProtectReferences(std::array{file});
        f.CallOn(
            file, "<init>", "(Ljava/lang/String;Ljava/lang/String;)V",
            {VmValue::Ref(f.interpreter.NewStringUtf8("/mapped-rw")), VmValue::Ref(f.interpreter.NewStringUtf8("rw"))});
        const auto channel = f.CallOn(file, "getChannel", "()Ljava/nio/channels/FileChannel;").ref;
        const auto channel_root = f.interpreter.ProtectReferences(std::array{channel});
        for (const auto mode : {"READ_ONLY", "READ_WRITE"}) {
            const auto map_mode = VmObjectRef{static_cast<std::uint32_t>(f.StaticField(
                "Ljava/nio/channels/FileChannel$MapMode;", mode, "Ljava/nio/channels/FileChannel$MapMode;"))};
            const auto mapped =
                f.CallOn(channel, "map", "(Ljava/nio/channels/FileChannel$MapMode;JJ)Ljava/nio/MappedByteBuffer;",
                         {VmValue::Ref(map_mode), VmValue::Long(0), VmValue::Long(8192)})
                    .ref;
            const auto mapped_root = f.interpreter.ProtectReferences(std::array{mapped});
            const auto type = f.linker.ResolveDescriptor("Ljava/nio/ByteBuffer;");
            const auto allocate = f.linker.FindDirectMethod(type, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
            REQUIRE(allocate);
            const auto created = f.interpreter.Call(*allocate, std::array{VmValue::Int(1)});
            REQUIRE_FALSE(created.exception.IsValid());
            const auto buffer = created.value.ref;
            const auto buffer_root = f.interpreter.ProtectReferences(std::array{buffer});
            f.CallOn(buffer, "put", "(IB)Ljava/nio/ByteBuffer;", {VmValue::Int(0), VmValue::Int(0x56)});
            CHECK(f.CallOn(channel, "write", "(Ljava/nio/ByteBuffer;J)I", {VmValue::Ref(buffer), VmValue::Long(3)})
                      .AsInt() == 1);
            CHECK(f.CallOn(mapped, "get", "(I)B", {VmValue::Int(3)}).AsInt() == 0x56);
            if (std::string_view{mode} == "READ_WRITE") {
                f.CallOn(mapped, "put", "(IB)Ljava/nio/ByteBuffer;", {VmValue::Int(4), VmValue::Int(0x67)});
                f.CallOn(buffer, "position", "(I)Ljava/nio/Buffer;", {VmValue::Int(0)});
                CHECK(f.CallOn(channel, "write", "(Ljava/nio/ByteBuffer;J)I", {VmValue::Ref(buffer), VmValue::Long(5)})
                          .AsInt() == 1);
                CHECK(f.CallOn(mapped, "get", "(I)B", {VmValue::Int(4)}).AsInt() == 0x67);
                f.CallOn(mapped, "force", "()Ljava/nio/MappedByteBuffer;");
            }
            f.CallOn(mapped, "free", "()V");
        }
        f.CallOn(file, "close", "()V");
    }
}

namespace {

std::vector<IntrinsicClassDecl> FileFilterTestIntrinsics() {
    std::vector<IntrinsicClassDecl> result;
    auto filename =
        IntrinsicClassBuilder::Class("Ltest/DatFilenameFilter;", "Ljava/lang/Object;", {"Ljava/io/FilenameFilter;"});
    filename.VirtualMethod("accept", "(Ljava/io/File;Ljava/lang/String;)Z", [](IntrinsicContext& call) {
        return VmValue::Int(call.vm.StringUtf8(call.arguments[1].ref).ends_with(".dat"));
    });
    result.push_back(std::move(filename).Build());

    auto file = IntrinsicClassBuilder::Class("Ltest/SavFileFilter;", "Ljava/lang/Object;", {"Ljava/io/FileFilter;"});
    file.VirtualMethod("accept", "(Ljava/io/File;)Z", [](IntrinsicContext& call) {
        const auto slots = call.vm.Model().InstanceSlots(call.arguments[0].ref);
        return VmValue::Int(call.vm.StringUtf8(VmObjectRef(slots[0].bits)).ends_with(".sav"));
    });
    result.push_back(std::move(file).Build());

    auto throwing = IntrinsicClassBuilder::Class("Ltest/ThrowingFilenameFilter;", "Ljava/lang/Object;",
                                                 {"Ljava/io/FilenameFilter;"});
    throwing.VirtualMethod("accept", "(Ljava/io/File;Ljava/lang/String;)Z", [](IntrinsicContext&) -> VmValue {
        throw VmJavaThrow{"Ljava/lang/IllegalStateException;", "filter rejected the traversal"};
    });
    result.push_back(std::move(throwing).Build());

    auto gc_filename =
        IntrinsicClassBuilder::Class("Ltest/GcFilenameFilter;", "Ljava/lang/Object;", {"Ljava/io/FilenameFilter;"});
    gc_filename.VirtualMethod("accept", "(Ljava/io/File;Ljava/lang/String;)Z", [](IntrinsicContext& call) {
        static_cast<void>(call.vm.CollectGarbage("file-filename-filter-callback"));
        return VmValue::Int(call.vm.StringUtf8(call.arguments[1].ref).ends_with(".dat"));
    });
    result.push_back(std::move(gc_filename).Build());

    auto gc_file = IntrinsicClassBuilder::Class("Ltest/GcFileFilter;", "Ljava/lang/Object;", {"Ljava/io/FileFilter;"});
    gc_file.VirtualMethod("accept", "(Ljava/io/File;)Z", [](IntrinsicContext& call) {
        static_cast<void>(call.vm.CollectGarbage("file-file-filter-callback"));
        const auto slots = call.vm.Model().InstanceSlots(call.arguments[0].ref);
        return VmValue::Int(call.vm.StringUtf8(VmObjectRef(slots[0].bits)).ends_with(".sav"));
    });
    result.push_back(std::move(gc_file).Build());

    const auto add_file_constructor = [](IntrinsicClassBuilder& builder) {
        builder.Constructor("(Ljava/lang/String;)V", [](IntrinsicContext& call) {
            call.vm.Model().InstanceSlots(call.receiver)[0] = {call.arguments[0].ref.Value(), SlotTag::ref};
            return VmValue::Void();
        });
    };
    auto fresh_path_file = IntrinsicClassBuilder::Class("Ltest/FreshPathFile;", "Ljava/io/File;");
    add_file_constructor(fresh_path_file);
    fresh_path_file.OverrideMethod("getPath", "()Ljava/lang/String;", [](IntrinsicContext& call) {
        const auto path = VmObjectRef(call.vm.Model().InstanceSlots(call.receiver)[0].bits);
        return VmValue::Ref(call.vm.NewStringUtf8(call.vm.StringUtf8(path)));
    });
    result.push_back(std::move(fresh_path_file).Build());

    auto gc_path_file = IntrinsicClassBuilder::Class("Ltest/GcPathFile;", "Ljava/io/File;");
    add_file_constructor(gc_path_file);
    gc_path_file.OverrideMethod("getPath", "()Ljava/lang/String;", [](IntrinsicContext& call) {
        static_cast<void>(call.vm.CollectGarbage("file-compare-to-callback"));
        return VmValue::Ref(VmObjectRef(call.vm.Model().InstanceSlots(call.receiver)[0].bits));
    });
    result.push_back(std::move(gc_path_file).Build());
    return result;
}

}  // namespace

TEST_CASE("DVM-243 original StatFs snapshots refresh guest quota and preserve errors") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        const TemporaryRoot root("statfs");
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage,
                                        {.byte_quota = 16 * 4096, .maximum_files = 32});
        FileVm f(store.get(), true, {.backend = backend});
        f.vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
        const auto type = f.linker.ResolveDescriptor("Landroid/os/StatFs;");
        CHECK(f.linker.Class(type).is_boot_dex);
        const auto stat = f.interpreter.NewIntrinsicInstance("Landroid/os/StatFs;");
        const auto roots = f.interpreter.ProtectReferences(std::array{stat});
        const auto refresh = [&](const char* path) {
            return f.CallOnOutcome(stat, "restat", "(Ljava/lang/String;)V",
                                   {VmValue::Ref(f.interpreter.NewStringUtf8(path))});
        };
        f.CallOn(stat, "<init>", "(Ljava/lang/String;)V", {VmValue::Ref(f.interpreter.NewStringUtf8("/sdcard"))});
        CHECK(f.CallOn(stat, "getBlockSizeLong", "()J").AsLong() == 4096);
        CHECK(f.CallOn(stat, "getBlockCountLong", "()J").AsLong() == 16);
        CHECK(f.CallOn(stat, "getFreeBlocks", "()I").AsInt() == 16);
        CHECK(f.CallOn(stat, "getAvailableBytes", "()J").AsLong() == 16 * 4096);
        REQUIRE_FALSE(refresh("/data").exception.IsValid());  // SQLiteGlobal page-size path
        CHECK(f.CallOn(stat, "getBlockSize", "()I").AsInt() == 4096);
        const auto fd = f.vfs.Open("/sdcard/save", {.write = true, .create = true});
        const std::vector<std::byte> data(4096);
        REQUIRE(f.vfs.Write(fd, data) == data.size());
        CHECK(f.CallOn(stat, "getFreeBlocks", "()I").AsInt() == 16);  // cached snapshot
        REQUIRE_FALSE(refresh("/storage/emulated/0/save").exception.IsValid());
        CHECK(f.CallOn(stat, "getFreeBlocksLong", "()J").AsLong() == 15);
        CHECK(f.CallOn(stat, "getFreeBytes", "()J").AsLong() == 15 * 4096);
        CHECK(f.CallOn(stat, "getTotalBytes", "()J").AsLong() == 16 * 4096);
        const auto fail = [&](const VmCallOutcome& outcome, const char* exception) {
            REQUIRE(outcome.exception.IsValid());
            CHECK(f.linker.Class(outcome.exception_class).descriptor == exception);
        };
        fail(refresh("/sdcard/absent"), "Ljava/lang/IllegalArgumentException;");
        CHECK(f.CallOn(stat, "getFreeBlocksLong", "()J").AsLong() == 15);
        f.vfs.PutFile("/system/ro", {}, false);
        REQUIRE_FALSE(refresh("/system/ro").exception.IsValid());
        CHECK(f.CallOn(stat, "getFreeBlocksLong", "()J").AsLong() == 0);
        const auto null = f.CallOnOutcome(stat, "restat", "(Ljava/lang/String;)V", {VmValue::Ref(VmObjectRef{})});
        fail(null, "Ljava/lang/NullPointerException;");
        f.interpreter.IO().SetFileSystem(nullptr);
        fail(refresh("/sdcard"), "Ljava/lang/IllegalArgumentException;");
        f.interpreter.IO().SetFileSystem(&f.io_file_system);
        f.vfs.Truncate(fd, 0);
        REQUIRE_FALSE(refresh("/data/data/com.example.game").exception.IsValid());
        CHECK(f.CallOn(stat, "getAvailableBlocks", "()I").AsInt() == 16);
        f.vfs.Close(fd);
        f.vfs.RemoveFile("/sdcard/save");
        const auto other = f.interpreter.NewIntrinsicInstance("Landroid/os/StatFs;");
        const auto other_root = f.interpreter.ProtectReferences(std::array{other});
        fail(f.CallOnOutcome(other, "<init>", "(Ljava/lang/String;)V",
                             {VmValue::Ref(f.interpreter.NewStringUtf8("/bad/path"))}),
             "Ljava/lang/IllegalArgumentException;");
        static_cast<void>(f.interpreter.CollectGarbage());
        CHECK(f.CallOn(stat, "getFreeBlocksLong", "()J").AsLong() == 16);
        const auto hits = f.ledger.Unimplemented();
        REQUIRE(hits.size() == 1);
        CHECK(hits.front().id == "runtime.vfs_filesystem_stats");
    }
}

TEST_CASE("DVM-243 original StatFs retains long values and API19 int truncation") {
    constexpr auto blocks = (UINT64_C(1) << 31) + 5;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        const TemporaryRoot root("statfs-large");
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage, {.byte_quota = blocks * 4096});
        FileVm f(store.get(), true, {.backend = backend});
        const auto stat = f.interpreter.NewIntrinsicInstance("Landroid/os/StatFs;");
        const auto roots = f.interpreter.ProtectReferences(std::array{stat});
        f.CallOn(stat, "<init>", "(Ljava/lang/String;)V", {VmValue::Ref(f.interpreter.NewStringUtf8("/sdcard"))});
        CHECK(f.CallOn(stat, "getAvailableBlocksLong", "()J").AsLong() == static_cast<std::int64_t>(blocks));
        CHECK(f.CallOn(stat, "getFreeBlocks", "()I").AsInt() == INT32_MIN + 5);
        CHECK(f.CallOn(stat, "getTotalBytes", "()J").AsLong() == static_cast<std::int64_t>(blocks * 4096));
    }
}

TEST_CASE("DVM-217 AtomicFile commits rolls back and recovers through VFS") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        const TemporaryRoot root("atomic-file");
        const std::string path = std::string(kWritableRoots[0]) + "/save/progress";
        InterpreterConfig config;
        config.backend = backend;
        {
            auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
            FileVm vm(store.get(), true, config);
            const auto type = vm.linker.ResolveDescriptor("Lcom/android/internal/os/AtomicFile;");
            CHECK(vm.linker.Class(type).is_boot_dex);
            CHECK_FALSE(vm.linker.Class(type).is_intrinsic);
            const auto file = vm.interpreter.NewIntrinsicInstance("Lcom/android/internal/os/AtomicFile;");
            const auto file_root = vm.interpreter.ProtectReferences(std::array{file});
            vm.CallOn(file, "<init>", "(Ljava/io/File;)V", {VmValue::Ref(vm.NewFile(path))});
            const auto write = [&](const std::string& text, const char* finish) {
                const auto stream = vm.CallOn(file, "startWrite", "()Ljava/io/FileOutputStream;").ref;
                const auto stream_root = vm.interpreter.ProtectReferences(std::array{stream});
                for (const char c : text)
                    vm.CallOn(stream, "write", "(I)V", {VmValue::Int(static_cast<unsigned char>(c))});
                if (finish)
                    vm.CallOn(file, finish, "(Ljava/io/FileOutputStream;)V", {VmValue::Ref(stream)});
                else
                    vm.CallOn(stream, "close", "()V");
            };
            // Save into a new directory through the normal VFS open path.
            write("committed", "finishWrite");
            CHECK(vm.NativeRead(path) == "committed");
            CHECK_FALSE(vm.BoolOn(vm.NewFile(path + ".bak"), "exists"));
            const auto permissions = vm.linker.FindDirectMethod(vm.linker.ResolveDescriptor("Landroid/os/FileUtils;"),
                                                                "setPermissions", "(Ljava/lang/String;III)I");
            REQUIRE(permissions.has_value());
            const auto permission_result =
                vm.interpreter.Call(*permissions, std::array{VmValue::Ref(vm.interpreter.NewStringUtf8(path)),
                                                             VmValue::Int(0771), VmValue::Int(-1), VmValue::Int(-1)});
            REQUIRE_FALSE(permission_result.exception.IsValid());
            // chmod on application storage updates guest metadata only.
            CHECK(permission_result.value.AsInt() == 0);
            CHECK(std::ranges::none_of(vm.ledger.Unimplemented(),
                                       [](const auto& hit) { return hit.id == "libcore.io.Posix.chmod"; }));
            write("rolled back", "failWrite");
            CHECK(vm.NativeRead(path) == "committed");
            CHECK_FALSE(vm.BoolOn(vm.NewFile(path + ".bak"), "exists"));
            write("replacement", "finishWrite");
            CHECK(vm.NativeRead(path) == "replacement");
            // Interrupt a write, persist both files, then open a new VM/store.
            write("incomplete", nullptr);
            CHECK(vm.NativeRead(path + ".bak") == "replacement");
            vm.vfs.FlushAll();
        }
        {
            auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
            FileVm vm(store.get(), true, config);
            const auto file = vm.interpreter.NewIntrinsicInstance("Lcom/android/internal/os/AtomicFile;");
            const auto file_root = vm.interpreter.ProtectReferences(std::array{file});
            vm.CallOn(file, "<init>", "(Ljava/io/File;)V", {VmValue::Ref(vm.NewFile(path))});
            const auto bytes = vm.CallOn(file, "readFully", "()[B").ref;
            const auto actual = vm.model.ReadByteRegion(bytes, 0, vm.model.ArrayLength(bytes));
            const std::string expected = "replacement";
            CHECK(actual.size() == expected.size());
            for (std::size_t i = 0; i < actual.size(); ++i)
                CHECK(actual[i] == static_cast<std::byte>(expected[i]));
            CHECK(vm.NativeRead(path) == expected);
            CHECK_FALSE(vm.BoolOn(vm.NewFile(path + ".bak"), "exists"));
            vm.vfs.FlushAll();
        }
    }
}

TEST_CASE("File and stream class shapes come from API19 BootDex") {
    FileVm vm;
    const auto file = vm.linker.ResolveDescriptor("Ljava/io/File;");
    CHECK(vm.linker.Class(file).is_boot_dex);
    for (const auto* interface : {"Ljava/io/Serializable;", "Ljava/lang/Comparable;"})
        CHECK(vm.linker.IsAssignable(vm.linker.ResolveDescriptor(interface), file));
    const auto path = vm.linker.FindFieldRecursive(file, "path", "Ljava/lang/String;");
    REQUIRE(path.has_value());
    CHECK(vm.linker.Field(*path).owner == file);
    CHECK((vm.linker.Field(*path).access_flags & 2U) != 0);
    const auto bridge = vm.linker.FindVtableIndex(file, "compareTo", "(Ljava/lang/Object;)I");
    REQUIRE(bridge.has_value());
    CHECK((vm.linker.Method(vm.linker.Class(file).vtable[*bridge]).access_flags & 0x1041U) == 0x1041U);
    for (const auto* owner : {"Ljava/io/FileInputStream;", "Ljava/io/FileOutputStream;"}) {
        const auto type = vm.linker.ResolveDescriptor(owner);
        CHECK(vm.linker.Class(type).is_boot_dex);
        CHECK(vm.linker.FindFieldRecursive(type, "fd", "Ljava/io/FileDescriptor;").has_value());
        for (const auto& [name, descriptor] :
             std::vector<std::pair<std::string, std::string>>{{"close", "()V"},
                                                              {"getFD", "()Ljava/io/FileDescriptor;"},
                                                              {"getChannel", "()Ljava/nio/channels/FileChannel;"}}) {
            const auto slot = vm.linker.FindVtableIndex(type, name, descriptor);
            REQUIRE(slot.has_value());
            CHECK(vm.linker.Method(vm.linker.Class(type).vtable[*slot]).kind == MethodKind::interpreted);
        }
    }
    for (const auto* owner : {"Ljava/io/FilenameFilter;", "Ljava/io/FileFilter;"}) {
        const auto& type = vm.linker.Class(vm.linker.ResolveDescriptor(owner));
        CHECK(type.is_interface);
        REQUIRE(type.own_virtual_methods.size() == 1);
        CHECK(vm.linker.Method(type.own_virtual_methods.front()).name == "accept");
        CHECK(vm.linker.Method(type.own_virtual_methods.front()).kind == MethodKind::abstract);
    }
}

TEST_CASE("File first-batch path and object semantics match on both backends") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        InterpreterConfig config;
        config.backend = backend;
        FileVm vm(nullptr, true, config);
        vm.vfs.CreateDirectory("/data");
        vm.vfs.CreateDirectory("/data/game");
        vm.vfs.SetWorkingDirectory("/data/game");
        const auto system = vm.linker.ResolveDescriptor("Ljava/lang/System;");
        const auto reset = vm.linker.FindDirectMethod(system, "setProperties", "(Ljava/util/Properties;)V");
        REQUIRE(reset);
        REQUIRE_FALSE(vm.interpreter.Call(*reset, std::array{VmValue::Ref(VmObjectRef{})}).exception.IsValid());

        const auto relative = vm.NewFile("saves/.slot");
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(relative, "getName", "()Ljava/lang/String;").ref) == ".slot");
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(relative, "getParent", "()Ljava/lang/String;").ref) == "saves");
        const auto parent = vm.CallOn(relative, "getParentFile", "()Ljava/io/File;").ref;
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(parent, "getPath", "()Ljava/lang/String;").ref) == "saves");
        CHECK_FALSE(vm.BoolOn(relative, "isAbsolute"));
        CHECK(vm.BoolOn(relative, "isHidden"));
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(relative, "getAbsolutePath", "()Ljava/lang/String;").ref) ==
              "/data/game/saves/.slot");
        const auto absolute = vm.CallOn(relative, "getAbsoluteFile", "()Ljava/io/File;").ref;
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(absolute, "getPath", "()Ljava/lang/String;").ref) ==
              "/data/game/saves/.slot");

        const auto same = vm.NewFile("saves/.slot");
        const auto later = vm.NewFile("saves/z");
        CHECK(vm.CallOn(relative, "equals", "(Ljava/lang/Object;)Z", {VmValue::Ref(same)}).AsInt() == 1);
        CHECK(vm.CallOn(relative, "hashCode", "()I").AsInt() == vm.CallOn(same, "hashCode", "()I").AsInt());
        CHECK(vm.CallOn(relative, "compareTo", "(Ljava/io/File;)I", {VmValue::Ref(later)}).AsInt() < 0);
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(relative, "toString", "()Ljava/lang/String;").ref) == "saves/.slot");

        const auto not_file = vm.interpreter.NewStringUtf8("not a file");
        const auto cast = vm.CallOnOutcome(relative, "compareTo", "(Ljava/lang/Object;)I", {VmValue::Ref(not_file)});
        REQUIRE(cast.exception.IsValid());
        CHECK(vm.linker.Class(cast.exception_class).descriptor == "Ljava/lang/ClassCastException;");

        const auto roots = vm.CallStatic("Ljava/io/File;", "listRoots", "()[Ljava/io/File;").ref;
        REQUIRE(vm.model.ArrayLength(roots) == 1);
        const auto root = vm.model.GetObjectElement(roots, 0);
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(root, "getPath", "()Ljava/lang/String;").ref) == "/");

        vm.vfs.CreateDirectory("/data/game/save dir");
        const auto directory = vm.NewFile("save dir");
        const auto uri = vm.CallOn(directory, "toURI", "()Ljava/net/URI;").ref;
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(uri, "toString", "()Ljava/lang/String;").ref) ==
              "file:/data/game/save%20dir/");

        const auto legal = vm.NewFile("save!$&'()+,;=@.dat");
        const auto legal_uri = vm.CallOn(legal, "toURI", "()Ljava/net/URI;").ref;
        CHECK(vm.interpreter.StringUtf8(vm.CallOn(legal_uri, "toString", "()Ljava/lang/String;").ref) ==
              "file:/data/game/save!$&'()+,;=@.dat");
    }
}

TEST_CASE("File mkdir creates one level while mkdirs creates parents") {
    FileVm vm;
    vm.vfs.CreateDirectory("/data");
    const auto missing_parent = vm.NewFile("/missing/leaf");
    CHECK_FALSE(vm.BoolOn(missing_parent, "mkdir"));
    CHECK_FALSE(vm.io_file_system.Stat("/missing/leaf").has_value());

    const auto one_level = vm.NewFile("/data/leaf");
    CHECK(vm.BoolOn(one_level, "mkdir"));
    CHECK_FALSE(vm.BoolOn(one_level, "mkdir"));
    CHECK(vm.vfs.Stat("/data/leaf").is_directory);

    const auto recursive = vm.NewFile("/data/a/b");
    CHECK(vm.BoolOn(recursive, "mkdirs"));
    CHECK(vm.vfs.Stat("/data/a/b").is_directory);
}

TEST_CASE("File second-batch VFS and filter semantics match on both backends") {
    const auto filters = FileFilterTestIntrinsics();
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        InterpreterConfig config;
        config.backend = backend;
        FileVm vm(nullptr, true, config, filters);
        const auto bytes = [](const std::string_view text) {
            std::vector<std::byte> result;
            for (const auto value : text)
                result.push_back(static_cast<std::byte>(value));
            return result;
        };
        vm.vfs.PutFile("/data/game/a.dat", bytes("dat"), true);
        vm.vfs.PutFile("/data/game/b.sav", bytes("save"), true);
        vm.vfs.PutFile("/data/game/c.txt", bytes("text"), false);
        vm.vfs.CreateDirectory("/data/game/sub");

        const auto directory = vm.NewFile("/data/game");
        const auto writable = vm.NewFile("/data/game/a.dat");
        const auto read_only = vm.NewFile("/data/game/c.txt");
        const auto missing = vm.NewFile("/data/game/missing");
        CHECK(vm.BoolOn(writable, "canRead"));
        CHECK(vm.BoolOn(writable, "canWrite"));
        CHECK(vm.BoolOn(writable, "isFile"));
        CHECK_FALSE(vm.BoolOn(directory, "isFile"));
        CHECK(vm.BoolOn(read_only, "canRead"));
        CHECK_FALSE(vm.BoolOn(read_only, "canWrite"));
        CHECK_FALSE(vm.BoolOn(missing, "canRead"));
        CHECK_FALSE(vm.BoolOn(missing, "canWrite"));
        CHECK_FALSE(vm.BoolOn(missing, "isFile"));

        // Writable application files accept chmod; read-only VFS entries reject it.
        CHECK(vm.CallOn(writable, "setWritable", "(Z)Z", {VmValue::Int(1)}).AsInt() == 1);
        CHECK(vm.CallOn(writable, "setWritable", "(ZZ)Z", {VmValue::Int(1), VmValue::Int(0)}).AsInt() == 1);
        CHECK(vm.CallOn(writable, "setWritable", "(Z)Z", {VmValue::Int(0)}).AsInt() == 1);
        CHECK(vm.CallOn(read_only, "setWritable", "(Z)Z", {VmValue::Int(1)}).AsInt() == 0);

        const auto array_strings = [&](const VmObjectRef array) {
            std::vector<std::string> result;
            for (JniSize index = 0; index < vm.model.ArrayLength(array); ++index) {
                result.push_back(vm.interpreter.StringUtf8(vm.model.GetObjectElement(array, index)));
            }
            return result;
        };
        const auto file_paths = [&](const VmObjectRef array) {
            std::vector<std::string> result;
            for (JniSize index = 0; index < vm.model.ArrayLength(array); ++index) {
                const auto file = vm.model.GetObjectElement(array, index);
                result.push_back(vm.interpreter.StringUtf8(vm.CallOn(file, "getPath", "()Ljava/lang/String;").ref));
            }
            return result;
        };

        const auto dat_filter = vm.interpreter.NewIntrinsicInstance("Ltest/DatFilenameFilter;");
        const auto names =
            vm.CallOn(directory, "list", "(Ljava/io/FilenameFilter;)[Ljava/lang/String;", {VmValue::Ref(dat_filter)})
                .ref;
        CHECK(array_strings(names) == std::vector<std::string>{"a.dat"});
        const auto null_names =
            vm.CallOn(directory, "list", "(Ljava/io/FilenameFilter;)[Ljava/lang/String;", {VmValue::Ref(VmObjectRef{})})
                .ref;
        CHECK(array_strings(null_names) == std::vector<std::string>{"a.dat", "b.sav", "c.txt", "sub"});

        const auto all_files = vm.CallOn(directory, "listFiles", "()[Ljava/io/File;").ref;
        CHECK(file_paths(all_files) ==
              std::vector<std::string>{"/data/game/a.dat", "/data/game/b.sav", "/data/game/c.txt", "/data/game/sub"});
        const auto dat_files =
            vm.CallOn(directory, "listFiles", "(Ljava/io/FilenameFilter;)[Ljava/io/File;", {VmValue::Ref(dat_filter)})
                .ref;
        CHECK(file_paths(dat_files) == std::vector<std::string>{"/data/game/a.dat"});
        const auto sav_filter = vm.interpreter.NewIntrinsicInstance("Ltest/SavFileFilter;");
        const auto sav_files =
            vm.CallOn(directory, "listFiles", "(Ljava/io/FileFilter;)[Ljava/io/File;", {VmValue::Ref(sav_filter)}).ref;
        CHECK(file_paths(sav_files) == std::vector<std::string>{"/data/game/b.sav"});

        const auto gc_filename_filter = vm.interpreter.NewIntrinsicInstance("Ltest/GcFilenameFilter;");
        const auto gc_names = vm.CallOn(directory, "list", "(Ljava/io/FilenameFilter;)[Ljava/lang/String;",
                                        {VmValue::Ref(gc_filename_filter)})
                                  .ref;
        CHECK(array_strings(gc_names) == std::vector<std::string>{"a.dat"});
        const auto gc_file_filter = vm.interpreter.NewIntrinsicInstance("Ltest/GcFileFilter;");
        const auto gc_files =
            vm.CallOn(directory, "listFiles", "(Ljava/io/FileFilter;)[Ljava/io/File;", {VmValue::Ref(gc_file_filter)})
                .ref;
        CHECK(file_paths(gc_files) == std::vector<std::string>{"/data/game/b.sav"});
        const auto non_directory = vm.NewFile("/data/game/a.dat");
        CHECK_FALSE(vm.CallOn(non_directory, "listFiles", "()[Ljava/io/File;").ref.IsValid());

        const auto throwing = vm.interpreter.NewIntrinsicInstance("Ltest/ThrowingFilenameFilter;");
        const auto filter_error = vm.CallOnOutcome(directory, "list", "(Ljava/io/FilenameFilter;)[Ljava/lang/String;",
                                                   {VmValue::Ref(throwing)});
        REQUIRE(filter_error.exception.IsValid());
        CHECK(vm.linker.Class(filter_error.exception_class).descriptor == "Ljava/lang/IllegalStateException;");

        const auto source = vm.NewFile("/data/game/a.dat");
        const auto target = vm.NewFile("/data/game/b.sav");
        CHECK(vm.CallOn(source, "renameTo", "(Ljava/io/File;)Z", {VmValue::Ref(target)}).AsInt() == 1);
        CHECK_FALSE(vm.BoolOn(source, "exists"));
        CHECK(vm.NativeRead("/data/game/b.sav") == "dat");
        const auto bad_target = vm.NewFile("/missing/a.dat");
        CHECK(vm.CallOn(target, "renameTo", "(Ljava/io/File;)Z", {VmValue::Ref(bad_target)}).AsInt() == 0);
        CHECK(vm.BoolOn(target, "exists"));
        CHECK(
            vm.CallOn(directory, "renameTo", "(Ljava/io/File;)Z", {VmValue::Ref(vm.NewFile("/data/moved"))}).AsInt() ==
            0);
        const auto null_target =
            vm.CallOnOutcome(target, "renameTo", "(Ljava/io/File;)Z", {VmValue::Ref(VmObjectRef{})});
        REQUIRE(null_target.exception.IsValid());
        CHECK(vm.linker.Class(null_target.exception_class).descriptor == "Ljava/lang/NullPointerException;");

        const auto new_path_file = [&](const std::string_view descriptor, const std::string_view path) {
            const auto file = vm.interpreter.NewIntrinsicInstance(descriptor);
            static_cast<void>(
                vm.CallOn(file, "<init>", "(Ljava/lang/String;)V", {VmValue::Ref(vm.interpreter.NewStringUtf8(path))}));
            return file;
        };
        const auto fresh_left = new_path_file("Ltest/FreshPathFile;", "left");
        const auto collecting_right = new_path_file("Ltest/GcPathFile;", "right");
        CHECK(vm.CallOn(fresh_left, "compareTo", "(Ljava/io/File;)I", {VmValue::Ref(collecting_right)}).AsInt() < 0);
    }
}

TEST_CASE("File Java failure results preserve the unavailable filesystem boundary") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        vm.interpreter.IO().SetFileSystem(nullptr);
        const auto file = vm.NewFile("/data/game/save.dat");
        const auto target = vm.NewFile("/data/game/moved.dat");
        for (const auto* name : {"canRead", "isFile", "mkdir"})
            CHECK_FALSE(vm.BoolOn(file, name));
        CHECK_FALSE(vm.CallOn(file, "list", "()[Ljava/lang/String;").ref.IsValid());
        CHECK(vm.CallOn(file, "renameTo", "(Ljava/io/File;)Z", {VmValue::Ref(target)}).AsInt() == 0);
        CHECK(vm.CallOn(file, "setWritable", "(Z)Z", {VmValue::Int(1)}).AsInt() == 0);
        const auto created = vm.CallOnOutcome(file, "createNewFile", "()Z");
        REQUIRE(created.exception.IsValid());
        CHECK(vm.linker.Class(created.exception_class).descriptor == "Ljava/io/IOException;");
        const auto input = vm.interpreter.NewIntrinsicInstance("Ljava/io/FileInputStream;");
        const auto opened = vm.CallOnOutcome(input, "<init>", "(Ljava/io/File;)V", {VmValue::Ref(file)});
        REQUIRE(opened.exception.IsValid());
        CHECK(vm.linker.Class(opened.exception_class).descriptor == "Ljava/io/FileNotFoundException;");
        const auto posix = vm.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto denied =
            vm.CallOnOutcome(posix, "access", "(Ljava/lang/String;I)Z",
                             {VmValue::Ref(vm.interpreter.NewStringUtf8("/data/game/save.dat")), VmValue::Int(2)});
        REQUIRE(denied.exception.IsValid());
        CHECK(vm.linker.Class(denied.exception_class).descriptor == "Llibcore/io/ErrnoException;");
        const auto errno_field = vm.linker.FindFieldRecursive(denied.exception_class, "errno", "I");
        REQUIRE(errno_field.has_value());
        CHECK(vm.model.InstanceSlots(denied.exception)[vm.linker.Field(*errno_field).slot].bits == 38);
    }
}

TEST_CASE("File relative absolute path uses the initial guest root directory") {
    FileVm vm;
    const auto file = vm.NewFile("relative.dat");
    const auto outcome = vm.CallOnOutcome(file, "getAbsolutePath", "()Ljava/lang/String;");
    REQUIRE_FALSE(outcome.exception.IsValid());
    CHECK(vm.interpreter.StringUtf8(outcome.value.ref) == "/relative.dat");
}

TEST_CASE("File.mkdirs creates real directories and reports the truth") {
    FileVm vm;
    const auto directory = vm.NewFile("/sdcard/game/saves");
    CHECK_FALSE(vm.BoolOn(directory, "exists"));

    CHECK(vm.BoolOn(directory, "mkdirs"));
    // If mkdirs still answered true unconditionally, none of the rest holds.
    CHECK(vm.BoolOn(directory, "exists"));
    CHECK(vm.BoolOn(directory, "isDirectory"));
    CHECK(vm.vfs.Stat("/sdcard/game/saves").is_directory);
    CHECK(vm.vfs.Stat("/sdcard/game").is_directory);

    // Java says false when the directory was already there.
    CHECK_FALSE(vm.BoolOn(directory, "mkdirs"));
}

TEST_CASE("File constructors and separators follow API 19 URI semantics") {
    FileVm vm;

    CHECK(vm.StaticField("Ljava/io/File;", "separatorChar", "C") == '/');
    CHECK(vm.StaticField("Ljava/io/File;", "pathSeparatorChar", "C") == ':');
    CHECK(vm.interpreter.StringUtf8(VmObjectRef(
              static_cast<std::uint32_t>(vm.StaticField("Ljava/io/File;", "separator", "Ljava/lang/String;")))) == "/");
    CHECK(vm.interpreter.StringUtf8(VmObjectRef(static_cast<std::uint32_t>(
              vm.StaticField("Ljava/io/File;", "pathSeparator", "Ljava/lang/String;")))) == ":");

    const auto parent = vm.NewFile("/sdcard//game/");
    CHECK(vm.interpreter.StringUtf8(vm.CallOn(parent, "getPath", "()Ljava/lang/String;").ref) == "/sdcard/game");
    const auto child = vm.NewFile(parent, "/saves//slot.dat/");
    CHECK(vm.interpreter.StringUtf8(vm.CallOn(child, "getPath", "()Ljava/lang/String;").ref) ==
          "/sdcard/game/saves/slot.dat");

    const auto uri = vm.NewUri("file:///sdcard/game%20save//slot.dat/");
    CHECK(vm.interpreter.StringUtf8(vm.CallOn(uri, "getRawPath", "()Ljava/lang/String;").ref) ==
          "/sdcard/game%20save//slot.dat/");
    const auto from_uri = vm.NewFileFromUri(uri);
    CHECK(vm.interpreter.StringUtf8(vm.CallOn(from_uri, "getPath", "()Ljava/lang/String;").ref) ==
          "/sdcard/game save/slot.dat");
}

TEST_CASE("File URI constructor rejects non-file URI components") {
    FileVm vm;
    for (const auto spec : {"relative/path", "http:///sdcard/file.dat", "file:opaque", "file://host/sdcard/file.dat",
                            "file:///sdcard/file.dat?query", "file:///sdcard/file.dat#fragment"}) {
        const auto file = vm.interpreter.NewIntrinsicInstance("Ljava/io/File;");
        const auto outcome = vm.CallOnOutcome(file, "<init>", "(Ljava/net/URI;)V", {VmValue::Ref(vm.NewUri(spec))});
        REQUIRE(outcome.exception.IsValid());
        CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
    }

    const auto malformed = vm.interpreter.NewIntrinsicInstance("Ljava/net/URI;");
    const auto outcome = vm.CallOnOutcome(malformed, "<init>", "(Ljava/lang/String;)V",
                                          {VmValue::Ref(vm.interpreter.NewStringUtf8("file:///bad%2"))});
    REQUIRE(outcome.exception.IsValid());
    CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Ljava/net/URISyntaxException;");
}

TEST_CASE("File writes and native reads share one filesystem") {
    FileVm vm;
    vm.vfs.CreateDirectory("/sdcard");
    vm.vfs.CreateDirectory("/sdcard/game");
    vm.JavaWrite("/sdcard/game/slot0.sav", "progress-42");

    CHECK(vm.NativeRead("/sdcard/game/slot0.sav") == "progress-42");
    const auto file = vm.NewFile("/sdcard/game/slot0.sav");
    CHECK(vm.BoolOn(file, "exists"));
    CHECK_FALSE(vm.BoolOn(file, "isDirectory"));
    CHECK(vm.CallOn(file, "length", "()J").AsLong() == 11);

    // A native write is visible to Java, which is the other direction.
    const auto descriptor = vm.vfs.Open("/sdcard/game/native.dat", {.write = true, .create = true, .truncate = true});
    const std::vector<std::byte> bytes{std::byte{'h'}, std::byte{'i'}};
    CHECK(vm.vfs.Write(descriptor, bytes) == 2);
    vm.vfs.Close(descriptor);
    CHECK(vm.CallOn(vm.NewFile("/sdcard/game/native.dat"), "length", "()J").AsLong() == 2);
}

TEST_CASE("File.delete removes real entries and refuses the rest") {
    FileVm vm;
    vm.vfs.CreateDirectory("/sdcard");
    vm.vfs.CreateDirectory("/sdcard/game");
    vm.JavaWrite("/sdcard/game/slot0.sav", "body");
    const auto file = vm.NewFile("/sdcard/game/slot0.sav");
    CHECK(vm.BoolOn(file, "delete"));
    CHECK_FALSE(vm.BoolOn(file, "exists"));
    // Deleting twice is false, not a silent success.
    CHECK_FALSE(vm.BoolOn(file, "delete"));

    // A non-empty directory really does refuse.
    vm.JavaWrite("/sdcard/game/keep.sav", "body");
    CHECK_FALSE(vm.BoolOn(vm.NewFile("/sdcard/game"), "delete"));
}

TEST_CASE("File.createNewFile reports whether it created anything") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        vm.vfs.CreateDirectory("/sdcard");
        const auto file = vm.NewFile("/sdcard/fresh.dat");
        CHECK(vm.CallOn(file, "createNewFile", "()Z").AsInt() == 1);
        CHECK(vm.BoolOn(file, "exists"));
        CHECK(vm.CallOn(file, "length", "()J").AsLong() == 0);
        vm.JavaWrite("/sdcard/fresh.dat", "preserved");
        CHECK(vm.CallOn(file, "createNewFile", "()Z").AsInt() == 0);
        CHECK(vm.NativeRead("/sdcard/fresh.dat") == "preserved");
    }
}

TEST_CASE("File.list distinguishes an empty directory from an invalid path") {
    FileVm vm;
    const auto directory = vm.NewFile("/sdcard/empty");
    REQUIRE(vm.BoolOn(directory, "mkdirs"));
    const auto empty = vm.CallOn(directory, "list", "()[Ljava/lang/String;").ref;
    REQUIRE(empty.IsValid());
    CHECK(vm.model.ArrayLength(empty) == 0);

    const auto missing = vm.NewFile("/sdcard/missing");
    CHECK_FALSE(vm.CallOn(missing, "list", "()[Ljava/lang/String;").ref.IsValid());
}

TEST_CASE("DVM-338 Posix lazily adopts guest descriptors and preserves errno") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend);
        FileVm vm(nullptr, true, {.backend = backend});
        const std::array data{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
        vm.vfs.PutFile("/raw", data, true);
        const auto native = vm.vfs.Open("/raw", {.read = true, .write = true});
        const auto fd = vm.interpreter.NewIntrinsicInstance("Ljava/io/FileDescriptor;");
        vm.CallOn(fd, "<init>", "()V");
        vm.CallOn(fd, "setInt$", "(I)V", {VmValue::Int(native)});
        const auto posix = vm.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto buffer = vm.model.NewPrimitiveArray(vm.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte, 3);
        const auto roots = vm.interpreter.ProtectReferences(std::array{fd, posix, buffer});
        CHECK(vm.vfs.Seek(native, 1, VfsSeekWhence::begin) == 1);
        const auto stat =
            vm.CallOn(posix, "fstat", "(Ljava/io/FileDescriptor;)Llibcore/io/StructStat;", {VmValue::Ref(fd)}).ref;
        REQUIRE(stat.IsValid());
        const auto* state = vm.interpreter.IO().FindDescriptor(fd);
        REQUIRE(state != nullptr);
        REQUIRE(state->file != nullptr);
        CHECK(state->file->path == "/proc/self/fd/" + std::to_string(native));
        CHECK(state->file->readable);
        CHECK(state->file->writable);
        CHECK(vm.vfs.Seek(native, 0, VfsSeekWhence::current) == 1);
        vm.interpreter.IO().Sweep(fd);
        CHECK(vm.CallOn(posix, "readBytes", "(Ljava/io/FileDescriptor;Ljava/lang/Object;II)I",
                        {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Int(0), VmValue::Int(1)})
                  .AsInt() == 1);
        CHECK(vm.model.ReadByteRegion(buffer, 0, 1)[0] == std::byte{'b'});
        vm.interpreter.IO().Sweep(fd);
        CHECK(vm.CallOn(posix, "lseek", "(Ljava/io/FileDescriptor;JI)J",
                        {VmValue::Ref(fd), VmValue::Long(0), VmValue::Int(0)})
                  .AsLong() == 0);
        vm.interpreter.IO().Sweep(fd);
        CHECK(vm.CallOn(posix, "writeBytes", "(Ljava/io/FileDescriptor;Ljava/lang/Object;II)I",
                        {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Int(0), VmValue::Int(1)})
                  .AsInt() == 1);
        const auto flags =
            vm.CallOn(posix, "fcntlVoid", "(Ljava/io/FileDescriptor;I)I", {VmValue::Ref(fd), VmValue::Int(3)}).AsInt();
        CHECK((flags & 3) == 2);
        CHECK(vm.CallOn(posix, "fcntlLong", "(Ljava/io/FileDescriptor;IJ)I",
                        {VmValue::Ref(fd), VmValue::Int(4), VmValue::Long(flags)})
                  .AsInt() == 0);
        CHECK(vm.ledger.Unimplemented().empty());
        const auto unsupported = vm.CallOnOutcome(posix, "fcntlLong", "(Ljava/io/FileDescriptor;IJ)I",
                                                  {VmValue::Ref(fd), VmValue::Int(4), VmValue::Long(flags | 2048)});
        REQUIRE(unsupported.exception.IsValid());
        CHECK(vm.linker.Class(unsupported.exception_class).descriptor == "Llibcore/io/ErrnoException;");
        const auto flags_after =
            vm.CallOn(posix, "fcntlVoid", "(Ljava/io/FileDescriptor;I)I", {VmValue::Ref(fd), VmValue::Int(3)}).AsInt();
        CHECK(flags_after == flags);
        REQUIRE_FALSE(vm.ledger.Unimplemented().empty());
        const auto duplicate =
            vm.CallOn(posix, "dup", "(Ljava/io/FileDescriptor;)Ljava/io/FileDescriptor;", {VmValue::Ref(fd)}).ref;
        const auto duplicate_root = vm.interpreter.ProtectReferences(std::array{duplicate});
        const auto dup_handle = vm.CallOn(duplicate, "getInt$", "()I").AsInt();
        CHECK(dup_handle != native);
        CHECK(vm.vfs.Seek(dup_handle, 0, VfsSeekWhence::current) == 1);
        CHECK(vm.vfs.Seek(dup_handle, 1, VfsSeekWhence::current) == 2);
        CHECK(vm.vfs.Seek(native, 0, VfsSeekWhence::current) == 2);
        vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(duplicate)});
        CHECK(vm.vfs.DescriptorInfo(native).size == data.size());
        // Collecting the Java FD resource entry must not close its guest handle.
        vm.interpreter.IO().Sweep(fd);
        CHECK(vm.vfs.DescriptorInfo(native).size == data.size());
        vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
        CHECK(vm.CallOn(fd, "getInt$", "()I").AsInt() == -1);
        CHECK_THROWS_AS(vm.vfs.Close(native), VfsError);
        const auto check_bad = [&](const VmCallOutcome& result) {
            REQUIRE(result.exception.IsValid());
            CHECK(vm.linker.Class(result.exception_class).descriptor == "Llibcore/io/ErrnoException;");
            const auto field = vm.linker.FindFieldRecursive(vm.model.ObjectClass(result.exception), "errno", "I");
            REQUIRE(field.has_value());
            CHECK(vm.model.InstanceSlots(result.exception)[vm.linker.Field(*field).slot].bits == 9);
        };
        check_bad(vm.CallOnOutcome(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)}));
        check_bad(
            vm.CallOnOutcome(posix, "fstat", "(Ljava/io/FileDescriptor;)Llibcore/io/StructStat;", {VmValue::Ref(fd)}));
        check_bad(vm.CallOnOutcome(posix, "lseek", "(Ljava/io/FileDescriptor;JI)J",
                                   {VmValue::Ref(fd), VmValue::Long(0), VmValue::Int(0)}));
        check_bad(vm.CallOnOutcome(posix, "readBytes", "(Ljava/io/FileDescriptor;Ljava/lang/Object;II)I",
                                   {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Int(0), VmValue::Int(1)}));
    }
}

TEST_CASE("NIO ROM Posix bytes natives share direct payload and preserve positioned IO offsets") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm f(nullptr, true, {.backend = backend});
        const std::array initial{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}, std::byte{'d'}};
        f.vfs.PutFile("/nio-io", initial, true);
        const auto handle = f.vfs.Open("/nio-io", {.read = true, .write = true});
        const auto fd = f.interpreter.NewIntrinsicInstance("Ljava/io/FileDescriptor;");
        f.CallOn(fd, "<init>", "()V");
        f.CallOn(fd, "setInt$", "(I)V", {VmValue::Int(handle)});
        const auto posix = f.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto type = f.linker.ResolveDescriptor("Ljava/nio/ByteBuffer;");
        const auto allocate = f.linker.FindDirectMethod(type, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
        REQUIRE(allocate);
        const auto created = f.interpreter.Call(*allocate, std::array{VmValue::Int(8)});
        REQUIRE_FALSE(created.exception.IsValid());
        const auto buffer = created.value.ref;
        const auto roots = f.interpreter.ProtectReferences(std::array{fd, posix, buffer});
        f.CallOn(buffer, "position", "(I)Ljava/nio/Buffer;", {VmValue::Int(2)});
        CHECK(f.CallOn(posix, "read", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;)I",
                       {VmValue::Ref(fd), VmValue::Ref(buffer)})
                  .AsInt() == 4);
        CHECK(f.CallOn(buffer, "get", "(I)B", {VmValue::Int(2)}).AsInt() == 'a');
        CHECK(f.CallOn(buffer, "position", "()I").AsInt() == 2);
        CHECK(f.vfs.Seek(handle, 0, VfsSeekWhence::current) == 4);
        CHECK(f.CallOn(posix, "pread", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;J)I",
                       {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Long(1)})
                  .AsInt() == 3);
        CHECK(f.CallOn(buffer, "get", "(I)B", {VmValue::Int(2)}).AsInt() == 'b');
        CHECK(f.vfs.Seek(handle, 0, VfsSeekWhence::current) == 4);
        f.CallOn(buffer, "limit", "(I)Ljava/nio/Buffer;", {VmValue::Int(3)});
        CHECK(f.CallOn(posix, "pwrite", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;J)I",
                       {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Long(0)})
                  .AsInt() == 1);
        CHECK(f.vfs.Seek(handle, 0, VfsSeekWhence::current) == 4);
        f.CallOn(posix, "lseek", "(Ljava/io/FileDescriptor;JI)J",
                 {VmValue::Ref(fd), VmValue::Long(1), VmValue::Int(0)});
        CHECK(f.CallOn(posix, "write", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;)I",
                       {VmValue::Ref(fd), VmValue::Ref(buffer)})
                  .AsInt() == 1);
        std::array<std::byte, 4> file{};
        CHECK(f.vfs.ReadAt(handle, 0, file) == 4);
        CHECK(file[0] == std::byte{'b'});
        CHECK(file[1] == std::byte{'b'});
        const auto bad = f.CallOnOutcome(posix, "pread", "(Ljava/io/FileDescriptor;Ljava/nio/ByteBuffer;J)I",
                                         {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Long(-1)});
        REQUIRE(bad.exception.IsValid());
        CHECK(f.linker.Class(bad.exception_class).descriptor == "Llibcore/io/ErrnoException;");
        f.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
    }
}

TEST_CASE("Java Posix stat lstat and fstat share VFS file identities") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        vm.vfs.PutFile("/sdcard/events/A", {}, true);
        vm.vfs.PutFile("/sdcard/events/B", {}, true);
        vm.vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
        const auto posix = vm.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto roots = vm.interpreter.ProtectReferences(std::array{posix});
        const auto type = vm.linker.ResolveDescriptor("Llibcore/io/StructStat;");
        const auto identity = [&](VmObjectRef stat) {
            const auto root = vm.interpreter.ProtectReferences(std::array{stat});
            const auto field = [&](const char* name) {
                const auto id = vm.linker.FindFieldRecursive(type, name, "J");
                REQUIRE(id.has_value());
                return vm.model.InstanceSlots(stat)[vm.linker.Field(*id).slot].bits;
            };
            return std::pair{field("st_dev"), field("st_ino")};
        };
        std::array<std::pair<std::uint64_t, std::uint64_t>, 2> identities;
        for (std::size_t i = 0; i < identities.size(); ++i) {
            const auto path = i == 0 ? "/sdcard/events/A" : "/sdcard/events/B";
            const auto native = vm.vfs.Open(path, {.read = true});
            const auto fd = vm.interpreter.NewIntrinsicInstance("Ljava/io/FileDescriptor;");
            const auto fd_root = vm.interpreter.ProtectReferences(std::array{fd});
            vm.CallOn(fd, "<init>", "()V");
            vm.CallOn(fd, "setInt$", "(I)V", {VmValue::Int(native)});
            const auto expected = vm.vfs.Stat(path);
            identities[i] = identity(
                vm.CallOn(posix, "fstat", "(Ljava/io/FileDescriptor;)Llibcore/io/StructStat;", {VmValue::Ref(fd)}).ref);
            CHECK(identities[i].first == expected.device);
            CHECK(identities[i].second == expected.inode);
            CHECK(identities[i].first != 0);
            CHECK(identities[i].second != 0);
            for (const auto method : {"stat", "lstat"}) {
                const auto spelling = i == 0 ? "/storage/emulated/0/EVENTS/a" : path;
                const auto stat = vm.CallOn(posix, method, "(Ljava/lang/String;)Llibcore/io/StructStat;",
                                            {VmValue::Ref(vm.interpreter.NewStringUtf8(spelling))})
                                      .ref;
                const auto actual = identity(stat);
                CHECK(actual.first == identities[i].first);
                CHECK(actual.second == identities[i].second);
            }
            vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
        }
        CHECK(identities[0] != identities[1]);
    }
}

TEST_CASE("ROM Posix umask shares syscall state and masks Java creation modes") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        vm.vfs.PutFile(std::string(kWritableRoots[0]) + "/parent", {}, true);
        const auto posix = vm.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto root = vm.interpreter.ProtectReferences(std::array{posix});
        ogplay::runtime::A32SyscallDispatcher dispatcher =
            ogplay::runtime::CreateAndroidArmSyscallDispatcher(vm.ledger);
        ogplay::memory::AddressSpace memory;
        ogplay::runtime::BindAndroidFileMetadataSyscalls(dispatcher, vm.vfs, memory);
        const auto syscall_umask = [&](std::uint32_t mask) {
            ogplay::runtime::A32SyscallFrame frame;
            frame.number = 60;
            frame.thread_id = 1;
            frame.arguments[0] = mask;
            return dispatcher.Dispatch(frame);
        };
        CHECK(vm.CallOn(posix, "umask", "(I)I", {VmValue::Int(0022)}).AsInt() == 0077);
        CHECK(syscall_umask(0077) == 0022);                                              // Java -> syscall
        CHECK(vm.CallOn(posix, "umask", "(I)I", {VmValue::Int(0077)}).AsInt() == 0077);  // syscall -> Java
        const std::string path = std::string(kWritableRoots[0]) + "/masked-file";
        const auto fd =
            vm.CallOn(posix, "open", "(Ljava/lang/String;II)Ljava/io/FileDescriptor;",
                      {VmValue::Ref(vm.interpreter.NewStringUtf8(path)), VmValue::Int(0102), VmValue::Int(0666)})
                .ref;
        const auto fd_root = vm.interpreter.ProtectReferences(std::array{fd});
        CHECK((vm.vfs.Stat(path).Mode() & 0777) == 0600);
        const std::string dir = std::string(kWritableRoots[0]) + "/masked-dir";
        vm.CallOn(posix, "mkdir", "(Ljava/lang/String;I)V",
                  {VmValue::Ref(vm.interpreter.NewStringUtf8(dir)), VmValue::Int(0777)});
        CHECK((vm.vfs.Stat(dir).Mode() & 0777) == 0700);
        vm.CallOn(posix, "chmod", "(Ljava/lang/String;I)V",
                  {VmValue::Ref(vm.interpreter.NewStringUtf8(path)), VmValue::Int(0666)});
        CHECK((vm.vfs.Stat(path).Mode() & 0777) == 0666);
        vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
    }
}

TEST_CASE("ROM Posix open shares ARM Linux flags errno and synchronous persistence with native open") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        const TemporaryRoot root("posix-open-flags");
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        FileVm vm(store.get(), true, {.backend = backend});
        auto dispatcher = CreateAndroidArmSyscallDispatcher(vm.ledger);
        ogplay::memory::AddressSpace memory;
        memory.Map({ogplay::memory::GuestAddress{0x20000}, memory.PageSize()},
                   ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
        BindAndroidFileSyscalls(dispatcher, vm.vfs, memory);
        const auto posix = vm.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto buffer = vm.model.NewPrimitiveArray(vm.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte, 3);
        const auto roots = vm.interpreter.ProtectReferences(std::array{posix, buffer});
        const std::array data{std::byte{'s'}, std::byte{'y'}, std::byte{'n'}};
        vm.model.WriteByteRegion(buffer, 0, data);
        const auto native_open = [&](const std::string& path, std::uint32_t flags) {
            memory.Write(ogplay::memory::GuestAddress{0x20000},
                         std::as_bytes(std::span(path.c_str(), path.size() + 1)));
            A32SyscallFrame frame;
            frame.number = 5;
            frame.arguments = {0x20000, flags, 0666};
            return dispatcher.Dispatch(frame);
        };
        const auto java_open = [&](const std::string& path, std::uint32_t flags) {
            return vm
                .CallOn(posix, "open", "(Ljava/lang/String;II)Ljava/io/FileDescriptor;",
                        {VmValue::Ref(vm.interpreter.NewStringUtf8(path)), VmValue::Int(static_cast<int>(flags)),
                         VmValue::Int(0666)})
                .ref;
        };
        const auto check_errno = [&](const std::string& path, std::uint32_t flags, std::uint32_t expected) {
            CHECK(native_open(path, flags) == -static_cast<std::int32_t>(expected));
            const auto result = vm.CallOnOutcome(posix, "open", "(Ljava/lang/String;II)Ljava/io/FileDescriptor;",
                                                 {VmValue::Ref(vm.interpreter.NewStringUtf8(path)),
                                                  VmValue::Int(static_cast<int>(flags)), VmValue::Int(0666)});
            REQUIRE(result.exception.IsValid());
            CHECK(vm.linker.Class(result.exception_class).descriptor == "Llibcore/io/ErrnoException;");
            const auto field = vm.linker.FindFieldRecursive(result.exception_class, "errno", "I");
            REQUIRE(field);
            CHECK(vm.model.InstanceSlots(result.exception)[vm.linker.Field(*field).slot].bits == expected);
        };
        for (const auto flags : {0x21042U, 0x101042U, 0x100042U, 0x820042U, 0x53442U, 0xa8842U}) {
            CAPTURE(flags);
            const auto path = "/sdcard/flags-" + std::to_string(flags);
            const auto fd = java_open(path, flags);
            const auto fd_root = vm.interpreter.ProtectReferences(std::array{fd});
            const auto native = native_open(path, flags);
            REQUIRE(native >= 3);
            const auto java_flags =
                vm.CallOn(posix, "fcntlVoid", "(Ljava/io/FileDescriptor;I)I", {VmValue::Ref(fd), VmValue::Int(3)})
                    .AsInt();
            CHECK(java_flags == ArmLinuxOpenStatusFlags(vm.vfs.DescriptorStatus(native)));
            const auto raw_fd = vm.CallOn(fd, "getInt$", "()I").AsInt();
            CHECK(vm.vfs.CloseOnExec(raw_fd) == ((flags & 0x80000) != 0));
            CHECK(vm.vfs.CloseOnExec(native) == ((flags & 0x80000) != 0));
            CHECK(vm.CallOn(posix, "writeBytes", "(Ljava/io/FileDescriptor;Ljava/lang/Object;II)I",
                            {VmValue::Ref(fd), VmValue::Ref(buffer), VmValue::Int(0), VmValue::Int(3)})
                      .AsInt() == 3);
            if ((flags & 0x101000) != 0) {
                std::ifstream input(store->HostPath(path), std::ios::binary);
                const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
                CHECK(text == "syn");
            }
            vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(fd)});
            vm.vfs.Close(native);
        }
        CHECK(vm.ledger.Unimplemented().empty());
        const auto exclusive = java_open("/sdcard/exclusive", 0xc2);
        const auto exclusive_root = vm.interpreter.ProtectReferences(std::array{exclusive});
        check_errno("/sdcard/exclusive", 0xc2, 17);
        const auto no_create = java_open("/sdcard/exclusive", 0x82);
        const auto no_create_root = vm.interpreter.ProtectReferences(std::array{no_create});
        vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(no_create)});
        vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(exclusive)});
        vm.vfs.CreateDirectory("/sdcard/directory");
        const auto directory = java_open("/sdcard/directory", 0x2c800);
        const auto directory_root = vm.interpreter.ProtectReferences(std::array{directory});
        CHECK(vm.CallOn(posix, "fcntlVoid", "(Ljava/io/FileDescriptor;I)I", {VmValue::Ref(directory), VmValue::Int(3)})
                  .AsInt() == 0x2c800);
        vm.CallOn(posix, "close", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(directory)});
        check_errno("/sdcard/exclusive", 0x200003, 22);
        check_errno("/sdcard/exclusive", 3, 22);
        const auto hits = vm.ledger.Unimplemented();
        REQUIRE(hits.size() == 2);
        CHECK(std::ranges::any_of(hits, [](const auto& hit) { return hit.id == "syscall.open.path"; }));
        CHECK(std::ranges::any_of(hits, [](const auto& hit) { return hit.id == "syscall.open.accmode3"; }));
    }
}
