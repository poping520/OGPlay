#include <bit>
#include "boot_dex.h"
#include "file_vfs_fixture.h"
#include "ogplay/session/device_preset.h"
#include <doctest/doctest.h>

#include <cstdint>
#include <filesystem>
#include <algorithm>
#include <memory>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "ogplay/runtime/dexvm/big_int_runtime.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/json.h"
#include <map>
#include "ogplay/loader/apk.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "tls_fixtures.h"

#include "bootdex_library_fixture.h"
#include "interpreter_backends.h"

using namespace ogplay::test::bootdex_library;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("DVM-87 Arrays primitive algorithms are deterministic") {
    Dvm87Vm fixture;
    const auto array =
        fixture.model.NewPrimitiveArray(fixture.linker.ResolveDescriptor("[I"), JniPrimitiveKind::integer, 4);
    for (std::int32_t index = 0; index < 4; ++index) {
        constexpr std::int32_t values[]{7, -2, 7, 3};
        fixture.model.SetPrimitiveElement(array, index, static_cast<std::uint64_t>(values[index]));
    }

    Dvm87Vm::RequireOk(fixture.Static("Ljava/util/Arrays;", "sort", "([I)V", {VmValue::Ref(array)}));
    CHECK(static_cast<std::int32_t>(fixture.model.GetPrimitiveElement(array, 0)) == -2);
    CHECK(fixture.model.GetPrimitiveElement(array, 1) == 3);
    CHECK(fixture.model.GetPrimitiveElement(array, 2) == 7);
    CHECK(fixture.Static("Ljava/util/Arrays;", "binarySearch", "([II)I", {VmValue::Ref(array), VmValue::Int(3)})
              .value.AsInt() == 1);

    const auto object_array = fixture.model.NewObjectArray(fixture.linker.ResolveDescriptor("[Ljava/lang/Object;"),
                                                           fixture.linker.ResolveDescriptor("Ljava/lang/Object;"), 3);
    const auto first = fixture.vm.NewStringUtf8("first");
    const auto second = fixture.vm.NewStringUtf8("second");
    fixture.model.SetObjectElement(object_array, 0, first);
    fixture.model.SetObjectElement(object_array, 1, second);
    fixture.model.SetObjectElement(object_array, 2, second);
    const auto list = fixture
                          .Static("Ljava/util/Arrays;", "asList", "([Ljava/lang/Object;)Ljava/util/List;",
                                  {VmValue::Ref(object_array)})
                          .value.ref;
    Dvm87Vm::RequireOk(
        fixture.Static("Ljava/util/Collections;", "reverse", "(Ljava/util/List;)V", {VmValue::Ref(list)}));
    CHECK(fixture.model.GetObjectElement(object_array, 0) == second);
    CHECK(fixture.model.GetObjectElement(object_array, 1) == second);
    CHECK(fixture.model.GetObjectElement(object_array, 2) == first);
    CHECK(fixture
              .Static("Ljava/util/Collections;", "frequency", "(Ljava/util/Collection;Ljava/lang/Object;)I",
                      {VmValue::Ref(list), VmValue::Ref(second)})
              .value.AsInt() == 2);
}

TEST_CASE("API19 regex runs host ICU without a guest JNI bridge") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Dvm87Vm fixture(backend);
        const auto result =
            fixture.Static("Ljava/util/regex/Pattern;", "compile", "(Ljava/lang/String;)Ljava/util/regex/Pattern;",
                           {VmValue::Ref(fixture.vm.NewStringUtf8("a+"))});
        Dvm87Vm::RequireOk(result);
        CHECK(result.value.ref.IsValid());
    }
}

TEST_CASE("API19 Build family executes from BootDex without class intrinsics") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Dvm87Vm f(backend);
        // Build's static initializer reads ro.* through SystemProperties.
        f.context->device_state.build_identity =
            ogplay::session::LoadDevicePreset(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/devices", "sm-g900f")
                .build;
        f.context->device_state.build_identity.serialno = "4df12a009c3e7105";  // per sandbox in production
        for (const auto descriptor :
             {"Landroid/os/Build;", "Landroid/os/Build$VERSION;", "Landroid/os/Build$VERSION_CODES;"}) {
            const auto type = f.linker.ResolveDescriptor(descriptor);
            CAPTURE(std::string(descriptor));
            CHECK(f.linker.Class(type).is_boot_dex);
            for (const auto method : f.linker.Class(type).own_direct_methods)
                CHECK(f.linker.Method(method).kind != MethodKind::intrinsic);
            for (const auto method : f.linker.Class(type).own_virtual_methods)
                CHECK(f.linker.Method(method).kind != MethodKind::intrinsic);
            Dvm87Vm::RequireOk(f.vm.EnsureClassInitialized(type));
        }
        const auto string_field = [&](const std::string_view descriptor, const std::string_view name) {
            const auto type = f.linker.ResolveDescriptor(descriptor);
            const auto field = f.linker.FindFieldRecursive(type, std::string(name), "Ljava/lang/String;");
            REQUIRE(field.has_value());
            return f.vm.StringUtf8(VmObjectRef{
                static_cast<std::uint32_t>(f.linker.Class(type).static_storage[f.linker.Field(*field).slot])});
        };
        const auto int_field = [&](const std::string_view descriptor, const std::string_view name) {
            const auto type = f.linker.ResolveDescriptor(descriptor);
            const auto field = f.linker.FindFieldRecursive(type, std::string(name), "I");
            REQUIRE(field.has_value());
            return static_cast<std::int32_t>(f.linker.Class(type).static_storage[f.linker.Field(*field).slot]);
        };
        CHECK(string_field("Landroid/os/Build;", "BRAND") == "samsung");
        CHECK(string_field("Landroid/os/Build;", "MANUFACTURER") == "samsung");
        CHECK(string_field("Landroid/os/Build;", "MODEL") == "SM-G900F");
        CHECK(string_field("Landroid/os/Build;", "PRODUCT") == "kltexx");
        CHECK(string_field("Landroid/os/Build;", "DEVICE") == "klte");
        CHECK(string_field("Landroid/os/Build;", "BOARD") == "MSM8974");
        CHECK(string_field("Landroid/os/Build;", "CPU_ABI") == "armeabi-v7a");
        CHECK(string_field("Landroid/os/Build;", "FINGERPRINT") ==
              "samsung/kltexx/klte:4.4.4/KTU84Q/G900FXXU1BNL9:user/release-keys");
        CHECK(string_field("Landroid/os/Build;", "HARDWARE") == "qcom");
        CHECK(string_field("Landroid/os/Build;", "ID") == "KTU84Q");
        CHECK(string_field("Landroid/os/Build;", "DISPLAY") == "KTU84Q.G900FXXU1BNL9");
        CHECK(string_field("Landroid/os/Build;", "TYPE") == "user");
        CHECK(string_field("Landroid/os/Build;", "SERIAL") == "4df12a009c3e7105");
        CHECK(string_field("Landroid/os/Build$VERSION;", "INCREMENTAL") == "G900FXXU1BNL9");
        CHECK(string_field("Landroid/os/Build;", "TAGS") == "release-keys");
        CHECK(string_field("Landroid/os/Build$VERSION;", "RELEASE") == "4.4.4");
        CHECK(string_field("Landroid/os/Build$VERSION;", "SDK") == "19");
        CHECK(int_field("Landroid/os/Build$VERSION;", "SDK_INT") == 19);
        CHECK(int_field("Landroid/os/Build$VERSION_CODES;", "KITKAT") == 19);
    }
}

TEST_CASE("DVM-103 intrinsic handlers win over boot DEX bodies and collections stay ordinary DEX") {
    Dvm87Vm f;
    auto catalog = CoreIntrinsicCatalog(AndroidCoreIntrinsicServices(f.context));
    const auto android = AndroidIntrinsicCatalog(f.context);
    catalog.insert(catalog.end(), android.begin(), android.end());
    std::map<std::string, bool> handled;  // "owner->name(descriptor)" -> has a handler
    for (const auto& declaration : catalog)
        for (const auto& method : declaration.methods)
            handled[declaration.descriptor + "->" + method.name + method.descriptor] =
                static_cast<bool>(method.implementation);
    const auto collection = f.linker.ResolveDescriptor("Ljava/util/Collection;");
    const auto map = f.linker.ResolveDescriptor("Ljava/util/Map;");
    std::size_t checked{};
    for (const auto type : f.linker.AllClasses()) {
        const auto& linked = f.linker.Class(type);
        if (!linked.is_boot_dex) continue;
        const auto descriptor = linked.descriptor;
        CAPTURE(std::string(descriptor));
        const bool java_util = descriptor.starts_with("Ljava/util/");
        if (java_util) f.linker.EnsureClassLinked(type);
        for (const auto* list : {&linked.own_virtual_methods, &linked.own_direct_methods}) {
            for (const auto method : *list) {
                const auto& m = f.linker.Method(method);
                CAPTURE(m.name);
                CAPTURE(m.descriptor);
                const auto found = handled.find(std::string(descriptor) + "->" + m.name + m.descriptor);
                if (found != handled.end() && found->second) {
                    CHECK(m.kind == MethodKind::intrinsic);
                } else if (!(m.access_flags & (kAccNative | kAccAbstract))) {
                    CHECK(m.kind == MethodKind::interpreted);
                    CHECK(m.code.has_value());
                }
                ++checked;
            }
        }
        if (!java_util || (!f.linker.IsAssignable(collection, type) && !f.linker.IsAssignable(map, type))) continue;
        for (const auto* list : {&linked.own_virtual_methods, &linked.own_direct_methods})
            for (const auto method : *list)
                CHECK(f.linker.Method(method).kind != MethodKind::intrinsic);
    }
    CHECK(checked > 50000);
}

TEST_CASE("DVM-103 deferred intrinsic interfaces preserve declaration order") {
    DexClassLinker linker;
    auto catalog = CoreIntrinsicCatalog();
    auto probe = IntrinsicClassBuilder::Class("Ltest/InterfaceOrder;", "Ljava/lang/Object;",
                                              {"Ljava/io/Serializable;", "Ljava/lang/Cloneable;"});
    catalog.push_back(std::move(probe).Build());
    linker.RegisterIntrinsics(catalog);
    ogplay::test::BindBootDexPlatformNatives(linker);
    ogplay::test::RegisterBootDex(linker);
    linker.Link();
    const auto owner = linker.ResolveDescriptor("Ltest/InterfaceOrder;");
    const auto& interfaces = linker.Class(owner).direct_interfaces;
    REQUIRE(interfaces.size() == 2);
    CHECK(linker.Class(interfaces[0]).descriptor == "Ljava/io/Serializable;");
    CHECK(linker.Class(interfaces[1]).descriptor == "Ljava/lang/Cloneable;");
}

TEST_CASE("DVM-104 tools events atomics and X500 execute API19 bytecode") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Dvm87Vm f(backend);
        const auto text = f.vm.NewStringUtf8("one,two,,three");
        const auto tokenizer = f.vm.NewIntrinsicInstance("Ljava/util/StringTokenizer;");
        f.Construct(tokenizer, "Ljava/util/StringTokenizer;", "(Ljava/lang/String;Ljava/lang/String;)V",
                    {VmValue::Ref(text), VmValue::Ref(f.vm.NewStringUtf8(","))});
        auto result = f.Virtual(tokenizer, "countTokens", "()I");
        f.RequireOk(result);
        CHECK(result.value.AsInt() == 3);
        result = f.Virtual(tokenizer, "nextToken", "()Ljava/lang/String;");
        f.RequireOk(result);
        CHECK(f.vm.StringUtf8(result.value.ref) == "one");
        const auto bitset = f.vm.NewIntrinsicInstance("Ljava/util/BitSet;");
        f.Construct(bitset, "Ljava/util/BitSet;", "()V");
        f.RequireOk(f.Virtual(bitset, "set", "(I)V", {VmValue::Int(130)}));
        result = f.Virtual(bitset, "nextSetBit", "(I)I", {VmValue::Int(0)});
        f.RequireOk(result);
        CHECK(result.value.AsInt() == 130);
        result = f.Static("Ljava/util/Objects;", "equals", "(Ljava/lang/Object;Ljava/lang/Object;)Z",
                          {VmValue::Ref(text), VmValue::Ref(text)});
        f.RequireOk(result);
        CHECK(result.value.AsInt() == 1);
        const auto math = f.vm.NewIntrinsicInstance("Ljava/math/MathContext;");
        f.Construct(math, "Ljava/math/MathContext;", "(I)V", {VmValue::Int(7)});
        result = f.Virtual(math, "getPrecision", "()I");
        f.RequireOk(result);
        CHECK(result.value.AsInt() == 7);
        const auto atomic = f.vm.NewIntrinsicInstance("Ljava/util/concurrent/atomic/AtomicLong;");
        f.Construct(atomic, "Ljava/util/concurrent/atomic/AtomicLong;", "(J)V", {VmValue::Long(INT64_MAX)});
        result = f.Virtual(atomic, "incrementAndGet", "()J");
        f.RequireOk(result);
        CHECK(result.value.AsLong() == INT64_MIN);
        const auto principal = f.vm.NewIntrinsicInstance("Ljavax/security/auth/x500/X500Principal;");
        f.Construct(principal, "Ljavax/security/auth/x500/X500Principal;", "(Ljava/lang/String;)V",
                    {VmValue::Ref(f.vm.NewStringUtf8("CN=Alice,O=Example,C=US"))});
        result = f.Virtual(principal, "getName", "(Ljava/lang/String;)Ljava/lang/String;",
                           {VmValue::Ref(f.vm.NewStringUtf8("CANONICAL"))});
        f.RequireOk(result);
        CHECK(f.vm.StringUtf8(result.value.ref) == "cn=alice,o=example,c=us");
        const auto encoded = f.Virtual(principal, "getEncoded", "()[B");
        f.RequireOk(encoded);
        const auto decoded = f.vm.NewIntrinsicInstance("Ljavax/security/auth/x500/X500Principal;");
        f.Construct(decoded, "Ljavax/security/auth/x500/X500Principal;", "([B)V", {VmValue::Ref(encoded.value.ref)});
        result = f.Virtual(principal, "equals", "(Ljava/lang/Object;)Z", {VmValue::Ref(decoded)});
        f.RequireOk(result);
        CHECK(result.value.AsInt() == 1);
    }
}

TEST_CASE("DVM-104 formatters events tokenizer and key parameters use guest state") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        auto calls = std::make_shared<int>();
        auto listener = IntrinsicClassBuilder::Class("Ltest/PropertyListener;", "Ljava/lang/Object;",
                                                     {"Ljava/beans/PropertyChangeListener;"});
        listener.VirtualMethod("propertyChange", "(Ljava/beans/PropertyChangeEvent;)V", [calls](IntrinsicContext&) {
            ++*calls;
            return VmValue::Void();
        });
        const std::vector<IntrinsicClassDecl> extras{std::move(listener).Build()};
        Dvm87Vm f(backend, "en", "US", "GMT", extras);
        const auto events = f.vm.NewIntrinsicInstance("Ljava/beans/PropertyChangeSupport;");
        const auto source = f.vm.NewIntrinsicInstance("Ljava/lang/Object;");
        f.Construct(events, "Ljava/beans/PropertyChangeSupport;", "(Ljava/lang/Object;)V", {VmValue::Ref(source)});
        const auto observer = f.vm.NewIntrinsicInstance("Ltest/PropertyListener;");
        f.RequireOk(f.Virtual(events, "addPropertyChangeListener", "(Ljava/beans/PropertyChangeListener;)V",
                              {VmValue::Ref(observer)}));
        const auto fire = [&](int old, int next) {
            return f.Virtual(events, "firePropertyChange", "(Ljava/lang/String;II)V",
                             {VmValue::Ref(f.vm.NewStringUtf8("value")), VmValue::Int(old), VmValue::Int(next)});
        };
        f.RequireOk(fire(1, 1));
        CHECK(*calls == 0);
        f.RequireOk(fire(1, 2));
        CHECK(*calls == 1);
        f.RequireOk(f.Virtual(events, "removePropertyChangeListener", "(Ljava/beans/PropertyChangeListener;)V",
                              {VmValue::Ref(observer)}));
        f.RequireOk(fire(2, 3));
        CHECK(*calls == 1);
        const auto choice = f.vm.NewIntrinsicInstance("Ljava/text/ChoiceFormat;");
        const auto limits =
            f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[D"), JniPrimitiveKind::double_value, 3);
        const std::array<double, 3> bounds{0.0, 1.0, 2.0};
        for (int i = 0; i < 3; ++i)
            f.model.SetPrimitiveElement(limits, i, std::bit_cast<std::uint64_t>(bounds[static_cast<std::size_t>(i)]));
        const auto labels = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Ljava/lang/String;"),
                                                   f.linker.ResolveDescriptor("Ljava/lang/String;"), 3);
        for (int i = 0; i < 3; ++i)
            f.model.SetObjectElement(
                labels, i, f.vm.NewStringUtf8(std::array{"none", "one", "many"}[static_cast<std::size_t>(i)]));
        f.Construct(choice, "Ljava/text/ChoiceFormat;", "([D[Ljava/lang/String;)V",
                    {VmValue::Ref(limits), VmValue::Ref(labels)});
        const auto rendered = f.Virtual(choice, "format", "(J)Ljava/lang/String;", {VmValue::Long(2)});
        f.RequireOk(rendered);
        CHECK(f.vm.StringUtf8(rendered.value.ref) == "many");
        const auto format = f.vm.NewIntrinsicInstance("Ljava/text/MessageFormat;");
        f.Construct(format, "Ljava/text/MessageFormat;", "(Ljava/lang/String;)V",
                    {VmValue::Ref(f.vm.NewStringUtf8("Hello {0}"))});
        const auto args = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Ljava/lang/Object;"),
                                                 f.linker.ResolveDescriptor("Ljava/lang/Object;"), 1);
        f.model.SetObjectElement(args, 0, f.vm.NewStringUtf8("world"));
        const auto message =
            f.Virtual(format, "format", "(Ljava/lang/Object;)Ljava/lang/String;", {VmValue::Ref(args)});
        f.RequireOk(message);
        CHECK(f.vm.StringUtf8(message.value.ref) == "Hello world");
        const auto reader = f.vm.NewIntrinsicInstance("Ljava/io/StringReader;");
        f.Construct(reader, "Ljava/io/StringReader;", "(Ljava/lang/String;)V",
                    {VmValue::Ref(f.vm.NewStringUtf8("word 42"))});
        const auto tokenizer = f.vm.NewIntrinsicInstance("Ljava/io/StreamTokenizer;");
        f.Construct(tokenizer, "Ljava/io/StreamTokenizer;", "(Ljava/io/Reader;)V", {VmValue::Ref(reader)});
        const auto token = f.Virtual(tokenizer, "nextToken", "()I");
        f.RequireOk(token);
        CHECK(token.value.AsInt() == -3);
        const auto keybytes = f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte, 3);
        f.model.WriteByteRegion(keybytes, 0, std::array{std::byte{1}, std::byte{2}, std::byte{3}});
        for (const auto* owner :
             {"Ljavax/crypto/spec/IvParameterSpec;", "Ljavax/crypto/spec/SecretKeySpec;",
              "Ljava/security/spec/PKCS8EncodedKeySpec;", "Ljava/security/spec/X509EncodedKeySpec;"}) {
            CAPTURE(owner);
            const auto key = f.vm.NewIntrinsicInstance(owner);
            const bool secret = std::string_view(owner).find("SecretKey") != std::string_view::npos;
            if (secret)
                f.Construct(key, owner, "([BLjava/lang/String;)V",
                            {VmValue::Ref(keybytes), VmValue::Ref(f.vm.NewStringUtf8("AES"))});
            else
                f.Construct(key, owner, "([B)V", {VmValue::Ref(keybytes)});
            const auto copied = f.Virtual(
                key, std::string_view(owner).find("IvParameter") != std::string_view::npos ? "getIV" : "getEncoded",
                "()[B");
            f.RequireOk(copied);
            CHECK(copied.value.ref != keybytes);
            CHECK(f.model.ReadByteRegion(copied.value.ref, 0, 3) == f.model.ReadByteRegion(keybytes, 0, 3));
        }
    }
}

TEST_CASE("BootDex STORED units retain and borrow the read-only jar mapping") {
    auto jars = ReadBootClasspath(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/android/19/framework");
    for (auto& jar : jars)
        jar.archive = ogplay::loader::ParseApkArchive(jar.bytes.bytes);
    auto files = BootClasspathDexFiles(jars);
    REQUIRE_FALSE(files.empty());
    DexClassLinker linker;
    const auto& mapping = jars.front().bytes;
    const auto begin = reinterpret_cast<std::uintptr_t>(mapping.bytes.data());
    const auto end = begin + mapping.bytes.size();
    std::weak_ptr<const void> lifetime = mapping.owner;
    std::vector<DexUnitId> units;
    for (auto& file : files) {
        REQUIRE(file.owner == mapping.owner);
        CHECK(file.owned.empty());
        const auto bytes = file.Bytes();
        const auto address = reinterpret_cast<std::uintptr_t>(bytes.data());
        CHECK(address >= begin);
        CHECK(address + bytes.size() <= end);
        CHECK(address % 4U == 0);
        const auto id = linker.RegisterBootDex(std::move(file));
        CHECK(linker.DexBytes(id).data() == bytes.data());
        CHECK(linker.DexBytes(id).size() == bytes.size());
        units.push_back(id);
    }
    files.clear();
    jars.clear();
    CHECK_FALSE(lifetime.expired());
    for (const auto unit : units)
        CHECK(linker.DexBytes(unit).front() == 'd');
}

TEST_CASE("BootDex deflate units keep owned storage for old payloads") {
    const auto input = ogplay::test::ReadBootDex().front();
    const auto bytes = std::as_bytes(input.Bytes());
    // Raw Deflate stored blocks exercise the legacy compression-method path.
    std::vector<std::byte> deflated;
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = static_cast<std::uint16_t>(std::min<std::size_t>(65535, bytes.size() - offset));
        deflated.push_back(std::byte(offset + count == bytes.size() ? 1 : 0));
        ogplay::test::file_vfs::Append16(deflated, count);
        ogplay::test::file_vfs::Append16(deflated, static_cast<std::uint16_t>(~count));
        deflated.insert(deflated.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                        bytes.begin() + static_cast<std::ptrdiff_t>(offset + count));
        offset += count;
    }
    BootClasspathJar jar;
    jar.guest_path = "/system/framework/bootdex.jar";
    jar.bytes = ogplay::test::OwnedMapping(ogplay::test::file_vfs::MakeStoredZip("classes.dex", bytes, deflated));
    jar.archive = ogplay::loader::ParseApkArchive(jar.bytes.bytes);
    auto files = BootClasspathDexFiles(std::span(&jar, 1));
    REQUIRE(files.size() == 1);
    CHECK_FALSE(files.front().owner);
    CHECK(std::ranges::equal(files.front().Bytes(), input.Bytes()));
    DexClassLinker linker;
    const auto expected = files.front().Bytes().data();
    const auto unit = linker.RegisterBootDex(std::move(files.front()));
    files.clear();
    jar = {};
    CHECK(linker.DexBytes(unit).data() == expected);
    CHECK(std::ranges::equal(linker.DexBytes(unit), input.Bytes()));
}
