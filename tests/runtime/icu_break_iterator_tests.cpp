#include <doctest/doctest.h>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "native_library_fixture.h"
#include "../dexvm/file_vfs_fixture.h"
#include "../dexvm/boot_dex.h"
#include "../dexvm/container_traversal_fixture.h"
#include "runtime/dexvm/intrinsics/icu/runtime.h"

namespace {
using namespace ogplay;
using namespace runtime::dexvm;
using namespace test::native_library;

struct BreakVm final {
    runtime::VirtualFileSystem filesystem;
    base::CapabilityLedger ledger;
    base::Logger logger;
    std::shared_ptr<runtime::DexVmAndroidContext> context{std::make_shared<runtime::DexVmAndroidContext>()};
    std::unique_ptr<test::container_traversal::AndroidTestRuntime> guest;

    explicit BreakVm(std::string_view language = "en", std::string_view region = "US") {
        context->locale_language = language;
        context->locale_region = region;
        test::BindBootDexArchive(*context);
        context->surface_width = 64;
        context->surface_height = 36;
        guest = std::make_unique<test::container_traversal::AndroidTestRuntime>(
            context, ledger, logger, runtime::AndroidIntrinsicCatalog(context), ReadDexFixture("cipher.dex"),
            InterpreterConfig{.backend = InterpreterBackend::threaded}, &filesystem);
    }

    Interpreter& Vm() { return guest->bridge->Vm(); }

    VmValue Checked(const VmCallOutcome& outcome) {
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return outcome.value;
    }

    VmCallOutcome CallStatic(const char* owner, const char* name, const char* descriptor,
                             std::vector<VmValue> args = {}) {
        const auto type = Vm().Linker().ResolveDescriptor(owner);
        const auto method = Vm().Linker().FindDirectMethod(type, name, descriptor);
        REQUIRE_MESSAGE(method, name);
        return Vm().Call(*method, args);
    }

    VmValue On(VmObjectRef receiver, const char* name, const char* descriptor, std::vector<VmValue> args = {}) {
        const auto type = Vm().Model().ObjectClass(receiver);
        const auto slot = Vm().Linker().FindVtableIndex(type, name, descriptor);
        REQUIRE_MESSAGE(slot, name);
        args.insert(args.begin(), VmValue::Ref(receiver));
        return Checked(Vm().Call(Vm().Linker().Class(type).vtable[*slot], args));
    }

    VmObjectRef Iterator(const char* factory = "getWordInstance", const char* language = "en") {
        const auto locale = Vm().NewIntrinsicInstance("Ljava/util/Locale;");
        const auto root = Vm().ProtectReferences(std::array{locale});
        Checked(CallStatic("Ljava/util/Locale;", "<init>", "(Ljava/lang/String;)V",
                           {VmValue::Ref(locale), VmValue::Ref(Vm().NewStringUtf8(language))}));
        return Checked(CallStatic("Ljava/text/BreakIterator;", factory, "(Ljava/util/Locale;)Ljava/text/BreakIterator;",
                                  {VmValue::Ref(locale)}))
            .ref;
    }

    void SetText(VmObjectRef iterator, std::u16string_view text) {
        On(iterator, "setText", "(Ljava/lang/String;)V", {VmValue::Ref(Vm().Model().NewString(text))});
    }

    std::vector<std::int32_t> Boundaries(VmObjectRef iterator) {
        std::vector<std::int32_t> result;
        auto position = On(iterator, "first", "()I").AsInt();
        for (int i = 0; position != -1 && i < 100; ++i) {
            result.push_back(position);
            position = On(iterator, "next", "()I").AsInt();
        }
        CHECK(position == -1);
        return result;
    }

    std::int64_t Token(VmObjectRef iterator) {
        auto& vm = Vm();
        const auto wrapped = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(iterator), "wrapped",
                                                            "Llibcore/icu/NativeBreakIterator;");
        REQUIRE(wrapped);
        const auto peer = VmObjectRef{vm.Model().InstanceSlots(iterator)[vm.Linker().Field(*wrapped).slot].bits};
        const auto address = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(peer), "address", "J");
        REQUIRE(address);
        const auto slot = vm.Linker().Field(*address).slot;
        const auto fields = vm.Model().InstanceSlots(peer);
        return static_cast<std::int64_t>(fields[slot].bits | (std::uint64_t{fields[slot + 1].bits} << 32));
    }
};
}  // namespace

TEST_CASE("ICU51 host BreakIterator ROM word character line and sentence boundaries") {
    BreakVm f;
    const VmExecutionLockScope lock(f.Vm().ExecutionLock());

    struct Sample {
        const char* factory;
        const char* language;
        std::u16string_view text;
        std::vector<std::int32_t> expected;
    };

    const Sample samples[]{
        {"getWordInstance", "en", u"Hello, world!", {0, 5, 6, 7, 12, 13}},
        {"getWordInstance", "zh", u"中华人民共和国", {0, 2, 4, 7}},
        {"getWordInstance", "ja", u"日本語の文章を解析します。", {0, 3, 4, 6, 7, 9, 10, 12, 13}},
        {"getWordInstance", "ko", u"한국어 문장 입니다.", {0, 3, 4, 6, 7, 10, 11}},
        // SDK smoke uses decomposed e + U+0301. The precomposed spelling
        // occupies one fewer UTF-16 code unit and has different offsets.
        {"getCharacterInstance", "en", u"A😀e\u0301B", {0, 1, 3, 5, 6}},
        {"getCharacterInstance", "en", u"A😀éB", {0, 1, 3, 4, 5}},
        {"getLineInstance", "en", u"Hello world", {0, 6, 11}},
        {"getSentenceInstance", "en", u"Hello world. Next!", {0, 13, 18}},
    };
    for (const auto& sample : samples) {
        CAPTURE(sample.factory);
        CAPTURE(sample.language);
        const auto iterator = f.Iterator(sample.factory, sample.language);
        const auto root = f.Vm().ProtectReferences(std::array{iterator});
        f.SetText(iterator, sample.text);
        CHECK(f.Boundaries(iterator) == sample.expected);
    }
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ICU51 host BreakIterator ROM navigation clone and text refresh") {
    BreakVm f;
    auto& vm = f.Vm();
    const VmExecutionLockScope lock(vm.ExecutionLock());
    const auto iterator = f.Iterator();
    const auto root = vm.ProtectReferences(std::array{iterator});
    f.SetText(iterator, u"Hello, world!");
    CHECK(f.On(iterator, "last", "()I").AsInt() == 13);
    CHECK(f.On(iterator, "previous", "()I").AsInt() == 12);
    CHECK(f.On(iterator, "current", "()I").AsInt() == 12);
    CHECK(f.On(iterator, "following", "(I)I", {VmValue::Int(5)}).AsInt() == 6);
    CHECK(f.On(iterator, "preceding", "(I)I", {VmValue::Int(12)}).AsInt() == 7);
    CHECK(f.On(iterator, "isBoundary", "(I)Z", {VmValue::Int(5)}).AsInt() == 1);
    CHECK(f.On(iterator, "isBoundary", "(I)Z", {VmValue::Int(4)}).AsInt() == 0);
    CHECK(f.On(iterator, "current", "()I").AsInt() == 5);
    CHECK(f.On(iterator, "first", "()I").AsInt() == 0);
    CHECK(f.On(iterator, "next", "(I)I", {VmValue::Int(3)}).AsInt() == 7);
    CHECK(f.On(iterator, "next", "(I)I", {VmValue::Int(0)}).AsInt() == 7);
    CHECK(f.On(iterator, "next", "(I)I", {VmValue::Int(-2)}).AsInt() == 5);
    CHECK(f.On(iterator, "next", "(I)I", {VmValue::Int(-1)}).AsInt() == 0);
    CHECK(f.On(iterator, "previous", "()I").AsInt() == -1);
    f.On(iterator, "first", "()I");
    f.On(iterator, "next", "()I");
    const auto clone = f.On(iterator, "clone", "()Ljava/lang/Object;").ref;
    const auto clone_root = vm.ProtectReferences(std::array{clone});
    CHECK(f.Token(clone) != f.Token(iterator));
    CHECK(f.On(clone, "current", "()I").AsInt() == 5);
    CHECK(f.On(clone, "next", "()I").AsInt() == 6);
    CHECK(f.On(iterator, "current", "()I").AsInt() == 5);
    CHECK(f.On(iterator, "last", "()I").AsInt() == 13);
    CHECK(f.On(clone, "current", "()I").AsInt() == 6);
    f.SetText(clone, u"one two");
    CHECK(f.Boundaries(clone) == std::vector<std::int32_t>{0, 3, 4, 7});
    CHECK(f.Boundaries(iterator) == std::vector<std::int32_t>{0, 5, 6, 7, 12, 13});
    // String.substring shares value with a nonzero offset. Navigation must
    // borrow that exact slice and keep working after GC, via ROM's String field.
    const auto source = vm.NewStringUtf8("xxabc defyy");
    const auto source_root = vm.ProtectReferences(std::array{source});
    const auto slice = f.On(source, "substring", "(II)Ljava/lang/String;", {VmValue::Int(2), VmValue::Int(9)}).ref;
    f.On(iterator, "setText", "(Ljava/lang/String;)V", {VmValue::Ref(slice)});
    static_cast<void>(vm.CollectGarbage("BreakIterator stable String backing"));
    CHECK(f.Boundaries(iterator) == std::vector<std::int32_t>{0, 3, 4, 7});
    CHECK(f.Boundaries(clone) == std::vector<std::int32_t>{0, 3, 4, 7});
    f.SetText(iterator, u"");
    CHECK(f.Boundaries(iterator) == std::vector<std::int32_t>{0});
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ICU51 host BreakIterator ROM finalization VM teardown and null locale") {
    BreakVm f("zh", "CN");
    std::weak_ptr<IcuRuntime::Resource> teardown;
    std::int64_t retired{};
    {
        auto& vm = f.Vm();
        const VmExecutionLockScope lock(vm.ExecutionLock());
        CHECK(vm.ICU().Size(IcuRuntime::Kind::break_iterator) == 0);
        const auto null_locale =
            f.CallStatic("Ljava/text/BreakIterator;", "getWordInstance",
                         "(Ljava/util/Locale;)Ljava/text/BreakIterator;", {VmValue::Ref(VmObjectRef{})});
        REQUIRE(null_locale.exception.IsValid());
        CHECK(vm.Linker().Class(null_locale.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        const auto null_native = f.CallStatic("Llibcore/icu/NativeBreakIterator;", "getWordInstanceImpl",
                                              "(Ljava/lang/String;)J", {VmValue::Ref(VmObjectRef{})});
        REQUIRE(null_native.exception.IsValid());
        CHECK(vm.Linker().Class(null_native.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        std::weak_ptr<IcuRuntime::Resource> finalized;
        {
            const auto iterator = f.Iterator();
            const auto root = vm.ProtectReferences(std::array{iterator});
            f.SetText(iterator, u"Hello world");
            retired = f.Token(iterator);
            finalized = vm.ICU().Get<IcuRuntime::Resource>(retired);
            const auto clone = f.On(iterator, "clone", "()Ljava/lang/Object;").ref;
            const auto clone_root = vm.ProtectReferences(std::array{clone});
            static_cast<void>(vm.CollectGarbage("BreakIterator live owners"));
            // ROM RuleBasedBreakIterator.clone calls BreakIterator.clone,
            // then replaces its cloned wrapped peer with a second clone.
            // Finalize that temporary peer before counting the two live owners.
            vm.RunFinalization();
            static_cast<void>(vm.CollectGarbage("BreakIterator temporary clone finalized"));
            CHECK(vm.ICU().Size(IcuRuntime::Kind::break_iterator) == 2);
            CHECK_FALSE(finalized.expired());
            CHECK(f.On(iterator, "next", "()I").AsInt() == 5);
        }
        static_cast<void>(vm.CollectGarbage("BreakIterator owners dropped"));
        vm.RunFinalization();
        static_cast<void>(vm.CollectGarbage("BreakIterator finalized"));
        CHECK(vm.ICU().Size(IcuRuntime::Kind::break_iterator) == 0);
        CHECK(finalized.expired());
        const auto stale =
            f.CallStatic("Llibcore/icu/NativeBreakIterator;", "cloneImpl", "(J)J", {VmValue::Long(retired)});
        REQUIRE(stale.exception.IsValid());
        CHECK(vm.Linker().Class(stale.exception_class).descriptor == "Ljava/lang/IllegalStateException;");
        const auto remaining = f.Iterator();
        const auto root = vm.ProtectReferences(std::array{remaining});
        CHECK(f.Token(remaining) > retired);
        teardown = vm.ICU().Get<IcuRuntime::Resource>(f.Token(remaining));
        CHECK(vm.ICU().Size(IcuRuntime::Kind::break_iterator) == 1);
        CHECK_FALSE(teardown.expired());
        // Each VM must verify its payload bytes, even after process-wide init.
        IcuRuntime other;
        const auto provider = runtime::AndroidCoreIntrinsicServices(f.context).icu_common_data;
        CHECK_THROWS_AS(other.Initialize({}), VmJavaThrow);
        CHECK_THROWS_AS(other.Initialize([] { return IcuCommonData{}; }), VmJavaThrow);
        CHECK_THROWS_AS(other.Initialize([&] {
            auto mapped = provider();
            auto data = std::make_shared<std::vector<std::byte>>(mapped.bytes.begin(), mapped.bytes.end());
            data->back() ^= std::byte{1};
            return IcuCommonData{data, *data};
        }),
                        VmJavaThrow);
        auto invalid_context = std::make_shared<runtime::DexVmAndroidContext>();
        const auto invalid_provider = runtime::AndroidCoreIntrinsicServices(invalid_context).icu_common_data;
        CHECK_THROWS_AS(invalid_provider(), VmJavaThrow);
        test::file_vfs::TemporaryRoot data_root("invalid-icu-data");
        invalid_context->icu_common_data = data_root.path / "missing.dat";
        CHECK_THROWS_AS(invalid_provider(), VmJavaThrow);
        invalid_context->icu_common_data = data_root.path / "empty.dat";
        {
            std::ofstream output(invalid_context->icu_common_data, std::ios::binary);
        }
        CHECK_THROWS_AS(invalid_provider(), VmJavaThrow);
        {
            std::ofstream output(invalid_context->icu_common_data, std::ios::binary);
            output.put('x');
        }
        CHECK_THROWS_AS(invalid_provider(), VmJavaThrow);
        CHECK(vm.ICU().Size(IcuRuntime::Kind::break_iterator) == 1);
        CHECK(f.ledger.Unimplemented().empty());
    }
    f.guest.reset();
    CHECK(teardown.expired());
    BreakVm next;
    const VmExecutionLockScope lock(next.Vm().ExecutionLock());
    const auto iterator = next.Iterator();
    const auto root = next.Vm().ProtectReferences(std::array{iterator});
    CHECK(next.Token(iterator) > retired);
    CHECK_THROWS_AS(next.Vm().ICU().Get<IcuRuntime::Resource>(retired), VmJavaThrow);
}
