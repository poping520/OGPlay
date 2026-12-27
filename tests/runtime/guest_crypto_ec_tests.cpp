#include <doctest/doctest.h>

#include "dexvm/bootdex_library_fixture.h"
#include "interpreter_backends.h"
#include "ogplay/hal/clock.h"

namespace {
using namespace ogplay::runtime::dexvm;
using ogplay::test::bootdex_library::Dvm87Vm;

struct KeyPair {
    VmValue pub;
    VmValue priv;
};

struct CryptoVm {
    Dvm87Vm f;
    std::vector<Interpreter::RootScope> roots;

    explicit CryptoVm(InterpreterBackend backend) : f(backend) {}

    VmValue Keep(VmObjectRef ref) {
        REQUIRE(ref.IsValid());
        roots.push_back(f.vm.ProtectReferences(std::array{ref}));
        return VmValue::Ref(ref);
    }

    VmValue Call(VmValue receiver, const char* method, const char* signature, std::vector<VmValue> args = {}) {
        const auto result = f.Virtual(receiver.ref, method, signature, std::move(args));
        f.RequireOk(result);
        if (result.value.ref.IsValid()) return Keep(result.value.ref);
        return result.value;
    }

    VmValue Instance(const char* type, const char* algorithm) {
        const auto result = f.Static(type, "getInstance", std::string("(Ljava/lang/String;)") + type,
                                     {VmValue::Ref(f.vm.NewStringUtf8(algorithm))});
        f.RequireOk(result);
        auto instance = Keep(result.value.ref);
        const auto provider = Call(instance, "getProvider", "()Ljava/security/Provider;");
        CHECK(f.vm.StringUtf8(Call(provider, "getName", "()Ljava/lang/String;").ref) == "AndroidOpenSSL");
        return instance;
    }

    KeyPair Generate(const char* algorithm, int bits) {
        auto generator = Instance("Ljava/security/KeyPairGenerator;", algorithm);
        Call(generator, "initialize", "(I)V", {VmValue::Int(bits)});
        auto pair = Call(generator, "generateKeyPair", "()Ljava/security/KeyPair;");
        return {Call(pair, "getPublic", "()Ljava/security/PublicKey;"),
                Call(pair, "getPrivate", "()Ljava/security/PrivateKey;")};
    }

    VmValue Import(VmValue factory, VmValue key, bool priv) {
        auto encoded = Call(key, "getEncoded", "()[B");
        const auto type = priv ? "Ljava/security/spec/PKCS8EncodedKeySpec;" : "Ljava/security/spec/X509EncodedKeySpec;";
        auto spec = Keep(f.vm.NewIntrinsicInstance(type));
        f.Construct(spec.ref, type, "([B)V", {encoded});
        return priv
                   ? Call(factory, "generatePrivate", "(Ljava/security/spec/KeySpec;)Ljava/security/PrivateKey;",
                          {spec})
                   : Call(factory, "generatePublic", "(Ljava/security/spec/KeySpec;)Ljava/security/PublicKey;", {spec});
    }

    void SignAndVerify(const char* algorithm, KeyPair pair) {
        auto signature = Instance("Ljava/security/Signature;", algorithm);
        Call(signature, "initSign", "(Ljava/security/PrivateKey;)V", {pair.priv});
        Call(signature, "update", "(B)V", {VmValue::Int('x')});
        auto signed_bytes = Call(signature, "sign", "()[B");
        Call(signature, "initVerify", "(Ljava/security/PublicKey;)V", {pair.pub});
        Call(signature, "update", "(B)V", {VmValue::Int('x')});
        CHECK(Call(signature, "verify", "([B)Z", {signed_bytes}).AsInt() == 1);
        Call(signature, "update", "(B)V", {VmValue::Int('y')});
        CHECK(Call(signature, "verify", "([B)Z", {signed_bytes}).AsInt() == 0);
    }

    std::vector<std::byte> Agree(VmValue priv, VmValue pub) {
        auto agreement = Instance("Ljavax/crypto/KeyAgreement;", "ECDH");
        Call(agreement, "init", "(Ljava/security/Key;)V", {priv});
        Call(agreement, "doPhase", "(Ljava/security/Key;Z)Ljava/security/Key;", {pub, VmValue::Int(1)});
        auto secret = Call(agreement, "generateSecret", "()[B");
        REQUIRE(f.model.ArrayLength(secret.ref) == 32);
        return f.model.ReadByteRegion(secret.ref, 0, 32);
    }

    void CheckCollection() {
        REQUIRE(f.vm.GuestNativeResourceCount() > 0);
        roots.clear();
        const auto deadline = ogplay::hal::Clock::SteadyTimestampNs() + UINT64_C(5000000000);
        do {
            static_cast<void>(f.vm.CollectGarbage("Conscrypt key owners dropped"));
            std::this_thread::yield();
        } while (f.vm.GuestNativeResourceCount() && ogplay::hal::Clock::SteadyTimestampNs() < deadline);
        CHECK(f.vm.GuestNativeResourceCount() == 0);
    }
};
}  // namespace

TEST_CASE("API19 EC imports P-256 keys, signs and agrees through AndroidOpenSSL") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        CryptoVm vm(backend);
        auto alice = vm.Generate("EC", 256);
        auto bob = vm.Generate("EC", 256);
        auto factory = vm.Instance("Ljava/security/KeyFactory;", "EC");
        KeyPair restored{vm.Import(factory, alice.pub, false), vm.Import(factory, alice.priv, true)};
        vm.SignAndVerify("SHA256withECDSA", restored);
        CHECK(vm.Agree(restored.priv, bob.pub) == vm.Agree(bob.priv, restored.pub));
        vm.CheckCollection();
    }
}

TEST_CASE("API19 DSA signs with a 1024-bit AndroidOpenSSL key and releases tokens") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        CryptoVm vm(backend);
        auto pair = vm.Generate("DSA", 1024);
        auto params = vm.Call(pair.pub, "getParams", "()Ljava/security/interfaces/DSAParams;");
        auto p = vm.Call(params, "getP", "()Ljava/math/BigInteger;");
        CHECK(vm.Call(p, "bitLength", "()I").AsInt() == 1024);
        vm.SignAndVerify("SHA1withDSA", pair);
        vm.CheckCollection();
    }
}
