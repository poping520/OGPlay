#include "dexvm/resource_fixture.h"
#include "boot_dex.h"
// java.io.File through the shared VFS (SBX-5, ADR-0020). Two things matter
// here: a Java save and a native read see one filesystem, and File.mkdirs
// reports the truth. The old handler returned true unconditionally without
// creating anything, so the mkdirs case below fails if that ever returns.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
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
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

#include "file_vfs_fixture.h"
#include "../runtime/resources_test_support.h"
#include "interpreter_backends.h"

using namespace ogplay::test::file_vfs;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

namespace {

void Set32(std::vector<std::byte>& bytes, const std::size_t offset, const std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes[offset + shift / 8U] = static_cast<std::byte>((value >> shift) & 0xffU);
    }
}

std::vector<std::byte> MakeBinaryXmlTextResource() {
    const std::vector<std::string> strings{"settings", "Level", "error"};
    std::vector<std::byte> string_data;
    std::vector<std::uint32_t> offsets;
    for (const auto& string : strings) {
        offsets.push_back(static_cast<std::uint32_t>(string_data.size()));
        string_data.push_back(static_cast<std::byte>(string.size()));
        string_data.push_back(static_cast<std::byte>(string.size()));
        for (const auto value : string) {
            string_data.push_back(static_cast<std::byte>(value));
        }
        string_data.push_back(std::byte{0});
    }
    while (string_data.size() % 4U != 0)
        string_data.push_back(std::byte{0});

    std::vector<std::byte> result;
    Append16(result, 0x0003);
    Append16(result, 8);
    Append32(result, 0);
    const auto string_pool = result.size();
    Append16(result, 0x0001);
    Append16(result, 28);
    Append32(result, 0);
    Append32(result, static_cast<std::uint32_t>(strings.size()));
    Append32(result, 0);
    Append32(result, 0x100U);
    Append32(result, static_cast<std::uint32_t>(28U + offsets.size() * 4U));
    Append32(result, 0);
    for (const auto offset : offsets)
        Append32(result, offset);
    result.insert(result.end(), string_data.begin(), string_data.end());
    Set32(result, string_pool + 4, static_cast<std::uint32_t>(result.size() - string_pool));

    const auto append_start = [&](const std::uint32_t name) {
        Append16(result, 0x0102);
        Append16(result, 16);
        Append32(result, 36);
        Append32(result, 1);
        Append32(result, 0xffffffffU);
        Append32(result, 0xffffffffU);
        Append32(result, name);
        Append16(result, 20);
        Append16(result, 20);
        Append16(result, 0);
        Append16(result, 0);
        Append16(result, 0);
        Append16(result, 0);
    };
    const auto append_end = [&](const std::uint32_t name) {
        Append16(result, 0x0103);
        Append16(result, 16);
        Append32(result, 24);
        Append32(result, 1);
        Append32(result, 0xffffffffU);
        Append32(result, 0xffffffffU);
        Append32(result, name);
    };
    append_start(0);
    append_start(1);
    Append16(result, 0x0104);
    Append16(result, 16);
    Append32(result, 28);
    Append32(result, 1);
    Append32(result, 0xffffffffU);
    Append32(result, 2);
    Append16(result, 8);
    result.push_back(std::byte{0});
    result.push_back(std::byte{0x03});
    Append32(result, 2);
    append_end(1);
    append_end(0);
    Set32(result, 4, static_cast<std::uint32_t>(result.size()));
    return result;
}

}  // namespace

TEST_CASE("AssetManager openFd publishes exact logical asset length") {
    FileVm vm;
    const std::vector<std::byte> payload{std::byte{'m'}, std::byte{'u'}, std::byte{'s'}, std::byte{'i'},
                                         std::byte{'c'}};
    vm.context->apk_bytes = ogplay::test::OwnedMapping(MakeStoredZip("assets/main.obb", payload));
    vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
    const auto manager = vm.AppAssets();
    const auto descriptor =
        vm.CallOn(manager, "openFd", "(Ljava/lang/String;)Landroid/content/res/AssetFileDescriptor;",
                  {VmValue::Ref(vm.interpreter.NewStringUtf8("main.obb"))})
            .ref;
    REQUIRE(descriptor.IsValid());
    CHECK(vm.CallOn(descriptor, "getLength", "()J").AsLong() == static_cast<std::int64_t>(payload.size()));
    const auto start = vm.CallOn(descriptor, "getStartOffset", "()J").AsLong();
    CHECK(start == 30 + std::string_view("assets/main.obb").size());
    const auto fd = vm.CallOn(descriptor, "getFileDescriptor", "()Ljava/io/FileDescriptor;").ref;
    REQUIRE(fd.IsValid());
    CHECK(vm.BoolOn(fd, "valid"));
    const auto* state = vm.interpreter.IO().FindDescriptor(fd);
    REQUIRE(state != nullptr);
    CHECK(state->kind == IoRuntime::DescriptorKind::vfs_path);
    CHECK(state->source == vm.context->package_resource_path);
    REQUIRE(state->file);
    CHECK_FALSE(state->file->writable);
    std::vector<std::byte> actual(payload.size());
    CHECK(vm.vfs.ReadAt(state->file->handle, static_cast<std::uint64_t>(start), actual) == actual.size());
    CHECK(actual == payload);
    static_cast<void>(vm.CallOn(descriptor, "close", "()V"));
    static_cast<void>(vm.CallOn(descriptor, "close", "()V"));
    CHECK_FALSE(vm.BoolOn(fd, "valid"));
    CHECK(vm.CallOn(descriptor, "getLength", "()J").AsLong() == static_cast<std::int64_t>(payload.size()));

    const auto missing =
        vm.CallOnOutcome(manager, "openFd", "(Ljava/lang/String;)Landroid/content/res/AssetFileDescriptor;",
                         {VmValue::Ref(vm.interpreter.NewStringUtf8("missing.obb"))});
    REQUIRE(missing.exception.IsValid());
    CHECK(vm.linker.Class(missing.exception_class).descriptor == "Ljava/io/FileNotFoundException;");
}

TEST_CASE("AssetManager opens ROM AssetInputStream for STORED and DEFLATED entries") {
    const std::array payload{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    const std::array deflate{std::byte{0x4b}, std::byte{0x4c}, std::byte{0x4a}, std::byte{0x06}, std::byte{0}};
    for (const bool compressed : {false, true}) {
        FileVm vm;
        vm.context->apk_bytes = ogplay::test::OwnedMapping(
            MakeStoredZip("assets/gamecfg.bar", payload,
                          compressed ? std::span<const std::byte>(deflate) : std::span<const std::byte>()));
        const auto manager = vm.AppAssets();
        CHECK_FALSE(vm.CallStatic("Landroid/content/res/AssetManager;", "getAssetAllocations", "()Ljava/lang/String;")
                        .ref.IsValid());
        const auto stream = vm.CallOn(manager, "open", "(Ljava/lang/String;)Ljava/io/InputStream;",
                                      {VmValue::Ref(vm.interpreter.NewStringUtf8("gamecfg.bar"))})
                                .ref;
        REQUIRE(stream.IsValid());
        const auto root = vm.interpreter.ProtectReferences(std::array{stream});
        CHECK(vm.linker.Class(vm.model.ObjectClass(stream)).descriptor ==
              "Landroid/content/res/AssetManager$AssetInputStream;");
        CHECK(vm.CallOn(stream, "available", "()I").AsInt() == 3);
        CHECK(vm.CallOn(stream, "read", "()I").AsInt() == 'a');
        vm.CallOn(stream, "mark", "(I)V", {VmValue::Int(32)});
        CHECK(vm.CallOn(stream, "skip", "(J)J", {VmValue::Long(1)}).AsLong() == 1);
        CHECK(vm.CallOn(stream, "available", "()I").AsInt() == 1);
        vm.CallOn(stream, "reset", "()V");
        CHECK(vm.CallOn(stream, "available", "()I").AsInt() == 2);
        const auto bytes = vm.model.NewPrimitiveArray(vm.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte, 2);
        CHECK(vm.CallOn(stream, "read", "([BII)I", {VmValue::Ref(bytes), VmValue::Int(0), VmValue::Int(2)}).AsInt() ==
              2);
        CHECK(vm.model.ReadByteRegion(bytes, 0, 2) == std::vector<std::byte>{std::byte{'b'}, std::byte{'c'}});
        CHECK(vm.CallOn(stream, "read", "()I").AsInt() == -1);
        const auto assetField = vm.linker.FindFieldRecursive(vm.model.ObjectClass(stream), "mAsset", "I");
        REQUIRE(assetField);
        const auto token = vm.model.InstanceSlots(stream)[vm.linker.Field(*assetField).slot].bits;
        vm.CallOn(stream, "close", "()V");
        const auto native = [&](const char* name, const char* signature, std::vector<VmValue> args) {
            const auto method = vm.linker.FindDirectMethod(vm.model.ObjectClass(manager), name, signature);
            REQUIRE(method);
            args.insert(args.begin(), VmValue::Ref(manager));
            return vm.interpreter.Call(*method, args);
        };
        CHECK(native("destroyAsset", "(I)V", {VmValue::Int(static_cast<std::int32_t>(token))}).exception.IsValid());
        CHECK(native("readAssetChar", "(I)I", {VmValue::Int(static_cast<std::int32_t>(token))}).exception.IsValid());
        CHECK_FALSE(native("destroy", "()V", {}).exception.IsValid());
        CHECK(native("destroy", "()V", {}).exception.IsValid());
        CHECK(vm.CallOnOutcome(manager, "getLocales", "()[Ljava/lang/String;").exception.IsValid());
    }
}

TEST_CASE("Resources Context and PackageManager share application assets and isolate system assets") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        vm.context->package_inventory_known = true;
        const std::vector<std::byte> payload{std::byte{0x41}};
        vm.context->apk_bytes = ogplay::test::OwnedMapping(MakeStoredZip("assets/gamecfg.bar", payload));
        vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
        const auto context = ogplay::test::MakeRomAppContext(vm.interpreter, vm.context);
        const auto context_root = vm.interpreter.ProtectReferences(std::array{context});
        const auto manager = vm.CallOn(context, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = vm.interpreter.ProtectReferences(std::array{manager});
        constexpr auto kPackageResources = "(Ljava/lang/String;)Landroid/content/res/Resources;";
        const auto package = vm.interpreter.NewStringUtf8(vm.context->package_name);
        const auto package_root = vm.interpreter.ProtectReferences(std::array{package});
        // The package query must also materialize a cold resource pair.
        const auto resources =
            vm.CallOn(manager, "getResourcesForApplication", kPackageResources, {VmValue::Ref(package)}).ref;
        const auto resources_root = vm.interpreter.ProtectReferences(std::array{resources});
        const auto direct_assets = vm.CallOn(context, "getAssets", "()Landroid/content/res/AssetManager;").ref;
        const auto resource_assets = vm.CallOn(resources, "getAssets", "()Landroid/content/res/AssetManager;").ref;
        REQUIRE(direct_assets.IsValid());
        CHECK(direct_assets == resource_assets);
        CHECK(vm.CallOn(context, "getResources", "()Landroid/content/res/Resources;").ref == resources);
        CHECK(vm.CallOn(manager, "getResourcesForApplication", kPackageResources, {VmValue::Ref(package)}).ref ==
              resources);
        CHECK(vm.CallOn(resources, "getAssets", "()Landroid/content/res/AssetManager;").ref == direct_assets);
        const auto wrapper = vm.interpreter.NewIntrinsicInstance("Landroid/content/ContextWrapper;");
        static_cast<void>(vm.CallOn(wrapper, "<init>", "(Landroid/content/Context;)V", {VmValue::Ref(context)}));
        CHECK(vm.CallOn(wrapper, "getResources", "()Landroid/content/res/Resources;").ref == resources);
        CHECK(vm.CallOn(wrapper, "getAssets", "()Landroid/content/res/AssetManager;").ref == direct_assets);
        static_cast<void>(vm.interpreter.CollectGarbage("resources-assets-identity"));
        CHECK(vm.CallOn(manager, "getResourcesForApplication", kPackageResources, {VmValue::Ref(package)}).ref ==
              resources);
        CHECK(vm.CallOn(resources, "getAssets", "()Landroid/content/res/AssetManager;").ref == direct_assets);
        const auto name = vm.interpreter.NewStringUtf8("gamecfg.bar");
        const auto name_root = vm.interpreter.ProtectReferences(std::array{name});
        const auto stream =
            vm.CallOn(resource_assets, "open", "(Ljava/lang/String;)Ljava/io/InputStream;", {VmValue::Ref(name)}).ref;
        REQUIRE(stream.IsValid());
        CHECK(vm.CallOn(stream, "read", "()I").AsInt() == 0x41);
        CHECK(vm.CallOn(stream, "read", "()I").AsInt() == -1);
        const auto missing_asset =
            vm.CallOnOutcome(resource_assets, "open", "(Ljava/lang/String;)Ljava/io/InputStream;",
                             {VmValue::Ref(vm.interpreter.NewStringUtf8("missing.bin"))});
        REQUIRE(missing_asset.exception.IsValid());
        CHECK(vm.linker.Class(missing_asset.exception_class).descriptor == "Ljava/io/FileNotFoundException;");

        for (const auto* other_package : {"org.example.other", "", "system"}) {
            const auto missing_package = vm.CallOnOutcome(manager, "getResourcesForApplication", kPackageResources,
                                                          {VmValue::Ref(vm.interpreter.NewStringUtf8(other_package))});
            REQUIRE(missing_package.exception.IsValid());
            CHECK(vm.linker.Class(missing_package.exception_class).descriptor ==
                  "Landroid/content/pm/PackageManager$NameNotFoundException;");
        }
        const auto null_package =
            vm.CallOnOutcome(manager, "getResourcesForApplication", kPackageResources, {VmValue::Ref(VmObjectRef{})});
        REQUIRE(null_package.exception.IsValid());
        CHECK(vm.linker.Class(null_package.exception_class).descriptor == "Ljava/lang/NullPointerException;");

        const auto system =
            vm.CallStatic("Landroid/content/res/Resources;", "getSystem", "()Landroid/content/res/Resources;").ref;
        REQUIRE(system.IsValid());
        const auto system_root = vm.interpreter.ProtectReferences(std::array{system});
        CHECK(system != resources);
        CHECK(vm.CallStatic("Landroid/content/res/Resources;", "getSystem", "()Landroid/content/res/Resources;").ref ==
              system);
        const auto system_assets = vm.CallOn(system, "getAssets", "()Landroid/content/res/AssetManager;").ref;
        REQUIRE(system_assets.IsValid());
        CHECK(system_assets != direct_assets);
        static_cast<void>(vm.interpreter.CollectGarbage("system-assets"));
        CHECK(vm.CallOn(system, "getAssets", "()Landroid/content/res/AssetManager;").ref == system_assets);
        const auto missing =
            vm.CallOnOutcome(system_assets, "open", "(Ljava/lang/String;)Ljava/io/InputStream;", {VmValue::Ref(name)});
        REQUIRE(missing.exception.IsValid());
        CHECK(vm.linker.Class(missing.exception_class).descriptor == "Ljava/io/FileNotFoundException;");
    }
}

TEST_CASE("Resources getXml exposes compiled APK XML as pull events") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        constexpr std::uint32_t kResourceId = 0x7f010000U;
        const auto xml = MakeBinaryXmlTextResource();
        vm.context->apk_bytes = ogplay::test::OwnedMapping(MakeStoredZip("res/xml/settings.xml", xml));
        vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
        ogplay::test::ResourceFixture(*vm.context)
            .entries.push_back({
                .resource_id = kResourceId,
                .type_name = "xml",
                .entry_name = "settings",
                .string_value = "res/xml/settings.xml",
                .value_type = 3,
            });

        const auto resources = vm.AppResources();
        const auto parser = vm.CallOn(resources, "getXml", "(I)Landroid/content/res/XmlResourceParser;",
                                      {VmValue::Int(static_cast<std::int32_t>(kResourceId))})
                                .ref;
        const auto event_type = [&] { return vm.CallOn(parser, "getEventType", "()I").AsInt(); };
        const auto next = [&] { return vm.CallOn(parser, "next", "()I").AsInt(); };
        const auto string_value = [&](const char* name) {
            const auto value = vm.CallOn(parser, name, "()Ljava/lang/String;").ref;
            return value.IsValid() ? vm.interpreter.StringUtf8(value) : std::string{};
        };

        const auto pull = vm.linker.ResolveDescriptor("Lorg/xmlpull/v1/XmlPullParser;");
        CHECK(vm.linker.Class(pull).is_boot_dex);
        CHECK(vm.linker.IsAssignable(pull, vm.model.ObjectClass(parser)));
        CHECK(vm.linker.Class(vm.model.ObjectClass(parser)).descriptor == "Landroid/content/res/XmlBlock$Parser;");
        CHECK(vm.CallOn(parser, "getAttributeCount", "()I").AsInt() <= 0);
        CHECK(vm.ledger.Unimplemented().empty());

        CHECK(event_type() == 0);
        CHECK(next() == 0);
        CHECK(next() == 2);
        CHECK(string_value("getName") == "settings");
        CHECK(next() == 2);
        CHECK(string_value("getName") == "Level");
        CHECK(next() == 4);
        CHECK(string_value("getText") == "error");
        CHECK(next() == 3);
        CHECK(string_value("getName") == "Level");
        CHECK(next() == 3);
        CHECK(string_value("getName") == "settings");
        CHECK(next() == 1);
        CHECK(next() == 1);
        static_cast<void>(vm.CallOn(parser, "close", "()V"));
        static_cast<void>(vm.CallOn(parser, "close", "()V"));
        CHECK(vm.CallOn(parser, "getEventType", "()I").AsInt() == 1);

        const auto missing = vm.CallOnOutcome(resources, "getXml", "(I)Landroid/content/res/XmlResourceParser;",
                                              {VmValue::Int(0x7f010001)});
        REQUIRE(missing.exception.IsValid());
        CHECK(vm.linker.Class(missing.exception_class).descriptor ==
              "Landroid/content/res/Resources$NotFoundException;");

        ogplay::test::ResourceFixture(*vm.context)
            .entries.push_back({
                .resource_id = 0x7f010002U,
                .type_name = "xml",
                .entry_name = "missing",
                .string_value = "res/xml/missing.xml",
                .value_type = 3,
            });
        const auto absent_entry = vm.CallOnOutcome(resources, "getXml", "(I)Landroid/content/res/XmlResourceParser;",
                                                   {VmValue::Int(0x7f010002)});
        REQUIRE(absent_entry.exception.IsValid());
        CHECK(vm.linker.Class(absent_entry.exception_class).descriptor ==
              "Landroid/content/res/Resources$NotFoundException;");
    }
}

TEST_CASE("Resources openRawResourceFd exposes a stored raw APK window") {
    FileVm vm;
    constexpr std::uint32_t kResourceId = 0x7f040001U;
    const std::vector<std::byte> payload{std::byte{'O'}, std::byte{'g'}, std::byte{'g'}, std::byte{'S'}};
    vm.context->apk_bytes = ogplay::test::OwnedMapping(MakeStoredZip("res/raw/click.ogg", payload));
    vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
    ogplay::test::ResourceFixture(*vm.context)
        .entries.push_back({
            .resource_id = kResourceId,
            .type_name = "raw",
            .entry_name = "click",
            .string_value = "res/raw/click.ogg",
            .value_type = 3,
        });
    const auto resources = vm.AppResources();
    const auto afd = vm.CallOn(resources, "openRawResourceFd", "(I)Landroid/content/res/AssetFileDescriptor;",
                               {VmValue::Int(static_cast<std::int32_t>(kResourceId))})
                         .ref;
    REQUIRE(afd.IsValid());
    CHECK(vm.CallOn(afd, "getLength", "()J").AsLong() == static_cast<std::int64_t>(payload.size()));
    const auto fd = vm.CallOn(afd, "getFileDescriptor", "()Ljava/io/FileDescriptor;").ref;
    const auto* state = vm.interpreter.IO().FindDescriptor(fd);
    REQUIRE(state != nullptr);
    CHECK(state->kind == IoRuntime::DescriptorKind::vfs_path);
    CHECK(state->source == vm.context->package_resource_path);
}

TEST_CASE("AssetManager openFd rejects a compressed APK entry") {
    FileVm vm;
    const std::string name = "assets/compressed.bin";
    auto zip = MakeStoredZip(name, std::vector<std::byte>{std::byte{'x'}});
    zip[8] = std::byte{8};
    const auto central = 30U + name.size() + 1U;
    zip[central + 10U] = std::byte{8};
    vm.context->apk_bytes = ogplay::test::OwnedMapping(std::move(zip));
    vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
    const auto manager = vm.AppAssets();
    const auto outcome =
        vm.CallOnOutcome(manager, "openFd", "(Ljava/lang/String;)Landroid/content/res/AssetFileDescriptor;",
                         {VmValue::Ref(vm.interpreter.NewStringUtf8("compressed.bin"))});
    REQUIRE(outcome.exception.IsValid());
    CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Ljava/io/FileNotFoundException;");
}

TEST_CASE("Parcel and asset file descriptors preserve VFS identity and range") {
    FileVm vm;
    // Overlay: the repository fixtures must never be written in place.
    vm.vfs.MountHostDirectory("/sdcard", std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/audio",
                              VfsHostWrites::overlay);
    const auto file = vm.NewFile("/sdcard/short-vorbis.ogg");
    const auto pfd_class = vm.linker.ResolveDescriptor("Landroid/os/ParcelFileDescriptor;");
    const auto open =
        vm.linker.FindDirectMethod(pfd_class, "open", "(Ljava/io/File;I)Landroid/os/ParcelFileDescriptor;");
    REQUIRE(open.has_value());
    const auto opened = vm.interpreter.Call(*open, std::vector<VmValue>{VmValue::Ref(file), VmValue::Int(0x10000000)});
    REQUIRE_MESSAGE(!opened.exception.IsValid(), opened.exception_message);
    const auto pfd = opened.value.ref;
    REQUIRE(pfd.IsValid());
    const auto fd = vm.CallOn(pfd, "getFileDescriptor", "()Ljava/io/FileDescriptor;").ref;
    REQUIRE(fd.IsValid());
    CHECK(vm.BoolOn(fd, "valid"));
    const auto* state = vm.interpreter.IO().FindDescriptor(fd);
    REQUIRE(state != nullptr);
    CHECK(state->kind == IoRuntime::DescriptorKind::vfs_path);
    CHECK(state->source == "/sdcard/short-vorbis.ogg");

    const auto afd = vm.interpreter.NewIntrinsicInstance("Landroid/content/res/AssetFileDescriptor;");
    vm.CallOn(afd, "<init>", "(Landroid/os/ParcelFileDescriptor;JJ)V",
              {VmValue::Ref(pfd), VmValue::Long(17), VmValue::Long(31)});
    CHECK(vm.CallOn(afd, "getFileDescriptor", "()Ljava/io/FileDescriptor;").ref == fd);
    CHECK(vm.CallOn(afd, "getStartOffset", "()J").AsLong() == 17);
    CHECK(vm.CallOn(afd, "getLength", "()J").AsLong() == 31);
    vm.CallOn(afd, "close", "()V");
    vm.CallOn(afd, "close", "()V");
    CHECK_FALSE(vm.BoolOn(fd, "valid"));
}

TEST_CASE("ParcelFileDescriptor open rejects missing paths and invalid modes") {
    FileVm vm;
    const auto file = vm.NewFile("/sdcard/missing.bin");
    const auto klass = vm.linker.ResolveDescriptor("Landroid/os/ParcelFileDescriptor;");
    const auto open = vm.linker.FindDirectMethod(klass, "open", "(Ljava/io/File;I)Landroid/os/ParcelFileDescriptor;");
    REQUIRE(open.has_value());
    const auto missing = vm.interpreter.Call(*open, std::vector<VmValue>{VmValue::Ref(file), VmValue::Int(0x10000000)});
    REQUIRE(missing.exception.IsValid());
    CHECK(vm.linker.Class(missing.exception_class).descriptor == "Ljava/io/FileNotFoundException;");
    const auto invalid = vm.interpreter.Call(*open, std::vector<VmValue>{VmValue::Ref(file), VmValue::Int(0)});
    REQUIRE(invalid.exception.IsValid());
    CHECK(vm.linker.Class(invalid.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
}

TEST_CASE("AssetManager list returns sorted unique direct children") {
    FileVm vm;
    std::vector<std::pair<std::string, std::vector<std::byte>>> entries;
    for (const auto* name :
         {"assets/root.txt", "assets/fixture-sounds/z.ogg", "assets/fixture-sounds/a.ogg",
          "assets/fixture-sounds/sub/deep.ogg", "assets/fixture-sounds/sub/second.ogg", "res/not-an-asset"})
        entries.emplace_back(name, std::vector<std::byte>{});
    vm.context->apk_bytes = ogplay::test::OwnedMapping(ogplay::test::resources::Zip(entries));
    const auto manager = vm.AppAssets();
    const auto list = [&](const std::string& path) {
        return vm
            .CallOn(manager, "list", "(Ljava/lang/String;)[Ljava/lang/String;",
                    {VmValue::Ref(vm.interpreter.NewStringUtf8(path))})
            .ref;
    };
    const auto strings = [&](const VmObjectRef array) {
        std::vector<std::string> result;
        for (JniSize index = 0; index < vm.model.ArrayLength(array); ++index) {
            result.push_back(vm.interpreter.StringUtf8(vm.model.GetObjectElement(array, index)));
        }
        return result;
    };

    CHECK(strings(list("")) == std::vector<std::string>{"fixture-sounds", "images", "root.txt", "sounds", "webkit"});
    CHECK(strings(list("fixture-sounds")) == std::vector<std::string>{"a.ogg", "sub", "z.ogg"});
    const auto missing = list("missing");
    REQUIRE(missing.IsValid());
    CHECK(vm.model.ArrayLength(missing) == 0);
}

TEST_CASE("XML Pull original factory parses BOM APK assets through KXml on both backends") {
    // A caller may supply an exact local text fixture without putting APK data
    // in the repository. The same AssetManager/Java parser path is always used.
    std::string document = "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                           "<settings><integer name=\"gles_mode\">2</integer>"
                           "<bool name=\"useObb\">True</bool></settings>";
    std::optional<std::string> input_path;
#if defined(_WIN32)
    char* input_env_value{};
    std::size_t input_env_size{};
    REQUIRE(_dupenv_s(&input_env_value, &input_env_size, "OGPLAY_XML_PULL_INPUT") == 0);
    if (input_env_value != nullptr) {
        input_path = input_env_value;
        std::free(input_env_value);
    }
#else
    if (const auto* value = std::getenv("OGPLAY_XML_PULL_INPUT")) input_path = value;
#endif
    if (input_path) {
        std::ifstream stream(*input_path, std::ios::binary);
        REQUIRE_MESSAGE(stream.good(), *input_path);
        document.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    }
    REQUIRE(document.starts_with("\xEF\xBB\xBF"));
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        FileVm vm(nullptr, true, {.backend = backend});
        for (const auto descriptor :
             {"Lorg/xmlpull/v1/XmlPullParserFactory;", "Lorg/xmlpull/v1/XmlPullParser;",
              "Lorg/xmlpull/v1/XmlPullParserException;", "Lorg/xmlpull/v1/XmlSerializer;", "Lorg/kxml2/io/KXmlParser;",
              "Lorg/kxml2/io/KXmlParser$ContentSource;", "Lorg/kxml2/io/KXmlParser$ValueContext;",
              "Lorg/kxml2/io/KXmlSerializer;", "Llibcore/internal/StringPool;"}) {
            const auto type = vm.linker.ResolveDescriptor(descriptor);
            vm.linker.EnsureClassLinked(type);
            CHECK(vm.linker.Class(type).is_boot_dex);
            for (const auto method : vm.linker.Class(type).own_virtual_methods)
                CHECK(vm.linker.Method(method).kind != MethodKind::intrinsic);
            for (const auto method : vm.linker.Class(type).own_direct_methods)
                CHECK(vm.linker.Method(method).kind != MethodKind::intrinsic);
        }
        const auto factory = vm.CallStatic("Lorg/xmlpull/v1/XmlPullParserFactory;", "newInstance",
                                           "()Lorg/xmlpull/v1/XmlPullParserFactory;")
                                 .ref;
        const auto factory_root = vm.interpreter.ProtectReferences(std::array{factory});
        static_cast<void>(vm.CallOn(factory, "setNamespaceAware", "(Z)V", {VmValue::Int(1)}));
        CHECK(vm.CallOn(factory, "isNamespaceAware", "()Z").AsInt() == 1);
        const auto parser = vm.CallOn(factory, "newPullParser", "()Lorg/xmlpull/v1/XmlPullParser;").ref;
        const auto parser_root = vm.interpreter.ProtectReferences(std::array{parser});
        CHECK(vm.linker.Class(vm.model.ObjectClass(parser)).descriptor == "Lorg/kxml2/io/KXmlParser;");
        const auto serializer = vm.CallOn(factory, "newSerializer", "()Lorg/xmlpull/v1/XmlSerializer;").ref;
        CHECK(vm.linker.Class(vm.model.ObjectClass(serializer)).descriptor == "Lorg/kxml2/io/KXmlSerializer;");
        const auto open = [&](std::string_view text) {
            std::vector<std::byte> bytes(text.size());
            std::memcpy(bytes.data(), text.data(), text.size());
            vm.context->apk_bytes = ogplay::test::OwnedMapping(MakeStoredZip("assets/settings.xml", bytes));
            vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
            vm.context->sealed_apk_bytes = ogplay::hal::HostReadMapping{};
            if (!vm.context->package_resource_path.empty()) vm.context->package_resource_path += ".next";
            vm.context->singletons.erase("resources");
            const auto manager = vm.AppAssets();
            const auto manager_root = vm.interpreter.ProtectReferences(std::array{manager});
            return vm
                .CallOn(manager, "open", "(Ljava/lang/String;)Ljava/io/InputStream;",
                        {VmValue::Ref(vm.interpreter.NewStringUtf8("settings.xml"))})
                .ref;
        };
        const auto input = open(document);
        const auto input_root = vm.interpreter.ProtectReferences(std::array{input});
        static_cast<void>(vm.CallOn(parser, "setInput", "(Ljava/io/InputStream;Ljava/lang/String;)V",
                                    {VmValue::Ref(input), VmValue::Ref(VmObjectRef{})}));
        const auto string_value = [&](std::string_view method) {
            const auto ref = vm.CallOn(parser, std::string(method), "()Ljava/lang/String;").ref;
            return ref.IsValid() ? vm.interpreter.StringUtf8(ref) : std::string{};
        };
        std::map<std::string, std::string> settings;
        std::string key;
        auto event = vm.CallOn(parser, "getEventType", "()I").AsInt();
        for (unsigned step = 0; event != 1 && step < 128; ++step) {
            if (event == 2 && vm.CallOn(parser, "getAttributeCount", "()I").AsInt() != 0) {
                const auto attribute =
                    vm.CallOn(parser, "getAttributeName", "(I)Ljava/lang/String;", {VmValue::Int(0)}).ref;
                CHECK(vm.interpreter.StringUtf8(attribute) == "name");
                const auto value =
                    vm.CallOn(parser, "getAttributeValue", "(I)Ljava/lang/String;", {VmValue::Int(0)}).ref;
                key = vm.interpreter.StringUtf8(value);
                const auto by_name =
                    vm.CallOn(parser, "getAttributeValue", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                              {VmValue::Ref(VmObjectRef{}), VmValue::Ref(vm.interpreter.NewStringUtf8("name"))})
                        .ref;
                CHECK(vm.interpreter.StringUtf8(by_name) == key);
            } else if (event == 4 && !key.empty()) {
                settings[key] = string_value("getText");
            } else if (event == 3)
                key.clear();
            event = vm.CallOn(parser, "next", "()I").AsInt();
        }
        CHECK(event == 1);
        CHECK(settings["gles_mode"] == "2");
        CHECK(settings["useObb"] == "True");
        CHECK(string_value("getInputEncoding") == "UTF-8");
        static_cast<void>(vm.CallOn(input, "close", "()V"));
        const auto bad_input = open("<settings><value></settings>");
        const auto bad_root = vm.interpreter.ProtectReferences(std::array{bad_input});
        static_cast<void>(vm.CallOn(parser, "setInput", "(Ljava/io/InputStream;Ljava/lang/String;)V",
                                    {VmValue::Ref(bad_input), VmValue::Ref(VmObjectRef{})}));
        bool rejected = false;
        for (unsigned step = 0; step < 16; ++step) {
            const auto outcome = vm.CallOnOutcome(parser, "next", "()I");
            if (outcome.exception.IsValid()) {
                CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Lorg/xmlpull/v1/XmlPullParserException;");
                rejected = true;
                break;
            }
            if (outcome.value.AsInt() == 1) break;
        }
        CHECK(rejected);
        static_cast<void>(vm.CallOn(bad_input, "close", "()V"));
    }
}

TEST_CASE("DVM-375 SAX dispatches APK text XML to a guest handler on both backends") {
    constexpr auto handler_type = "Ltest/SaxHandler;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::vector<std::string> events;
        auto builder = IntrinsicClassBuilder::Class(handler_type, "Lorg/xml/sax/helpers/DefaultHandler;");
        builder.VirtualMethod("startDocument", "()V", [&](IntrinsicContext&) {
            events.emplace_back("start");
            return VmValue::Void();
        });
        builder.VirtualMethod(
            "startElement", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Lorg/xml/sax/Attributes;)V",
            [&](IntrinsicContext& call) {
                const auto attributes = call.arguments[3].ref;
                const auto type = call.vm.Model().ObjectClass(attributes);
                const auto slot =
                    call.vm.Linker().FindVtableIndex(type, "getValue", "(Ljava/lang/String;)Ljava/lang/String;");
                REQUIRE(slot.has_value());
                const auto name = call.vm.NewStringUtf8("name");
                const auto value = call.vm.Call(call.vm.Linker().Class(type).vtable[*slot],
                                                std::array{VmValue::Ref(attributes), VmValue::Ref(name)});
                REQUIRE_FALSE(value.exception.IsValid());
                REQUIRE(value.value.ref.IsValid());
                events.push_back(call.vm.StringUtf8(call.arguments[0].ref) + "/" +
                                 call.vm.StringUtf8(call.arguments[1].ref) + "=" + call.vm.StringUtf8(value.value.ref));
                return VmValue::Void();
            });
        builder.VirtualMethod("characters", "([CII)V", [&](IntrinsicContext& call) {
            std::string text;
            const auto offset = call.arguments[1].AsInt();
            for (auto index = 0; index < call.arguments[2].AsInt(); ++index)
                text += static_cast<char>(call.vm.Model().GetPrimitiveElement(call.arguments[0].ref, offset + index));
            events.push_back(text);
            return VmValue::Void();
        });
        builder.VirtualMethod("endElement", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                              [&](IntrinsicContext& call) {
                                  events.push_back("/" + call.vm.StringUtf8(call.arguments[1].ref));
                                  return VmValue::Void();
                              });
        builder.VirtualMethod("endDocument", "()V", [&](IntrinsicContext&) {
            events.emplace_back("end");
            return VmValue::Void();
        });
        const std::array extra{std::move(builder).Build()};
        FileVm vm(nullptr, true, {.backend = backend}, extra);
        const auto factory = vm.CallStatic("Ljavax/xml/parsers/SAXParserFactory;", "newInstance",
                                           "()Ljavax/xml/parsers/SAXParserFactory;")
                                 .ref;
        const auto factory_root = vm.interpreter.ProtectReferences(std::array{factory});
        const auto parser = vm.CallOn(factory, "newSAXParser", "()Ljavax/xml/parsers/SAXParser;").ref;
        const auto parser_root = vm.interpreter.ProtectReferences(std::array{parser});
        const auto reader = vm.CallOn(parser, "getXMLReader", "()Lorg/xml/sax/XMLReader;").ref;
        CHECK(vm.CallOn(parser, "getXMLReader", "()Lorg/xml/sax/XMLReader;").ref == reader);
        const auto handler = vm.interpreter.NewIntrinsicInstance(handler_type);
        vm.CallOn(reader, "setContentHandler", "(Lorg/xml/sax/ContentHandler;)V", {VmValue::Ref(handler)});
        CHECK(vm.CallOn(reader, "getContentHandler", "()Lorg/xml/sax/ContentHandler;").ref == handler);
        const auto input_type = vm.linker.ResolveDescriptor("Lorg/xml/sax/InputSource;");
        const auto ctor = vm.linker.FindDirectMethod(input_type, "<init>", "(Ljava/io/InputStream;)V");
        REQUIRE(ctor.has_value());
        const auto parse = [&](const std::string_view document) {
            vm.context->apk_bytes =
                ogplay::test::OwnedMapping(MakeStoredZip("assets/settings.xml", std::as_bytes(std::span(document))));
            vm.context->archive = ogplay::loader::ParseApkArchive(vm.context->apk_bytes.bytes);
            vm.context->sealed_apk_bytes = ogplay::hal::HostReadMapping{};
            if (!vm.context->package_resource_path.empty()) vm.context->package_resource_path += ".next";
            vm.context->singletons.erase("resources");
            const auto assets = vm.AppAssets();
            const auto assets_root = vm.interpreter.ProtectReferences(std::array{assets});
            const auto stream = vm.CallOn(assets, "open", "(Ljava/lang/String;)Ljava/io/InputStream;",
                                          {VmValue::Ref(vm.interpreter.NewStringUtf8("settings.xml"))})
                                    .ref;
            const auto stream_root = vm.interpreter.ProtectReferences(std::array{stream});
            const auto source = vm.interpreter.NewIntrinsicInstance("Lorg/xml/sax/InputSource;");
            const auto source_root = vm.interpreter.ProtectReferences(std::array{source});
            const auto initialized = vm.interpreter.Call(*ctor, std::array{VmValue::Ref(source), VmValue::Ref(stream)});
            REQUIRE_FALSE(initialized.exception.IsValid());
            return vm.CallOnOutcome(reader, "parse", "(Lorg/xml/sax/InputSource;)V", {VmValue::Ref(source)});
        };
        const auto good = parse("\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                                "<cfg:item xmlns:cfg=\"urn:config\" name=\"texture\">1 &amp; 2</cfg:item>");
        INFO(good.exception_message);
        REQUIRE_FALSE(good.exception.IsValid());
        CHECK(events == std::vector<std::string>{"start", "urn:config/item=texture", "1 & 2", "/item", "end"});

        events.clear();
        const auto malformed = parse("<item name=\"texture\"></different>");
        REQUIRE(malformed.exception.IsValid());
        CHECK(vm.linker.Class(malformed.exception_class).descriptor == "Lorg/xml/sax/SAXParseException;");
        CHECK(events == std::vector<std::string>{"start", "/item=texture"});

        events.clear();
        const auto dtd = parse("<!DOCTYPE item SYSTEM \"file:///external.dtd\"><item name=\"texture\"/>");
        REQUIRE(dtd.exception.IsValid());
        CHECK(vm.linker.Class(dtd.exception_class).descriptor == "Lorg/xml/sax/SAXNotSupportedException;");
        CHECK(events == std::vector<std::string>{"start"});
    }
}

TEST_CASE("DVM-338 ROM PFD duplicates detaches opens and rejects unsupported transports") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend);
        FileVm vm(nullptr, true, {.backend = backend}, {}, true);
        const auto invoke = [&](const char* owner, const char* name, const char* signature, std::vector<VmValue> args) {
            const auto type = vm.linker.ResolveDescriptor(owner);
            const auto method = vm.linker.FindDirectMethod(type, name, signature);
            REQUIRE(method.has_value());
            return vm.interpreter.Call(*method, args);
        };
        const auto pfd_call = [&](const char* name, const char* signature, std::vector<VmValue> args) {
            const auto result = invoke("Landroid/os/ParcelFileDescriptor;", name, signature, std::move(args));
            REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
            return result.value.ref;
        };
        vm.vfs.PutFile("/original", std::array{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}}, true);
        const auto original = vm.vfs.Open("/original", {.read = true});
        const auto pfd = pfd_call("fromFd", "(I)Landroid/os/ParcelFileDescriptor;", {VmValue::Int(original)});
        const auto root = vm.interpreter.ProtectReferences(std::array{pfd});
        const auto copied = vm.CallOn(pfd, "getFd", "()I").AsInt();
        CHECK(copied != original);
        CHECK(vm.vfs.Seek(copied, 1, VfsSeekWhence::begin) == 1);
        CHECK(vm.vfs.Seek(original, 0, VfsSeekWhence::current) == 1);
        const auto dup = vm.CallOn(pfd, "dup", "()Landroid/os/ParcelFileDescriptor;").ref;
        const auto dup_root = vm.interpreter.ProtectReferences(std::array{dup});
        const auto third = vm.CallOn(dup, "getFd", "()I").AsInt();
        CHECK(third != copied);
        CHECK(third != original);
        CHECK(vm.vfs.Seek(third, 1, VfsSeekWhence::current) == 2);
        CHECK(vm.vfs.Seek(original, 0, VfsSeekWhence::current) == 2);
        vm.CallOn(dup, "close", "()V");
        CHECK_THROWS_AS(vm.vfs.Close(third), VfsError);
        const auto fd = vm.CallOn(pfd, "getFileDescriptor", "()Ljava/io/FileDescriptor;").ref;
        const auto parcel_dup = invoke("Landroid/os/Parcel;", "dupFileDescriptor",
                                       "(Ljava/io/FileDescriptor;)Ljava/io/FileDescriptor;", {VmValue::Ref(fd)});
        REQUIRE_FALSE(parcel_dup.exception.IsValid());
        const auto parcel_fd = parcel_dup.value.ref;
        const auto parcel_root = vm.interpreter.ProtectReferences(std::array{parcel_fd});
        const auto parcel_handle = vm.CallOn(parcel_fd, "getInt$", "()I").AsInt();
        CHECK(parcel_handle != copied);
        CHECK(vm.vfs.Seek(parcel_handle, 0, VfsSeekWhence::current) == 2);
        REQUIRE_FALSE(invoke("Landroid/os/Parcel;", "closeFileDescriptor", "(Ljava/io/FileDescriptor;)V",
                             {VmValue::Ref(parcel_fd)})
                          .exception.IsValid());
        CHECK_THROWS_AS(vm.vfs.Close(parcel_handle), VfsError);
        CHECK(vm.CallOn(pfd, "detachFd", "()I").AsInt() == copied);
        CHECK(vm.interpreter.IO().FindDescriptor(fd) == nullptr);
        // API19 detach clears mFd; close, rather than detach, sets mClosed.
        CHECK(vm.CallOn(pfd, "getFd", "()I").AsInt() == -1);
        vm.CallOn(pfd, "close", "()V");
        const auto closed = vm.CallOnOutcome(pfd, "getFd", "()I");
        REQUIRE(closed.exception.IsValid());
        CHECK(vm.linker.Class(closed.exception_class).descriptor == "Ljava/lang/IllegalStateException;");
        CHECK(vm.vfs.DescriptorInfo(copied).size == 3);
        vm.vfs.Close(copied);
        CHECK(vm.vfs.DescriptorInfo(original).size == 3);
        vm.vfs.Close(original);
        const auto file = vm.NewFile("/created");
        const auto created = pfd_call("open", "(Ljava/io/File;I)Landroid/os/ParcelFileDescriptor;",
                                      {VmValue::Ref(file), VmValue::Int(0x38000000)});
        const auto created_root = vm.interpreter.ProtectReferences(std::array{created});
        const auto created_handle = vm.CallOn(created, "getFd", "()I").AsInt();
        const auto status = vm.vfs.DescriptorStatus(created_handle);
        CHECK(status.read);
        CHECK(status.write);
        CHECK(vm.vfs.Write(created_handle, std::array{std::byte{'x'}}) == 1);
        vm.CallOn(created, "close", "()V");
        CHECK(vm.vfs.Stat("/created").size == 1);
        CHECK(vm.ledger.Unimplemented().empty());
        const auto pipe =
            invoke("Landroid/os/ParcelFileDescriptor;", "createPipe", "()[Landroid/os/ParcelFileDescriptor;", {});
        CHECK(pipe.exception.IsValid());
        REQUIRE_FALSE(vm.ledger.Unimplemented().empty());
        const auto socket = vm.interpreter.NewIntrinsicInstance("Ljava/net/Socket;");
        const auto socket_root = vm.interpreter.ProtectReferences(std::array{socket});
        vm.CallOn(socket, "<init>", "()V");
        const auto from_socket = invoke("Landroid/os/ParcelFileDescriptor;", "fromSocket",
                                        "(Ljava/net/Socket;)Landroid/os/ParcelFileDescriptor;", {VmValue::Ref(socket)});
        CAPTURE(from_socket.exception_message);
        CHECK(from_socket.exception.IsValid());
        const auto written = invoke("Landroid/os/Parcel;", "nativeWriteFileDescriptor", "(ILjava/io/FileDescriptor;)V",
                                    {VmValue::Int(0), VmValue::Ref(fd)});
        CHECK(written.exception.IsValid());
        const auto hits = vm.ledger.Unimplemented();
        CHECK(std::ranges::any_of(hits, [](const auto& hit) { return hit.id == "dexvm.parcel.file_descriptors"; }));
    }
}
