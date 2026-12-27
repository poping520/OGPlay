#include <cerrno>
#include "../dexvm/boot_dex.h"
#include "../dexvm/tls_fixtures.h"
#include "native_library_fixture.h"
#include "resources_test_support.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include "ogplay/hal/clock.h"
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <doctest/doctest.h>

namespace ogplay::runtime::dexvm {
struct ConscryptResourceTestAccess {
    static std::size_t HeapVisits(const JavaObjectModel& model) { return model.live_object_visits_; }
};
}  // namespace ogplay::runtime::dexvm

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#undef CreateDirectory
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/gles/angle_backend.h"
#include "ogplay/loader/apk.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/network_runtime.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/net/guest_network.h"
#include "host_network_fixture.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/session/android_app_process.h"
#include "interpreter_backends.h"

namespace {

using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;
using ogplay::session::AndroidAppProcess;
using ogplay::session::AndroidAppProcessRequest;
using ogplay::test::InstallCaPack;
using ogplay::test::ReadTlsFixture;

#ifdef _WIN32
using HostSocket = SOCKET;
constexpr HostSocket kInvalidSocket = INVALID_SOCKET;
#else
using HostSocket = int;
constexpr HostSocket kInvalidSocket = -1;
#endif

// Winsock send/recv take an int length; POSIX takes size_t.
#ifdef _WIN32
using SocketLength = int;
#else
using SocketLength = std::size_t;
#endif

[[nodiscard]] std::vector<std::uint8_t> ReadDexFixture(const std::string& name) {
    const std::string path = std::string(OGPLAY_DEXVM_FIXTURE_DIR) + "/" + name;
    std::ifstream stream(path, std::ios::binary);
    REQUIRE_MESSAGE(stream.good(), path);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::vector<std::byte> ReadPayloadBytes(const std::string& relative) {
    std::ifstream stream(std::string(OGPLAY_SOURCE_DIR) + "/data/android/19/" + relative, std::ios::binary);
    REQUIRE_MESSAGE(stream.good(), relative);
    const std::vector<char> raw{std::istreambuf_iterator<char>(stream), {}};
    std::vector<std::byte> result(raw.size());
    std::memcpy(result.data(), raw.data(), raw.size());
    return result;
}

[[nodiscard]] ogplay::loader::AndroidManifestFacts AppManifest() {
    ogplay::loader::AndroidManifestFacts manifest;
    manifest.package = "fixture";
    manifest.version_code = 1;
    manifest.target_sdk = 19;
    manifest.application_class = "android.app.Application";
    manifest.activity_components.push_back({ogplay::loader::AndroidManifestComponentKind::activity,
                                            "fixture.MainActivity",
                                            std::nullopt,
                                            true,
                                            {{{"android.intent.action.MAIN"}, {"android.intent.category.LAUNCHER"}}}});
    return manifest;
}

struct OracleServer final {
    OracleServer(const std::string& cert, const std::string& key, const std::string& client_ca = {},
                 bool require_sni = true) {
        const auto root = std::filesystem::path(OGPLAY_SOURCE_DIR);
        const auto script = root / "tests/fixtures/tls/loopback_https.py";
#ifdef _WIN32
        const std::string python = "python";
#else
        const std::string python = "python3";
#endif
        std::string command = python + " \"" + script.string() + "\" --cert \"" +
                              (root / "tests/fixtures/tls" / cert).string() + "\" --key \"" +
                              (root / "tests/fixtures/tls" / key).string() + "\"";
        if (!require_sni) command += " --allow-no-sni";
        if (!client_ca.empty()) {
            command += " --client-ca \"" + (root / "tests/fixtures/tls" / client_ca).string() + "\"";
        }
#ifdef _WIN32
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        HANDLE write{};
        REQUIRE(CreatePipe(&stdout_read_, &write, &attributes, 0));
        REQUIRE(SetHandleInformation(stdout_read_, HANDLE_FLAG_INHERIT, 0));
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = write;
        startup.hStdError = write;
        PROCESS_INFORMATION info{};
        std::vector<char> mutable_command(command.begin(), command.end());
        mutable_command.push_back('\0');
        REQUIRE(CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                               nullptr, &startup, &info));
        CloseHandle(write);
        CloseHandle(info.hThread);
        process_ = info.hProcess;
        char buffer[64]{};
        DWORD read{};
        std::string line;
        while (line.find("PORT=") == std::string::npos) {
            REQUIRE(ReadFile(stdout_read_, buffer, sizeof(buffer) - 1, &read, nullptr));
            buffer[read] = 0;
            line.append(buffer, read);
            REQUIRE(line.size() < 256);
        }
        const auto marker = line.find("PORT=");
        port_ = static_cast<std::uint16_t>(std::stoi(line.substr(marker + 5)));
#else
        int output[2]{};
        REQUIRE(pipe(output) == 0);
        const auto exec_command = "exec " + command;
        child_pid_ = fork();
        REQUIRE(child_pid_ >= 0);
        if (child_pid_ == 0) {
            dup2(output[1], STDOUT_FILENO);
            close(output[0]);
            close(output[1]);
            execl("/bin/sh", "sh", "-c", exec_command.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        close(output[1]);
        pipe_ = fdopen(output[0], "r");
        REQUIRE(pipe_ != nullptr);
        char line[64]{};
        REQUIRE(fgets(line, sizeof(line), pipe_) != nullptr);
        REQUIRE(std::strncmp(line, "PORT=", 5) == 0);
        port_ = static_cast<std::uint16_t>(std::atoi(line + 5));
#endif
        REQUIRE(port_ != 0);
    }

    ~OracleServer() {
#ifdef _WIN32
        if (process_ != nullptr) {
            TerminateProcess(process_, 0);
            WaitForSingleObject(process_, 5000);
            CloseHandle(process_);
        }
        if (stdout_read_ != nullptr) CloseHandle(stdout_read_);
#else
        if (child_pid_ > 0) {
            kill(child_pid_, SIGTERM);
            while (waitpid(child_pid_, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
        if (pipe_ != nullptr) fclose(pipe_);
#endif
    }

    [[nodiscard]] std::uint16_t Port() const { return port_; }

private:
    std::uint16_t port_{};
#ifdef _WIN32
    HANDLE process_{};
    HANDLE stdout_read_{};
#else
    FILE* pipe_{};
    pid_t child_pid_{};
#endif
};

struct TlsApp final {
    VirtualFileSystem filesystem;
    std::shared_ptr<DexVmAndroidContext> context{std::make_shared<DexVmAndroidContext>()};
    ogplay::base::CapabilityLedger ledger;
    ogplay::base::Logger logger;
    std::vector<std::vector<std::byte>> contents;
    std::vector<BionicModuleSource> libraries;
    ogplay::test::native_library::MainThreadActions main;
    std::unique_ptr<AndroidAppProcess> app;

    // The online egress is injected; null keeps the device offline. TLS always
    // runs through ROM Conscrypt and the host engine.
    explicit TlsApp(ogplay::hal::HostNetwork* network = nullptr,
                    const InterpreterBackend backend = InterpreterBackend::threaded) {
        InstallCaPack(filesystem);
        for (const auto name : {"libc.so", "libm.so", "libdl.so", "libstdc++.so", "libcrypto.so", "libssl.so"}) {
            contents.push_back(ReadPayloadBytes(std::string("lib/") + name));
            libraries.push_back({name, contents.back()});
        }
        const std::array entries{std::pair{std::string("fixture"), std::vector<std::byte>{}}};
        context->apk_bytes = ogplay::test::OwnedMapping(ogplay::test::resources::Zip(entries));
        AndroidAppProcessRequest request;
        request.manifest = AppManifest();
        request.system_libraries = libraries;
        request.dex_bytes = ReadDexFixture("cipher.dex");
        ogplay::test::native_library::MountTestSystemPayload(filesystem);
        request.boot_dex_files = ogplay::test::ReadBootDex();
        request.context = context;
        request.dexvm.interpreter.backend = backend;
        request.surface_width = 64;
        request.surface_height = 36;
        request.maximum_ticks_per_call = UINT64_C(100000000);
#if defined(_WIN32)
        request.backend = {ogplay::gles::AngleRenderer::d3d11, ogplay::gles::AngleDevice::hardware};
#elif defined(__APPLE__)
        request.backend = {ogplay::gles::AngleRenderer::metal, ogplay::gles::AngleDevice::hardware};
#else
        request.backend = {ogplay::gles::AngleRenderer::vulkan, ogplay::gles::AngleDevice::hardware};
#endif
        request.filesystem = &filesystem;
        request.ledger = &ledger;
        request.logger = &logger;
        request.platform.network_mode = network != nullptr ? ogplay::runtime::net::NetworkMode::online
                                                           : ogplay::runtime::net::NetworkMode::disabled;
        request.platform.host_network = network;
        ogplay::test::BindBootDexArchive(*context);
        main.Install(request);
        app = AndroidAppProcess::Create(std::move(request));
        app->StartApplication();
    }

    void Run(const std::function<void()>& action) { main.Run(*app, action); }

    Interpreter& Vm() { return app->DexVm().Vm(); }

    DexClassLinker& Linker() { return Vm().Linker(); }

    VmValue Direct(const char* owner, const char* name, const char* desc, std::vector<VmValue> args = {}) {
        auto type = Linker().FindClass(owner);
        REQUIRE(type.has_value());
        auto method = Linker().FindDirectMethod(*type, name, desc);
        REQUIRE_MESSAGE(method.has_value(), name);
        auto result = Vm().Call(*method, args);
        REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
        return result.value;
    }

    VmCallOutcome DirectResult(const char* owner, const char* name, const char* desc, std::vector<VmValue> args = {}) {
        auto type = Linker().FindClass(owner);
        REQUIRE(type.has_value());
        auto method = Linker().FindDirectMethod(*type, name, desc);
        REQUIRE_MESSAGE(method.has_value(), name);
        return Vm().Call(*method, args);
    }

    VmValue Invoke(VmObjectRef obj, const char* name, const char* desc, std::vector<VmValue> args = {}) {
        auto result = InvokeResult(obj, name, desc, std::move(args));
        REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
        return result.value;
    }

    VmCallOutcome InvokeResult(VmObjectRef obj, const char* name, const char* desc, std::vector<VmValue> args = {}) {
        auto type = Vm().Model().ObjectClass(obj);
        auto slot = Linker().FindVtableIndex(type, name, desc);
        REQUIRE_MESSAGE(slot.has_value(), name);
        args.insert(args.begin(), VmValue::Ref(obj));
        return Vm().Call(Linker().Class(type).vtable[*slot], args);
    }

    VmObjectRef Bytes(const std::vector<std::byte>& data) {
        auto array = Vm().Model().NewPrimitiveArray(Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte,
                                                    static_cast<JniSize>(data.size()));
        Vm().Model().WriteByteRegion(array, 0, data);
        return array;
    }

    VmObjectRef Certificate(const std::string_view fixture) {
        const auto der = ReadTlsFixture(fixture);
        auto encoded = Bytes(der);
        auto stream = Vm().NewIntrinsicInstance("Ljava/io/ByteArrayInputStream;");
        auto roots = Vm().ProtectReferences(std::array{encoded, stream});
        Direct("Ljava/io/ByteArrayInputStream;", "<init>", "([B)V", {VmValue::Ref(stream), VmValue::Ref(encoded)});
        auto factory = Direct("Ljava/security/cert/CertificateFactory;", "getInstance",
                              "(Ljava/lang/String;)Ljava/security/cert/CertificateFactory;",
                              {VmValue::Ref(Vm().NewStringUtf8("X.509"))})
                           .ref;
        const auto factory_roots = Vm().ProtectReferences(std::array{factory});
        return Invoke(factory, "generateCertificate", "(Ljava/io/InputStream;)Ljava/security/cert/Certificate;",
                      {VmValue::Ref(stream)})
            .ref;
    }

    VmObjectRef CertArray(std::initializer_list<std::string_view> fixtures) {
        auto array = Vm().Model().NewObjectArray(Linker().ResolveDescriptor("[Ljava/security/cert/X509Certificate;"),
                                                 Linker().ResolveDescriptor("Ljava/security/cert/X509Certificate;"),
                                                 static_cast<JniSize>(fixtures.size()));
        const auto roots = Vm().ProtectReferences(std::array{array});
        JniSize index{};
        for (const auto fixture : fixtures) {
            Vm().Model().SetObjectElement(array, index++, Certificate(fixture));
        }
        return array;
    }

    void EnableTls12(VmObjectRef socket) {
        auto protocols = Vm().Model().NewObjectArray(Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                     Linker().ResolveDescriptor("Ljava/lang/String;"), 1);
        Vm().Model().SetObjectElement(protocols, 0, Vm().NewStringUtf8("TLSv1.2"));
        Invoke(socket, "setEnabledProtocols", "([Ljava/lang/String;)V", {VmValue::Ref(protocols)});
    }

    VmObjectRef TrustedManagers() {
        auto manager = TrustManager({"ca.der"});
        const auto roots = Vm().ProtectReferences(std::array{manager});
        auto array = Vm().Model().NewObjectArray(Linker().ResolveDescriptor("[Ljavax/net/ssl/TrustManager;"),
                                                 Linker().ResolveDescriptor("Ljavax/net/ssl/TrustManager;"), 1);
        Vm().Model().SetObjectElement(array, 0, manager);
        return array;
    }

    VmObjectRef TrustManager(std::initializer_list<std::string_view> anchors) {
        auto store = Direct("Ljava/security/KeyStore;", "getInstance", "(Ljava/lang/String;)Ljava/security/KeyStore;",
                            {VmValue::Ref(Vm().NewStringUtf8("BKS"))})
                         .ref;
        const auto roots = Vm().ProtectReferences(std::array{store});
        Invoke(store, "load", "(Ljava/io/InputStream;[C)V", {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
        int index{};
        for (const auto fixture : anchors) {
            Invoke(
                store, "setCertificateEntry", "(Ljava/lang/String;Ljava/security/cert/Certificate;)V",
                {VmValue::Ref(Vm().NewStringUtf8("ca" + std::to_string(index++))), VmValue::Ref(Certificate(fixture))});
        }
        auto factory = Direct("Ljavax/net/ssl/TrustManagerFactory;", "getInstance",
                              "(Ljava/lang/String;)Ljavax/net/ssl/TrustManagerFactory;",
                              {VmValue::Ref(Vm().NewStringUtf8("PKIX"))})
                           .ref;
        Invoke(factory, "init", "(Ljava/security/KeyStore;)V", {VmValue::Ref(store)});
        auto managers = Invoke(factory, "getTrustManagers", "()[Ljavax/net/ssl/TrustManager;").ref;
        return Vm().Model().GetObjectElement(managers, 0);
    }
};

[[nodiscard]] std::vector<std::byte> PackTlsCerts(std::initializer_list<std::string_view> fixtures) {
    std::vector<std::byte> out;
    const auto put_i32 = [&](int value) {
        out.push_back(static_cast<std::byte>(value));
        out.push_back(static_cast<std::byte>(value >> 8));
        out.push_back(static_cast<std::byte>(value >> 16));
        out.push_back(static_cast<std::byte>(value >> 24));
    };
    put_i32(static_cast<int>(fixtures.size()));
    for (const auto fixture : fixtures) {
        const auto der = ReadTlsFixture(fixture);
        put_i32(static_cast<int>(der.size()));
        out.insert(out.end(), der.begin(), der.end());
    }
    return out;
}

void CheckBytes(TlsApp& app, VmObjectRef array, const std::vector<std::byte>& expected) {
    REQUIRE(app.Vm().Model().ArrayLength(array) == static_cast<JniSize>(expected.size()));
    CHECK(app.Vm().Model().ReadByteRegion(array, 0, static_cast<JniSize>(expected.size())) == expected);
}

[[nodiscard]] VmObjectRef RefField(TlsApp& app, VmObjectRef object, const char* name, const char* descriptor) {
    const auto field = app.Linker().FindFieldRecursive(app.Vm().Model().ObjectClass(object), name, descriptor);
    REQUIRE(field.has_value());
    const auto& linked = app.Linker().Field(*field);
    REQUIRE(linked.is_ref);
    const auto slots = app.Vm().Model().InstanceSlots(object);
    REQUIRE(linked.slot < slots.size());
    return VmObjectRef(slots[linked.slot].bits);
}

void ExpectCheckFailure(TlsApp& app, VmObjectRef manager, VmObjectRef chain, const char* auth, const char* exception) {
    const auto roots = app.Vm().ProtectReferences(std::array{manager, chain});
    std::string fixture = "unknown";
    if (app.Vm().Model().ArrayLength(chain) > 0) {
        const auto cert = app.Vm().Model().GetObjectElement(chain, 0);
        const auto cert_roots = app.Vm().ProtectReferences(std::array{cert});
        const auto encoded = app.Invoke(cert, "getEncoded", "()[B").ref;
        const auto bytes = app.Vm().Model().ReadByteRegion(encoded, 0, app.Vm().Model().ArrayLength(encoded));
        for (const auto name : {"untrusted.der", "expired.der", "notyet.der", "non-ca-leaf.der", "pathlen-leaf.der",
                                "wrong-eku.der", "nc-leaf.der", "unknown-critical.der", "server.der"}) {
            if (bytes == ReadTlsFixture(name)) fixture = name;
        }
    }
    CAPTURE(fixture);
    const auto auth_string = app.Vm().NewStringUtf8(auth);
    const auto auth_roots = app.Vm().ProtectReferences(std::array{auth_string});
    auto result =
        app.InvokeResult(manager, "checkServerTrusted", "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                         {VmValue::Ref(chain), VmValue::Ref(auth_string)});
    REQUIRE(result.exception.IsValid());
    CHECK(app.Linker().Class(result.exception_class).descriptor == exception);
}

}  // namespace

TEST_CASE("TLS-01 path validation uses host libcrypto") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(static_cast<int>(backend));
        TlsApp app(nullptr, backend);
        app.Run([&] {
            {
                auto leaf = app.Bytes(ReadTlsFixture("server.der"));
                auto extras = app.Bytes(PackTlsCerts({}));
                auto anchors = app.Bytes(PackTlsCerts({"ca.der"}));
                const auto roots = app.Vm().ProtectReferences(std::array{leaf, extras, anchors});
                const auto verified =
                    app.DirectResult("Lorg/ogplay/security/NativeTrust;", "verifyPath", "([B[B[BLjava/lang/String;)Z",
                                     {VmValue::Ref(leaf), VmValue::Ref(extras), VmValue::Ref(anchors),
                                      VmValue::Ref(app.Vm().NewStringUtf8("SERVER"))});
                REQUIRE_MESSAGE(!verified.exception.IsValid(), verified.exception_message);
            }
            {
                auto leaf = app.Certificate("server.der");
                auto leaf_roots = app.Vm().ProtectReferences(std::array{leaf});
                auto ca = app.Certificate("ca.der");
                const auto ca_roots = app.Vm().ProtectReferences(std::array{ca});
                CheckBytes(app, app.Invoke(leaf, "getEncoded", "()[B").ref, ReadTlsFixture("server.der"));
                CheckBytes(app, app.Invoke(ca, "getEncoded", "()[B").ref, ReadTlsFixture("ca.der"));
            }
            auto trusted = app.TrustManager({"ca.der"});
            auto trust_roots = app.Vm().ProtectReferences(std::array{trusted});
            auto packed_anchors = RefField(app, trusted, "packedAnchors", "[B");
            const auto packed_anchor_roots = app.Vm().ProtectReferences(std::array{packed_anchors});
            CheckBytes(app, packed_anchors, PackTlsCerts({"ca.der"}));
            auto accepted = app.Invoke(trusted, "getAcceptedIssuers", "()[Ljava/security/cert/X509Certificate;").ref;
            const auto accepted_roots = app.Vm().ProtectReferences(std::array{accepted});
            REQUIRE(app.Vm().Model().ArrayLength(accepted) == 1);
            auto issuer_cert = app.Vm().Model().GetObjectElement(accepted, 0);
            const auto issuer_roots = app.Vm().ProtectReferences(std::array{issuer_cert});
            CheckBytes(app, app.Invoke(issuer_cert, "getEncoded", "()[B").ref, ReadTlsFixture("ca.der"));
            CheckBytes(app,
                       app.Direct("Lorg/ogplay/security/NativeTrust;", "encodedCopy",
                                  "(Ljava/security/cert/X509Certificate;)[B", {VmValue::Ref(issuer_cert)})
                           .ref,
                       ReadTlsFixture("ca.der"));
            CheckBytes(app,
                       app.Direct("Lorg/ogplay/security/X509TrustManagerImpl;", "copyEncoded",
                                  "(Ljava/security/cert/X509Certificate;)[B", {VmValue::Ref(issuer_cert)})
                           .ref,
                       ReadTlsFixture("ca.der"));
            CheckBytes(app,
                       app.Direct("Lorg/ogplay/security/X509TrustManagerImpl;", "packCertificates",
                                  "([Ljava/security/cert/X509Certificate;)[B", {VmValue::Ref(accepted)})
                           .ref,
                       PackTlsCerts({"ca.der"}));
            auto chain = app.CertArray({"server.der"});
            const auto chain_roots = app.Vm().ProtectReferences(std::array{chain});
            auto chain_leaf = app.Vm().Model().GetObjectElement(chain, 0);
            const auto chain_leaf_roots = app.Vm().ProtectReferences(std::array{chain_leaf});
            CheckBytes(app, app.Invoke(chain_leaf, "getEncoded", "()[B").ref, ReadTlsFixture("server.der"));
            CheckBytes(app,
                       app.Direct("Lorg/ogplay/security/NativeTrust;", "encodedCopy",
                                  "(Ljava/security/cert/X509Certificate;)[B", {VmValue::Ref(chain_leaf)})
                           .ref,
                       ReadTlsFixture("server.der"));
            app.Invoke(trusted, "checkServerTrusted", "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                       {VmValue::Ref(chain), VmValue::Ref(app.Vm().NewStringUtf8("RSA"))});
            CheckBytes(app, RefField(app, trusted, "packedAnchors", "[B"), PackTlsCerts({"ca.der"}));
            auto accepted_after_decode =
                app.Invoke(trusted, "getAcceptedIssuers", "()[Ljava/security/cert/X509Certificate;").ref;
            const auto accepted_after_decode_roots = app.Vm().ProtectReferences(std::array{accepted_after_decode});
            auto issuer_after_decode = app.Vm().Model().GetObjectElement(accepted_after_decode, 0);
            const auto issuer_after_decode_roots = app.Vm().ProtectReferences(std::array{issuer_after_decode});
            CheckBytes(app, app.Invoke(issuer_after_decode, "getEncoded", "()[B").ref, ReadTlsFixture("ca.der"));
            auto trusted_leaf_chain = app.CertArray({"trusted-leaf.der"});
            const auto trusted_leaf_chain_roots = app.Vm().ProtectReferences(std::array{trusted_leaf_chain});
            CheckBytes(app, RefField(app, trusted, "packedAnchors", "[B"), PackTlsCerts({"ca.der"}));
            app.Invoke(trusted, "checkServerTrusted", "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                       {VmValue::Ref(trusted_leaf_chain), VmValue::Ref(app.Vm().NewStringUtf8("RSA"))});
            auto leaf_trusted = app.TrustManager({"trusted-leaf.der"});
            const auto leaf_trusted_roots = app.Vm().ProtectReferences(std::array{leaf_trusted});
            auto leaf_trusted_chain = app.CertArray({"trusted-leaf.der"});
            const auto leaf_trusted_chain_roots = app.Vm().ProtectReferences(std::array{leaf_trusted_chain});
            app.Invoke(leaf_trusted, "checkServerTrusted", "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                       {VmValue::Ref(leaf_trusted_chain), VmValue::Ref(app.Vm().NewStringUtf8("RSA"))});
            auto empty = app.Vm().Model().NewObjectArray(
                app.Linker().ResolveDescriptor("[Ljava/security/cert/X509Certificate;"),
                app.Linker().ResolveDescriptor("Ljava/security/cert/X509Certificate;"), 0);
            const auto empty_roots = app.Vm().ProtectReferences(std::array{empty});
            auto empty_args = app.InvokeResult(trusted, "checkServerTrusted",
                                               "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                                               {VmValue::Ref(empty), VmValue::Ref(app.Vm().NewStringUtf8("RSA"))});
            REQUIRE(empty_args.exception.IsValid());
            CHECK(app.Linker().Class(empty_args.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
            ExpectCheckFailure(app, trusted, app.CertArray({"untrusted.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            ExpectCheckFailure(app, trusted, app.CertArray({"expired.der"}), "RSA",
                               "Ljava/security/cert/CertificateExpiredException;");
            ExpectCheckFailure(app, trusted, app.CertArray({"notyet.der"}), "RSA",
                               "Ljava/security/cert/CertificateNotYetValidException;");
            ExpectCheckFailure(app, trusted, app.CertArray({"non-ca-leaf.der", "non-ca.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            auto pathlen_manager = app.TrustManager({"pathlen-ca.der"});
            const auto pathlen_manager_roots = app.Vm().ProtectReferences(std::array{pathlen_manager});
            ExpectCheckFailure(app, pathlen_manager,
                               app.CertArray({"pathlen-leaf.der", "pathlen-bridge.der", "pathlen-mid.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            ExpectCheckFailure(app, trusted, app.CertArray({"wrong-eku.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            auto nc_manager = app.TrustManager({"nc-ca.der"});
            const auto nc_manager_roots = app.Vm().ProtectReferences(std::array{nc_manager});
            ExpectCheckFailure(app, nc_manager, app.CertArray({"nc-leaf.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            ExpectCheckFailure(app, trusted, app.CertArray({"unknown-critical.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            auto same_subject_manager = app.TrustManager({"same-subject-ca.der"});
            const auto same_subject_manager_roots = app.Vm().ProtectReferences(std::array{same_subject_manager});
            ExpectCheckFailure(app, same_subject_manager, app.CertArray({"server.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            auto cross_chain = app.CertArray({"cross-leaf.der", "cross-mid.der"});
            const auto cross_chain_roots = app.Vm().ProtectReferences(std::array{cross_chain});
            for (JniSize i = 0; i < 2; ++i) {
                const auto cert = app.Vm().Model().GetObjectElement(cross_chain, i);
                CheckBytes(app,
                           app.Direct("Lorg/ogplay/security/NativeTrust;", "encodedCopy",
                                      "(Ljava/security/cert/X509Certificate;)[B", {VmValue::Ref(cert)})
                               .ref,
                           ReadTlsFixture(i == 0 ? "cross-leaf.der" : "cross-mid.der"));
            }
            app.Invoke(trusted, "checkServerTrusted", "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                       {VmValue::Ref(cross_chain), VmValue::Ref(app.Vm().NewStringUtf8("RSA"))});
            auto empty_store = app.TrustManager({});
            const auto empty_store_roots = app.Vm().ProtectReferences(std::array{empty_store});
            ExpectCheckFailure(app, empty_store, app.CertArray({"server.der"}), "RSA",
                               "Ljava/security/cert/CertificateException;");
            auto default_factory = app.Direct("Ljavax/net/ssl/TrustManagerFactory;", "getInstance",
                                              "(Ljava/lang/String;)Ljavax/net/ssl/TrustManagerFactory;",
                                              {VmValue::Ref(app.Vm().NewStringUtf8("PKIX"))})
                                       .ref;
            const auto default_factory_roots = app.Vm().ProtectReferences(std::array{default_factory});
            app.Invoke(default_factory, "init", "(Ljava/security/KeyStore;)V", {VmValue::Ref(VmObjectRef{})});
            auto default_managers =
                app.Invoke(default_factory, "getTrustManagers", "()[Ljavax/net/ssl/TrustManager;").ref;
            const auto default_managers_roots = app.Vm().ProtectReferences(std::array{default_managers});
            auto default_manager = app.Vm().Model().GetObjectElement(default_managers, 0);
            const auto default_manager_roots = app.Vm().ProtectReferences(std::array{default_manager});
            auto issuers =
                app.Invoke(default_manager, "getAcceptedIssuers", "()[Ljava/security/cert/X509Certificate;").ref;
            const auto issuers_roots = app.Vm().ProtectReferences(std::array{issuers});
            REQUIRE(app.Vm().Model().ArrayLength(issuers) == 1);
            app.Vm().Model().SetObjectElement(issuers, 0, VmObjectRef{});
            auto issuers_again =
                app.Invoke(default_manager, "getAcceptedIssuers", "()[Ljava/security/cert/X509Certificate;").ref;
            const auto issuers_again_roots = app.Vm().ProtectReferences(std::array{issuers_again});
            CHECK(app.Vm().Model().GetObjectElement(issuers_again, 0).IsValid());
            auto default_chain = app.CertArray({"server.der"});
            const auto default_chain_roots = app.Vm().ProtectReferences(std::array{default_chain});
            ExpectCheckFailure(app, default_manager, default_chain, "RSA", "Ljava/security/cert/CertificateException;");
            auto android_store =
                app.Direct("Ljava/security/KeyStore;", "getInstance", "(Ljava/lang/String;)Ljava/security/KeyStore;",
                           {VmValue::Ref(app.Vm().NewStringUtf8("AndroidCAStore"))})
                    .ref;
            const auto android_store_roots = app.Vm().ProtectReferences(std::array{android_store});
            app.Invoke(android_store, "load", "(Ljava/io/InputStream;[C)V",
                       {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
            CHECK(app.Invoke(android_store, "size", "()I").AsInt() == 1);
            auto write_cert = app.Certificate("ca.der");
            const auto write_cert_roots = app.Vm().ProtectReferences(std::array{write_cert});
            auto write = app.InvokeResult(
                android_store, "setCertificateEntry", "(Ljava/lang/String;Ljava/security/cert/Certificate;)V",
                {VmValue::Ref(app.Vm().NewStringUtf8("user:test")), VmValue::Ref(write_cert)});
            REQUIRE(write.exception.IsValid());
            CHECK(app.Linker().Class(write.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
            auto auth_chain = app.CertArray({"server.der"});
            const auto auth_chain_roots = app.Vm().ProtectReferences(std::array{auth_chain});
            auto auth = app.InvokeResult(trusted, "checkServerTrusted",
                                         "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                                         {VmValue::Ref(auth_chain), VmValue::Ref(app.Vm().NewStringUtf8("ECDSA"))});
            REQUIRE(auth.exception.IsValid());
            CHECK(app.Linker().Class(auth.exception_class).descriptor == "Ljava/security/cert/CertificateException;");
            const auto previous = app.context->UptimeMillis();
            // AndroidAppProcess wall clock is 1_400_000_000_000 + uptime_millis.
            // 714'380'800'000 yields 2037-01-01, after fixture notAfter 2036-12-31.
            app.context->uptime_nanos.store((714'380'800'000LL) * 1'000'000);
            auto expired_chain = app.CertArray({"server.der"});
            const auto expired_chain_roots = app.Vm().ProtectReferences(std::array{expired_chain});
            auto clocked = app.InvokeResult(trusted, "checkServerTrusted",
                                            "([Ljava/security/cert/X509Certificate;Ljava/lang/String;)V",
                                            {VmValue::Ref(expired_chain), VmValue::Ref(app.Vm().NewStringUtf8("RSA"))});
            app.context->uptime_nanos.store((previous) * 1'000'000);
            REQUIRE(clocked.exception.IsValid());
            CHECK(app.Linker().Class(clocked.exception_class).descriptor ==
                  "Ljava/security/cert/CertificateExpiredException;");
        });
    }
}

TEST_CASE("TLS-02 client handshake HTTPS layered autoClose") {
    OracleServer server("server.crt", "server.key");
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        TlsApp app(&transport, backend);
        app.Run([&] {
            auto context = app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance",
                                      "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                                      {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                               .ref;
            app.Invoke(context, "init",
                       "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;"
                       "Ljava/security/SecureRandom;)V",
                       {VmValue::Ref(VmObjectRef{}), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
            auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
            app.Direct("Ljavax/net/ssl/HttpsURLConnection;", "setDefaultSSLSocketFactory",
                       "(Ljavax/net/ssl/SSLSocketFactory;)V", {VmValue::Ref(factory)});
            auto suites = app.Invoke(factory, "getDefaultCipherSuites", "()[Ljava/lang/String;").ref;
            CHECK(app.Vm().Model().ArrayLength(suites) > 0);
            auto socket = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                     {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                              .ref;
            app.Invoke(socket, "setHostname", "(Ljava/lang/String;)V",
                       {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
            auto handshake = app.InvokeResult(socket, "startHandshake", "()V");
            REQUIRE_MESSAGE(!handshake.exception.IsValid(), handshake.exception_message);
            auto session = app.Invoke(socket, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
            CHECK(app.Vm().StringUtf8(app.Invoke(session, "getProtocol", "()Ljava/lang/String;").ref) == "TLSv1.2");
            CHECK(app.Vm().StringUtf8(app.Invoke(session, "getCipherSuite", "()Ljava/lang/String;").ref).find("TLS_") ==
                  0);
            auto session_id = app.Invoke(session, "getId", "()[B").ref;
            CHECK(app.Vm().Model().ArrayLength(session_id) > 4);
            CHECK(app.Vm().StringUtf8(app.Invoke(session, "getPeerHost", "()Ljava/lang/String;").ref) == "tls.test");
            auto peers = app.Invoke(session, "getPeerCertificates", "()[Ljava/security/cert/Certificate;").ref;
            CHECK(app.Vm().Model().ArrayLength(peers) >= 1);
            app.Invoke(socket, "close", "()V");

            auto url = app.Vm().NewIntrinsicInstance("Ljava/net/URL;");
            const auto spec = "https://tls.test:" + std::to_string(server.Port()) + "/";
            app.Direct("Ljava/net/URL;", "<init>", "(Ljava/lang/String;)V",
                       {VmValue::Ref(url), VmValue::Ref(app.Vm().NewStringUtf8(spec))});
            auto connection = app.Invoke(url, "openConnection", "()Ljava/net/URLConnection;").ref;
            CHECK(app.Linker().Class(app.Vm().Model().ObjectClass(connection)).descriptor ==
                  "Lcom/android/okhttp/internal/http/HttpsURLConnectionImpl;");
            auto opened_connect = app.InvokeResult(connection, "connect", "()V");
            REQUIRE_MESSAGE(!opened_connect.exception.IsValid(), opened_connect.exception_message);
            auto body_result = app.InvokeResult(connection, "getInputStream", "()Ljava/io/InputStream;");
            REQUIRE_MESSAGE(!body_result.exception.IsValid(), body_result.exception_message);
            auto code = app.InvokeResult(connection, "getResponseCode", "()I");
            REQUIRE_MESSAGE(!code.exception.IsValid(), code.exception_message);
            CHECK(code.value.AsInt() == 200);
            auto body = app.Invoke(connection, "getInputStream", "()Ljava/io/InputStream;").ref;
            auto bytes = app.Vm().NewIntrinsicInstance("Ljava/io/ByteArrayOutputStream;");
            app.Direct("Ljava/io/ByteArrayOutputStream;", "<init>", "()V", {VmValue::Ref(bytes)});
            std::array<std::byte, 16> scratch{};
            auto buffer = app.Bytes(std::vector<std::byte>(scratch.begin(), scratch.end()));
            int total{};
            while (true) {
                auto read = app.Invoke(body, "read", "([B)I", {VmValue::Ref(buffer)});
                if (read.AsInt() < 0) break;
                app.Invoke(bytes, "write", "([BII)V", {VmValue::Ref(buffer), VmValue::Int(0), read});
                total += read.AsInt();
                REQUIRE(total < 64);
            }
            auto payload = app.Invoke(bytes, "toByteArray", "()[B").ref;
            const auto text = app.Vm().Model().ReadByteRegion(payload, 0, app.Vm().Model().ArrayLength(payload));
            CHECK(std::string(reinterpret_cast<const char*>(text.data()), text.size()) == "tls-ok");
            app.Invoke(connection, "disconnect", "()V");

            auto raw = app.Vm().NewIntrinsicInstance("Ljava/net/Socket;");
            app.Direct(
                "Ljava/net/Socket;", "<init>", "(Ljava/lang/String;I)V",
                {VmValue::Ref(raw), VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())});
            auto layered =
                app.Invoke(factory, "createSocket", "(Ljava/net/Socket;Ljava/lang/String;IZ)Ljava/net/Socket;",
                           {VmValue::Ref(raw), VmValue::Ref(app.Vm().NewStringUtf8("tls.test")),
                            VmValue::Int(server.Port()), VmValue::Int(0)})
                    .ref;
            app.Invoke(layered, "close", "()V");
            auto closed = app.Invoke(raw, "isClosed", "()Z");
            CHECK(closed.AsInt() == 0);
            app.Invoke(raw, "close", "()V");
        });
    }
}

TEST_CASE("TLS-02 SSLContext init does not replace the HTTPS factory") {
    TlsApp app;
    app.Run([&] {
        auto defaults =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("Default"))})
                .ref;
        auto default_context =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getDefault", "()Ljavax/net/ssl/SSLContext;").ref;
        auto default_factory =
            app.Invoke(default_context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
        auto default_socket = app.Invoke(default_factory, "createSocket", "()Ljava/net/Socket;").ref;
        CHECK(app.Linker().Class(app.Vm().Model().ObjectClass(default_socket)).descriptor ==
              "Lcom/android/org/conscrypt/OpenSSLSocketImpl;");
        app.Invoke(default_socket, "close", "()V");
        auto original = app.Direct("Ljavax/net/ssl/HttpsURLConnection;", "getDefaultSSLSocketFactory",
                                   "()Ljavax/net/ssl/SSLSocketFactory;")
                            .ref;
        auto https_socket = app.Invoke(original, "createSocket", "()Ljava/net/Socket;").ref;
        CHECK(app.Linker().Class(app.Vm().Model().ObjectClass(https_socket)).descriptor ==
              "Lcom/android/org/conscrypt/OpenSSLSocketImpl;");
        app.Invoke(https_socket, "close", "()V");
        auto context =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                .ref;
        app.Invoke(context, "init",
                   "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;"
                   "Ljava/security/SecureRandom;)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
        auto after = app.Direct("Ljavax/net/ssl/HttpsURLConnection;", "getDefaultSSLSocketFactory",
                                "()Ljavax/net/ssl/SSLSocketFactory;")
                         .ref;
        CHECK(after.Value() == original.Value());
        auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
        CHECK(factory.Value() != original.Value());
        app.Direct("Ljavax/net/ssl/HttpsURLConnection;", "setDefaultSSLSocketFactory",
                   "(Ljavax/net/ssl/SSLSocketFactory;)V", {VmValue::Ref(factory)});
        auto created_default =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("Default"))})
                .ref;
        auto after_default = app.Direct("Ljavax/net/ssl/HttpsURLConnection;", "getDefaultSSLSocketFactory",
                                        "()Ljavax/net/ssl/SSLSocketFactory;")
                                 .ref;
        CHECK(after_default.Value() == factory.Value());
        auto url = app.Vm().NewIntrinsicInstance("Ljava/net/URL;");
        app.Direct("Ljava/net/URL;", "<init>", "(Ljava/lang/String;)V",
                   {VmValue::Ref(url), VmValue::Ref(app.Vm().NewStringUtf8("https://tls.test/"))});
        auto connection = app.InvokeResult(url, "openConnection", "()Ljava/net/URLConnection;");
        REQUIRE_FALSE(connection.exception.IsValid());
        REQUIRE(connection.value.ref.IsValid());
        auto failure = app.InvokeResult(connection.value.ref, "connect", "()V");
        REQUIRE(failure.exception.IsValid());
        CHECK(app.Linker().IsAssignable(app.Linker().ResolveDescriptor("Ljava/io/IOException;"),
                                        failure.exception_class));
        CHECK(failure.exception_message.find("Unable to resolve host") != std::string::npos);
        app.Invoke(connection.value.ref, "disconnect", "()V");
        app.Invoke(connection.value.ref, "disconnect", "()V");
        (void)defaults;
        (void)created_default;
    });
}

TEST_CASE("TLS-02 enabled protocols and SNI apply to the handshake") {
    OracleServer server("server.crt", "server.key");
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    TlsApp app(&transport);
    app.Run([&] {
        auto context =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                .ref;
        app.Invoke(context, "init",
                   "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;"
                   "Ljava/security/SecureRandom;)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
        auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
        auto tls1 = app.Invoke(factory, "createSocket", "()Ljava/net/Socket;").ref;
        auto v1 = app.Vm().Model().NewObjectArray(app.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                  app.Linker().ResolveDescriptor("Ljava/lang/String;"), 1);
        app.Vm().Model().SetObjectElement(v1, 0, app.Vm().NewStringUtf8("TLSv1"));
        app.Invoke(tls1, "setEnabledProtocols", "([Ljava/lang/String;)V", {VmValue::Ref(v1)});
        auto endpoint = app.Vm().NewIntrinsicInstance("Ljava/net/InetSocketAddress;");
        app.Direct(
            "Ljava/net/InetSocketAddress;", "<init>", "(Ljava/lang/String;I)V",
            {VmValue::Ref(endpoint), VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())});
        app.Invoke(tls1, "connect", "(Ljava/net/SocketAddress;)V", {VmValue::Ref(endpoint)});
        auto denied = app.InvokeResult(tls1, "startHandshake", "()V");
        REQUIRE(denied.exception.IsValid());
        app.Invoke(tls1, "close", "()V");

        auto limited = app.Invoke(factory, "createSocket", "()Ljava/net/Socket;").ref;
        auto three = app.Vm().Model().NewObjectArray(app.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                     app.Linker().ResolveDescriptor("Ljava/lang/String;"), 3);
        int index = 0;
        for (const auto* name : {"SSLv3", "TLSv1", "TLSv1.1"})
            app.Vm().Model().SetObjectElement(three, index++, app.Vm().NewStringUtf8(name));
        app.Invoke(limited, "setEnabledProtocols", "([Ljava/lang/String;)V", {VmValue::Ref(three)});
        app.Invoke(limited, "setHostname", "(Ljava/lang/String;)V", {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        app.Invoke(limited, "connect", "(Ljava/net/SocketAddress;)V", {VmValue::Ref(endpoint)});
        auto limited_handshake = app.InvokeResult(limited, "startHandshake", "()V");
        REQUIRE(limited_handshake.exception.IsValid());
        app.Invoke(limited, "close", "()V");

        auto created = app.Invoke(factory, "createSocket", "()Ljava/net/Socket;").ref;
        auto created_endpoint = app.Vm().NewIntrinsicInstance("Ljava/net/InetSocketAddress;");
        app.Direct("Ljava/net/InetSocketAddress;", "<init>", "(Ljava/lang/String;I)V",
                   {VmValue::Ref(created_endpoint), VmValue::Ref(app.Vm().NewStringUtf8("tls.test")),
                    VmValue::Int(server.Port())});
        app.Invoke(created, "connect", "(Ljava/net/SocketAddress;)V", {VmValue::Ref(created_endpoint)});
        app.Invoke(created, "setHostname", "(Ljava/lang/String;)V", {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        auto handshake = app.InvokeResult(created, "startHandshake", "()V");
        REQUIRE_MESSAGE(!handshake.exception.IsValid(), handshake.exception_message);
        auto session = app.Invoke(created, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
        CHECK(app.Vm().StringUtf8(app.Invoke(session, "getPeerHost", "()Ljava/lang/String;").ref) == "tls.test");
        CHECK(app.Vm().StringUtf8(app.Invoke(session, "getProtocol", "()Ljava/lang/String;").ref) == "TLSv1.2");
        app.Invoke(created, "close", "()V");
    });
}

TEST_CASE("TLS-02 session cache resumes and honors timeout") {
    OracleServer server("server.crt", "server.key");
    ogplay::test::host_network::RedirectHostNetwork transport(
        {"tls.test", "cache0.test", "cache1.test", "cache2.test"});
    TlsApp app(&transport);
    app.Run([&] {
        auto context =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                .ref;
        app.Invoke(context, "init",
                   "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;"
                   "Ljava/security/SecureRandom;)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
        auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
        auto first = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                         .ref;
        app.EnableTls12(first);
        app.Invoke(first, "setHostname", "(Ljava/lang/String;)V", {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        auto first_handshake = app.InvokeResult(first, "startHandshake", "()V");
        REQUIRE_MESSAGE(!first_handshake.exception.IsValid(), first_handshake.exception_message);
        auto first_session = app.Invoke(first, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
        auto first_id = app.Invoke(first_session, "getId", "()[B").ref;
        REQUIRE(app.Vm().Model().ArrayLength(first_id) > 4);
        auto session_context =
            app.Invoke(context, "getClientSessionContext", "()Ljavax/net/ssl/SSLSessionContext;").ref;
        const auto session_roots =
            app.Vm().ProtectReferences(std::array{context, factory, first, first_session, first_id, session_context});
        auto cached =
            app.Invoke(session_context, "getSession", "([B)Ljavax/net/ssl/SSLSession;", {VmValue::Ref(first_id)}).ref;
        REQUIRE(cached.IsValid());
        auto cached_id = app.Invoke(cached, "getId", "()[B").ref;
        CHECK(app.Vm().Model().ReadByteRegion(first_id, 0, app.Vm().Model().ArrayLength(first_id)) ==
              app.Vm().Model().ReadByteRegion(cached_id, 0, app.Vm().Model().ArrayLength(cached_id)));
        auto ids = app.Invoke(session_context, "getIds", "()Ljava/util/Enumeration;").ref;
        CHECK(app.Invoke(ids, "hasMoreElements", "()Z").AsInt() == 1);
        auto enumerated = app.Invoke(ids, "nextElement", "()Ljava/lang/Object;").ref;
        CHECK(app.Vm().Model().ReadByteRegion(first_id, 0, app.Vm().Model().ArrayLength(first_id)) ==
              app.Vm().Model().ReadByteRegion(enumerated, 0, app.Vm().Model().ArrayLength(enumerated)));
        app.Invoke(first, "close", "()V");

        const auto original_uptime = app.context->UptimeMillis();
        app.context->uptime_nanos.store((original_uptime + 500) * 1'000'000);
        app.Invoke(session_context, "setSessionCacheSize", "(I)V", {VmValue::Int(1)});
        CHECK(app.Invoke(session_context, "getSession", "([B)Ljavax/net/ssl/SSLSession;", {VmValue::Ref(first_id)})
                  .ref.IsValid());
        app.Invoke(session_context, "setSessionCacheSize", "(I)V", {VmValue::Int(10)});
        auto resumed = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                  {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                           .ref;
        app.EnableTls12(resumed);
        app.Invoke(resumed, "setHostname", "(Ljava/lang/String;)V", {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        app.Invoke(resumed, "setEnableSessionCreation", "(Z)V", {VmValue::Int(0)});
        auto resume_handshake = app.InvokeResult(resumed, "startHandshake", "()V");
        REQUIRE_MESSAGE(!resume_handshake.exception.IsValid(), resume_handshake.exception_message);
        auto resumed_session = app.Invoke(resumed, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
        auto resumed_id = app.Invoke(resumed_session, "getId", "()[B").ref;
        CHECK(resumed_session.Value() == first_session.Value());
        CHECK(app.Invoke(session_context, "getSession", "([B)Ljavax/net/ssl/SSLSession;", {VmValue::Ref(first_id)})
                  .ref.IsValid());
        CHECK(app.Vm().Model().ReadByteRegion(first_id, 0, app.Vm().Model().ArrayLength(first_id)) ==
              app.Vm().Model().ReadByteRegion(resumed_id, 0, app.Vm().Model().ArrayLength(resumed_id)));
        app.Invoke(resumed, "close", "()V");

        auto isolated =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                .ref;
        app.Invoke(isolated, "init",
                   "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;"
                   "Ljava/security/SecureRandom;)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
        auto isolated_factory = app.Invoke(isolated, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
        auto disabled = app.Invoke(isolated_factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                   {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                            .ref;
        app.EnableTls12(disabled);
        app.Invoke(disabled, "setHostname", "(Ljava/lang/String;)V",
                   {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        app.Invoke(disabled, "setEnableSessionCreation", "(Z)V", {VmValue::Int(0)});
        auto blocked = app.InvokeResult(disabled, "startHandshake", "()V");
        REQUIRE(blocked.exception.IsValid());
        app.Invoke(disabled, "close", "()V");

        app.Invoke(session_context, "setSessionTimeout", "(I)V", {VmValue::Int(1)});
        const auto previous = app.context->UptimeMillis();
        app.context->uptime_nanos.store((original_uptime + 900) * 1'000'000);
        CHECK(app.Invoke(session_context, "getSession", "([B)Ljavax/net/ssl/SSLSession;", {VmValue::Ref(first_id)})
                  .ref.IsValid());
        app.context->uptime_nanos.store((original_uptime + 1100) * 1'000'000);
        auto expired =
            app.Invoke(session_context, "getSession", "([B)Ljavax/net/ssl/SSLSession;", {VmValue::Ref(first_id)}).ref;
        CHECK_FALSE(expired.IsValid());
        app.context->uptime_nanos.store((previous) * 1'000'000);
        app.Invoke(session_context, "setSessionTimeout", "(I)V", {VmValue::Int(0)});
        // Populate distinct host entries with real ROM sessions, then check eviction.
        for (int i = 0; i < 3; ++i) {
            auto item = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                   {VmValue::Ref(app.Vm().NewStringUtf8("cache" + std::to_string(i) + ".test")),
                                    VmValue::Int(server.Port())})
                            .ref;
            app.EnableTls12(item);
            app.Invoke(item, "setHostname", "(Ljava/lang/String;)V",
                       {VmValue::Ref(app.Vm().NewStringUtf8("cache" + std::to_string(i) + ".test"))});
            app.Invoke(item, "startHandshake", "()V");
            auto session = app.Invoke(item, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
            app.Invoke(session_context, "putSession", "(Ljavax/net/ssl/SSLSession;)V", {VmValue::Ref(session)});
            app.Invoke(item, "close", "()V");
        }
        app.Invoke(session_context, "setSessionCacheSize", "(I)V", {VmValue::Int(2)});
        auto remaining = app.Invoke(session_context, "getIds", "()Ljava/util/Enumeration;").ref;
        int count = 0;
        while (app.Invoke(remaining, "hasMoreElements", "()Z").AsInt()) {
            app.Invoke(remaining, "nextElement", "()Ljava/lang/Object;");
            ++count;
            REQUIRE(count <= 3);
        }
        CHECK(count == 2);
        // Preserve the actual API19 ROM cache behavior rather than the
        // retired OGPlaySslSessionContext's zero-means-unlimited policy.
        app.Invoke(session_context, "setSessionCacheSize", "(I)V", {VmValue::Int(0)});
        auto emptied = app.Invoke(session_context, "getIds", "()Ljava/util/Enumeration;").ref;
        CHECK_FALSE(app.Invoke(emptied, "hasMoreElements", "()Z").AsInt());
    });
}

void HandshakeMutualTls(TlsApp& app, std::uint16_t port, const char* algorithm, const char* pkcs8, const char* der) {
    auto store = app.Direct("Ljava/security/KeyStore;", "getInstance", "(Ljava/lang/String;)Ljava/security/KeyStore;",
                            {VmValue::Ref(app.Vm().NewStringUtf8("BKS"))})
                     .ref;
    app.Invoke(store, "load", "(Ljava/io/InputStream;[C)V", {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
    auto key_factory =
        app.Direct("Ljava/security/KeyFactory;", "getInstance", "(Ljava/lang/String;)Ljava/security/KeyFactory;",
                   {VmValue::Ref(app.Vm().NewStringUtf8(algorithm))})
            .ref;
    constexpr auto spec_type = "Ljava/security/spec/PKCS8EncodedKeySpec;";
    auto spec = app.Vm().NewIntrinsicInstance(spec_type);
    const auto roots = app.Vm().ProtectReferences(std::array{store, key_factory, spec});
    app.Direct(spec_type, "<init>", "([B)V", {VmValue::Ref(spec), VmValue::Ref(app.Bytes(ReadTlsFixture(pkcs8)))});
    auto key = app.Invoke(key_factory, "generatePrivate", "(Ljava/security/spec/KeySpec;)Ljava/security/PrivateKey;",
                          {VmValue::Ref(spec)})
                   .ref;
    const auto key_root = app.Vm().ProtectReferences(std::array{key});
    auto chain = app.Vm().Model().NewObjectArray(app.Linker().ResolveDescriptor("[Ljava/security/cert/Certificate;"),
                                                 app.Linker().ResolveDescriptor("Ljava/security/cert/Certificate;"), 1);
    app.Vm().Model().SetObjectElement(chain, 0, app.Certificate(der));
    auto password =
        app.Vm().Model().NewPrimitiveArray(app.Linker().ResolveDescriptor("[C"), JniPrimitiveKind::character, 0);
    app.Invoke(store, "setKeyEntry", "(Ljava/lang/String;Ljava/security/Key;[C[Ljava/security/cert/Certificate;)V",
               {VmValue::Ref(app.Vm().NewStringUtf8("client")), VmValue::Ref(key), VmValue::Ref(password),
                VmValue::Ref(chain)});
    auto kmf = app.Direct("Ljavax/net/ssl/KeyManagerFactory;", "getInstance",
                          "(Ljava/lang/String;)Ljavax/net/ssl/KeyManagerFactory;",
                          {VmValue::Ref(app.Vm().NewStringUtf8("PKIX"))})
                   .ref;
    app.Invoke(kmf, "init", "(Ljava/security/KeyStore;[C)V", {VmValue::Ref(store), VmValue::Ref(password)});
    auto kms = app.Invoke(kmf, "getKeyManagers", "()[Ljavax/net/ssl/KeyManager;").ref;
    auto context =
        app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                   {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
            .ref;
    app.Invoke(context, "init",
               "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;"
               "Ljava/security/SecureRandom;)V",
               {VmValue::Ref(kms), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
    auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
    auto socket = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                             {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(port)})
                      .ref;
    app.Invoke(socket, "setHostname", "(Ljava/lang/String;)V", {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
    auto protocol = app.Invoke(app.Invoke(socket, "getSession", "()Ljavax/net/ssl/SSLSession;").ref, "getProtocol",
                               "()Ljava/lang/String;");
    CHECK(app.Vm().StringUtf8(protocol.ref) == "TLSv1.2");
    app.Invoke(socket, "close", "()V");
}

TEST_CASE("TLS-02 mutual TLS installs a BKS client certificate") {
    OracleServer server("server.crt", "server.key", "ca.crt");
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        TlsApp app(&transport, backend);
        app.Run([&] {
            HandshakeMutualTls(app, server.Port(), "RSA", "client.pkcs8", "client.der");
            HandshakeMutualTls(app, server.Port(), "EC", "ec-client.pkcs8", "ec-client.der");
        });
    }
}

TEST_CASE("TLS-02 network stays offline by default") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        TlsApp app(nullptr, backend);
        app.Run([&] {
            REQUIRE(app.Vm().Network().Stack() != nullptr);
            CHECK(app.Vm().Network().Stack()->Mode() == ogplay::runtime::net::NetworkMode::disabled);
            auto url = app.Vm().NewIntrinsicInstance("Ljava/net/URL;");
            app.Direct("Ljava/net/URL;", "<init>", "(Ljava/lang/String;)V",
                       {VmValue::Ref(url), VmValue::Ref(app.Vm().NewStringUtf8("https://tls.test/"))});
            const auto io_exception = app.Linker().ResolveDescriptor("Ljava/io/IOException;");
            for (const auto* operation : {"connect", "getResponseCode", "getInputStream"}) {
                auto opened = app.InvokeResult(url, "openConnection", "()Ljava/net/URLConnection;");
                REQUIRE_FALSE(opened.exception.IsValid());
                REQUIRE(opened.value.ref.IsValid());
                const auto connection = opened.value.ref;
                app.Invoke(connection, "setRequestMethod", "(Ljava/lang/String;)V",
                           {VmValue::Ref(app.Vm().NewStringUtf8("GET"))});
                app.Invoke(connection, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V",
                           {VmValue::Ref(app.Vm().NewStringUtf8("Connection")),
                            VmValue::Ref(app.Vm().NewStringUtf8("close"))});
                app.Invoke(connection, "setConnectTimeout", "(I)V", {VmValue::Int(100)});
                CHECK(app.Invoke(connection, "getConnectTimeout", "()I").AsInt() == 100);
                app.Invoke(connection, "disconnect", "()V");
                const auto* descriptor = std::string_view(operation) == "getResponseCode"  ? "()I"
                                         : std::string_view(operation) == "getInputStream" ? "()Ljava/io/InputStream;"
                                                                                           : "()V";
                auto failure = app.InvokeResult(connection, operation, descriptor);
                REQUIRE(failure.exception.IsValid());
                CHECK(app.Linker().IsAssignable(io_exception, failure.exception_class));
                CHECK(failure.exception_message.find("Unable to resolve host") != std::string::npos);
                app.Invoke(connection, "disconnect", "()V");
                app.Invoke(connection, "disconnect", "()V");
            }
        });
    }
}

TEST_CASE("TLS-04 host engine defers trust to the TrustManager and rejects unknown roots by default") {
    OracleServer server("server.crt", "server.key");
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    TlsApp app(&transport, InterpreterBackend::threaded);
    app.Run([&] {
        const auto connect = [&](const VmObjectRef context) {
            auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
            auto socket = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                     {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                              .ref;
            app.Invoke(socket, "setHostname", "(Ljava/lang/String;)V",
                       {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
            return std::pair{socket, app.InvokeResult(socket, "startHandshake", "()V")};
        };
        const auto new_context = [&](const VmObjectRef managers) {
            auto context = app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance",
                                      "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                                      {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                               .ref;
            app.Invoke(context, "init",
                       "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;Ljava/security/SecureRandom;)V",
                       {VmValue::Ref(VmObjectRef{}), VmValue::Ref(managers), VmValue::Ref(VmObjectRef{})});
            return context;
        };
        // Default trust: the host's roots do not include the fixture CA.
        auto [rejected_socket, rejected] = connect(new_context(VmObjectRef{}));
        REQUIRE(rejected.exception.IsValid());
        CHECK(app.Linker().Class(rejected.exception_class).descriptor == "Ljavax/net/ssl/SSLHandshakeException;");
        app.Invoke(rejected_socket, "close", "()V");

        // A TrustManager over the bundled AndroidCAStore accepts the fixture chain.
        auto store =
            app.Direct("Ljava/security/KeyStore;", "getInstance", "(Ljava/lang/String;)Ljava/security/KeyStore;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("AndroidCAStore"))})
                .ref;
        app.Invoke(store, "load", "(Ljava/io/InputStream;[C)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
        auto tmf = app.Direct("Ljavax/net/ssl/TrustManagerFactory;", "getInstance",
                              "(Ljava/lang/String;)Ljavax/net/ssl/TrustManagerFactory;",
                              {VmValue::Ref(app.Vm().NewStringUtf8("PKIX"))})
                       .ref;
        app.Invoke(tmf, "init", "(Ljava/security/KeyStore;)V", {VmValue::Ref(store)});
        auto managers = app.Invoke(tmf, "getTrustManagers", "()[Ljavax/net/ssl/TrustManager;").ref;
        auto [socket, handshake] = connect(new_context(managers));
        REQUIRE_MESSAGE(!handshake.exception.IsValid(), handshake.exception_message);
        auto session = app.Invoke(socket, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
        const auto protocol = app.Vm().StringUtf8(app.Invoke(session, "getProtocol", "()Ljava/lang/String;").ref);
        CHECK((protocol == "TLSv1.2" || protocol == "TLSv1.3"));
        CHECK(app.Vm().StringUtf8(app.Invoke(session, "getCipherSuite", "()Ljava/lang/String;").ref).find("TLS_") == 0);
        auto enabled = app.Invoke(socket, "getEnabledProtocols", "()[Ljava/lang/String;").ref;
        REQUIRE(app.Vm().Model().ArrayLength(enabled) == 2);
        CHECK(app.Vm().StringUtf8(app.Vm().Model().GetObjectElement(enabled, 0)) == "SSLv3");
        CHECK(app.Vm().StringUtf8(app.Vm().Model().GetObjectElement(enabled, 1)) == "TLSv1");
        int upgrades = 0;
        for (const auto& warning : app.ledger.Warnings())
            if (warning.id == "conscrypt.default_protocol_upgrade") {
                ++upgrades;
                CHECK(warning.count == 1);
            }
        CHECK(upgrades == 1);
        auto supported = app.Invoke(socket, "getSupportedProtocols", "()[Ljava/lang/String;").ref;
        CHECK(app.Vm().StringUtf8(app.Vm().Model().GetObjectElement(supported, app.Vm().Model().ArrayLength(supported) -
                                                                                   1)) == "TLSv1.2");
        app.Invoke(socket, "close", "()V");
    });
}

TEST_CASE("Conscrypt SSLCertificateSocketFactory echoes caches and interrupts blocked reads") {
    OracleServer server("server.crt", "server.key");
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    TlsApp app(&transport);
    app.Run([&] {
        app.filesystem.CreateDirectory("/tls-cache");
        auto dir = app.Vm().NewIntrinsicInstance("Ljava/io/File;");
        const auto dir_root = app.Vm().ProtectReferences(std::array{dir});
        app.Direct("Ljava/io/File;", "<init>", "(Ljava/lang/String;)V",
                   {VmValue::Ref(dir), VmValue::Ref(app.Vm().NewStringUtf8("/tls-cache"))});
        auto cache = app.Vm().NewIntrinsicInstance("Landroid/net/SSLSessionCache;");
        const auto cache_root = app.Vm().ProtectReferences(std::array{cache});
        app.Direct("Landroid/net/SSLSessionCache;", "<init>", "(Ljava/io/File;)V",
                   {VmValue::Ref(cache), VmValue::Ref(dir)});
        auto factory = app.Direct("Landroid/net/SSLCertificateSocketFactory;", "getInsecure",
                                  "(ILandroid/net/SSLSessionCache;)Ljavax/net/ssl/SSLSocketFactory;",
                                  {VmValue::Int(3000), VmValue::Ref(cache)})
                           .ref;
        const auto factory_root = app.Vm().ProtectReferences(std::array{factory});
        const auto connect = [&] {
            auto socket = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                     {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                              .ref;
            app.Invoke(factory, "setHostname", "(Ljava/net/Socket;Ljava/lang/String;)V",
                       {VmValue::Ref(socket), VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
            app.EnableTls12(socket);
            CHECK(app.Linker().Class(app.Vm().Model().ObjectClass(socket)).descriptor ==
                  "Lcom/android/org/conscrypt/OpenSSLSocketImpl;");
            app.Invoke(socket, "startHandshake", "()V");
            return socket;
        };
        auto socket = connect();
        const auto socket_root = app.Vm().ProtectReferences(std::array{socket});
        auto session = app.Invoke(socket, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
        const auto session_root = app.Vm().ProtectReferences(std::array{session});
        auto id = app.Invoke(session, "getId", "()[B").ref;
        const auto id_root = app.Vm().ProtectReferences(std::array{id});
        auto output = app.Invoke(socket, "getOutputStream", "()Ljava/io/OutputStream;").ref;
        const std::string message = "ECHO conscrypt-host-no-close-notify\n";
        std::vector<std::byte> data(message.size());
        std::memcpy(data.data(), message.data(), message.size());
        app.Invoke(output, "write", "([B)V", {VmValue::Ref(app.Bytes(data))});
        auto input = app.Invoke(socket, "getInputStream", "()Ljava/io/InputStream;").ref;
        auto buffer = app.Bytes(std::vector<std::byte>(64));
        const auto buffer_root = app.Vm().ProtectReferences(std::array{buffer});
        auto count = app.Invoke(input, "read", "([B)I", {VmValue::Ref(buffer)}).AsInt();
        auto echoed = app.Vm().Model().ReadByteRegion(buffer, 0, count);
        CHECK(std::string(reinterpret_cast<const char*>(echoed.data()), echoed.size()) ==
              "conscrypt-host-no-close-notify\n");
        const auto close_started = ogplay::hal::Clock::SteadyTimestampNs();
        app.Invoke(socket, "close", "()V");
        CHECK(ogplay::hal::Clock::SteadyTimestampNs() - close_started < UINT64_C(200000000));
        auto resumed = connect();
        const auto resumed_root = app.Vm().ProtectReferences(std::array{resumed});
        auto resumed_session = app.Invoke(resumed, "getSession", "()Ljavax/net/ssl/SSLSession;").ref;
        auto resumed_id = app.Invoke(resumed_session, "getId", "()[B").ref;
        CheckBytes(app, resumed_id, app.Vm().Model().ReadByteRegion(id, 0, app.Vm().Model().ArrayLength(id)));
        app.Invoke(resumed, "setSoTimeout", "(I)V", {VmValue::Int(40)});
        auto waiting = app.Invoke(resumed, "getInputStream", "()Ljava/io/InputStream;").ref;
        const auto waiting_root = app.Vm().ProtectReferences(std::array{waiting});
        auto timeout = app.InvokeResult(waiting, "read", "([B)I", {VmValue::Ref(buffer)});
        REQUIRE(timeout.exception.IsValid());
        CHECK(app.Linker().Class(timeout.exception_class).descriptor == "Ljava/net/SocketTimeoutException;");
        app.Invoke(resumed, "setSoTimeout", "(I)V", {VmValue::Int(3000)});
        auto close_slot = app.Linker().FindVtableIndex(app.Vm().Model().ObjectClass(resumed), "close", "()V");
        REQUIRE(close_slot);
        auto close_method = app.Linker().Class(app.Vm().Model().ObjectClass(resumed)).vtable[*close_slot];
        auto context = app.Vm().CreateExecutionContext();
        auto closer = std::async(std::launch::async, [&] {
            ogplay::hal::SleepPreciseNs(50'000'000);
            return app.Vm().Call(context, close_method, std::array{VmValue::Ref(resumed)});
        });
        auto blocked = app.InvokeResult(waiting, "read", "([B)I", {VmValue::Ref(buffer)});
        REQUIRE(blocked.exception.IsValid());
        CHECK(app.Linker().Class(blocked.exception_class).descriptor == "Ljava/net/SocketException;");
        const auto depth = app.Vm().ExecutionLock().ReleaseForBlocking();
        closer.wait();
        app.Vm().ExecutionLock().ReacquireAfterBlocking(depth);
        auto closed = closer.get();
        CHECK_FALSE(closed.exception.IsValid());
        app.Vm().DiscardExecutionContext(context);

        auto secure = app.Direct("Landroid/net/SSLCertificateSocketFactory;", "getDefault",
                                 "(ILandroid/net/SSLSessionCache;)Ljavax/net/ssl/SSLSocketFactory;",
                                 {VmValue::Int(3000), VmValue::Ref(VmObjectRef{})})
                          .ref;
        // Use the no-host overload so the factory does not perform an eager
        // hostname handshake before we opt in to the oracle's required SNI.
        auto rejected = app.Invoke(secure, "createSocket", "()Ljava/net/Socket;").ref;
        auto endpoint = app.Vm().NewIntrinsicInstance("Ljava/net/InetSocketAddress;");
        app.Direct(
            "Ljava/net/InetSocketAddress;", "<init>", "(Ljava/lang/String;I)V",
            {VmValue::Ref(endpoint), VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())});
        app.Invoke(rejected, "connect", "(Ljava/net/SocketAddress;)V", {VmValue::Ref(endpoint)});
        app.Invoke(secure, "setHostname", "(Ljava/net/Socket;Ljava/lang/String;)V",
                   {VmValue::Ref(rejected), VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        auto failure = app.InvokeResult(rejected, "startHandshake", "()V");
        REQUIRE(failure.exception.IsValid());
        CHECK(app.Linker().Class(failure.exception_class).descriptor == "Ljavax/net/ssl/SSLHandshakeException;");
    });
}

TEST_CASE("Conscrypt AndroidHttpClient performs HTTPS GET with explicit test trust") {
    OracleServer server("server.crt", "server.key", {}, false);
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    TlsApp app(&transport);
    app.Run([&] {
        auto client = app.Direct("Landroid/net/http/AndroidHttpClient;", "newInstance",
                                 "(Ljava/lang/String;)Landroid/net/http/AndroidHttpClient;",
                                 {VmValue::Ref(app.Vm().NewStringUtf8("conscrypt-test"))})
                          .ref;
        const auto root = app.Vm().ProtectReferences(std::array{client});
        auto store =
            app.Direct("Ljava/security/KeyStore;", "getInstance", "(Ljava/lang/String;)Ljava/security/KeyStore;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("BKS"))})
                .ref;
        const auto store_root = app.Vm().ProtectReferences(std::array{store});
        app.Invoke(store, "load", "(Ljava/io/InputStream;[C)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
        app.Invoke(store, "setCertificateEntry", "(Ljava/lang/String;Ljava/security/cert/Certificate;)V",
                   {VmValue::Ref(app.Vm().NewStringUtf8("ca")), VmValue::Ref(app.Certificate("ca.der"))});
        auto ssl = app.Vm().NewIntrinsicInstance("Lorg/apache/http/conn/ssl/SSLSocketFactory;");
        const auto ssl_root = app.Vm().ProtectReferences(std::array{ssl});
        app.Direct("Lorg/apache/http/conn/ssl/SSLSocketFactory;", "<init>", "(Ljava/security/KeyStore;)V",
                   {VmValue::Ref(ssl), VmValue::Ref(store)});
        auto manager =
            app.Invoke(client, "getConnectionManager", "()Lorg/apache/http/conn/ClientConnectionManager;").ref;
        auto registry = app.Invoke(manager, "getSchemeRegistry", "()Lorg/apache/http/conn/scheme/SchemeRegistry;").ref;
        auto scheme = app.Vm().NewIntrinsicInstance("Lorg/apache/http/conn/scheme/Scheme;");
        app.Direct("Lorg/apache/http/conn/scheme/Scheme;", "<init>",
                   "(Ljava/lang/String;Lorg/apache/http/conn/scheme/SocketFactory;I)V",
                   {VmValue::Ref(scheme), VmValue::Ref(app.Vm().NewStringUtf8("https")), VmValue::Ref(ssl),
                    VmValue::Int(443)});
        app.Invoke(registry, "register", "(Lorg/apache/http/conn/scheme/Scheme;)Lorg/apache/http/conn/scheme/Scheme;",
                   {VmValue::Ref(scheme)});
        auto request = app.Vm().NewIntrinsicInstance("Lorg/apache/http/client/methods/HttpGet;");
        app.Direct("Lorg/apache/http/client/methods/HttpGet;", "<init>", "(Ljava/lang/String;)V",
                   {VmValue::Ref(request),
                    VmValue::Ref(app.Vm().NewStringUtf8("https://tls.test:" + std::to_string(server.Port()) + "/"))});
        const auto slot = app.Linker().FindVtableIndex(
            app.Vm().Model().ObjectClass(client), "execute",
            "(Lorg/apache/http/client/methods/HttpUriRequest;)Lorg/apache/http/HttpResponse;");
        REQUIRE(slot);
        const auto method = app.Linker().Class(app.Vm().Model().ObjectClass(client)).vtable[*slot];
        auto worker_context = app.Vm().CreateExecutionContext();
        app.Vm().Threads().RegisterNativeContext(worker_context, false, "HTTPS test worker");
        const auto worker_id = app.Vm().Threads().AllocateThreadId();
        app.Vm().AttachNativeThread(worker_id, worker_context.Token());
        auto response_task = std::async(std::launch::async, [&] {
            return app.Vm().Call(worker_context, method, std::array{VmValue::Ref(client), VmValue::Ref(request)});
        });
        const auto depth = app.Vm().ExecutionLock().ReleaseForBlocking();
        response_task.wait();
        app.Vm().ExecutionLock().ReacquireAfterBlocking(depth);
        auto outcome = response_task.get();
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        auto response = outcome.value.ref;
        const auto response_root = app.Vm().ProtectReferences(std::array{response});
        app.Vm().DetachNativeThread(worker_id, worker_context.Token());
        app.Vm().Threads().DetachNativeContext(worker_context.Token());
        app.Vm().DiscardExecutionContext(worker_context);
        auto status = app.Invoke(response, "getStatusLine", "()Lorg/apache/http/StatusLine;").ref;
        CHECK(app.Invoke(status, "getStatusCode", "()I").AsInt() == 200);
        auto entity = app.Invoke(response, "getEntity", "()Lorg/apache/http/HttpEntity;").ref;
        auto body = app.Direct("Lorg/apache/http/util/EntityUtils;", "toString",
                               "(Lorg/apache/http/HttpEntity;)Ljava/lang/String;", {VmValue::Ref(entity)})
                        .ref;
        CHECK(app.Vm().StringUtf8(body) == "tls-ok");
        app.Invoke(client, "close", "()V");
    });
}

TEST_CASE("Conscrypt native tokens validate type lifetime and refused TLS features") {
    TlsApp app;
    app.Run([&] {
        constexpr auto native = "Lcom/android/org/conscrypt/NativeCrypto;";
        const auto expect = [&](VmCallOutcome result, const char* type) {
            REQUIRE(result.exception.IsValid());
            CHECK(app.Linker().Class(result.exception_class).descriptor == type);
        };
        expect(app.DirectResult(native, "SSL_CTX_free", "(J)V", {VmValue::Long(0)}),
               "Ljava/lang/NullPointerException;");
        const auto ctx = app.Direct(native, "SSL_CTX_new", "()J");
        const auto ssl = app.Direct(native, "SSL_new", "(J)J", {ctx});
        CHECK(ssl.AsLong() > 0);
        CHECK(ssl.AsLong() <= INT32_MAX);
        expect(app.DirectResult(native, "SSL_CTX_free", "(J)V", {ssl}), "Ljava/lang/IllegalStateException;");
        expect(app.DirectResult(native, "SSL_new", "(J)J", {ssl}), "Ljava/lang/IllegalStateException;");
        for (const auto* method : {"SSL_renegotiate", "SSL_enable_tls_channel_id"})
            expect(app.DirectResult(native, method, "(J)V", {ssl}), "Ljavax/net/ssl/SSLException;");
        expect(app.DirectResult(native, "SSL_set_client_CA_list", "(J[[B)V", {ssl, VmValue::Ref(VmObjectRef{})}),
               "Ljava/lang/NullPointerException;");
        app.Direct(native, "SSL_free", "(J)V", {ssl});
        expect(app.DirectResult(native, "SSL_get_options", "(J)J", {ssl}), "Ljava/lang/IllegalStateException;");
        app.Direct(native, "SSL_CTX_free", "(J)V", {ctx});
        expect(app.DirectResult(native, "SSL_new", "(J)J", {ctx}), "Ljava/lang/IllegalStateException;");
        for (const auto& name : {"SSL_renegotiate", "SSL_enable_tls_channel_id"}) {
            const auto hits = app.ledger.Unimplemented();
            CHECK(std::any_of(hits.begin(), hits.end(),
                              [&](const auto& hit) { return hit.id == std::string("dexvm.conscrypt.") + name; }));
        }
        auto encoded = app.Bytes(ReadTlsFixture("server.der"));
        const auto encoded_root = app.Vm().ProtectReferences(std::array{encoded});
        // Many live ordinary objects must not make X509_free visit the heap.
        auto objects = app.Vm().Model().NewObjectArray(app.Linker().ResolveDescriptor("[Ljava/lang/Object;"),
                                                       app.Linker().ResolveDescriptor("Ljava/lang/Object;"), 30000);
        const auto objects_root = app.Vm().ProtectReferences(std::array{objects});
        for (int i = 0; i < 30000; ++i)
            app.Vm().Model().SetObjectElement(objects, i, app.Vm().NewIntrinsicInstance("Ljava/lang/Object;"));
        static_cast<void>(app.Vm().CollectGarbage("before-native-free-probe"));
        const auto visits = ogplay::runtime::dexvm::ConscryptResourceTestAccess::HeapVisits(app.Vm().Model());
        for (int i = 0; i < 500; ++i) {
            auto certificate = app.Direct(native, "d2i_X509", "([B)J", {VmValue::Ref(encoded)});
            app.Direct(native, "X509_free", "(J)V", {certificate});
        }
        CHECK(ogplay::runtime::dexvm::ConscryptResourceTestAccess::HeapVisits(app.Vm().Model()) == visits);
        auto certificate = app.Direct("Lcom/android/org/conscrypt/OpenSSLX509Certificate;", "fromX509Der",
                                      "([B)Lcom/android/org/conscrypt/OpenSSLX509Certificate;", {VmValue::Ref(encoded)})
                               .ref;
        const auto certificate_root = app.Vm().ProtectReferences(std::array{certificate});
        const auto field = *app.Linker().FindFieldRecursive(app.Vm().Model().ObjectClass(certificate), "mContext", "J");
        const auto slot = app.Linker().Field(field).slot;
        auto fields = app.Vm().Model().InstanceSlots(certificate);
        const auto token = std::uint64_t(fields[slot].bits) | (std::uint64_t(fields[slot + 1].bits) << 32U);
        app.Direct(native, "X509_free", "(J)V", {VmValue::Long(static_cast<std::int64_t>(token))});
        static_cast<void>(app.Vm().CollectGarbage("explicitly-freed-certificate"));
        CHECK(app.Vm().Model().InstanceSlots(certificate)[slot].bits == 0);
        CHECK(app.Vm().Model().InstanceSlots(certificate)[slot + 1].bits == 0);
    });
}

TEST_CASE("Conscrypt network Stop wakes an unlimited TLS read") {
    OracleServer server("server.crt", "server.key");
    ogplay::test::host_network::RedirectHostNetwork transport({"tls.test"});
    TlsApp app(&transport);
    app.Run([&] {
        auto context =
            app.Direct("Ljavax/net/ssl/SSLContext;", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;",
                       {VmValue::Ref(app.Vm().NewStringUtf8("TLS"))})
                .ref;
        app.Invoke(context, "init",
                   "([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;Ljava/security/SecureRandom;)V",
                   {VmValue::Ref(VmObjectRef{}), VmValue::Ref(app.TrustedManagers()), VmValue::Ref(VmObjectRef{})});
        auto factory = app.Invoke(context, "getSocketFactory", "()Ljavax/net/ssl/SSLSocketFactory;").ref;
        auto socket = app.Invoke(factory, "createSocket", "(Ljava/lang/String;I)Ljava/net/Socket;",
                                 {VmValue::Ref(app.Vm().NewStringUtf8("tls.test")), VmValue::Int(server.Port())})
                          .ref;
        app.Invoke(socket, "setHostname", "(Ljava/lang/String;)V", {VmValue::Ref(app.Vm().NewStringUtf8("tls.test"))});
        app.Invoke(socket, "startHandshake", "()V");
        app.Invoke(socket, "setSoTimeout", "(I)V", {VmValue::Int(0)});
        auto input = app.Invoke(socket, "getInputStream", "()Ljava/io/InputStream;").ref;
        auto buffer = app.Bytes(std::vector<std::byte>(32));
        auto* stack = app.Vm().Network().Stack();
        REQUIRE(stack);
        auto stopper = std::async(std::launch::async, [stack] {
            ogplay::hal::SleepPreciseNs(50'000'000);
            stack->Stop();
        });
        const auto start = ogplay::hal::Clock::SteadyTimestampNs();
        auto blocked = app.InvokeResult(input, "read", "([B)I", {VmValue::Ref(buffer)});
        CHECK(ogplay::hal::Clock::SteadyTimestampNs() - start < UINT64_C(2000000000));
        REQUIRE(blocked.exception.IsValid());
        CHECK(app.Linker().Class(blocked.exception_class).descriptor == "Ljava/net/SocketException;");
        stopper.get();
        app.Invoke(socket, "close", "()V");
    });
}
