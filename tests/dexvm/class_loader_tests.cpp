#include "ogplay/runtime/jni/host_copy_payload_provider.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "boot_dex.h"
#include "container_traversal_fixture.h"
#include "../runtime/resources_test_support.h"
#include <cstddef>
#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/loader/dex.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/reflection.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "interpreter_backends.h"

namespace {

using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

std::vector<std::uint8_t> ReadFixture(const std::string& name) {
    const std::string path = std::string(OGPLAY_DEXVM_FIXTURE_DIR) + "/" + name;
    std::ifstream stream(path, std::ios::binary);
    REQUIRE_MESSAGE(stream.good(), "missing fixture: ", path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

struct LoaderVm final {
    ogplay::base::CapabilityLedger ledger;
    ogplay::base::Logger logger;
    VirtualFileSystem filesystem;
    std::shared_ptr<DexVmAndroidContext> context{std::make_shared<DexVmAndroidContext>()};
    std::unique_ptr<ogplay::test::container_traversal::AndroidTestRuntime> runtime;
    JavaObjectModel& model;
    DexClassLinker& linker;
    Interpreter& interpreter;

    explicit LoaderVm(const InterpreterBackend backend = InterpreterBackend::threaded,
                      CoreIntrinsicServices services = {}, const char* main_dex = "interp.dex",
                      std::vector<ogplay::loader::ApkNativeLibrary> libraries = {},
                      std::vector<std::pair<std::string, std::vector<std::uint8_t>>> extra_dex_entries = {})
        : runtime([&] {
              ogplay::test::BindBootDexArchive(*context);
              context->package_name = "test";
              context->package_resource_path = "/data/app/test-1.apk";
              auto dex = ReadFixture(main_dex);
              const auto bytes = std::as_bytes(std::span{dex});
              std::vector<std::pair<std::string, std::vector<std::byte>>> entries{
                  {"classes.dex", std::vector(bytes.begin(), bytes.end())}};
              for (const auto& [name, data] : extra_dex_entries) {
                  const auto raw = std::as_bytes(std::span(data));
                  entries.emplace_back(name, std::vector(raw.begin(), raw.end()));
              }
              if (services.read_classpath_resource) {
                  for (const auto* name : {"app.txt", "root %.txt"}) {
                      const auto data = services.read_classpath_resource({context->package_resource_path, name});
                      if (data) entries.emplace_back(name, *data);
                  }
                  const auto data =
                      services.read_classpath_resource({"/system/framework/test-resources.jar", "java/lang/boot.txt"});
                  if (data) {
                      const std::array boot_entries{std::pair{std::string("java/lang/boot.txt"), *data}};
                      BootClasspathJar jar;
                      jar.guest_path = "/system/framework/test-resources.jar";
                      jar.bytes = ogplay::test::OwnedMapping(ogplay::test::resources::Zip(boot_entries));
                      jar.archive = ogplay::loader::ParseApkArchive(jar.bytes.bytes);
                      context->boot_classpath.push_back(std::move(jar));
                  }
              }
              context->sealed_apk_bytes = ogplay::test::OwnedMapping(
                  std::make_shared<const std::vector<std::byte>>(ogplay::test::resources::Zip(entries)));
              context->archive = ogplay::loader::ParseApkArchive(context->sealed_apk_bytes.bytes);
              filesystem.PutFile(context->package_resource_path, context->sealed_apk_bytes.bytes, false);
              return std::make_unique<ogplay::test::container_traversal::AndroidTestRuntime>(
                  context, ledger, logger, AndroidIntrinsicCatalog(context), std::move(dex),
                  InterpreterConfig{.backend = backend}, &filesystem, std::move(libraries),
                  ogplay::gles::AngleBackend{}, ogplay::gles::CompressedTextureFamily::all,
                  ApplicationSecondaryDexFiles(context->sealed_apk_bytes.bytes, context->archive));
          }()),
          model(runtime->bridge->Model()), linker(runtime->bridge->Linker()), interpreter(runtime->bridge->Vm()) {}

    [[nodiscard]] VmObjectRef String(const std::string_view value) { return interpreter.NewStringUtf8(value); }

    [[nodiscard]] VmCallOutcome Static(const std::string_view owner, const std::string_view name,
                                       const std::string_view descriptor, std::vector<VmValue> arguments = {}) {
        const auto java_class = linker.FindClass(owner);
        REQUIRE(java_class.has_value());
        const auto method = linker.FindDirectMethod(*java_class, std::string(name), std::string(descriptor));
        REQUIRE(method.has_value());
        return interpreter.Call(*method, arguments);
    }

    [[nodiscard]] VmCallOutcome Virtual(const VmObjectRef receiver, const std::string_view name,
                                        const std::string_view descriptor, std::vector<VmValue> arguments = {}) {
        const auto actual = model.ObjectClass(receiver);
        const auto index = linker.FindVtableIndex(actual, std::string(name), std::string(descriptor));
        REQUIRE(index.has_value());
        const auto& linked = linker.Class(actual);
        REQUIRE(*index < linked.vtable.size());
        arguments.insert(arguments.begin(), VmValue::Ref(receiver));
        return interpreter.Call(linked.vtable[*index], arguments);
    }

    [[nodiscard]] VmCallOutcome Direct(const VmObjectRef receiver, const std::string_view name,
                                       const std::string_view descriptor, std::vector<VmValue> arguments = {}) {
        const auto actual = model.ObjectClass(receiver);
        const auto method = linker.FindDirectMethod(actual, std::string(name), std::string(descriptor));
        REQUIRE(method.has_value());
        arguments.insert(arguments.begin(), VmValue::Ref(receiver));
        return interpreter.Call(*method, arguments);
    }
};

VmObjectRef Ref(const VmCallOutcome& outcome) {
    INFO(outcome.exception_message);
    REQUIRE_FALSE(outcome.exception.IsValid());
    REQUIRE(outcome.value.kind == VmValue::Kind::ref);
    return outcome.value.ref;
}

void ExpectException(LoaderVm& vm, const VmCallOutcome& outcome, const std::string_view descriptor) {
    REQUIRE(outcome.exception.IsValid());
    CHECK(outcome.exception_class.IsValid());
    CHECK(vm.linker.Class(outcome.exception_class).descriptor == descriptor);
}

void ExpectClassNotFound(LoaderVm& vm, const VmCallOutcome& outcome) {
    ExpectException(vm, outcome, "Ljava/lang/ClassNotFoundException;");
    CHECK(outcome.exception_message.size() > 0);
}

}  // namespace

TEST_CASE("ClassLoader findLibrary declares the API19 hierarchy and boot null result") {
    LoaderVm vm;
    const auto base = vm.linker.ResolveDescriptor("Ljava/lang/ClassLoader;");
    const auto dex = vm.linker.ResolveDescriptor("Ldalvik/system/BaseDexClassLoader;");
    const auto path = vm.linker.ResolveDescriptor("Ldalvik/system/PathClassLoader;");
    CHECK(vm.linker.Class(dex).super == base);
    CHECK(vm.linker.Class(path).super == dex);
    const auto index = vm.linker.FindVtableIndex(base, "findLibrary", "(Ljava/lang/String;)Ljava/lang/String;");
    REQUIRE(index.has_value());
    CHECK((vm.linker.Method(vm.linker.Class(base).vtable[*index]).access_flags & kAccProtected) != 0U);
    CHECK((vm.linker.Method(vm.linker.Class(dex).vtable[*index]).access_flags & kAccPublic) != 0U);
    const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();
    for (const auto name : {vm.String("a"), VmObjectRef{}}) {
        CHECK_FALSE(Ref(vm.Virtual(boot, "findLibrary", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(name)}))
                        .IsValid());
    }
}

TEST_CASE("Class and ClassLoader resource streams preserve loader and package semantics") {
    CoreIntrinsicServices services;
    services.read_classpath_resource =
        [](const CoreIntrinsicServices::ClasspathResource& resource) -> std::optional<std::vector<std::byte>> {
        return std::vector<std::byte>{resource.entry_name == "app.txt" ? std::byte{'a'} : std::byte{'b'}};
    };
    LoaderVm vm(InterpreterBackend::threaded, std::move(services));
    const auto read = [&](const VmObjectRef stream) {
        REQUIRE(stream.IsValid());
        return vm.Virtual(stream, "read", "()I").value.AsInt();
    };

    const auto string_class = vm.model.ClassObject(vm.linker.ResolveDescriptor("Ljava/lang/String;"));
    const auto boot_stream =
        Ref(vm.Virtual(string_class, "getResourceAsStream", "(Ljava/lang/String;)Ljava/io/InputStream;",
                       {VmValue::Ref(vm.String("boot.txt"))}));
    CHECK(read(boot_stream) == 'b');
    CHECK(read(boot_stream) == -1);

    const auto counter_class = vm.model.ClassObject(vm.linker.ResolveDescriptor("LCounter;"));
    const auto app_stream =
        Ref(vm.Virtual(counter_class, "getResourceAsStream", "(Ljava/lang/String;)Ljava/io/InputStream;",
                       {VmValue::Ref(vm.String("/app.txt"))}));
    CHECK(read(app_stream) == 'a');

    const auto boot_loader = vm.interpreter.ClassLoaders().BootstrapLoader();
    CHECK_FALSE(Ref(vm.Virtual(boot_loader, "getResourceAsStream", "(Ljava/lang/String;)Ljava/io/InputStream;",
                               {VmValue::Ref(vm.String("app.txt"))}))
                    .IsValid());
}

TEST_CASE("Class resource URLs preserve API19 names and open actual streams") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        using Resource = CoreIntrinsicServices::ClasspathResource;
        CoreIntrinsicServices services;
        services.read_classpath_resource = [](const Resource& resource) -> std::optional<std::vector<std::byte>> {
            if (resource.archive_path != "/system/framework/test-resources.jar" &&
                resource.archive_path != "/data/app/test-1.apk") {
                throw std::invalid_argument("unregistered archive");
            }
            if (resource.entry_name == "corrupt") throw std::runtime_error("CRC mismatch");
            if (resource.entry_name != "root %.txt" && resource.entry_name != "java/lang/boot.txt") return std::nullopt;
            return std::vector<std::byte>{std::byte{'x'}, std::byte{'y'}};
        };
        LoaderVm vm(backend, services);
        const auto app = vm.interpreter.ClassLoaders().ApplicationLoader();
        const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();
        const auto lookup = [&](VmObjectRef owner, std::string_view name) {
            return Ref(vm.Virtual(owner, "getResource", "(Ljava/lang/String;)Ljava/net/URL;",
                                  {VmValue::Ref(vm.String(name))}));
        };
        const auto text = [&](VmObjectRef owner, const char* method) {
            return vm.interpreter.StringUtf8(Ref(vm.Virtual(owner, method, "()Ljava/lang/String;")));
        };
        const auto url = lookup(app, "root %.txt");
        REQUIRE(url.IsValid());
        // ROM DexPathList.Element.findResource concatenates the raw ZIP entry;
        // JarHandler.parseURL and JarURLConnection do not percent-decode it.
        CHECK(text(url, "toExternalForm") == "jar:file:/data/app/test-1.apk!/root %.txt");
        CHECK(text(url, "getProtocol") == "jar");
        const auto connection = Ref(vm.Virtual(url, "openConnection", "()Ljava/net/URLConnection;"));
        CHECK(Ref(vm.Virtual(connection, "getURL", "()Ljava/net/URL;")) == url);
        const auto stream = Ref(vm.Virtual(connection, "getInputStream", "()Ljava/io/InputStream;"));
        CHECK(vm.linker.Class(vm.model.ObjectClass(stream)).descriptor == "Ljava/io/ByteArrayInputStream;");
        CHECK(vm.Virtual(stream, "read", "()I").value.AsInt() == 'x');
        CHECK(vm.Virtual(stream, "read", "()I").value.AsInt() == 'y');
        CHECK(vm.Virtual(stream, "read", "()I").value.AsInt() == -1);
        const auto fresh = Ref(vm.Virtual(url, "openStream", "()Ljava/io/InputStream;"));
        CHECK(fresh != stream);
        CHECK(vm.Virtual(fresh, "read", "()I").value.AsInt() == 'x');
        CHECK_FALSE(lookup(boot, "root %.txt").IsValid());
        CHECK_FALSE(lookup(app, "missing").IsValid());
        CHECK_FALSE(lookup(app, "/root %.txt").IsValid());
        const auto string = vm.model.ClassObject(vm.linker.ResolveDescriptor("Ljava/lang/String;"));
        CHECK(text(lookup(string, "boot.txt"), "toExternalForm") ==
              "jar:file:/system/framework/test-resources.jar!/java/lang/boot.txt");
        CHECK_FALSE(lookup(string, "/root %.txt").IsValid());
        const auto counter = vm.model.ClassObject(vm.linker.ResolveDescriptor("LCounter;"));
        CHECK(lookup(counter, "/root %.txt").IsValid());
        CHECK_FALSE(lookup(counter, "root %.txt").IsValid());    // API19 default package prepends '/'.
        CHECK_FALSE(lookup(counter, "//root %.txt").IsValid());  // strip exactly one slash.
        const auto primitive = vm.model.ClassObject(vm.linker.ResolveDescriptor("I"));
        CHECK(lookup(primitive, "/root %.txt").IsValid());  // null loader -> system loader.
        CHECK(Ref(vm.Static("Ljava/lang/ClassLoader;", "getSystemResource", "(Ljava/lang/String;)Ljava/net/URL;",
                            {VmValue::Ref(vm.String("root %.txt"))}))
                  .IsValid());
        for (const auto owner : {app, string}) {
            ExpectException(
                vm,
                vm.Virtual(owner, "getResource", "(Ljava/lang/String;)Ljava/net/URL;", {VmValue::Ref(VmObjectRef{})}),
                "Ljava/lang/NullPointerException;");
        }
        const auto from_spec = [&](std::string_view spec) {
            const auto result = vm.interpreter.NewIntrinsicInstance("Ljava/net/URL;");
            REQUIRE_FALSE(vm.Direct(result, "<init>", "(Ljava/lang/String;)V", {VmValue::Ref(vm.String(spec))})
                              .exception.IsValid());
            return result;
        };
        const auto restored = from_spec(text(url, "toExternalForm"));
        CHECK(vm.Virtual(Ref(vm.Virtual(restored, "openStream", "()Ljava/io/InputStream;")), "read", "()I")
                  .value.AsInt() == 'x');
        for (const auto spec : {"jar:file:/tmp/host.zip!/root%20%25.txt", "jar:https://example.com/a.jar!/x"}) {
            ExpectException(vm, vm.Virtual(from_spec(spec), "openStream", "()Ljava/io/InputStream;"),
                            "Ljava/io/IOException;");
        }
        // JarURLConnectionImpl.findJarEntry: missing raw names fail at open,
        // not at URL construction, even if a name contains invalid URI escapes.
        for (const auto name : {"missing", "corrupt", "bad%zz", "root%20%25.txt"}) {
            ExpectException(vm,
                            vm.Virtual(from_spec(std::string("jar:file:/data/app/test-1.apk!/") + name), "openStream",
                                       "()Ljava/io/InputStream;"),
                            "Ljava/io/FileNotFoundException;");
        }
        // ROM Class.getResource now delegates to the same ClassLoader path;
        // it no longer percent-encodes a raw entry through the former C++ helper.
        const auto class_url = lookup(counter, "/root %.txt");
        CHECK(text(class_url, "toExternalForm") == "jar:file:/data/app/test-1.apk!/root %.txt");
        const auto class_stream = Ref(vm.Virtual(class_url, "openStream", "()Ljava/io/InputStream;"));
        CHECK(vm.Virtual(class_stream, "read", "()I").value.AsInt() == 'x');
        const auto no_input = Ref(vm.Virtual(url, "openConnection", "()Ljava/net/URLConnection;"));
        REQUIRE_FALSE(vm.Virtual(no_input, "setDoInput", "(Z)V", {VmValue::Int(0)}).exception.IsValid());
        ExpectException(vm, vm.Virtual(no_input, "getInputStream", "()Ljava/io/InputStream;"),
                        "Ljava/net/ProtocolException;");
        const auto hits = vm.ledger.Unimplemented();
        CHECK(std::any_of(hits.begin(), hits.end(),
                          [](const auto& hit) { return hit.id == "dexvm.classloader.resource_url"; }));
        const auto gc_connection = Ref(vm.Virtual(url, "openConnection", "()Ljava/net/URLConnection;"));
        const auto gc_stream = Ref(vm.Virtual(gc_connection, "getInputStream", "()Ljava/io/InputStream;"));
        CHECK(vm.Virtual(gc_stream, "read", "()I").value.AsInt() == 'x');
        const auto roots = vm.interpreter.ProtectReferences(std::array{gc_connection});
        static_cast<void>(vm.interpreter.CollectGarbage("classpath_connection_roots"));
        CHECK(Ref(vm.Virtual(gc_connection, "getURL", "()Ljava/net/URL;")) == url);
        CHECK(Ref(vm.Virtual(gc_connection, "getInputStream", "()Ljava/io/InputStream;")) == gc_stream);
        CHECK(vm.Virtual(gc_stream, "read", "()I").value.AsInt() == 'y');
    }
    LoaderVm no_provider;
    // ROM ClassLoader.getResource: an absent entry returns null; this fixture
    // now has a real sealed APK/provider rather than the former empty facade.
    CHECK_FALSE(Ref(no_provider.Virtual(no_provider.interpreter.ClassLoaders().ApplicationLoader(), "getResource",
                                        "(Ljava/lang/String;)Ljava/net/URL;", {VmValue::Ref(no_provider.String("x"))}))
                    .IsValid());
}

TEST_CASE("ClassLoader system and bootstrap facades have stable API19 identity") {
    LoaderVm vm;

    // AOSP API19: libcore ClassLoader.java :: createSystemClassLoader/getParent
    const auto system_one =
        Ref(vm.Static("Ljava/lang/ClassLoader;", "getSystemClassLoader", "()Ljava/lang/ClassLoader;"));
    const auto system_two =
        Ref(vm.Static("Ljava/lang/ClassLoader;", "getSystemClassLoader", "()Ljava/lang/ClassLoader;"));
    CHECK(system_one == system_two);
    CHECK(vm.linker.Class(vm.model.ObjectClass(system_one)).descriptor == "Ldalvik/system/PathClassLoader;");

    const auto boot = Ref(vm.Virtual(system_one, "getParent", "()Ljava/lang/ClassLoader;"));
    CHECK(vm.linker.Class(vm.model.ObjectClass(boot)).descriptor == "Ljava/lang/BootClassLoader;");
    CHECK_FALSE(Ref(vm.Virtual(boot, "getParent", "()Ljava/lang/ClassLoader;")).IsValid());

    static_cast<void>(vm.interpreter.CollectGarbage("class_loader_roots"));
    CHECK(Ref(vm.Static("Ljava/lang/ClassLoader;", "getSystemClassLoader", "()Ljava/lang/ClassLoader;")) == system_one);
    CHECK(Ref(vm.Virtual(system_one, "getParent", "()Ljava/lang/ClassLoader;")) == boot);
}

TEST_CASE("Class getClassLoader follows defining loader and primitive rules") {
    LoaderVm vm;
    const auto class_loader = [&](const std::string_view descriptor) {
        const auto represented = vm.linker.ResolveDescriptor(descriptor);
        return Ref(vm.Virtual(vm.model.ClassObject(represented), "getClassLoader", "()Ljava/lang/ClassLoader;"));
    };

    // AOSP API19: libcore Class.java :: getClassLoader/getClassLoaderImpl
    const auto boot = class_loader("Ljava/lang/String;");
    const auto application = class_loader("LCounter;");
    CHECK(boot == vm.interpreter.ClassLoaders().BootstrapLoader());
    CHECK(application == vm.interpreter.ClassLoaders().ApplicationLoader());
    CHECK_FALSE(class_loader("I").IsValid());
    CHECK_FALSE(class_loader("V").IsValid());
    CHECK(class_loader("[Ljava/lang/String;") == boot);
    CHECK(class_loader("[[LCounter;") == application);
}

TEST_CASE("ClassLoader separates known classes from initiating loader state") {
    LoaderVm vm;
    const auto system = vm.interpreter.ClassLoaders().ApplicationLoader();
    const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();
    const auto counter = vm.linker.FindClass("LCounter;");
    REQUIRE(counter.has_value());
    CHECK_FALSE(vm.linker.IsInitiatedBy(*counter, kApplicationLoader));

    const auto find_loaded = [&](const VmObjectRef loader, const std::string_view name) {
        return Ref(vm.Virtual(loader, "findLoadedClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                              {VmValue::Ref(vm.String(name))}));
    };
    CHECK_FALSE(find_loaded(system, "Counter").IsValid());
    CHECK(find_loaded(boot, "java.lang.String").IsValid());
    CHECK_FALSE(find_loaded(system, "[broken").IsValid());

    const auto loaded = Ref(vm.Virtual(system, "loadClass", "(Ljava/lang/String;Z)Ljava/lang/Class;",
                                       {VmValue::Ref(vm.String("Counter")), VmValue::Int(1)}));
    CHECK(loaded == vm.model.ClassObject(*counter));
    CHECK(vm.linker.IsInitiatedBy(*counter, kApplicationLoader));
    CHECK(find_loaded(system, "Counter") == loaded);

    const auto string_class = vm.linker.FindClass("Ljava/lang/String;");
    REQUIRE(string_class.has_value());
    CHECK_FALSE(vm.linker.IsInitiatedBy(*string_class, kApplicationLoader));
    const auto delegated = Ref(vm.Virtual(system, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                                          {VmValue::Ref(vm.String("java.lang.String"))}));
    CHECK(delegated == vm.model.ClassObject(*string_class));
    // ROM Java parent delegation alone does not enter an application VM resolution.
    CHECK_FALSE(vm.linker.IsInitiatedBy(*string_class, kApplicationLoader));
    CHECK(vm.linker.Class(*string_class).defining_loader == kBootstrapLoader);

    const auto app_array =
        Ref(vm.Static("Ljava/lang/Class;", "forName", "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;",
                      {VmValue::Ref(vm.String("[LCounter;")), VmValue::Int(0), VmValue::Ref(system)}));
    CHECK(vm.interpreter.ClassLoaders().LoaderForClass(vm.model.ClassOfClassObject(app_array)) == system);

    const auto clinit_user = vm.linker.FindClass("LClinitUser;");
    REQUIRE(clinit_user.has_value());
    CHECK(vm.linker.Class(*clinit_user).clinit_state == ClinitState::uninitialized);
    static_cast<void>(Ref(vm.Virtual(system, "loadClass", "(Ljava/lang/String;Z)Ljava/lang/Class;",
                                     {VmValue::Ref(vm.String("ClinitUser")), VmValue::Int(1)})));
    CHECK(vm.linker.Class(*clinit_user).clinit_state == ClinitState::uninitialized);
}

TEST_CASE("ClassLoader custom loaders reuse bootstrap primitives and arrays") {
    LoaderVm vm;
    constexpr VmClassLoaderId loader_a{100};
    constexpr VmClassLoaderId loader_b{101};

    for (const auto descriptor : {"B", "[B", "[[B", "I", "[I"}) {
        INFO(descriptor);
        const auto bootstrap = vm.linker.ResolveDescriptor(descriptor);
        DexClassId resolved;
        REQUIRE_NOTHROW(resolved = vm.linker.ResolveDescriptor(descriptor, loader_a));
        CHECK(resolved == bootstrap);
        CHECK(vm.linker.Class(resolved).defining_loader == kBootstrapLoader);
        CHECK(vm.linker.IsInitiatedBy(resolved, loader_a));
        CHECK(vm.linker.ResolveDescriptor(descriptor, loader_a) == resolved);

        if (descriptor == std::string_view("I") || descriptor == std::string_view("[I")) {
            DexClassId other;
            REQUIRE_NOTHROW(other = vm.linker.ResolveDescriptor(descriptor, loader_b));
            CHECK(other == resolved);
            CHECK(other == bootstrap);
            CHECK(vm.linker.Class(other).defining_loader == kBootstrapLoader);
            CHECK(vm.linker.IsInitiatedBy(other, loader_b));
            CHECK(vm.linker.ResolveDescriptor(descriptor, loader_b) == other);
        }
    }
}

TEST_CASE("ClassLoader findLoadedClass accepts slash-separated names like Dalvik") {
    LoaderVm vm;
    const auto system = vm.interpreter.ClassLoaders().ApplicationLoader();
    const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();
    const auto java_system = vm.linker.FindClass("Ljava/lang/System;");
    REQUIRE(java_system.has_value());
    const auto system_class = vm.model.ClassObject(*java_system);
    const auto find_loaded = [&](const VmObjectRef loader, const std::string_view name) {
        return Ref(vm.Virtual(loader, "findLoadedClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                              {VmValue::Ref(vm.String(name))}));
    };
    const auto load = [&](const std::string_view name) {
        return vm.Virtual(system, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                          {VmValue::Ref(vm.String(name))});
    };

    // AOSP API19 java_lang_VMClassLoader.cpp: findLoadedClass converts with dvmDotToDescriptor,
    // which maps '.' to '/' without validation, so a JNI-style name still finds the loaded class.
    CHECK(find_loaded(boot, "java/lang/System") == system_class);
    CHECK(find_loaded(boot, "java.lang.System") == system_class);
    // Native SDKs pass JNI names to the application loader; parent delegation reaches the boot hit.
    CHECK(Ref(load("java/lang/System")) == system_class);
    CHECK_FALSE(find_loaded(boot, "java/lang/NoSuchClass").IsValid());
    ExpectClassNotFound(vm, load("java/lang/NoSuchClass"));
}

TEST_CASE("ClassLoader preserves bootstrap isolation and ROM delegation") {
    LoaderVm vm;
    const auto system = vm.interpreter.ClassLoaders().ApplicationLoader();
    const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();

    ExpectClassNotFound(vm, vm.Virtual(boot, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                                       {VmValue::Ref(vm.String("Counter"))}));
    ExpectClassNotFound(vm, vm.Virtual(system, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                                       {VmValue::Ref(vm.String("missing.Type"))}));
    ExpectClassNotFound(
        vm, vm.Virtual(system, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", {VmValue::Ref(vm.String("int"))}));
    ExpectException(
        vm, vm.Virtual(system, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", {VmValue::Ref(VmObjectRef(0))}),
        "Ljava/lang/NullPointerException;");
    ExpectException(vm,
                    vm.Virtual(system, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                               {VmValue::Ref(vm.String("DormantOptional"))}),
                    "Ljava/lang/ClassNotFoundException;");

    const auto custom = vm.interpreter.NewIntrinsicInstance("Ljava/lang/ClassLoader;");
    const auto constructed = vm.Direct(custom, "<init>", "()V");
    CHECK_FALSE(constructed.exception.IsValid());
    CHECK(Ref(vm.Virtual(custom, "getParent", "()Ljava/lang/ClassLoader;")) ==
          vm.interpreter.ClassLoaders().SystemLoader());
    ExpectClassNotFound(vm, vm.Virtual(custom, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                                       {VmValue::Ref(vm.String("Counter"))}));

    ExpectClassNotFound(vm, vm.Virtual(custom, "findClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                                       {VmValue::Ref(vm.String("dynamic.Type"))}));
}

TEST_CASE("Class forName follows API19 caller loader initialization and errors") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        LoaderVm vm(backend);
        const auto find = [&](const std::string_view name) {
            return vm.Static("LForNameCaller;", "find", "(Ljava/lang/String;)Ljava/lang/Class;",
                             {VmValue::Ref(vm.String(name))});
        };
        const auto find_with_loader = [&](const std::string_view name, const bool initialize,
                                          const VmObjectRef loader) {
            return vm.Static("LForNameCaller;", "findWithLoader",
                             "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;",
                             {VmValue::Ref(vm.String(name)), VmValue::Int(initialize ? 1 : 0), VmValue::Ref(loader)});
        };

        // AOSP API19: libcore Class.java :: forName and Dalvik
        // java_lang_Class.cpp :: Dalvik_java_lang_Class_classForName.
        CHECK(Ref(find("Counter")) == vm.model.ClassObject(vm.linker.ResolveDescriptor("LCounter;")));
        CHECK(Ref(find("java.lang.String")) == vm.model.ClassObject(vm.linker.ResolveDescriptor("Ljava/lang/String;")));
        CHECK(Ref(find("[LCounter;")) == vm.model.ClassObject(vm.linker.ResolveDescriptor("[LCounter;")));
        ExpectClassNotFound(vm, find("int"));
        ExpectClassNotFound(vm, find("missing.Type"));
        const auto linkage = find("DormantOptional");
        ExpectClassNotFound(vm, linkage);
        const auto linkage_cause = Ref(vm.Virtual(linkage.exception, "getCause", "()Ljava/lang/Throwable;"));
        CHECK(vm.linker.Class(vm.model.ObjectClass(linkage_cause)).descriptor == "Ljava/lang/NoClassDefFoundError;");
        CHECK(Ref(vm.Virtual(linkage.exception, "getException", "()Ljava/lang/Throwable;")) == linkage_cause);
        CHECK(Ref(find("[I")) == vm.model.ClassObject(vm.linker.ResolveDescriptor("[I")));

        const auto system = vm.interpreter.ClassLoaders().ApplicationLoader();
        const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();
        // Pinned ROM Class.forName normalizes null to the distinct system
        // loader; it cannot define sealed APK classes.
        ExpectClassNotFound(vm, find_with_loader("Counter", false, VmObjectRef{}));
        CHECK(Ref(find_with_loader("java.lang.String", false, boot)) ==
              vm.model.ClassObject(vm.linker.ResolveDescriptor("Ljava/lang/String;")));
        ExpectClassNotFound(vm, find_with_loader("Counter", false, boot));

        const auto custom = vm.interpreter.NewIntrinsicInstance("Ljava/lang/ClassLoader;");
        REQUIRE_FALSE(
            vm.Direct(custom, "<init>", "(Ljava/lang/ClassLoader;)V", {VmValue::Ref(system)}).exception.IsValid());
        CHECK(Ref(find_with_loader("Counter", false, custom)) ==
              vm.model.ClassObject(vm.linker.ResolveDescriptor("LCounter;")));

        const auto clinit = vm.linker.ResolveDescriptor("LClinitUser;");
        CHECK(vm.linker.Class(clinit).clinit_state == ClinitState::uninitialized);
        CHECK(Ref(find_with_loader("ClinitUser", false, system)) == vm.model.ClassObject(clinit));
        CHECK(vm.linker.Class(clinit).clinit_state == ClinitState::uninitialized);
        CHECK(Ref(find_with_loader("ClinitUser", true, system)) == vm.model.ClassObject(clinit));
        CHECK(vm.linker.Class(clinit).clinit_state == ClinitState::initialized);

        const auto null_name = vm.Static("LForNameCaller;", "find", "(Ljava/lang/String;)Ljava/lang/Class;",
                                         {VmValue::Ref(VmObjectRef{})});
        ExpectException(vm, null_name, "Ljava/lang/NullPointerException;");

        const auto failing = vm.linker.ResolveDescriptor("LForNameInitFailure;");
        const auto failed = find_with_loader("ForNameInitFailure", true, system);
        REQUIRE(failed.exception.IsValid());
        CHECK(vm.linker.Class(failed.exception_class).descriptor == "Ljava/lang/ExceptionInInitializerError;");
        const auto target_field = vm.linker.FindFieldRecursive(failing, "target", "Ljava/lang/Throwable;");
        REQUIRE(target_field.has_value());
        const auto& field = vm.linker.Field(*target_field);
        CHECK(failed.exception == VmObjectRef(vm.linker.Class(failing).static_storage[field.slot]));
    }
}

namespace {
std::vector<IntrinsicClassDecl> ParentFirstCatalog() {
    auto catalog = CoreIntrinsicCatalog();
    return catalog;
}
}  // namespace

TEST_CASE("ClassLoader sees secondary classes after app dexElements is extended") {
    LoaderVm vm;
    const auto app = vm.interpreter.ClassLoaders().ApplicationLoader();
    const auto for_name = [&] {
        return vm.Static("Ljava/lang/Class;", "forName",
                         "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;",
                         {VmValue::Ref(vm.String("fixture.Aps5")), VmValue::Int(0), VmValue::Ref(app)});
    };
    ExpectClassNotFound(vm, for_name());

    const auto dex = ReadFixture("aps5.dex");
    const auto raw = std::as_bytes(std::span(dex));
    const std::array entries{std::pair{std::string("classes.dex"), std::vector(raw.begin(), raw.end())}};
    vm.filesystem.SetApplicationOwner("/data/local", vm.context->application_uid);
    vm.filesystem.PutFile("/data/local/secondary.zip", ogplay::test::resources::Zip(entries), false);
    const auto loader = vm.interpreter.NewIntrinsicInstance("Ldalvik/system/DexClassLoader;");
    const auto init =
        vm.Direct(loader, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V",
                  {VmValue::Ref(vm.String("/data/local/secondary.zip")), VmValue::Ref(vm.String("/data/local")),
                   VmValue::Ref(VmObjectRef{}), VmValue::Ref(vm.interpreter.ClassLoaders().BootstrapLoader())});
    INFO(init.exception_message);
    REQUIRE_FALSE(init.exception.IsValid());

    const auto output = vm.filesystem.Open("/data/local/secondary.dex", {.read = true});
    std::vector<std::uint8_t> written(dex.size());
    const auto count = vm.filesystem.Read(output, std::as_writable_bytes(std::span(written)));
    vm.filesystem.Close(output);
    CHECK(count == dex.size());
    CHECK(written == dex);
    CHECK_FALSE(vm.linker.FindClass("Lfixture/Aps5;"));
    ExpectClassNotFound(vm, for_name());

    const auto ref_slot = [&](VmObjectRef object, const char* name, const char* descriptor) -> Slot& {
        const auto field = vm.linker.FindFieldRecursive(vm.model.ObjectClass(object), name, descriptor);
        REQUIRE(field);
        return vm.model.InstanceSlots(object)[vm.linker.Field(*field).slot];
    };
    const auto path_list = [&](VmObjectRef object) {
        return VmObjectRef(ref_slot(object, "pathList", "Ldalvik/system/DexPathList;").bits);
    };
    constexpr auto elements_type = "[Ldalvik/system/DexPathList$Element;";
    auto& field = ref_slot(path_list(app), "dexElements", elements_type);
    const auto primary = VmObjectRef(field.bits);
    const auto secondary = VmObjectRef(ref_slot(path_list(loader), "dexElements", elements_type).bits);
    const auto primary_count = vm.model.ArrayLength(primary);
    REQUIRE(vm.model.ArrayLength(secondary) == 1);
    const auto array = vm.model.ObjectClass(primary);
    const auto combined =
        vm.model.NewObjectArray(array, *vm.linker.ClassHeader(array).array_element_class, primary_count + 1);
    for (JniSize i = 0; i < primary_count; ++i)
        vm.model.SetObjectElement(combined, i, vm.model.GetObjectElement(primary, i));
    vm.model.SetObjectElement(combined, primary_count, vm.model.GetObjectElement(secondary, 0));
    field = {combined.Value(), SlotTag::ref};

    const auto type = vm.model.ClassOfClassObject(Ref(for_name()));
    CHECK(vm.linker.ClassHeader(type).defining_loader == kApplicationLoader);
    CHECK(vm.interpreter.ClassLoaders().FindLoadedClass(kApplicationLoader, "fixture.Aps5") == type);
}

TEST_CASE("ClassLoader sealed APK loads secondary classes without MultiDex installation") {
    LoaderVm vm(InterpreterBackend::threaded, {}, "interp.dex", {},
                {{"classes2.dex", ReadFixture("aps5.dex")}, {"classes3.dex", ReadFixture("core.dex")}});
    REQUIRE(vm.linker.ApplicationUnits().size() == 3);
    const auto app = vm.interpreter.ClassLoaders().ApplicationLoader();
    const auto type = Ref(vm.Virtual(app, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                                     {VmValue::Ref(vm.String("fixture.Aps5"))}));
    CHECK(Ref(vm.Static("LForNameCaller;", "find", "(Ljava/lang/String;)Ljava/lang/Class;",
                        {VmValue::Ref(vm.String("fixture.Aps5"))})) == type);
    CHECK(Ref(vm.Virtual(type, "getClassLoader", "()Ljava/lang/ClassLoader;")) == app);
    const auto secondary = vm.model.ClassOfClassObject(type);
    CHECK(vm.linker.ClassHeader(secondary).dex_unit == vm.linker.ApplicationUnits()[1]);
    const auto field = vm.linker.FindFieldRecursive(secondary, "exitCode", "I");
    REQUIRE(field);
    REQUIRE_FALSE(vm.interpreter.EnsureClassInitialized(secondary).exception.IsValid());
    vm.linker.MutableClass(secondary).static_storage[vm.linker.Field(*field).slot] = 37;
    const auto result = vm.Static("LForNameCaller;", "readSecondary", "()I");
    REQUIRE_FALSE(result.exception.IsValid());
    CHECK(result.value.AsInt() == 37);
    const auto third = Ref(
        vm.Virtual(app, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", {VmValue::Ref(vm.String("Fixture"))}));
    CHECK(vm.linker.ClassHeader(vm.model.ClassOfClassObject(third)).dex_unit == vm.linker.ApplicationUnits()[2]);
    CHECK(vm.interpreter.GetSystemProperty("java.vm.version") == "1.6.0");

    const auto cookie = VmValue::Int(static_cast<std::int32_t>(vm.linker.ApplicationUnit()->value));
    CHECK_FALSE(vm.Static("Ldalvik/system/DexFile;", "closeDexFile", "(I)V", {cookie}).exception.IsValid());
    CHECK(vm.linker.IsUserDex(*vm.linker.ApplicationUnit()));
    for (const auto unit : vm.linker.ApplicationUnits().subspan(1)) {
        CHECK_FALSE(vm.linker.IsUserDex(unit));
        vm.linker.CloseDex(unit);
        ExpectException(vm,
                        vm.Static("Ldalvik/system/DexFile;", "getClassNameList", "(I)[Ljava/lang/String;",
                                  {VmValue::Int(static_cast<std::int32_t>(unit.value))}),
                        "Ljava/lang/RuntimeException;");
    }
    CHECK(vm.linker.ResolveDescriptor("Lfixture/Aps5;", kApplicationLoader) == secondary);
    CHECK_THROWS_AS(vm.linker.RegisterDex(ReadFixture("aps5.dex")), DexVmError);
}

TEST_CASE("ClassLoader sealed APK keeps the first definition and enumerates the whole DEX group once") {
    LoaderVm vm(InterpreterBackend::threaded, {}, "parent_first_boot.dex", {},
                {{"classes2.dex", ReadFixture("parent_first_app.dex")},
                 {"classes3.dex", ReadFixture("parent_first_boot.dex")}});
    const auto primary = vm.linker.ResolveDescriptor("Lshared/ParentOwned;");
    CHECK(vm.linker.Class(primary).dex_unit == vm.linker.ApplicationUnit());
    CHECK(vm.linker.Class(primary).super == vm.linker.ResolveDescriptor("Ljava/lang/Object;"));
    CHECK(vm.linker.Class(primary).own_static_fields.size() == 1);
    CHECK_FALSE(vm.linker.FindDirectMethod(primary, "appOnly", "()I"));
    CHECK_FALSE(vm.linker.FindFieldRecursive(primary, "appOnly", "I"));
    const auto result = vm.Static("Lshared/Caller;", "readParent", "()I");
    REQUIRE_FALSE(result.exception.IsValid());
    CHECK(result.value.AsInt() == 42);
    // A platform definition appearing in the secondary unit still delegates to boot.
    CHECK(vm.linker.ClassHeader(vm.linker.ResolveDescriptor("Ljava/io/Serializable;")).defining_loader ==
          kBootstrapLoader);
    const auto app = vm.interpreter.ClassLoaders().ApplicationLoader();
    CHECK(Ref(vm.Static("Ldalvik/system/DexFile;", "defineClassNative",
                        "(Ljava/lang/String;Ljava/lang/ClassLoader;I)Ljava/lang/Class;",
                        {VmValue::Ref(vm.String("shared.Caller")), VmValue::Ref(app),
                         VmValue::Int(static_cast<std::int32_t>(vm.linker.ApplicationUnit()->value))})) ==
          vm.model.ClassObject(vm.linker.ResolveDescriptor("Lshared/Caller;")));
    const auto names = Ref(vm.Static("Ldalvik/system/DexFile;", "getClassNameList", "(I)[Ljava/lang/String;",
                                     {VmValue::Int(static_cast<std::int32_t>(vm.linker.ApplicationUnit()->value))}));
    std::vector<std::string> expected;
    std::set<std::string> seen;
    for (const auto* fixture : {"parent_first_boot.dex", "parent_first_app.dex"}) {
        const auto image = ogplay::loader::ParseDex(ReadFixture(fixture));
        for (const auto& definition : image.classes) {
            auto name = image.types[definition.class_type_index].descriptor;
            name = name.substr(1, name.size() - 2);
            std::replace(name.begin(), name.end(), '/', '.');
            if (seen.insert(name).second) expected.push_back(name);
        }
    }
    REQUIRE(vm.model.ArrayLength(names) == static_cast<JniSize>(expected.size()));
    for (JniSize i = 0; i < vm.model.ArrayLength(names); ++i)
        CHECK(vm.interpreter.StringUtf8(vm.model.GetObjectElement(names, i)) == expected[static_cast<std::size_t>(i)]);
}

TEST_CASE("ClassLoader sealed APK stops secondary enumeration at the first missing number") {
    LoaderVm vm(InterpreterBackend::threaded, {}, "interp.dex", {}, {{"classes3.dex", ReadFixture("aps5.dex")}});
    CHECK(vm.linker.ApplicationUnits().size() == 1);
    CHECK_FALSE(vm.linker.FindClass("Lfixture/Aps5;"));
    ExpectClassNotFound(vm,
                        vm.Virtual(vm.interpreter.ClassLoaders().ApplicationLoader(), "loadClass",
                                   "(Ljava/lang/String;)Ljava/lang/Class;", {VmValue::Ref(vm.String("fixture.Aps5"))}));
}

TEST_CASE("ClassLoader sealed APK coexists with redundant MultiDex dexElements") {
    const auto dex = ReadFixture("aps5.dex");
    LoaderVm vm(InterpreterBackend::threaded, {}, "interp.dex", {}, {{"classes2.dex", dex}});
    const auto app = vm.interpreter.ClassLoaders().ApplicationLoader();
    const auto load = [&] {
        return Ref(vm.Virtual(app, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                              {VmValue::Ref(vm.String("fixture.Aps5"))}));
    };
    const auto original = load();
    const auto raw = std::as_bytes(std::span(dex));
    const std::array entries{std::pair{std::string("classes.dex"), std::vector(raw.begin(), raw.end())}};
    vm.filesystem.SetApplicationOwner("/data/local", vm.context->application_uid);
    vm.filesystem.PutFile("/data/local/secondary.zip", ogplay::test::resources::Zip(entries), false);
    const auto loader = vm.interpreter.NewIntrinsicInstance("Ldalvik/system/DexClassLoader;");
    REQUIRE_FALSE(
        vm.Direct(loader, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V",
                  {VmValue::Ref(vm.String("/data/local/secondary.zip")), VmValue::Ref(vm.String("/data/local")),
                   VmValue::Ref(VmObjectRef{}), VmValue::Ref(vm.interpreter.ClassLoaders().BootstrapLoader())})
            .exception.IsValid());
    const auto ref_slot = [&](VmObjectRef object, const char* name, const char* descriptor) -> Slot& {
        const auto field = vm.linker.FindFieldRecursive(vm.model.ObjectClass(object), name, descriptor);
        REQUIRE(field);
        return vm.model.InstanceSlots(object)[vm.linker.Field(*field).slot];
    };
    const auto path_list = [&](VmObjectRef object) {
        return VmObjectRef(ref_slot(object, "pathList", "Ldalvik/system/DexPathList;").bits);
    };
    constexpr auto elements_type = "[Ldalvik/system/DexPathList$Element;";
    auto& field = ref_slot(path_list(app), "dexElements", elements_type);
    const auto primary = VmObjectRef(field.bits);
    const auto secondary = VmObjectRef(ref_slot(path_list(loader), "dexElements", elements_type).bits);
    const auto primary_count = vm.model.ArrayLength(primary);
    REQUIRE(vm.model.ArrayLength(secondary) == 1);
    const auto array = vm.model.ObjectClass(primary);
    const auto combined =
        vm.model.NewObjectArray(array, *vm.linker.ClassHeader(array).array_element_class, primary_count + 1);
    for (JniSize i = 0; i < primary_count; ++i)
        vm.model.SetObjectElement(combined, i, vm.model.GetObjectElement(primary, i));
    vm.model.SetObjectElement(combined, primary_count, vm.model.GetObjectElement(secondary, 0));
    field = {combined.Value(), SlotTag::ref};
    CHECK(load() == original);
    // Force the external cookie path too: loadClass alone can stop at findLoadedClass.
    const auto external_cookie =
        vm.Static("Ldalvik/system/DexFile;", "openDexFileNative", "(Ljava/lang/String;Ljava/lang/String;I)I",
                  {VmValue::Ref(vm.String("/data/local/secondary.zip")), VmValue::Ref(VmObjectRef{}), VmValue::Int(0)});
    REQUIRE_FALSE(external_cookie.exception.IsValid());
    CHECK(Ref(vm.Static("Ldalvik/system/DexFile;", "defineClassNative",
                        "(Ljava/lang/String;Ljava/lang/ClassLoader;I)Ljava/lang/Class;",
                        {VmValue::Ref(vm.String("fixture.Aps5")), VmValue::Ref(app), external_cookie.value})) ==
          original);
    CHECK(Ref(vm.Static("LForNameCaller;", "find", "(Ljava/lang/String;)Ljava/lang/Class;",
                        {VmValue::Ref(vm.String("fixture.Aps5"))})) == original);
}

TEST_CASE("ClassLoader resolves JNI FindClass in the native method's external namespace") {
    using namespace ogplay::test::native_library;
    auto image = AppElf({"libloader_probe.so", "", kJniVersion1_6});
    // Static native: return env->IsSameObject(owner, env->FindClass("Fixture")).
    const std::array code{
        0xe92d4070U,  // push {r4,r5,r6,lr}
        0xe1a04000U,  // mov r4,r0 (JNIEnv)
        0xe1a05001U,  // mov r5,r1 (owner)
        0xe5902000U,  // ldr r2,[r0]
        0xe592c018U,  // ldr ip,[r2,#24] (FindClass)
        0xe28f101cU,  // adr r1,name
        0xe12fff3cU,  // blx ip
        0xe1a02000U,  // mov r2,r0 (result)
        0xe1a01005U,  // mov r1,r5
        0xe1a00004U,  // mov r0,r4
        0xe5903000U,  // ldr r3,[r0]
        0xe593c060U,  // ldr ip,[r3,#96] (IsSameObject)
        0xe12fff3cU,  // blx ip
        0xe8bd8070U,  // pop {r4,r5,r6,pc}
    };
    constexpr std::size_t code_offset = 0x20U;
    constexpr std::size_t file_offset = 0x1000U + code_offset;
    for (std::size_t i = 0; i < code.size(); ++i)
        Put32(image, file_offset + i * 4U, code[i]);
    constexpr std::string_view name = "Fixture";
    std::ranges::copy(name, reinterpret_cast<char*>(image.data() + file_offset + code.size() * 4U));
    LoaderVm vm(InterpreterBackend::threaded, {}, "core.dex", {Library("libloader_probe.so", std::move(image))});
    const auto bytes = ReadFixture("core.dex");
    vm.filesystem.PutFile("/data/local/external.dex", std::as_bytes(std::span(bytes)), false);

    const auto boot = vm.interpreter.ClassLoaders().BootstrapLoader();
    const auto loader = vm.interpreter.NewIntrinsicInstance("Ldalvik/system/PathClassLoader;");
    REQUIRE_FALSE(vm.Direct(loader, "<init>", "(Ljava/lang/String;Ljava/lang/ClassLoader;)V",
                            {VmValue::Ref(vm.String("/data/local/external.dex")), VmValue::Ref(boot)})
                      .exception.IsValid());
    const auto external =
        Ref(vm.Virtual(loader, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", {VmValue::Ref(vm.String(name))}));
    const auto type = vm.model.ClassOfClassObject(external);
    const auto app = vm.linker.ResolveDescriptor("LFixture;");
    CHECK(app != type);
    CHECK_FALSE(vm.linker.IsAssignable(app, type));
    CHECK_FALSE(vm.linker.IsAssignable(vm.linker.ArrayClass(app), vm.linker.ArrayClass(type)));
    auto& bridge = *vm.runtime->bridge;
    static_cast<void>(bridge.PublishLocal(external));
    const auto identity = bridge.RegisteredClassIdentity(type);
    REQUIRE(identity);
    CHECK(identity != bridge.RegisteredClassIdentity(app));

    auto& session = *vm.runtime->session;
    const auto lib = vm.runtime->libraries->LoadPath(NativeLibraryLoader::SyntheticGuestPath("libloader_probe.so"),
                                                     vm.context->application_class_loader_token);
    const auto code_address = session.Process().FindModuleExport(lib.module_index, "JNI_OnLoad").Add(code_offset);
    const std::array natives{JniNativeMethod{"nativeHook", "(I)I", code_address}};
    session.Natives().RegisterNatives(*identity, natives);
    const auto method = vm.linker.FindDirectMethod(type, "nativeHook", "(I)I");
    REQUIRE(method);
    const auto result = vm.interpreter.Call(*method, std::array{VmValue::Int(0)});
    INFO(result.exception_message);
    REQUIRE_FALSE(result.exception.IsValid());
    CHECK(result.value.AsInt() == 1);
}

TEST_CASE("ClassLoader maps DexFile VFS and format failures to Java exceptions") {
    LoaderVm vm;
    constexpr auto owner = "Ldalvik/system/DexFile;";
    const auto open = [&](VmObjectRef path, VmObjectRef output = VmObjectRef{}) {
        return vm.Static(owner, "openDexFileNative", "(Ljava/lang/String;Ljava/lang/String;I)I",
                         {VmValue::Ref(path), VmValue::Ref(output), VmValue::Int(0)});
    };
    const auto opt = [&](VmObjectRef path) {
        return vm.Static(owner, "isDexOptNeeded", "(Ljava/lang/String;)Z", {VmValue::Ref(path)});
    };
    const auto missing = vm.String("/missing.dex");
    ExpectException(vm, open(VmObjectRef{}), "Ljava/lang/NullPointerException;");
    ExpectException(vm, open(missing), "Ljava/io/IOException;");
    ExpectException(vm, opt(VmObjectRef{}), "Ljava/lang/NullPointerException;");
    ExpectException(vm, opt(missing), "Ljava/io/FileNotFoundException;");
    ExpectException(vm, open(vm.String("/system/framework/bootdex.jar")), "Ljava/io/IOException;");

    const auto corrupt = vm.String("/data/local/corrupt.dex");
    vm.filesystem.PutFile("/data/local/corrupt.dex", std::array{std::byte{0}}, true);
    ExpectException(vm, open(corrupt), "Ljava/io/IOException;");
    vm.filesystem.Chmod("/data/local/corrupt.dex", 0);
    ExpectException(vm, opt(corrupt), "Ljava/io/IOException;");

    const auto bytes = ReadFixture("aps5.dex");
    vm.filesystem.PutFile("/data/local/readable.dex", std::as_bytes(std::span(bytes)), false);
    const auto readable = vm.String("/data/local/readable.dex");
    const auto needed = opt(readable);
    REQUIRE_FALSE(needed.exception.IsValid());
    CHECK(needed.value.AsInt() == 0);
    vm.filesystem.CreateDirectory("/data/local/readonly");
    vm.filesystem.Chmod("/data/local/readonly", 0555);
    ExpectException(vm, open(readable, vm.String("/data/local/readonly/out.dex")), "Ljava/io/IOException;");
}

TEST_CASE("ClassLoader parent-first registration preserves bootstrap identity and app-only classes") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        DexClassLinker linker;
        auto catalog = ParentFirstCatalog();
        auto intrinsic = IntrinsicClassBuilder::Class("Lshared/IntrinsicOwned;");
        intrinsic.StaticMethod("answer", "()I", [](IntrinsicContext&) { return VmValue::Int(71); });
        catalog.push_back(std::move(intrinsic).Build());
        linker.RegisterIntrinsics(catalog);
        ogplay::test::RegisterBootDex(linker);
        const auto boot = linker.RegisterBootDex(ReadFixture("parent_first_boot.dex"));
        const auto original = linker.FindClass("Lshared/ParentOwned;");
        REQUIRE(original.has_value());
        const auto app_bytes = ReadFixture("parent_first_app.dex");
        const auto image = ogplay::loader::ParseDex(app_bytes);
        const auto app = linker.RegisterDex(app_bytes);
        linker.Link();
        CHECK(linker.FindClass("Lshared/ParentOwned;") == original);
        CHECK(linker.Class(*original).dex_unit == boot);
        CHECK(linker.Class(*original).defining_loader == kBootstrapLoader);
        CHECK(linker.Class(*original).own_static_fields.size() == 1);
        CHECK_FALSE(linker.FindFieldRecursive(*original, "appOnly", "I").has_value());
        CHECK_FALSE(linker.FindDirectMethod(*original, "appOnly", "()I").has_value());
        const auto child = linker.ResolveDescriptor("Lshared/AppOnly;");
        CHECK(linker.Class(child).defining_loader == kApplicationLoader);
        CHECK(linker.Class(child).super == original);
        CHECK(linker.IsAssignable(linker.ResolveDescriptor("Lshared/Contract;"), child));
        for (std::uint32_t i = 0; i < image.types.size(); ++i) {
            if (image.types[i].descriptor == "Lshared/ParentOwned;")
                CHECK(linker.ResolveTypeIndex(app, i) == *original);
        }
        for (std::uint32_t i = 0; i < image.methods.size(); ++i) {
            const auto& entry = image.methods[i];
            if (image.types[entry.class_type_index].descriptor != "Lshared/ParentOwned;") continue;
            const auto& name = image.strings[entry.name_string_index].value;
            if (name == u"answer") {
                const auto call = linker.ResolveMethodIndex(app, i, InvokeKind::static_call);
                CHECK(linker.Method(call.method).dex_unit == boot);
            } else if (name == u"appOnly") {
                CHECK_THROWS_AS(static_cast<void>(linker.ResolveMethodIndex(app, i, InvokeKind::static_call)),
                                JavaLinkageError);
            }
        }
        ogplay::runtime::HostCopyJavaPayloadProvider arrays_payload;
        JniPrimitiveArrayStore arrays{arrays_payload};
        JavaObjectModel model(arrays);
        ogplay::base::CapabilityLedger ledger;
        Interpreter vm(linker, model, nullptr, ledger, {.backend = backend});
        auto& loaders = vm.ClassLoaders();
        CHECK_FALSE(linker.IsInitiatedBy(*original, kApplicationLoader));
        CHECK(loaders.LoadClass(kApplicationLoader, "shared.ParentOwned") == *original);
        CHECK(loaders.LoadClass(kBootstrapLoader, "shared.ParentOwned") == *original);
        CHECK(linker.IsInitiatedBy(*original, kApplicationLoader));
        CHECK(loaders.LoaderForClass(*original) == loaders.BootstrapLoader());
        // A bare linker VM cannot run the ROM PathClassLoader constructor; check the defining role.
        CHECK(linker.ClassHeader(child).defining_loader == kApplicationLoader);
        CHECK(model.ClassObject(linker.ResolveDescriptor("Lshared/ParentOwned;")) == model.ClassObject(*original));
        CHECK(linker.Class(*original).clinit_state == ClinitState::uninitialized);
        for (const auto& [name, expected] : std::array<std::pair<const char*, int>, 5>{{{"readParent", 42},
                                                                                        {"readField", 42},
                                                                                        {"readObserver", 0},
                                                                                        {"readIntrinsic", 71},
                                                                                        {"useInterface", 7}}}) {
            const auto method = linker.FindDirectMethod(linker.ResolveDescriptor("Lshared/Caller;"), name, "()I");
            REQUIRE(method.has_value());
            const auto result = vm.Call(*method, {});
            REQUIRE_FALSE(result.exception.IsValid());
            CHECK(result.value.AsInt() == expected);
        }
        CHECK(linker.Class(*original).clinit_state == ClinitState::initialized);
        const auto fields = vm.Reflection().DeclaredFields(*original);
        REQUIRE(fields.size() == 1);
        CHECK(linker.Field(fields[0].field).name == "seed");
        const auto methods = vm.Reflection().DeclaredMethods(*original);
        REQUIRE(methods.size() == 1);
        CHECK(linker.Method(methods[0].method).name == "answer");
    }
}

TEST_CASE("ClassLoader parent-first registration also accepts identical boot and app definitions") {
    DexClassLinker linker;
    linker.RegisterIntrinsics(ParentFirstCatalog());
    ogplay::test::RegisterBootDex(linker);
    const auto bytes = ReadFixture("parent_first_boot.dex");
    const auto boot = linker.RegisterBootDex(bytes);
    const auto original = linker.FindClass("Lshared/ParentOwned;");
    REQUIRE(original.has_value());
    linker.RegisterDex(bytes);
    linker.Link();
    CHECK(linker.FindClass("Lshared/ParentOwned;") == original);
    CHECK(linker.Class(*original).dex_unit == boot);
    CHECK(linker.Class(*original).defining_loader == kBootstrapLoader);
}

TEST_CASE("ClassLoader parent-first registration still rejects malformed duplicate class definitions") {
    const auto bytes = ReadFixture("parent_first_boot.dex");
    const auto image = ogplay::loader::ParseDex(bytes);
    REQUIRE(image.classes.size() >= 2);
    auto invalid = bytes;
    const auto offset = image.header.class_defs_offset;
    std::copy_n(invalid.begin() + offset, 4, invalid.begin() + offset + 32);
    for (const bool boot : {false, true}) {
        DexClassLinker linker;
        linker.RegisterIntrinsics(ParentFirstCatalog());
        if (!boot) linker.RegisterBootDex(bytes);
        try {
            if (boot)
                linker.RegisterBootDex(invalid);
            else
                linker.RegisterDex(invalid);
            FAIL("duplicate class_def must fail even if a parent definition exists");
        } catch (const ogplay::loader::DexError& error) {
            CHECK(error.Reason() == ogplay::loader::DexErrorReason::invalid_class_def);
            CHECK(error.Offset() == offset + 32);
        }
    }
}

TEST_CASE("WU7-3 ClassLoader default assertion setter is an API19 no-op") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        LoaderVm vm(backend);
        const auto loader =
            Ref(vm.Static("Ljava/lang/ClassLoader;", "getSystemClassLoader", "()Ljava/lang/ClassLoader;"));
        const auto type = Ref(vm.Static("Ljava/lang/Class;", "forName", "(Ljava/lang/String;)Ljava/lang/Class;",
                                        {VmValue::Ref(vm.String("java.lang.String"))}));
        for (const auto enabled : {1, 0}) {
            const auto result = vm.Virtual(loader, "setDefaultAssertionStatus", "(Z)V", {VmValue::Int(enabled)});
            REQUIRE_FALSE(result.exception.IsValid());
            const auto status = vm.Virtual(type, "desiredAssertionStatus", "()Z");
            REQUIRE_FALSE(status.exception.IsValid());
            CHECK(status.value.AsInt() == 0);
        }
    }
}

TEST_CASE("ADR-0153 JNI pending enters class initialization and becomes its failure") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        for (const auto* descriptor : {"Ljava/lang/RuntimeException;", "Ljava/lang/LinkageError;"}) {
            LoaderVm vm(backend);
            auto original = vm.interpreter.MakeThrowable(descriptor, "pending-clinit");
            const auto root = vm.interpreter.ProtectReferences(std::array{original});
            // Allocation/constructor invocation need not initialize the class.
            const auto exception_class = vm.linker.ResolveDescriptor(descriptor);
            REQUIRE_FALSE(vm.interpreter.EnsureClassInitialized(exception_class).exception.IsValid());
            REQUIRE_FALSE(
                vm.interpreter
                    .EnsureClassInitialized(vm.linker.ResolveDescriptor("Ljava/lang/ExceptionInInitializerError;"))
                    .exception.IsValid());
            bool initialized_called = false;
            vm.interpreter.SetClassInitializationPendingSource([&]() -> VmObjectRef {
                initialized_called = true;
                return original;
            });
            CHECK_FALSE(vm.interpreter.EnsureClassInitialized(exception_class).exception.IsValid());
            CHECK_FALSE(initialized_called);
            const auto target = vm.linker.ResolveDescriptor("LClinitUser;");
            REQUIRE(vm.linker.Class(target).clinit_state == ClinitState::uninitialized);
            bool transferred = false;
            vm.interpreter.SetClassInitializationPendingSource([&]() -> VmObjectRef {
                if (transferred) return VmObjectRef{};
                transferred = true;
                return original;
            });
            const auto outcome = vm.interpreter.EnsureClassInitialized(target);
            REQUIRE(outcome.exception.IsValid());
            CHECK(transferred);
            CHECK(vm.linker.Class(target).clinit_state == ClinitState::failed);
            if (std::string_view(descriptor) == "Ljava/lang/LinkageError;") {
                CHECK(outcome.exception == original);
            } else {
                CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/ExceptionInInitializerError;");
                CHECK(vm.interpreter.ThrowableCause(outcome.exception) == original);
            }
            vm.interpreter.SetClassInitializationPendingSource({});
        }
    }
}
