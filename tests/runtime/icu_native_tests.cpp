#include <doctest/doctest.h>
#include <array>
#include <cmath>
#include <limits>
#include <tuple>
#include "native_library_fixture.h"
#include "../dexvm/boot_dex.h"
#include "../dexvm/container_traversal_fixture.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/session/android_app_process.h"
#include "interpreter_backends.h"

namespace {
using namespace ogplay;
using namespace runtime::dexvm;
using namespace test::native_library;

struct IcuVm final {
    runtime::VirtualFileSystem filesystem;
    core::CapabilityLedger ledger;
    core::Logger logger;
    std::shared_ptr<runtime::DexVmAndroidContext> context{std::make_shared<runtime::DexVmAndroidContext>()};
    std::unique_ptr<test::container_traversal::AndroidTestRuntime> guest;

    explicit IcuVm(InterpreterBackend backend, std::string_view language = "en", std::string_view region = "US") {
        context->locale_language = language;
        context->locale_region = region;
        test::BindBootDexArchive(*context);
        context->surface_width = 64;
        context->surface_height = 36;
        guest = std::make_unique<test::container_traversal::AndroidTestRuntime>(
            context, ledger, logger, runtime::AndroidIntrinsicCatalog(context), ReadDexFixture("cipher.dex"),
            InterpreterConfig{.backend = backend}, &filesystem);
    }

    Interpreter& Vm() { return guest->bridge->Vm(); }

    void RunOnMainThread(const std::function<void()>& action) {
        const VmExecutionLockScope lock(Vm().ExecutionLock());
        action();
    }

    VmValue Checked(const VmCallOutcome& outcome) {
        REQUIRE_MESSAGE(!outcome.exception.IsValid(),
                        (outcome.exception.IsValid()
                             ? std::string(Vm().Linker().Class(outcome.exception_class).descriptor) + ": " +
                                   outcome.exception_message
                             : ""));
        return outcome.value;
    }

    VmValue Static(const char* owner, const char* name, const char* descriptor, std::vector<VmValue> args = {}) {
        auto& vm = Vm();
        const auto type = vm.Linker().ResolveDescriptor(owner);
        const auto method = vm.Linker().FindDirectMethod(type, name, descriptor);
        REQUIRE_MESSAGE(method, name);
        return Checked(vm.Call(*method, args));
    }

    VmCallOutcome Invoke(VmObjectRef receiver, const char* name, const char* descriptor,
                         std::vector<VmValue> args = {}) {
        auto& vm = Vm();
        const auto type = vm.Model().ObjectClass(receiver);
        const auto slot = vm.Linker().FindVtableIndex(type, name, descriptor);
        REQUIRE_MESSAGE(slot, name);
        args.insert(args.begin(), VmValue::Ref(receiver));
        return vm.Call(vm.Linker().Class(type).vtable[*slot], args);
    }

    VmValue On(VmObjectRef receiver, const char* name, const char* descriptor, std::vector<VmValue> args = {}) {
        return Checked(Invoke(receiver, name, descriptor, std::move(args)));
    }

    VmObjectRef Text(const char* text) { return Vm().NewStringUtf8(text); }

    void Construct(VmObjectRef result, const char* owner, const char* descriptor, std::vector<VmValue> args = {}) {
        const auto root = Vm().ProtectReferences(std::array{result});
        args.insert(args.begin(), VmValue::Ref(result));
        Static(owner, "<init>", descriptor, std::move(args));
    }

    VmObjectRef New(const char* owner, const char* descriptor, std::vector<VmValue> args = {}) {
        std::vector<VmObjectRef> refs;
        for (const auto& value : args)
            if (value.kind == VmValue::Kind::ref) refs.push_back(value.ref);
        const auto roots = Vm().ProtectReferences(refs);
        const auto result = Vm().NewIntrinsicInstance(owner);
        const auto root = Vm().ProtectReferences(std::array{result});
        args.insert(args.begin(), VmValue::Ref(result));
        Static(owner, "<init>", descriptor, std::move(args));
        return result;
    }

    std::string String(VmValue value) { return Vm().StringUtf8(value.ref); }

    VmObjectRef Pattern(const char* regex) {
        return Static("Ljava/util/regex/Pattern;", "compile", "(Ljava/lang/String;)Ljava/util/regex/Pattern;",
                      {VmValue::Ref(Text(regex))})
            .ref;
    }

    VmObjectRef Matcher(VmObjectRef pattern, const char* text) {
        return On(pattern, "matcher", "(Ljava/lang/CharSequence;)Ljava/util/regex/Matcher;", {VmValue::Ref(Text(text))})
            .ref;
    }
};
}  // namespace

TEST_CASE("WU7-6 ICU51 supplies locale data decimal double digit lists and date fields") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            // TimeZone clinit compiles a platform ICU pattern. Keep the DEX
            // static-field ordering regression on the production guest path.
            const auto zone = vm.Linker().ResolveDescriptor("Ljava/util/TimeZone;");
            f.Checked(vm.EnsureClassInitialized(zone));
            for (const auto& [name, expected] : std::array{std::pair{"LONG", 1U}, std::pair{"SHORT", 0U}}) {
                const auto field = vm.Linker().FindFieldRecursive(zone, name, "I");
                REQUIRE(field);
                CHECK(vm.Linker().Class(zone).static_storage[vm.Linker().Field(*field).slot] == expected);
            }
            const auto formatter =
                f.New("Ljava/text/DecimalFormat;", "(Ljava/lang/String;)V", {VmValue::Ref(f.Text("#,##0.00"))});
            const auto formatter_root = vm.ProtectReferences(std::array{formatter});
            CHECK(f.String(f.On(formatter, "format", "(D)Ljava/lang/String;", {VmValue::Double(1234.5)})) ==
                  "1,234.50");
            CHECK(f.String(f.On(formatter, "format", "(D)Ljava/lang/String;", {VmValue::Double(-0.25)})) == "-0.25");
            CHECK(f.String(f.On(formatter, "format", "(D)Ljava/lang/String;",
                                {VmValue::Double(std::numeric_limits<double>::infinity())})) == "∞");
            CHECK(f.String(f.On(formatter, "format", "(D)Ljava/lang/String;",
                                {VmValue::Double(std::numeric_limits<double>::quiet_NaN())})) == "NaN");
            const auto big = f.New("Ljava/math/BigInteger;", "(Ljava/lang/String;)V",
                                   {VmValue::Ref(f.Text("123456789012345678901234567890"))});
            const auto big_root = vm.ProtectReferences(std::array{big});
            CHECK(f.String(f.On(formatter, "format", "(Ljava/lang/Object;)Ljava/lang/String;", {VmValue::Ref(big)})) ==
                  "123,456,789,012,345,678,901,234,567,890.00");
            const auto buffer = f.New("Ljava/lang/StringBuffer;", "()V");
            const auto buffer_root = vm.ProtectReferences(std::array{buffer});
            const auto position = f.New("Ljava/text/FieldPosition;", "(I)V", {VmValue::Int(1)});
            const auto position_root = vm.ProtectReferences(std::array{position});
            f.On(formatter, "format", "(DLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",
                 {VmValue::Double(1234.5), VmValue::Ref(buffer), VmValue::Ref(position)});
            CHECK(f.On(position, "getBeginIndex", "()I").AsInt() == 6);
            CHECK(f.On(position, "getEndIndex", "()I").AsInt() == 8);
            const auto france = f.New("Ljava/util/Locale;", "(Ljava/lang/String;Ljava/lang/String;)V",
                                      {VmValue::Ref(f.Text("fr")), VmValue::Ref(f.Text("FR"))});
            const auto france_root = vm.ProtectReferences(std::array{france});
            const auto number = f.Static("Ljava/text/NumberFormat;", "getInstance",
                                         "(Ljava/util/Locale;)Ljava/text/NumberFormat;", {VmValue::Ref(france)})
                                    .ref;
            const auto number_root = vm.ProtectReferences(std::array{number});
            CHECK(f.String(f.On(number, "format", "(D)Ljava/lang/String;", {VmValue::Double(1234.5)})) == "1 234,5");
            const auto date =
                f.Static("Ljava/text/DateFormat;", "getDateInstance", "(ILjava/util/Locale;)Ljava/text/DateFormat;",
                         {VmValue::Int(0), VmValue::Ref(france)})
                    .ref;
            const auto date_root = vm.ProtectReferences(std::array{date});
            const auto value = f.New("Ljava/util/Date;", "(J)V", {VmValue::Long(1325462400000LL)});
            const auto value_root = vm.ProtectReferences(std::array{value});
            CHECK(f.String(f.On(date, "format", "(Ljava/util/Date;)Ljava/lang/String;", {VmValue::Ref(value)})) ==
                  "lundi 2 janvier 2012");
            CHECK(f.ledger.Unimplemented().empty());
        });
    }
}

TEST_CASE("WU7-6 ICU51 regex preserves UTF16 groups regions replacement syntax errors and cleanup") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            std::string stage = "unicode";
            INFO(stage);
            {
                const auto pattern = f.Pattern("(\\p{L}+)(\\p{Nd})?");
                const auto pattern_root = vm.ProtectReferences(std::array{pattern});
                const auto matcher = f.On(pattern, "matcher", "(Ljava/lang/CharSequence;)Ljava/util/regex/Matcher;",
                                          {VmValue::Ref(vm.Model().NewString(u"😀éé𝟙!"))})
                                         .ref;
                const auto matcher_root = vm.ProtectReferences(std::array{matcher});
                CHECK(f.On(matcher, "groupCount", "()I").AsInt() == 2);
                CHECK(f.On(matcher, "find", "()Z").AsInt() == 1);
                CHECK(f.On(matcher, "start", "()I").AsInt() == 2);
                CHECK(f.On(matcher, "end", "()I").AsInt() == 6);
                CHECK(f.String(f.On(matcher, "group", "(I)Ljava/lang/String;", {VmValue::Int(1)})) == "éé");
                static_cast<void>(vm.CollectGarbage("live-regex-owner"));
                f.On(matcher, "reset", "(Ljava/lang/CharSequence;)Ljava/util/regex/Matcher;",
                     {VmValue::Ref(f.Text("xx"))});
                CHECK(f.On(matcher, "find", "()Z").AsInt() == 1);
                CHECK_FALSE(f.On(matcher, "group", "(I)Ljava/lang/String;", {VmValue::Int(2)}).ref.IsValid());
                CHECK(f.On(matcher, "start", "(I)I", {VmValue::Int(2)}).AsInt() == -1);
            }
            {
                stage = "transparent";
                const auto p = f.Pattern("a(?=Z)");
                const auto root = vm.ProtectReferences(std::array{p});
                const auto m = f.Matcher(p, "xaZ");
                const auto mr = vm.ProtectReferences(std::array{m});
                f.On(m, "region", "(II)Ljava/util/regex/Matcher;", {VmValue::Int(1), VmValue::Int(2)});
                CHECK(f.On(m, "regionStart", "()I").AsInt() == 1);
                CHECK(f.On(m, "regionEnd", "()I").AsInt() == 2);
                CHECK(f.On(m, "hasTransparentBounds", "()Z").AsInt() == 0);
                CHECK(f.On(m, "matches", "()Z").AsInt() == 0);
                f.On(m, "useTransparentBounds", "(Z)Ljava/util/regex/Matcher;", {VmValue::Int(1)});
                CHECK(f.On(m, "matches", "()Z").AsInt() == 1);
            }
            {
                stage = "anchoring";
                const auto p = f.Pattern("^a$");
                const auto root = vm.ProtectReferences(std::array{p});
                const auto m = f.Matcher(p, "xaZ");
                const auto mr = vm.ProtectReferences(std::array{m});
                f.On(m, "region", "(II)Ljava/util/regex/Matcher;", {VmValue::Int(1), VmValue::Int(2)});
                CHECK(f.On(m, "matches", "()Z").AsInt() == 1);
                f.On(m, "useAnchoringBounds", "(Z)Ljava/util/regex/Matcher;", {VmValue::Int(0)});
                CHECK(f.On(m, "matches", "()Z").AsInt() == 0);
            }
            {
                stage = "empty";
                const auto p = f.Pattern("");
                const auto root = vm.ProtectReferences(std::array{p});
                const auto m = f.On(p, "matcher", "(Ljava/lang/CharSequence;)Ljava/util/regex/Matcher;",
                                    {VmValue::Ref(vm.Model().NewString(u"😀a"))})
                                   .ref;
                const auto mr = vm.ProtectReferences(std::array{m});
                for (int expected : {0, 2, 3}) {
                    CHECK(f.On(m, "find", "()Z").AsInt() == 1);
                    CHECK(f.On(m, "start", "()I").AsInt() == expected);
                }
                CHECK(f.On(m, "find", "()Z").AsInt() == 0);
                CHECK(f.On(m, "hitEnd", "()Z").AsInt() == 1);
            }
            stage = "bad syntax";
            const auto bad = vm.Linker().FindDirectMethod(vm.Linker().ResolveDescriptor("Ljava/util/regex/Pattern;"),
                                                          "compile", "(Ljava/lang/String;)Ljava/util/regex/Pattern;");
            REQUIRE(bad);
            const auto error = vm.Call(*bad, std::array{VmValue::Ref(f.Text("[abc"))});
            REQUIRE(error.exception.IsValid());
            const auto eroot = vm.ProtectReferences(std::array{error.exception});
            CHECK(vm.Linker().Class(error.exception_class).descriptor == "Ljava/util/regex/PatternSyntaxException;");
            CHECK(f.String(f.On(error.exception, "getPattern", "()Ljava/lang/String;")) == "[abc");
            CHECK(f.On(error.exception, "getIndex", "()I").AsInt() >= 0);
            CHECK(f.String(f.On(f.Text("xxaaay"), "replaceAll",
                                "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                                {VmValue::Ref(f.Text("a+")), VmValue::Ref(f.Text("_"))})) == "xx_y");
            const auto before = vm.GuestNativeResourceCount();
            static_cast<void>(vm.CollectGarbage("regex-peers-reclaimed"));
            try {
                vm.RunFinalization();
            } catch (const VmJavaThrow& error) {
                FAIL(error.descriptor << ": " << error.message);
            }
            static_cast<void>(vm.CollectGarbage("regex-peers-reclaimed-finalized"));
            CHECK(vm.GuestNativeResourceCount() < before);
            CHECK(f.ledger.Unimplemented().empty());
        });
    }
}

TEST_CASE("WU7-6 charset enumeration exposes only supported ICU codecs in an immutable case insensitive map") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            const auto map = f.Static("Ljava/nio/charset/Charset;", "availableCharsets", "()Ljava/util/SortedMap;").ref;
            const auto root = vm.ProtectReferences(std::array{map});
            CHECK(f.On(map, "size", "()I").AsInt() == 77);
            for (const char* name : {"US-ASCII", "ISO-8859-1", "UTF-8", "UTF-16", "UTF-16BE", "UTF-16LE"}) {
                const auto item =
                    f.On(map, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", {VmValue::Ref(f.Text(name))}).ref;
                REQUIRE(item.IsValid());
                CHECK(f.String(f.On(item, "name", "()Ljava/lang/String;")) == name);
            }
            CHECK(f.On(map, "containsKey", "(Ljava/lang/Object;)Z", {VmValue::Ref(f.Text("utf-8"))}).AsInt() == 1);
            const auto rejected = f.Invoke(map, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                                           {VmValue::Ref(f.Text("fake")), VmValue::Ref(map)});
            REQUIRE(rejected.exception.IsValid());
            CHECK(vm.Linker().Class(rejected.exception_class).descriptor ==
                  "Ljava/lang/UnsupportedOperationException;");
            CHECK(f.ledger.Unimplemented().empty());
        });
    }
}

TEST_CASE("WU7-6 JNI chars leases keep strings alive across guest cleanup GC") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            auto& strings = f.guest->session->Process().Strings();
            const auto text = f.Text("leased");
            const auto identity = vm.Model().ToIdentity(text);
            const auto access = strings.Acquire(identity, runtime::JniStringAccessKind::chars);
            {
                const auto root = vm.ProtectReferences(std::array{text});
                static_cast<void>(vm.CollectGarbage("active-string-lease"));
                CHECK(strings.Contains(identity));
                CHECK(vm.StringUtf8(text) == "leased");
                strings.Release(identity, access.kind);
            }
            static_cast<void>(vm.CollectGarbage("released-string-lease"));
            CHECK_FALSE(strings.Contains(identity));
        });
    }
}

TEST_CASE("DVM-183 SQL date value types use API 19 BootDex") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        IcuVm fixture(backend);
        fixture.RunOnMainThread([&] {
            auto& vm = fixture.Vm();
            auto& linker = vm.Linker();
            const auto util_date = linker.ResolveDescriptor("Ljava/util/Date;");
            const auto sql_date = linker.ResolveDescriptor("Ljava/sql/Date;");
            const auto sql_time = linker.ResolveDescriptor("Ljava/sql/Time;");
            const auto sql_timestamp = linker.ResolveDescriptor("Ljava/sql/Timestamp;");
            for (const auto type : {sql_date, sql_time, sql_timestamp}) {
                linker.EnsureClassLinked(type);
                const auto& linked = linker.Class(type);
                CHECK(linked.is_boot_dex);
                CHECK_FALSE(linked.is_intrinsic);
                CHECK(linked.super.has_value());
                CHECK(*linked.super == util_date);
                CHECK(linker.IsAssignable(util_date, type));
                for (const auto method : linked.own_virtual_methods) {
                    CHECK(linker.Method(method).kind != MethodKind::intrinsic);
                }
                for (const auto method : linked.own_direct_methods) {
                    CHECK(linker.Method(method).kind != MethodKind::intrinsic);
                }
            }

            const auto date = vm.NewIntrinsicInstance("Ljava/sql/Date;");
            fixture.Construct(date, "Ljava/sql/Date;", "(J)V", {VmValue::Long(0)});
            auto outcome = fixture.Invoke(date, "getTime", "()J");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsLong() == 0);
            outcome = fixture.Invoke(date, "toString", "()Ljava/lang/String;");
            fixture.Checked(outcome);
            CHECK(vm.StringUtf8(outcome.value.ref) == "1970-01-01");
            outcome = fixture.Invoke(date, "getHours", "()I");
            REQUIRE(outcome.exception.IsValid());
            CHECK(linker.Class(outcome.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");

            const auto kept = vm.NewIntrinsicInstance("Ljava/sql/Date;");
            fixture.Construct(kept, "Ljava/sql/Date;", "(J)V", {VmValue::Long(12345)});
            outcome = fixture.Invoke(kept, "getTime", "()J");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsLong() == 12345);

            const auto time = vm.NewIntrinsicInstance("Ljava/sql/Time;");
            fixture.Construct(time, "Ljava/sql/Time;", "(J)V", {VmValue::Long(0)});
            outcome = fixture.Invoke(time, "getTime", "()J");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsLong() == 0);
            outcome = fixture.Invoke(time, "toString", "()Ljava/lang/String;");
            fixture.Checked(outcome);
            CHECK(vm.StringUtf8(outcome.value.ref) == "00:00:00");

            constexpr auto millis = 1'704'067'200'123LL;
            const auto timestamp = vm.NewIntrinsicInstance("Ljava/sql/Timestamp;");
            fixture.Construct(timestamp, "Ljava/sql/Timestamp;", "(J)V", {VmValue::Long(millis)});
            outcome = fixture.Invoke(timestamp, "getTime", "()J");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsLong() == millis);
            outcome = fixture.Invoke(timestamp, "getNanos", "()I");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsInt() == 123000000);
            fixture.Checked(fixture.Invoke(timestamp, "setNanos", "(I)V", {VmValue::Int(7)}));
            outcome = fixture.Invoke(timestamp, "getNanos", "()I");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsInt() == 7);
            outcome = fixture.Invoke(timestamp, "getTime", "()J");
            fixture.Checked(outcome);
            CHECK(outcome.value.AsLong() == 1'704'067'200'000LL);
        });
    }
}

TEST_CASE("WU7-6 guest timezone defaults clone reset and isolate production VM state") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            const auto get = [&] {
                return f.Static("Ljava/util/TimeZone;", "getDefault", "()Ljava/util/TimeZone;").ref;
            };
            const auto set = [&](VmObjectRef zone) {
                f.Static("Ljava/util/TimeZone;", "setDefault", "(Ljava/util/TimeZone;)V", {VmValue::Ref(zone)});
            };
            const auto zone = get();
            const auto root = vm.ProtectReferences(std::array{zone});
            f.On(zone, "setRawOffset", "(I)V", {VmValue::Int(28800000)});
            CHECK(f.On(get(), "getRawOffset", "()I").AsInt() == 0);
            set(zone);
            f.On(zone, "setRawOffset", "(I)V", {VmValue::Int(0)});
            CHECK(f.On(get(), "getRawOffset", "()I").AsInt() == 28800000);
            IcuVm separate(backend);
            separate.RunOnMainThread([&] {
                const auto other = separate.Static("Ljava/util/TimeZone;", "getDefault", "()Ljava/util/TimeZone;").ref;
                CHECK(separate.On(other, "getRawOffset", "()I").AsInt() == 0);
            });
            f.On(zone, "setRawOffset", "(I)V", {VmValue::Int(-12600000)});
            set(zone);
            CHECK(f.On(get(), "getRawOffset", "()I").AsInt() == -12600000);
            set(VmObjectRef{});
            CHECK(f.On(get(), "getRawOffset", "()I").AsInt() == 0);
            const auto method = vm.Linker().FindDirectMethod(vm.Linker().ResolveDescriptor("Ljava/util/TimeZone;"),
                                                             "getTimeZone", "(Ljava/lang/String;)Ljava/util/TimeZone;");
            REQUIRE(method);
            const auto named = vm.Call(*method, std::array{VmValue::Ref(f.Text("CET"))});
            REQUIRE_FALSE(named.exception.IsValid());
            REQUIRE(named.value.ref.IsValid());
            CHECK(f.On(named.value.ref, "getRawOffset", "()I").AsInt() == 3600000);
        });
    }
}

TEST_CASE("DVM-260 guest String backing preserves char array builder substring and value semantics") {
    for (auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            auto& model = vm.Model();
            const auto array =
                model.NewPrimitiveArray(vm.Linker().ResolveDescriptor("[C"), runtime::JniPrimitiveKind::character, 3);
            const auto array_root = vm.ProtectReferences(std::array{array});
            for (runtime::JniSize i = 0; i < 3; ++i)
                model.SetPrimitiveElement(array, i, static_cast<std::uint64_t>('A' + i));
            const auto text = f.New("Ljava/lang/String;", "([C)V", {VmValue::Ref(array)});
            const auto text_root = vm.ProtectReferences(std::array{text});
            const auto sub = f.On(text, "substring", "(II)Ljava/lang/String;", {VmValue::Int(1), VmValue::Int(3)}).ref;
            const auto sub_root = vm.ProtectReferences(std::array{sub});
            const auto builder = f.New("Ljava/lang/StringBuilder;", "()V");
            const auto builder_root = vm.ProtectReferences(std::array{builder});
            f.On(builder, "append", "([C)Ljava/lang/StringBuilder;", {VmValue::Ref(array)});
            const auto snapshot = f.On(builder, "toString", "()Ljava/lang/String;").ref;
            const auto snapshot_root = vm.ProtectReferences(std::array{snapshot});
            model.SetPrimitiveElement(array, 0, 'X');
            f.On(builder, "setCharAt", "(IC)V", {VmValue::Int(0), VmValue::Int('Y')});
            CHECK(vm.StringUtf8(text) == "ABC");
            CHECK(vm.StringUtf8(sub) == "BC");
            CHECK(vm.StringUtf8(snapshot) == "ABC");
            CHECK(f.On(text, "hashCode", "()I").AsInt() == 64578);
            CHECK(f.On(text, "equals", "(Ljava/lang/Object;)Z", {VmValue::Ref(snapshot)}).AsInt() == 1);
            CHECK(f.On(text, "intern", "()Ljava/lang/String;").ref ==
                  f.On(snapshot, "intern", "()Ljava/lang/String;").ref);
            auto& strings = f.guest->session->Process().Strings();
            const auto a = strings.Acquire(model.ToIdentity(text), runtime::JniStringAccessKind::chars);
            const auto b = strings.Acquire(model.ToIdentity(sub), runtime::JniStringAccessKind::critical);
            const auto c = strings.Acquire(model.ToIdentity(snapshot), runtime::JniStringAccessKind::chars);
            CHECK(a.address.Add(sizeof(runtime::JniChar)) == b.address);
            CHECK_FALSE(a.is_copy);
            CHECK_FALSE(b.is_copy);
            CHECK_FALSE(c.is_copy);
            const auto value_field = vm.Linker().FindFieldRecursive(model.ObjectClass(text), "value", "[C");
            REQUIRE(value_field);
            const auto value = VmObjectRef{model.InstanceSlots(text)[vm.Linker().Field(*value_field).slot].bits};
            CHECK(a.address == model.PrimitiveArrayAddress(value));
            CHECK(a.address != c.address);
            CHECK(b.address != c.address);
            strings.Release(model.ToIdentity(text), runtime::JniStringAccessKind::chars);
            strings.Release(model.ToIdentity(sub), runtime::JniStringAccessKind::chars);
            strings.Release(model.ToIdentity(snapshot), runtime::JniStringAccessKind::critical);
            const auto accent = model.NewString(u"\u00e9");
            const auto caps = model.NewString(u"\u00c9");
            CHECK(f.On(accent, "equalsIgnoreCase", "(Ljava/lang/String;)Z", {VmValue::Ref(caps)}).AsInt() == 1);
            CHECK(model.StringChars(f.On(accent, "toUpperCase", "()Ljava/lang/String;").ref) == u"\u00c9");
            const auto parts = f.On(f.Text("one,two,"), "split", "(Ljava/lang/String;)[Ljava/lang/String;",
                                    {VmValue::Ref(f.Text(","))})
                                   .ref;
            CHECK(model.ArrayLength(parts) == 2);
            CHECK(vm.StringUtf8(model.GetObjectElement(parts, 0)) == "one");
            CHECK(vm.StringUtf8(model.GetObjectElement(parts, 1)) == "two");
        });
    }
}

TEST_CASE("DVM-331 orchestrated ROM FrameLayout construction uses host ICU regex without a window") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        OrchestratedApp fixture("fixture.ResultCaller", true, false, {}, {}, true, backend);
        fixture.app->StartApplication();
        const auto startup_gaps = fixture.ledger.Unimplemented().size();
        fixture.RunOnMainThread([&] {
            auto& vm = fixture.app->DexVm().Vm();
            const auto owner = fixture.context->application_base_context;
            const auto frame = vm.NewIntrinsicInstance("Landroid/widget/FrameLayout;");
            const auto roots = vm.ProtectReferences(std::array{owner, frame});
            const auto type = vm.Linker().ResolveDescriptor("Landroid/widget/FrameLayout;");
            const auto initialized = vm.EnsureClassInitialized(type);
            REQUIRE_MESSAGE(!initialized.exception.IsValid(), initialized.exception_message);
            const auto constructor = vm.Linker().FindDirectMethod(type, "<init>", "(Landroid/content/Context;)V");
            REQUIRE(constructor);
            // The same ROM constructor reached from lifecycle onCreate initializes
            // Rect, whose static regex and matcher must execute through host ICU.
            const auto constructed = vm.Call(*constructor, std::array{VmValue::Ref(frame), VmValue::Ref(owner)});
            REQUIRE_MESSAGE(!constructed.exception.IsValid(), constructed.exception_message);
            const auto rect_type = vm.Linker().ResolveDescriptor("Landroid/graphics/Rect;");
            const auto parse = vm.Linker().FindDirectMethod(rect_type, "unflattenFromString",
                                                            "(Ljava/lang/String;)Landroid/graphics/Rect;");
            REQUIRE(parse);
            const auto parsed = vm.Call(*parse, std::array{VmValue::Ref(vm.NewStringUtf8("1 2 3 4"))});
            REQUIRE_MESSAGE(!parsed.exception.IsValid(), parsed.exception_message);
            REQUIRE(parsed.value.ref.IsValid());
            for (const auto& [field, expected] :
                 std::array{std::pair{"left", 1}, std::pair{"top", 2}, std::pair{"right", 3}, std::pair{"bottom", 4}}) {
                const auto id = vm.Linker().FindFieldRecursive(rect_type, field, "I");
                REQUIRE(id);
                CHECK(static_cast<std::int32_t>(
                          vm.Model().InstanceSlots(parsed.value.ref)[vm.Linker().Field(*id).slot].bits) == expected);
            }
            CHECK(fixture.ledger.Unimplemented().size() == startup_gaps);
        });
    }
}

TEST_CASE("DVM-342 Locale executes ROM Java with injected device facts and ICU51") {
    using namespace ogplay;
    using namespace runtime::dexvm;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        IcuVm f(backend, "fr", "CA");
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            auto& linker = vm.Linker();
            const auto direct = [&](const char* owner, const char* name, const char* desc, std::vector<VmValue> args) {
                const auto method = linker.FindDirectMethod(linker.ResolveDescriptor(owner), name, desc);
                REQUIRE(method.has_value());
                return vm.Call(*method, args);
            };
            const auto require_string = [&](const VmCallOutcome& result) {
                REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
                return vm.StringUtf8(result.value.ref);
            };
            const auto expect_exception = [&](const VmCallOutcome& result, const char* descriptor) {
                REQUIRE(result.exception.IsValid());
                CHECK(linker.Class(result.exception_class).descriptor == descriptor);
            };
            const auto on = [&](VmObjectRef receiver, const char* name, const char* desc,
                                std::vector<VmValue> args = {}) {
                const auto owner = vm.Model().ObjectClass(receiver);
                const auto slot = linker.FindVtableIndex(owner, name, desc);
                REQUIRE_MESSAGE(slot.has_value(), name);
                args.insert(args.begin(), VmValue::Ref(receiver));
                return vm.Call(linker.Class(owner).vtable[*slot], args);
            };
            const auto locale_type = linker.ResolveDescriptor("Ljava/util/Locale;");
            CHECK(linker.Class(locale_type).is_boot_dex);
            const auto make = [&](const char* language, const char* country = "", const char* variant = "") {
                const auto value = vm.NewIntrinsicInstance("Ljava/util/Locale;");
                const auto root = vm.ProtectReferences(std::array{value});
                const auto l = vm.NewStringUtf8(language);
                const auto lr = vm.ProtectReferences(std::array{l});
                const auto c = vm.NewStringUtf8(country);
                const auto cr = vm.ProtectReferences(std::array{c});
                const auto v = vm.NewStringUtf8(variant);
                const auto result =
                    *country == '\0' && *variant == '\0'
                        ? direct("Ljava/util/Locale;", "<init>", "(Ljava/lang/String;)V",
                                 {VmValue::Ref(value), VmValue::Ref(l)})
                        : direct("Ljava/util/Locale;", "<init>",
                                 "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                                 {VmValue::Ref(value), VmValue::Ref(l), VmValue::Ref(c), VmValue::Ref(v)});
                REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
                return value;
            };
            const auto def = direct("Ljava/util/Locale;", "getDefault", "()Ljava/util/Locale;", {});
            REQUIRE_FALSE(def.exception.IsValid());
            CHECK(require_string(on(def.value.ref, "toString", "()Ljava/lang/String;")) == "fr_CA");
            CHECK(vm.GetSystemProperty("user.language") == "fr");
            CHECK(vm.GetSystemProperty("user.region") == "CA");
            const auto english_field = linker.FindFieldRecursive(locale_type, "ENGLISH", "Ljava/util/Locale;");
            REQUIRE(english_field.has_value());
            const auto& field = linker.Field(*english_field);
            const VmObjectRef english(linker.Class(field.owner).static_storage[field.slot]);
            CHECK(require_string(on(english, "toString", "()Ljava/lang/String;")) == "en");
            for (const auto [input, expected] : {std::pair{"he", "iw"}, {"id", "in"}, {"yi", "ji"}}) {
                const auto value = make(input);
                const auto root = vm.ProtectReferences(std::array{value});
                CHECK(require_string(on(value, "getLanguage", "()Ljava/lang/String;")) == expected);
            }
            const auto french_language = make("fr");
            const auto french_language_root = vm.ProtectReferences(std::array{french_language});
            CHECK(require_string(on(french_language, "getISO3Language", "()Ljava/lang/String;")) == "fra");
            const auto french = make("fr", "FR");
            const auto french_root = vm.ProtectReferences(std::array{french});
            CHECK(require_string(on(french, "getISO3Language", "()Ljava/lang/String;")) == "fra");
            CHECK(require_string(on(french, "getISO3Country", "()Ljava/lang/String;")) == "FRA");
            const auto cloned = on(french, "clone", "()Ljava/lang/Object;");
            REQUIRE_FALSE(cloned.exception.IsValid());
            const auto clone_root = vm.ProtectReferences(std::array{cloned.value.ref});
            CHECK(cloned.value.ref != french);
            CHECK(on(french, "equals", "(Ljava/lang/Object;)Z", {cloned.value}).value.AsInt() == 1);
            CHECK(on(french, "hashCode", "()I").value.AsInt() == on(cloned.value.ref, "hashCode", "()I").value.AsInt());
            CHECK(require_string(on(french, "getDisplayLanguage", "(Ljava/util/Locale;)Ljava/lang/String;",
                                    {VmValue::Ref(english)})) == "French");
            CHECK(require_string(on(french, "getDisplayCountry", "(Ljava/util/Locale;)Ljava/lang/String;",
                                    {VmValue::Ref(english)})) == "France");
            CHECK(require_string(on(french, "getDisplayName", "(Ljava/util/Locale;)Ljava/lang/String;",
                                    {VmValue::Ref(english)})) == "French (France)");
            const auto variant = make("en", "US", "POSIX");
            const auto variant_root = vm.ProtectReferences(std::array{variant});
            CHECK_FALSE(require_string(on(variant, "getDisplayVariant", "(Ljava/util/Locale;)Ljava/lang/String;",
                                          {VmValue::Ref(english)}))
                            .empty());
            const auto empty = make("");
            const auto empty_root = vm.ProtectReferences(std::array{empty});
            CHECK(require_string(on(empty, "getISO3Language", "()Ljava/lang/String;")).empty());
            CHECK(require_string(on(empty, "getISO3Country", "()Ljava/lang/String;")).empty());
            const auto unknown = make("zz", "ZZ");
            const auto unknown_root = vm.ProtectReferences(std::array{unknown});
            expect_exception(on(unknown, "getISO3Language", "()Ljava/lang/String;"),
                             "Ljava/util/MissingResourceException;");
            expect_exception(on(unknown, "getISO3Country", "()Ljava/lang/String;"),
                             "Ljava/util/MissingResourceException;");
            CHECK(require_string(on(unknown, "getDisplayLanguage", "(Ljava/util/Locale;)Ljava/lang/String;",
                                    {VmValue::Ref(english)})) == "zz");
            const auto available = direct("Ljava/util/Locale;", "getAvailableLocales", "()[Ljava/util/Locale;", {});
            REQUIRE_FALSE(available.exception.IsValid());
            const auto available_root = vm.ProtectReferences(std::array{available.value.ref});
            REQUIRE(vm.Model().ArrayLength(available.value.ref) > 0);
            vm.Model().SetObjectElement(available.value.ref, 0, VmObjectRef{});
            const auto second = direct("Ljava/util/Locale;", "getAvailableLocales", "()[Ljava/util/Locale;", {});
            REQUIRE_FALSE(second.exception.IsValid());
            CHECK(second.value.ref != available.value.ref);
            CHECK(vm.Model().GetObjectElement(second.value.ref, 0).IsValid());
            // DVM-113: ISO tables remain cached in Java and each public result is cloned.
            for (const auto* name : {"getISOLanguages", "getISOCountries"}) {
                const auto first = direct("Ljava/util/Locale;", name, "()[Ljava/lang/String;", {});
                REQUIRE_FALSE(first.exception.IsValid());
                const auto first_root = vm.ProtectReferences(std::array{first.value.ref});
                CHECK(vm.Model().ArrayLength(first.value.ref) ==
                      (std::string_view(name) == "getISOLanguages" ? 559 : 249));
                vm.Model().SetObjectElement(first.value.ref, 0, VmObjectRef{});
                const auto next = direct("Ljava/util/Locale;", name, "()[Ljava/lang/String;", {});
                REQUIRE_FALSE(next.exception.IsValid());
                CHECK(next.value.ref != first.value.ref);
                CHECK(vm.Model().GetObjectElement(next.value.ref, 0).IsValid());
            }
            const auto changed =
                direct("Ljava/util/Locale;", "setDefault", "(Ljava/util/Locale;)V", {VmValue::Ref(french)});
            REQUIRE_FALSE(changed.exception.IsValid());
            CHECK(direct("Ljava/util/Locale;", "getDefault", "()Ljava/util/Locale;", {}).value.ref == french);
            // Configuration's existing layout-direction boundary supports en/zh.
            REQUIRE_FALSE(direct("Ljava/util/Locale;", "setDefault", "(Ljava/util/Locale;)V", {VmValue::Ref(english)})
                              .exception.IsValid());
            const auto system =
                direct("Landroid/content/res/Resources;", "getSystem", "()Landroid/content/res/Resources;", {});
            REQUIRE_MESSAGE(!system.exception.IsValid(), system.exception_message);
            const auto resources = system.value.ref;
            REQUIRE(resources.IsValid());
            const auto config = on(resources, "getConfiguration", "()Landroid/content/res/Configuration;");
            REQUIRE_FALSE(config.exception.IsValid());
            const auto config_root = vm.ProtectReferences(std::array{config.value.ref});
            const auto locale_field =
                linker.FindFieldRecursive(vm.Model().ObjectClass(config.value.ref), "locale", "Ljava/util/Locale;");
            REQUIRE(locale_field.has_value());
            CHECK(vm.Model().InstanceSlots(config.value.ref)[linker.Field(*locale_field).slot].bits == english.Value());
            CHECK(require_string(on(vm.NewStringUtf8("Ä"), "toLowerCase", "(Ljava/util/Locale;)Ljava/lang/String;",
                                    {VmValue::Ref(english)})) == "ä");
            const auto turkish = make("tr");
            const auto turkish_root = vm.ProtectReferences(std::array{turkish});
            CHECK(require_string(on(vm.NewStringUtf8("I"), "toLowerCase", "(Ljava/util/Locale;)Ljava/lang/String;",
                                    {VmValue::Ref(turkish)})) == "ı");
            const auto chinese_field = linker.FindFieldRecursive(locale_type, "CHINESE", "Ljava/util/Locale;");
            REQUIRE(chinese_field.has_value());
            const auto& cf = linker.Field(*chinese_field);
            const VmObjectRef chinese(linker.Class(cf.owner).static_storage[cf.slot]);
            REQUIRE_FALSE(direct("Ljava/util/Locale;", "setDefault", "(Ljava/util/Locale;)V", {VmValue::Ref(chinese)})
                              .exception.IsValid());
            CHECK(direct("Ljava/util/Locale;", "getDefault", "()Ljava/util/Locale;", {}).value.ref == chinese);
            const auto requested =
                f.New("Landroid/content/res/Configuration;", "(Landroid/content/res/Configuration;)V", {config.value});
            const auto requested_root = vm.ProtectReferences(std::array{requested});
            f.On(requested, "setLocale", "(Ljava/util/Locale;)V", {VmValue::Ref(chinese)});
            f.On(resources, "updateConfiguration",
                 "(Landroid/content/res/Configuration;Landroid/util/DisplayMetrics;)V",
                 {VmValue::Ref(requested), VmValue::Ref(VmObjectRef{})});
            const auto updated = f.On(resources, "getConfiguration", "()Landroid/content/res/Configuration;");
            const VmObjectRef updated_locale{
                vm.Model().InstanceSlots(updated.ref)[linker.Field(*locale_field).slot].bits};
            CHECK(f.String(f.On(updated_locale, "getLanguage", "()Ljava/lang/String;")) == "zh");
        });
    }
}

TEST_CASE("DVM-376 Android Time uses fixed Clock and API19 guest date rules") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend);
        IcuVm f(backend);
        f.RunOnMainThread([&] {
            auto& vm = f.Vm();
            constexpr auto owner = "Landroid/text/format/Time;";
            constexpr auto text_signature = "Ljava/lang/String;";
            constexpr std::int64_t now = 1704045845000LL;  // 2023-12-31 18:04:05Z
            f.context->uptime_nanos = (now - 1400000000000LL) * 1'000'000;

            const auto new_time = [&](const char* zone) {
                return f.New(owner, "(Ljava/lang/String;)V", {VmValue::Ref(f.Text(zone))});
            };
            const auto time = new_time("GMT+8");
            const auto root = vm.ProtectReferences(std::array{time});
            const auto slot = [&](const char* name, const char* type = "I") {
                const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(time), name, type);
                REQUIRE_MESSAGE(field, name);
                return vm.Linker().Field(*field).slot;
            };
            const auto get = [&](VmObjectRef object, const char* name, const char* type = "I") {
                return vm.Model().InstanceSlots(object)[slot(name, type)].bits;
            };
            const auto format = [&](VmObjectRef object, const char* pattern) {
                return f.String(
                    f.On(object, "format", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(f.Text(pattern))}));
            };
            const auto millis = [&](VmObjectRef object, bool ignore_dst = false) {
                return f.On(object, "toMillis", "(Z)J", {VmValue::Int(ignore_dst)}).AsLong();
            };
            const auto set = [&](VmObjectRef object, std::int64_t value) {
                f.On(object, "set", "(J)V", {VmValue::Long(value)});
            };
            const auto basic = [&](VmObjectRef object) {
                return f.String(f.On(object, "format2445", "()Ljava/lang/String;"));
            };
            const auto rfc3339 = [&](VmObjectRef object, bool all_day = false) {
                return f.String(f.On(object, "format3339", "(Z)Ljava/lang/String;", {VmValue::Int(all_day)}));
            };
            const auto expect_error = [&](const VmCallOutcome& outcome, std::string_view type) {
                REQUIRE_MESSAGE(outcome.exception.IsValid(), type);
                CHECK(vm.Linker().Class(outcome.exception_class).descriptor == type);
            };

            f.On(time, "setToNow", "()V");
            CHECK(get(time, "year") == 2024);
            CHECK(get(time, "month") == 0);
            CHECK(get(time, "monthDay") == 1);
            CHECK(get(time, "weekDay") == 1);
            CHECK(get(time, "yearDay") == 0);
            CHECK(get(time, "gmtoff", "J") == 28800);
            CHECK(millis(time) == now);
            CHECK(basic(time) == "20240101T020405");
            CHECK(rfc3339(time) == "2024-01-01T02:04:05.000+08:00");
            CHECK(format(time, "%A %a %B %b %-B %j %u %G-%V %z %%") ==
                  "Monday Mon January Jan January 001 1 2024-01 +0800 %");
            CHECK(format(time, "%c|%x|%X") == "Jan 1, 2024, 2:04:05 AM|January 1, 2024|2:04:05 AM");
            CHECK(f.String(f.On(time, "toString", "()Ljava/lang/String;")) ==
                  "20240101T020405GMT+8(1,0,28800,0,1704045845)");
            expect_error(
                f.Invoke(time, "format", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(f.Text("%Q"))}),
                "Ljava/lang/UnsupportedOperationException;");

            vm.Model().InstanceSlots(time)[slot("minute")] = {64, SlotTag::cat1};
            CHECK(millis(time, true) == now + 3600000);
            CHECK(get(time, "minute") == 64);
            CHECK(f.On(time, "normalize", "(Z)J", {VmValue::Int(1)}).AsLong() == now + 3600000);
            CHECK(get(time, "minute") == 4);
            CHECK(get(time, "hour") == 3);
            set(time, now + 999);
            CHECK(millis(time) == now);
            f.On(time, "switchTimezone", "(Ljava/lang/String;)V", {VmValue::Ref(f.Text("UTC"))});
            CHECK(basic(time) == "20231231T180405Z");
            CHECK(rfc3339(time) == "2023-12-31T18:04:05.000Z");
            CHECK(millis(time) == now);

            const auto east = new_time("America/New_York");
            const auto east_root = vm.ProtectReferences(std::array{east});
            set(east, 1710053999000LL);
            CHECK(basic(east) == "20240310T015959");
            CHECK(get(east, "isDst") == 0);
            CHECK(format(east, "%Z %z") == "EST -0500");
            CHECK(millis(east) == 1710053999000LL);
            set(east, 1710054000000LL);
            CHECK(basic(east) == "20240310T030000");
            CHECK(get(east, "isDst") == 1);
            CHECK(format(east, "%Z %z") == "EDT -0400");
            CHECK(millis(east) == 1710054000000LL);
            CHECK(rfc3339(east) == "2024-03-10T03:00:00.000-04:00");
            for (auto value : {1730611800000LL, 1730615400000LL}) {
                set(east, value);
                CHECK(basic(east) == "20241103T013000");
                CHECK(millis(east) == value);
            }
            f.On(east, "set", "(IIIIII)V",
                 {VmValue::Int(0), VmValue::Int(30), VmValue::Int(2), VmValue::Int(10), VmValue::Int(2),
                  VmValue::Int(2024)});
            CHECK(millis(east, true) == -1);

            const auto zone =
                f.Static("Ljava/util/TimeZone;", "getTimeZone", "(Ljava/lang/String;)Ljava/util/TimeZone;",
                         {VmValue::Ref(f.Text("America/New_York"))});
            f.Static("Ljava/util/TimeZone;", "setDefault", "(Ljava/util/TimeZone;)V", {zone});
            const auto default_time = f.New(owner, "()V");
            const auto default_root = vm.ProtectReferences(std::array{default_time});
            CHECK(vm.StringUtf8(VmObjectRef(get(default_time, "timezone", text_signature))) == "America/New_York");
            f.On(default_time, "setToNow", "()V");
            CHECK(basic(default_time) == "20231231T130405");
            CHECK(f.Static(owner, "compare", "(Landroid/text/format/Time;Landroid/text/format/Time;)I",
                           {VmValue::Ref(time), VmValue::Ref(default_time)})
                      .AsInt() == 0);

            const auto parse = [&](const char* name, const char* value) {
                return f.On(time, name, "(Ljava/lang/String;)Z", {VmValue::Ref(f.Text(value))}).AsInt();
            };
            CHECK(parse("parse3339", "2024-01-01T02:30:00.999+02:00") == 1);
            CHECK(basic(time) == "20240101T003000Z");
            CHECK(millis(time) == 1704069000000LL);
            CHECK(get(time, "isDst") == UINT32_MAX);
            CHECK(get(time, "gmtoff", "J") == 0);
            CHECK(parse("parse3339", "2024-01-02T04:05:06.000Z") == 1);
            CHECK(rfc3339(time) == "2024-01-02T04:05:06.000Z");
            CHECK(parse("parse3339", "2024-02-29") == 0);
            CHECK(get(time, "allDay", "Z") == 1);
            CHECK(basic(time) == "20240229");
            CHECK(rfc3339(time, true) == "2024-02-29");
            CHECK(parse("parse", "20240229T120000Z") == 1);
            CHECK(basic(time) == "20240229T120000Z");
            expect_error(f.Invoke(time, "parse3339", "(Ljava/lang/String;)Z", {VmValue::Ref(f.Text("bad"))}),
                         "Landroid/util/TimeFormatException;");
            CHECK(parse("parse", "20240229") == 0);
            vm.Model().InstanceSlots(time)[slot("hour")] = {1, SlotTag::cat1};
            expect_error(f.Invoke(time, "normalize", "(Z)J", {VmValue::Int(0)}),
                         "Ljava/lang/IllegalArgumentException;");
        });
    }
}

TEST_CASE("ROM TextUtils layout direction uses pinned host ICU likely subtags and scripts") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        IcuVm fixture(backend);
        fixture.RunOnMainThread([&] {
            for (const auto& [language, script, direction] :
                 std::array{std::tuple{"en", "Latn", 0}, std::tuple{"zh", "Hans", 0}, std::tuple{"ar", "Arab", 1}}) {
                const auto locale = fixture.Vm().NewIntrinsicInstance("Ljava/util/Locale;");
                const auto root = fixture.Vm().ProtectReferences(std::array{locale});
                fixture.Construct(locale, "Ljava/util/Locale;", "(Ljava/lang/String;)V",
                                  {VmValue::Ref(fixture.Text(language))});
                const auto maximized =
                    fixture
                        .Static("Llibcore/icu/ICU;", "addLikelySubtags", "(Ljava/lang/String;)Ljava/lang/String;",
                                {VmValue::Ref(fixture.Text(language))})
                        .ref;
                const auto maximized_root = fixture.Vm().ProtectReferences(std::array{maximized});
                const auto actual = fixture
                                        .Static("Llibcore/icu/ICU;", "getScript",
                                                "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(maximized)})
                                        .ref;
                CHECK(fixture.Vm().StringUtf8(actual) == script);
                CHECK(fixture
                          .Static("Landroid/text/TextUtils;", "getLayoutDirectionFromLocale", "(Ljava/util/Locale;)I",
                                  {VmValue::Ref(locale)})
                          .AsInt() == direction);
            }
        });
    }
}

TEST_CASE("core ROM Character executes every native through host ICU51") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        OrchestratedApp fixture("fixture.ResultCaller", true, false, {}, {}, true, backend);
        fixture.app->StartApplication();
        fixture.RunOnMainThread([&] {
            auto& vm = fixture.app->DexVm().Vm();
            const auto invoke = [&](const char* owner, const char* name, const char* signature,
                                    std::vector<VmValue> args) {
                const auto id = vm.Linker().FindDirectMethod(vm.Linker().ResolveDescriptor(owner), name, signature);
                REQUIRE_MESSAGE(id, name);
                const auto result = vm.Call(*id, args);
                REQUIRE_MESSAGE(!result.exception.IsValid(), name, ": ", result.exception_message);
                return result.value;
            };
            const auto character = [&](const char* name, const char* signature, std::vector<VmValue> args) {
                return invoke("Ljava/lang/Character;", name, signature, std::move(args));
            };
            // ICU51/AOSP java_lang_Character.cpp semantics, including non-ASCII paths.
            for (const auto& [name, signature, input, expected] :
                 std::vector<std::tuple<const char*, const char*, int, int>>{
                     {"getDirectionalityImpl", "(I)B", 0x0627, 13},
                     {"getTypeImpl", "(I)I", 0x216b, 10},
                     {"getNumericValueImpl", "(I)I", 0x216b, 12},
                     {"getNumericValueImpl", "(I)I", 0x00bd, -2},
                     {"getNumericValueImpl", "(I)I", 0x2603, -1},
                     {"isAlphabetic", "(I)Z", 0x03b1, 1},
                     {"isDefinedImpl", "(I)Z", 0x0378, 0},
                     {"isDigitImpl", "(I)Z", 0x0665, 1},
                     {"isIdentifierIgnorableImpl", "(I)Z", 0, 1},
                     {"isIdeographic", "(I)Z", 0x4e00, 1},
                     {"isLetterImpl", "(I)Z", 0x03b1, 1},
                     {"isLetterOrDigitImpl", "(I)Z", 0x0665, 1},
                     {"isLowerCaseImpl", "(I)Z", 0x03b1, 1},
                     {"isMirroredImpl", "(I)Z", '(', 1},
                     {"isSpaceCharImpl", "(I)Z", 0x00a0, 1},
                     {"isTitleCaseImpl", "(I)Z", 0x01c5, 1},
                     {"isUnicodeIdentifierPartImpl", "(I)Z", 0x0665, 1},
                     {"isUnicodeIdentifierStartImpl", "(I)Z", 0x03b1, 1},
                     {"isUpperCaseImpl", "(I)Z", 0x0391, 1},
                     {"isWhitespaceImpl", "(I)Z", 0x00a0, 0},
                     {"ofImpl", "(I)I", 'A', 1},
                     {"toLowerCaseImpl", "(I)I", 0x0391, 0x03b1},
                     {"toTitleCaseImpl", "(I)I", 0x01c6, 0x01c5},
                     {"toUpperCaseImpl", "(I)I", 0x03b1, 0x0391},
                     // ROM performs the directionality mapping and numeric letter adjustment.
                     {"getDirectionality", "(I)B", 0x0627, 2},
                     {"getNumericValue", "(I)I", 'A', 10},
                     {"getType", "(C)I", 0x03b1, 2},
                     {"getType", "(I)I", 0x03b1, 2},
                     {"isDefined", "(C)Z", 0x03b1, 1},
                     {"isDefined", "(I)Z", 0x03b1, 1},
                     {"isTitleCase", "(C)Z", 0x01c5, 1},
                     {"toTitleCase", "(C)C", 0x01c6, 0x01c5},
                     {"isIdentifierIgnorable", "(C)Z", 0, 1},
                     {"isJavaIdentifierStart", "(C)Z", 0x03b1, 1},
                     {"isJavaIdentifierPart", "(C)Z", 0x0665, 1}}) {
                INFO(std::string(name));
                CHECK(character(name, signature, {VmValue::Int(input)}).AsInt() == expected);
            }
            CHECK(character("digitImpl", "(II)I", {VmValue::Int(0x0665), VmValue::Int(10)}).AsInt() == 5);
            CHECK(vm.StringUtf8(character("getNameImpl", "(I)Ljava/lang/String;", {VmValue::Int('A')}).ref) ==
                  "LATIN CAPITAL LETTER A");
            CHECK_FALSE(character("getNameImpl", "(I)Ljava/lang/String;", {VmValue::Int(0x0378)}).ref.IsValid());
            const auto alias = vm.NewStringUtf8("BASIC_LATIN");
            const auto root = vm.ProtectReferences(std::array{alias});
            CHECK(character("forNameImpl", "(Ljava/lang/String;)I", {VmValue::Ref(alias)}).AsInt() == 1);
            const auto for_name = vm.Linker().FindDirectMethod(vm.Linker().ResolveDescriptor("Ljava/lang/Character;"),
                                                               "forNameImpl", "(Ljava/lang/String;)I");
            REQUIRE(for_name);
            const auto null_name = vm.Call(*for_name, std::array{VmValue::Ref(VmObjectRef{})});
            REQUIRE(null_name.exception.IsValid());
            CHECK(vm.Linker().Class(null_name.exception_class).descriptor == "Ljava/lang/NullPointerException;");
            const auto block = invoke("Ljava/lang/Character$UnicodeBlock;", "forName",
                                      "(Ljava/lang/String;)Ljava/lang/Character$UnicodeBlock;", {VmValue::Ref(alias)});
            CHECK(block.ref == invoke("Ljava/lang/Character$UnicodeBlock;", "of",
                                      "(I)Ljava/lang/Character$UnicodeBlock;", {VmValue::Int('A')})
                                   .ref);
        });
    }
}

TEST_CASE("ICU51 Normalizer NFC NFD and normalized predicates") {
    IcuVm f(InterpreterBackend::threaded);
    f.RunOnMainThread([&] {
        for (const auto& [mode, input, expected] : std::array{std::tuple{4, "é", "é"}, std::tuple{2, "é", "é"}}) {
            CHECK(f.String(f.Static("Llibcore/icu/NativeNormalizer;", "normalizeImpl",
                                    "(Ljava/lang/String;I)Ljava/lang/String;",
                                    {VmValue::Ref(f.Text(input)), VmValue::Int(mode)})) == expected);
            CHECK(f.Static("Llibcore/icu/NativeNormalizer;", "isNormalizedImpl", "(Ljava/lang/String;I)Z",
                           {VmValue::Ref(f.Text(expected)), VmValue::Int(mode)})
                      .AsInt() == 1);
            CHECK(f.Static("Llibcore/icu/NativeNormalizer;", "isNormalizedImpl", "(Ljava/lang/String;I)Z",
                           {VmValue::Ref(f.Text(input)), VmValue::Int(mode)})
                      .AsInt() == 0);
        }
    });
}

TEST_CASE("ICU51 converters fixed CJK bytes and malformed REPLACE REPORT") {
    IcuVm f(InterpreterBackend::threaded);
    f.RunOnMainThread([&] {
        auto& vm = f.Vm();
        const auto action_type = vm.Linker().ResolveDescriptor("Ljava/nio/charset/CodingErrorAction;");
        f.Checked(vm.EnsureClassInitialized(action_type));
        const auto field =
            vm.Linker().FindFieldRecursive(action_type, "REPLACE", "Ljava/nio/charset/CodingErrorAction;");
        REQUIRE(field);
        const auto replace = VmObjectRef{vm.Linker().Class(action_type).static_storage[vm.Linker().Field(*field).slot]};
        for (const auto& [name, bytes] : std::array{std::pair{"GBK", std::array{0xd6, 0xd0, 0xce, 0xc4}},
                                                    std::pair{"Big5", std::array{0xa4, 0xa4, 0xa4, 0xe5}},
                                                    std::pair{"Shift_JIS", std::array{0x92, 0x86, 0x95, 0xb6}}}) {
            INFO(std::string(name));
            const auto charset =
                f.Static("Ljava/nio/charset/Charset;", "forName", "(Ljava/lang/String;)Ljava/nio/charset/Charset;",
                         {VmValue::Ref(f.Text(name))})
                    .ref;
            const auto charset_root = vm.ProtectReferences(std::array{charset});
            const auto text = f.Text("中文");
            const auto text_root = vm.ProtectReferences(std::array{text});
            const auto encoded = f.On(text, "getBytes", "(Ljava/nio/charset/Charset;)[B", {VmValue::Ref(charset)}).ref;
            const auto encoded_root = vm.ProtectReferences(std::array{encoded});
            REQUIRE(vm.Model().ArrayLength(encoded) == 4);
            for (int i = 0; i < 4; ++i)
                CHECK((vm.Model().GetPrimitiveElement(encoded, i) & 255U) ==
                      static_cast<unsigned>(bytes[static_cast<std::size_t>(i)]));
            const auto decoded = f.New("Ljava/lang/String;", "([BLjava/nio/charset/Charset;)V",
                                       {VmValue::Ref(encoded), VmValue::Ref(charset)});
            CHECK(vm.StringUtf8(decoded) == "中文");
            const auto decoder = f.On(charset, "newDecoder", "()Ljava/nio/charset/CharsetDecoder;").ref;
            const auto decoder_root = vm.ProtectReferences(std::array{decoder});
            const auto bad =
                vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[B"), runtime::JniPrimitiveKind::byte, 2);
            const auto bad_root = vm.ProtectReferences(std::array{bad});
            vm.Model().SetPrimitiveElement(bad, 0, 0x81);
            vm.Model().SetPrimitiveElement(bad, 1, 0x20);
            const auto input =
                f.Static("Ljava/nio/ByteBuffer;", "wrap", "([B)Ljava/nio/ByteBuffer;", {VmValue::Ref(bad)}).ref;
            const auto input_root = vm.ProtectReferences(std::array{input});
            const auto report =
                f.Invoke(decoder, "decode", "(Ljava/nio/ByteBuffer;)Ljava/nio/CharBuffer;", {VmValue::Ref(input)});
            REQUIRE(report.exception.IsValid());
            CHECK(vm.Linker().Class(report.exception_class).descriptor == "Ljava/nio/charset/MalformedInputException;");
            f.On(decoder, "onMalformedInput", "(Ljava/nio/charset/CodingErrorAction;)Ljava/nio/charset/CharsetDecoder;",
                 {VmValue::Ref(replace)});
            f.On(input, "rewind", "()Ljava/nio/Buffer;");
            const auto chars =
                f.On(decoder, "decode", "(Ljava/nio/ByteBuffer;)Ljava/nio/CharBuffer;", {VmValue::Ref(input)}).ref;
            const auto chars_root = vm.ProtectReferences(std::array{chars});
            CHECK(f.String(f.On(chars, "toString", "()Ljava/lang/String;")) == "� ");
            const auto encoder = f.On(charset, "newEncoder", "()Ljava/nio/charset/CharsetEncoder;").ref;
            const auto encoder_root = vm.ProtectReferences(std::array{encoder});
            const auto malformed = vm.Model().NewString(std::u16string{static_cast<char16_t>(0xd800), u'X'});
            const auto malformed_root = vm.ProtectReferences(std::array{malformed});
            const auto characters =
                f.Static("Ljava/nio/CharBuffer;", "wrap", "(Ljava/lang/CharSequence;)Ljava/nio/CharBuffer;",
                         {VmValue::Ref(malformed)})
                    .ref;
            const auto characters_root = vm.ProtectReferences(std::array{characters});
            const auto error =
                f.Invoke(encoder, "encode", "(Ljava/nio/CharBuffer;)Ljava/nio/ByteBuffer;", {VmValue::Ref(characters)});
            REQUIRE(error.exception.IsValid());
            CHECK(vm.Linker().Class(error.exception_class).descriptor == "Ljava/nio/charset/MalformedInputException;");
            f.On(encoder, "onMalformedInput", "(Ljava/nio/charset/CodingErrorAction;)Ljava/nio/charset/CharsetEncoder;",
                 {VmValue::Ref(replace)});
            f.On(characters, "rewind", "()Ljava/nio/Buffer;");
            const auto output =
                f.On(encoder, "encode", "(Ljava/nio/CharBuffer;)Ljava/nio/ByteBuffer;", {VmValue::Ref(characters)}).ref;
            const auto output_root = vm.ProtectReferences(std::array{output});
            CHECK(f.On(output, "remaining", "()I").AsInt() > 0);
        }
    });
}
