#include "bootdex_library_fixture.h"
#include "interpreter_backends.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <string>
#include <tuple>

#include "../runtime/native_library_fixture.h"
#include <vector>

using namespace ogplay::test::bootdex_library;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("DVM-104 NativeBN tokens are isolated checked and swept with BigInt owners") {
    Dvm87Vm f;
    const auto baseline = f.vm.BigInts().Size();
    const auto owner = f.vm.NewIntrinsicInstance("Ljava/math/BigInt;");
    f.Construct(owner, "Ljava/math/BigInt;", "()V");
    auto call = [&](const char* name, const char* sig, std::vector<VmValue> args) {
        return f.Virtual(owner, name, sig, args);
    };
    f.RequireOk(call("putLongInt", "(J)V", {VmValue::Long(INT64_MIN)}));
    const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(owner), "bignum", "J");
    REQUIRE(field);
    const auto slot = f.linker.Field(*field).slot;
    const auto slots = f.model.InstanceSlots(owner);
    const auto token =
        static_cast<std::uint64_t>(slots[slot].bits) | (static_cast<std::uint64_t>(slots[slot + 1].bits) << 32U);
    CHECK(f.vm.BigInts().ToString(token, 10) == "-9223372036854775808");
    CHECK(f.vm.BigInts().Size() == baseline + 1);
    const auto gcd =
        f.Static("Ljava/math/NativeBN;", "BN_gcd", "(JJJ)V",
                 {VmValue::Long(static_cast<std::int64_t>(token)), VmValue::Long(static_cast<std::int64_t>(token)),
                  VmValue::Long(static_cast<std::int64_t>(token))});
    f.RequireOk(gcd);

    Dvm87Vm other;
    CHECK_THROWS(other.vm.BigInts().Require(token));
    const VmExecutionLockScope lock(f.vm.ExecutionLock());
    static_cast<void>(f.vm.CollectGarbage());
    const auto deadline = ogplay::hal::Clock::SteadyTimestampNs() + UINT64_C(5000000000);
    while (f.vm.BigInts().Size() != baseline && ogplay::hal::Clock::SteadyTimestampNs() < deadline) {
        f.vm.ExecutionLock().YieldToWaiter();
        static_cast<void>(f.vm.CollectGarbage());
    }
    CHECK(f.vm.BigInts().Size() == baseline);
    CHECK_THROWS(f.vm.BigInts().Require(token));
}

TEST_CASE("DVM-106 BigInteger certificate values preserve long signed encodings") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Dvm87Vm f(backend);

        struct Case {
            const char* bytes;
            const char* decimal;
            const char* hex;
            int bits;
        };

        for (const auto& value : std::array{
                 Case{"00", "0", "0", 0},
                 Case{"01", "1", "1", 1},
                 Case{"ff", "-1", "-1", 0},
                 Case{"7f", "127", "7f", 7},
                 Case{"0080", "128", "80", 8},
                 Case{"80", "-128", "-80", 7},
                 Case{"ff7f", "-129", "-81", 8},
                 Case{"0100000000", "4294967296", "100000000", 33},
                 Case{"ff00000000", "-4294967296", "-100000000", 32},
                 Case{"00ffffffffffffffff", "18446744073709551615", "ffffffffffffffff", 64},
                 Case{"010000000000000000", "18446744073709551616", "10000000000000000", 65},
                 Case{"ff0000000000000000", "-18446744073709551616", "-10000000000000000", 64},
                 Case{"00ffffffffffffffffffffffffffffffffffffffff", "1461501637330902918203684832716283019655932542975",
                      "ffffffffffffffffffffffffffffffffffffffff", 160},
                 Case{"8000000000000000000000000000000000000000", "-730750818665451459101842416358141509827966271488",
                      "-8000000000000000000000000000000000000000", 159},
                 Case{"1234567890abcdef1234567890abcdef12345678", "103929005307927756724354605802047639613112342136",
                      "1234567890abcdef1234567890abcdef12345678", 157},
             }) {
            CAPTURE(value.decimal);
            std::vector<std::byte> data;
            for (std::size_t i = 0; value.bytes[i]; i += 2)
                data.push_back(static_cast<std::byte>(std::stoul(std::string(value.bytes + i, 2), nullptr, 16)));
            const auto array = f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte,
                                                         static_cast<JniSize>(data.size()));
            f.model.WriteByteRegion(array, 0, data);
            const auto array_root = f.vm.ProtectReferences(std::array{array});
            const auto integer = f.vm.NewIntrinsicInstance("Ljava/math/BigInteger;");
            const auto root = f.vm.ProtectReferences(std::array{integer});
            f.Construct(integer, "Ljava/math/BigInteger;", "([B)V", {VmValue::Ref(array)});
            const auto decimal = f.Virtual(integer, "toString", "()Ljava/lang/String;");
            f.RequireOk(decimal);
            CHECK(f.vm.StringUtf8(decimal.value.ref) == value.decimal);
            CHECK(f.Virtual(integer, "bitLength", "()I").value.AsInt() == value.bits);
            const auto output = f.Virtual(integer, "toByteArray", "()[B");
            f.RequireOk(output);
            CHECK(f.model.ReadByteRegion(output.value.ref, 0, f.model.ArrayLength(output.value.ref)) == data);
            const auto hex = f.Virtual(integer, "toString", "(I)Ljava/lang/String;", {VmValue::Int(16)});
            f.RequireOk(hex);
            CHECK(f.vm.StringUtf8(hex.value.ref) == value.hex);
            const auto from_decimal = f.vm.NewIntrinsicInstance("Ljava/math/BigInteger;");
            const auto decimal_root = f.vm.ProtectReferences(std::array{from_decimal});
            f.Construct(from_decimal, "Ljava/math/BigInteger;", "(Ljava/lang/String;)V",
                        {VmValue::Ref(f.vm.NewStringUtf8(value.decimal))});
            const auto parsed = f.Virtual(from_decimal, "toByteArray", "()[B");
            f.RequireOk(parsed);
            CHECK(f.model.ReadByteRegion(parsed.value.ref, 0, f.model.ArrayLength(parsed.value.ref)) == data);
            static_cast<void>(f.vm.CollectGarbage());
            CHECK(f.vm.StringUtf8(f.Virtual(integer, "toString", "()Ljava/lang/String;").value.ref) == value.decimal);
        }
    }
}

TEST_CASE("NativeBN decimal input preserves prefix count sign and bounded failure") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Dvm87Vm f(backend);
        const auto allocated = f.Static("Ljava/math/NativeBN;", "BN_new", "()J", {});
        f.RequireOk(allocated);
        const auto token = allocated.value;
        const auto parse = [&](const std::string& text) {
            return f.Static("Ljava/math/NativeBN;", "BN_dec2bn", "(JLjava/lang/String;)I",
                            {token, VmValue::Ref(f.vm.NewStringUtf8(text))});
        };
        for (const auto& value : std::array{std::pair{"-0000", "0"}, std::pair{"0000123x", "123"},
                                            std::pair{"-18446744073709551617!", "-18446744073709551617"}}) {
            const auto parsed = parse(value.first);
            f.RequireOk(parsed);
            const auto expected_count = std::string(value.first).find_first_of("x!");
            CHECK(parsed.value.AsInt() == static_cast<int>(expected_count == std::string::npos
                                                               ? std::string(value.first).size()
                                                               : expected_count));
            CHECK(f.vm.BigInts().ToString(static_cast<std::uint64_t>(token.AsLong()), 10) == value.second);
        }
        for (const auto* invalid : {"", "-", "+1", "x1"}) {
            const auto result = parse(invalid);
            f.RequireOk(result);
            CHECK(result.value.AsInt() == 0);
        }
        const auto null = f.Static("Ljava/math/NativeBN;", "BN_dec2bn", "(JLjava/lang/String;)I",
                                   {token, VmValue::Ref(VmObjectRef{})});
        REQUIRE(null.exception.IsValid());
        CHECK(f.linker.Class(null.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        for (const auto size : {200000U, 1048577U}) {
            const auto rejected = parse(std::string(size, '9'));
            REQUIRE(rejected.exception.IsValid());
            CHECK(f.linker.Class(rejected.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        }
        CHECK(f.vm.BigInts().ToString(static_cast<std::uint64_t>(token.AsLong()), 10) == "-18446744073709551617");
        f.vm.BigInts().Free(static_cast<std::uint64_t>(token.AsLong()));
    }
}

TEST_CASE("DVM-106 NativeBN unsigned and limb codecs preserve magnitude and validate length") {
    Dvm87Vm f;
    const auto native = [&](const char* name, const char* sig, std::vector<VmValue> args) {
        auto result = f.Static("Ljava/math/NativeBN;", name, sig, args);
        f.RequireOk(result);
        return result.value;
    };
    const auto token = native("BN_new", "()J", {});
    const auto bytes = f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte, 9);
    const auto bytes_root = f.vm.ProtectReferences(std::array{bytes});
    const std::vector<std::byte> value{std::byte{0x80}, std::byte{}, std::byte{}, std::byte{}, std::byte{},
                                       std::byte{},     std::byte{}, std::byte{}, std::byte{1}};
    f.model.WriteByteRegion(bytes, 0, value);
    native("BN_bin2bn", "([BIZJ)V", {VmValue::Ref(bytes), VmValue::Int(9), VmValue::Int(1), token});
    CHECK(f.vm.StringUtf8(native("BN_bn2dec", "(J)Ljava/lang/String;", {token}).ref) == "-2361183241434822606849");
    CHECK(f.vm.StringUtf8(native("BN_bn2hex", "(J)Ljava/lang/String;", {token}).ref) == "-800000000000000001");
    const auto output = native("BN_bn2bin", "(J)[B", {token}).ref;
    CHECK(f.model.ReadByteRegion(output, 0, f.model.ArrayLength(output)) == value);
    const auto invalid = f.Static("Ljava/math/NativeBN;", "BN_bin2bn", "([BIZJ)V",
                                  {VmValue::Ref(bytes), VmValue::Int(10), VmValue::Int(0), token});
    REQUIRE(invalid.exception.IsValid());
    CHECK(f.linker.Class(invalid.exception_class).descriptor == "Ljava/lang/ArrayIndexOutOfBoundsException;");
    CHECK(f.vm.StringUtf8(native("BN_bn2dec", "(J)Ljava/lang/String;", {token}).ref) == "-2361183241434822606849");
    const auto words = f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[I"), JniPrimitiveKind::integer, 4);
    f.model.SetPrimitiveElement(words, 0, UINT32_MAX);
    f.model.SetPrimitiveElement(words, 3, 1);
    native("litEndInts2bn", "([IIZJ)V", {VmValue::Ref(words), VmValue::Int(4), VmValue::Int(0), token});
    CHECK(f.vm.StringUtf8(native("BN_bn2hex", "(J)Ljava/lang/String;", {token}).ref) == "010000000000000000FFFFFFFF");
    CHECK(native("longInt", "(J)J", {token}).AsLong() == UINT32_MAX);
    const auto roundtrip_words = native("bn2litEndInts", "(J)[I", {token}).ref;
    CHECK(f.model.ArrayLength(roundtrip_words) == 4);
    CHECK(f.model.GetPrimitiveElement(roundtrip_words, 0) == UINT32_MAX);
    CHECK(f.model.GetPrimitiveElement(roundtrip_words, 3) == 1);
    native("putLongInt", "(JJ)V", {token, VmValue::Long(0)});
    CHECK(f.model.ArrayLength(native("BN_bn2bin", "(J)[B", {token}).ref) == 0);
    native("BN_free", "(J)V", {token});
}

TEST_CASE("DVM-215 API19 decimal JSON uses bounded host BIGNUM arithmetic") {
    using namespace ogplay;
    using namespace runtime::dexvm;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        Dvm87Vm fixture(backend);
        auto& vm = fixture.vm;
        auto& ledger = fixture.ledger;
        auto& linker = vm.Linker();
        const auto direct = [&](const char* owner, const char* name, const char* descriptor,
                                std::vector<VmValue> arguments) {
            const auto method = linker.FindDirectMethod(linker.ResolveDescriptor(owner), name, descriptor);
            REQUIRE(method.has_value());
            return vm.Call(*method, arguments);
        };
        const auto invoke_result = [&](VmObjectRef object, const char* name, const char* descriptor,
                                       std::vector<VmValue> arguments) {
            const auto slot = linker.FindVtableIndex(vm.Model().ObjectClass(object), name, descriptor);
            REQUIRE(slot.has_value());
            arguments.insert(arguments.begin(), VmValue::Ref(object));
            return vm.Call(linker.Class(vm.Model().ObjectClass(object)).vtable[*slot], arguments);
        };
        const auto invoke = [&](VmObjectRef object, const char* name, const char* descriptor,
                                std::vector<VmValue> arguments = {}) {
            INFO((std::string{name} + descriptor));
            const auto outcome = invoke_result(object, name, descriptor, std::move(arguments));
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
            return outcome.value;
        };
        const auto construct = [&](const char* owner, const char* descriptor = "()V",
                                   std::vector<VmValue> arguments = {}) {
            const auto object = vm.NewIntrinsicInstance(owner);
            const auto root = vm.ProtectReferences(std::array{object});
            arguments.insert(arguments.begin(), VmValue::Ref(object));
            const auto outcome = direct(owner, "<init>", descriptor, std::move(arguments));
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
            return object;
        };
        const auto expect_exception = [&](const VmCallOutcome& outcome, const char* type) {
            REQUIRE(outcome.exception.IsValid());
            CHECK(linker.Class(outcome.exception_class).descriptor == type);
        };

        // BigDecimal's exponent parsing uses the VM String char-region value boundary.
        const auto chars =
            vm.Model().NewPrimitiveArray(linker.ResolveDescriptor("[C"), runtime::JniPrimitiveKind::character, 4);
        const auto chars_root = vm.ProtectReferences(std::array{chars});
        vm.Model().SetPrimitiveElement(chars, 0, 'x');
        vm.Model().SetPrimitiveElement(chars, 1, 0xd83d);
        vm.Model().SetPrimitiveElement(chars, 2, 0xde00);
        vm.Model().SetPrimitiveElement(chars, 3, 'y');
        const auto region = [&](VmObjectRef array, int offset, int count) {
            return direct("Ljava/lang/String;", "valueOf", "([CII)Ljava/lang/String;",
                          {VmValue::Ref(array), VmValue::Int(offset), VmValue::Int(count)});
        };
        const auto copied = region(chars, 1, 2);
        REQUIRE_FALSE(copied.exception.IsValid());
        const auto copied_root = vm.ProtectReferences(std::array{copied.value.ref});
        vm.Model().SetPrimitiveElement(chars, 1, 'a');
        CHECK(vm.Model().StringValue(copied.value.ref) == u"\U0001f600");
        CHECK(vm.Model().StringValue(region(chars, 4, 0).value.ref).empty());
        expect_exception(region(chars, -1, 1), "Ljava/lang/StringIndexOutOfBoundsException;");
        expect_exception(region(chars, 1, INT32_MAX), "Ljava/lang/StringIndexOutOfBoundsException;");
        expect_exception(region(VmObjectRef{}, 0, 0), "Ljava/lang/NullPointerException;");
        for (const auto owner : {"Ljava/math/Multiplication;", "Ljava/math/BigDecimal$1;"}) {
            const auto type = linker.ResolveDescriptor(owner);
            linker.EnsureClassLinked(type);
            CHECK(linker.Class(type).is_boot_dex);
            CHECK_FALSE(linker.Class(type).is_intrinsic);
        }

        struct Vector {
            const char* text;
            std::uint64_t bits;
            const char* json;
        };

        // IEEE754 patterns from Python float(text), except the two documented API19 cases.
        const Vector vectors[] = {
            {"0", UINT64_C(0x0000000000000000), "0"},
            {"1", UINT64_C(0x3ff0000000000000), "1"},
            {"-7", UINT64_C(0xc01c000000000000), "-7"},
            {"0.1", UINT64_C(0x3fb999999999999a), "0.1"},
            {"-0.1", UINT64_C(0xbfb999999999999a), "-0.1"},
            {"1.234567890123456789", UINT64_C(0x3ff3c0ca428c59fb), "1.234567890123456789"},
            {"1E-40", UINT64_C(0x37a16c262777579c), "1E-40"},
            {"1E+40", UINT64_C(0x483d6329f1c35ca5), "1E+40"},
            {"1E-308", UINT64_C(0x000730d67819e8d2), "1E-308"},
            {"4.9E-324", UINT64_C(0x0000000000000001), "4.9E-324"},
            {"1E-325", UINT64_C(0x0000000000000000), "0"},
            {"9007199254740993", UINT64_C(0x4340000000000000), "9007199254740993"},
            {"18446744073709551616", UINT64_C(0x43f0000000000000), "18446744073709551616"},
            {"-9223372036854775809", UINT64_C(0xc3e0000000000000), "-9223372036854775809"},
            {"123.4500", UINT64_C(0x405edccccccccccd), "123.4500"},
            // API19 BigDecimal discards the source sign for zero.
            {"-0.0", UINT64_C(0x0000000000000000), "0"},
            {"1.00000000000000011102230246251565404236316680908203125", UINT64_C(0x3ff0000000000000), "1"},
            // Pinned API19 source on an independent JVM/JDK integer backend yields 1.0 here.
            {"1.00000000000000011102230246251565404236316680908203126", UINT64_C(0x3ff0000000000000), "1"},
        };
        for (const auto& v : vectors) {
            CAPTURE(v.text);
            const auto decimal =
                construct("Ljava/math/BigDecimal;", "(Ljava/lang/String;)V", {VmValue::Ref(vm.NewStringUtf8(v.text))});
            const auto decimal_root = vm.ProtectReferences(std::array{decimal});
            static_cast<void>(vm.CollectGarbage("decimal-json-live-value"));
            CHECK(std::bit_cast<std::uint64_t>(invoke(decimal, "doubleValue", "()D").AsDouble()) == v.bits);
            const auto number = direct("Lorg/json/JSONObject;", "numberToString",
                                       "(Ljava/lang/Number;)Ljava/lang/String;", {VmValue::Ref(decimal)});
            REQUIRE_MESSAGE(!number.exception.IsValid(), number.exception_message);
            CHECK(vm.StringUtf8(number.value.ref) == v.json);
            const auto object = construct("Lorg/json/JSONObject;");
            const auto object_root = vm.ProtectReferences(std::array{object});
            invoke(object, "put", "(Ljava/lang/String;Ljava/lang/Object;)Lorg/json/JSONObject;",
                   {VmValue::Ref(vm.NewStringUtf8("metric")), VmValue::Ref(decimal)});
            CHECK(vm.StringUtf8(invoke(object, "toString", "()Ljava/lang/String;").ref) ==
                  std::string("{\"metric\":") + v.json + "}");
        }
        const auto bn = [&](const char* name, const char* descriptor, std::vector<VmValue> arguments) {
            return direct("Ljava/math/NativeBN;", name, descriptor, std::move(arguments));
        };
        const auto success = [&](const char* name, const char* descriptor, std::vector<VmValue> arguments) {
            const auto outcome = bn(name, descriptor, std::move(arguments));
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        };
        const auto new_number = [&](const char* decimal) {
            const auto token = vm.BigInts().New();
            vm.BigInts().FromDecimal(token, decimal);
            return VmValue::Long(static_cast<std::int64_t>(token));
        };
        const auto value = [&](VmValue token) {
            return vm.BigInts().ToString(static_cast<std::uint64_t>(token.AsLong()), 10);
        };
        const auto a = new_number("-12345678901234567890"), b = new_number("123456789"), q = new_number("99"),
                   r = new_number("88"), zero = new_number("0");
        success("BN_div", "(JJJJ)V", {q, r, a, b});
        CHECK(value(q) == "-100000000010");
        CHECK(value(r) == "0");
        vm.BigInts().FromDecimal(static_cast<std::uint64_t>(a.AsLong()), "-100");
        vm.BigInts().FromDecimal(static_cast<std::uint64_t>(b.AsLong()), "7");
        success("BN_div", "(JJJJ)V",
                {a, b, a, b});  // Both destinations alias inputs; commit only after both results succeed.
        CHECK(value(a) == "-14");
        CHECK(value(b) == "-2");
        success("BN_div", "(JJJJ)V", {VmValue::Long(0), r, a, b});
        CHECK(value(r) == "0");
        success("BN_add", "(JJJ)V", {a, a, b});
        CHECK(value(a) == "-16");
        success("BN_mul", "(JJJ)V", {a, a, b});
        CHECK(value(a) == "32");
        success("BN_mul_word", "(JI)V", {a, VmValue::Int(-1)});
        CHECK(value(a) == "137438953440");
        success("BN_shift", "(JJI)V", {a, a, VmValue::Int(65)});
        CHECK(value(a) == "5070602399732325985269401518080");
        success("BN_shift", "(JJI)V", {a, a, VmValue::Int(-65)});
        CHECK(value(a) == "137438953440");
        success("BN_shift", "(JJI)V", {a, a, VmValue::Int(INT32_MIN)});
        CHECK(value(a) == "0");
        success("BN_mul", "(JJJ)V", {a, a, b});
        CHECK(value(a) == "0");
        success("BN_shift", "(JJI)V", {a, a, VmValue::Int(INT32_MAX)});
        CHECK(value(a) == "0");
        CHECK(bn("sign", "(J)I", {a}).value.AsInt() == 0);
        expect_exception(bn("BN_div", "(JJJJ)V", {q, r, b, zero}), "Ljava/lang/ArithmeticException;");
        CHECK(value(q) == "-100000000010");
        CHECK(value(r) == "0");
        expect_exception(bn("BN_div", "(JJJJ)V", {q, VmValue::Long(INT64_MAX), b, a}),
                         "Ljava/lang/IllegalStateException;");
        CHECK(value(q) == "-100000000010");
        expect_exception(bn("BN_div", "(JJJJ)V", {q, q, b, b}), "Ljava/lang/IllegalArgumentException;");
        success("BN_exp", "(JJJ)V", {b, b, b});  // API19 BN_exp ignores exponent sign: (-2)^abs(-2).
        CHECK(value(b) == "4");
        success("BN_exp", "(JJJ)V", {q, b, zero});
        CHECK(value(q) == "1");
        const auto huge = new_number("2147483647");
        expect_exception(bn("BN_exp", "(JJJ)V", {q, b, huge}), "Ljava/lang/UnsupportedOperationException;");
        CHECK(value(q) == "1");
        expect_exception(bn("BN_shift", "(JJI)V", {q, b, VmValue::Int(INT32_MAX)}),
                         "Ljava/lang/UnsupportedOperationException;");
        CHECK(value(q) == "1");
        // Work rejection happens before host OpenSSL computation; values fit the codec limit.
        success("BN_shift", "(JJI)V", {r, b, VmValue::Int(131072)});
        expect_exception(bn("BN_mul", "(JJJ)V", {q, r, r}), "Ljava/lang/UnsupportedOperationException;");
        CHECK(value(q) == "1");
        success("BN_gcd", "(JJJ)V", {q, b, b});
        CHECK(value(q) == "4");
        const auto minus_one = new_number("-1"), wide_exponent = new_number("18446744073709551617"),
                   minus_three = new_number("-3"), ten = new_number("10"), many = new_number("10000");
        success("BN_exp", "(JJJ)V", {q, minus_one, wide_exponent});
        CHECK(value(q) == "-1");
        success("BN_exp", "(JJJ)V", {q, zero, zero});
        CHECK(value(q) == "1");
        success("BN_exp", "(JJJ)V", {q, minus_three, minus_three});
        CHECK(value(q) == "-27");
        success("BN_shift", "(JJI)V", {q, minus_three, VmValue::Int(-1)});
        CHECK(value(q) == "-1");
        expect_exception(bn("BN_exp", "(JJJ)V", {q, ten, many}), "Ljava/lang/UnsupportedOperationException;");
        CHECK(value(q) == "-1");
        const auto hits = ledger.Unimplemented();
        CHECK(std::any_of(hits.begin(), hits.end(),
                          [](const auto& hit) { return hit.id == "dexvm.native_bn.budget" && hit.count >= 4; }));
        const auto stale = new_number("1");
        vm.BigInts().Free(static_cast<std::uint64_t>(stale.AsLong()));
        expect_exception(bn("BN_add", "(JJJ)V", {q, stale, b}), "Ljava/lang/IllegalStateException;");
        for (const auto t : {a, b, q, r, zero, huge, minus_one, wide_exponent, minus_three, ten, many})
            vm.BigInts().Free(static_cast<std::uint64_t>(t.AsLong()));
        static_cast<void>(vm.CollectGarbage("decimal-json-dead-values"));
        // Original Java cache roots remain live through collection.
        const auto again =
            construct("Ljava/math/BigDecimal;", "(Ljava/lang/String;)V", {VmValue::Ref(vm.NewStringUtf8("0.1"))});
        const auto again_root = vm.ProtectReferences(std::array{again});
        CHECK(std::bit_cast<std::uint64_t>(invoke(again, "doubleValue", "()D").AsDouble()) ==
              UINT64_C(0x3fb999999999999a));
        // Scope teardown releases VM-owned tokens; native temporaries never persist.
    }
}

namespace {
constexpr auto kNativeBn = "Ljava/math/NativeBN;";
constexpr auto kInMobiModulus = "C10F7968CFE2C76AC6F0650C877806D4514DE58FC239592D2385BCE5609A84B2A0FBD"
                                "AF29B05505EAD1FDFEF3D7209ACBF34B5D0A806DF18147EA9C0337D6B5B";

struct MathVm final {
    Dvm87Vm f;
    std::vector<VmValue> tokens;

    ~MathVm() {
        for (auto token : tokens)
            f.vm.BigInts().Sweep(static_cast<std::uint64_t>(token.AsLong()));
    }

    VmCallOutcome Try(const char* name, const char* signature, std::vector<VmValue> args) {
        return f.Static(kNativeBn, name, signature, std::move(args));
    }

    VmValue Call(const char* name, const char* signature, std::vector<VmValue> args) {
        const auto result = Try(name, signature, std::move(args));
        f.RequireOk(result);
        return result.value;
    }

    VmValue Number(const char* decimal) {
        auto value = Call("BN_new", "()J", {});
        tokens.push_back(value);
        f.vm.BigInts().FromDecimal(static_cast<std::uint64_t>(value.AsLong()), decimal);
        return value;
    }

    std::string Text(VmValue token) { return f.vm.BigInts().ToString(static_cast<std::uint64_t>(token.AsLong()), 10); }

    void Exception(const VmCallOutcome& result, const char* descriptor, const char* message = nullptr) {
        REQUIRE(result.exception.IsValid());
        CHECK(f.linker.Class(result.exception_class).descriptor == descriptor);
        if (message) CHECK(result.exception_message == message);
    }

    VmValue Integer(const char* text, int radix = 10) {
        auto result = f.vm.NewIntrinsicInstance("Ljava/math/BigInteger;");
        const auto root = f.vm.ProtectReferences(std::array{result});
        f.Construct(result, "Ljava/math/BigInteger;", "(Ljava/lang/String;I)V",
                    {VmValue::Ref(f.vm.NewStringUtf8(text)), VmValue::Int(radix)});
        return VmValue::Ref(result);
    }
};
}  // namespace

TEST_CASE("NativeBN hex input preserves prefixes signs and bounded failure") {
    MathVm m;
    const auto n = m.Number("99");
    for (const auto& [text, count, value] :
         std::array{std::tuple{"aBcDeF!", 6, "11259375"}, std::tuple{"-fFz", 3, "-255"}, std::tuple{"-0000", 5, "0"},
                    std::tuple{"00001x", 5, "1"}}) {
        const auto parsed =
            m.Call("BN_hex2bn", "(JLjava/lang/String;)I", {n, VmValue::Ref(m.f.vm.NewStringUtf8(text))});
        CHECK(parsed.AsInt() == count);
        CHECK(m.Text(n) == value);
    }
    for (const auto* invalid : {"", "-", "x", "+1"}) {
        CHECK(m.Call("BN_hex2bn", "(JLjava/lang/String;)I", {n, VmValue::Ref(m.f.vm.NewStringUtf8(invalid))}).AsInt() ==
              0);
        CHECK(m.Text(n) == "1");
    }
    m.Exception(m.Try("BN_hex2bn", "(JLjava/lang/String;)I", {n, VmValue::Ref(VmObjectRef{})}),
                "Ljava/lang/NullPointerException;");
    m.Exception(m.Try("BN_hex2bn", "(JLjava/lang/String;)I",
                      {n, VmValue::Ref(m.f.vm.NewStringUtf8(std::string(1048577, 'f')))}),
                "Ljava/lang/UnsupportedOperationException;");
    CHECK(m.Text(n) == "1");
    CHECK(m.f.vm.StringUtf8(m.Call("BN_bn2hex", "(J)Ljava/lang/String;", {n}).ref) == "01");
    const auto integer = m.Integer(kInMobiModulus, 16);
    const auto root = m.f.vm.ProtectReferences(std::array{integer.ref});
    const auto roundtrip = m.f.Virtual(integer.ref, "toString", "(I)Ljava/lang/String;", {VmValue::Int(16)});
    m.f.RequireOk(roundtrip);
    auto lower = std::string(kInMobiModulus);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](char ch) { return static_cast<char>(ch >= 'A' && ch <= 'F' ? ch + 32 : ch); });
    CHECK(m.f.vm.StringUtf8(roundtrip.value.ref) == lower);
}

TEST_CASE("NativeBN subtraction word operations and aliases use ARM32 word semantics") {
    MathVm m;
    const auto a = m.Number("-123456789012345678901234567890"), b = m.Number("9876543210987654321"), r = m.Number("0");
    // Python int oracle: a-b, abs(a)%0xffffffff, -5+0xffffffff.
    m.Call("BN_sub", "(JJJ)V", {r, a, b});
    CHECK(m.Text(r) == "-123456789022222222112222222211");
    CHECK(static_cast<std::uint32_t>(m.Call("BN_mod_word", "(JI)I", {a, VmValue::Int(-1)}).AsInt()) == 2694577080U);
    CHECK(m.Call("BN_mod_word", "(JI)I", {a, VmValue::Int(0)}).AsInt() == -1);
    const auto word = m.Number("-5");
    m.Call("BN_add_word", "(JI)V", {word, VmValue::Int(-1)});
    CHECK(m.Text(word) == "4294967290");
    m.Call("BN_mul_word", "(JI)V", {word, VmValue::Int(-1)});
    CHECK(m.Text(word) == "18446744043644780550");
    for (const auto* op : {"BN_add", "BN_sub", "BN_mul", "BN_gcd"}) {
        m.f.vm.BigInts().FromDecimal(static_cast<std::uint64_t>(r.AsLong()), "12");
        m.Call(op, "(JJJ)V", {r, r, r});
        CHECK(m.Text(r) == (std::string_view(op) == "BN_add"   ? "24"
                            : std::string_view(op) == "BN_sub" ? "0"
                            : std::string_view(op) == "BN_mul" ? "144"
                                                               : "12"));
    }
    CHECK(m.Call("BN_is_bit_set", "(JI)Z", {b, VmValue::Int(-1)}).AsInt() == 0);
    CHECK(m.Call("BN_is_bit_set", "(JI)Z", {b, VmValue::Int(0)}).AsInt() == 1);
    CHECK(m.Call("BN_is_bit_set", "(JI)Z", {a, VmValue::Int(1)}).AsInt() == 1);
    m.Call("BN_copy", "(JJ)V", {r, a});
    CHECK(m.Call("BN_cmp", "(JJ)I", {r, a}).AsInt() == 0);
    m.Call("BN_copy", "(JJ)V", {r, r});
    CHECK(m.Text(r) == m.Text(a));
}

TEST_CASE("NativeBN modular arithmetic maps errors and commits successful aliases") {
    MathVm m;
    const auto a = m.Number("-123456789012345678901234567890"), b = m.Number("9876543210987654321"),
               modulus = m.Number("1000000007"), exponent = m.Number("65537"), r = m.Number("99"), zero = m.Number("0");
    // Python math.gcd(a,b), a%modulus, pow(a,65537,modulus), pow(123456789,-1,modulus).
    m.Call("BN_gcd", "(JJJ)V", {r, a, b});
    CHECK(m.Text(r) == "9");
    m.Call("BN_gcd", "(JJJ)V", {r, zero, zero});
    CHECK(m.Text(r) == "0");
    m.Call("BN_nnmod", "(JJJ)V", {r, a, modulus});
    CHECK(m.Text(r) == "802565165");
    m.Call("BN_mod_exp", "(JJJJ)V", {r, a, exponent, modulus});
    CHECK(m.Text(r) == "78948621");
    const auto inverse = m.Number("123456789");
    m.Call("BN_mod_inverse", "(JJJ)V", {inverse, inverse, modulus});
    CHECK(m.Text(inverse) == "18633540");
    const auto six = m.Number("6"), nine = m.Number("9");
    m.Exception(m.Try("BN_mod_inverse", "(JJJ)V", {r, six, nine}), "Ljava/lang/ArithmeticException;",
                "BigInteger not invertible");
    CHECK(m.Text(r) == "78948621");
    for (const auto* op : {"BN_div", "BN_nnmod", "BN_mod_exp"}) {
        INFO(op);
        const auto result = std::string_view(op) == "BN_div"     ? m.Try(op, "(JJJJ)V", {r, VmValue::Long(0), a, zero})
                            : std::string_view(op) == "BN_nnmod" ? m.Try(op, "(JJJ)V", {r, a, zero})
                                                                 : m.Try(op, "(JJJJ)V", {r, a, exponent, zero});
        m.Exception(result, "Ljava/lang/ArithmeticException;", "BigInteger division by zero");
        CHECK(m.Text(r) == "78948621");
    }
    // A successful operation following each failure must see a clean ERR queue.
    m.Call("BN_add", "(JJJ)V", {r, six, nine});
    CHECK(m.Text(r) == "15");
    m.Call("BN_nnmod", "(JJJ)V", {six, six, six});
    CHECK(m.Text(six) == "0");
    m.Call("BN_mod_exp", "(JJJJ)V", {nine, nine, nine, nine});
    CHECK(m.Text(nine) == "0");

    const auto five = m.Integer("5"), negative_three = m.Integer("-3"), ninety_seven = m.Integer("97");
    const auto roots = m.f.vm.ProtectReferences(std::array{five.ref, negative_three.ref, ninety_seven.ref});
    const auto pow =
        m.f.Virtual(five.ref, "modPow", "(Ljava/math/BigInteger;Ljava/math/BigInteger;)Ljava/math/BigInteger;",
                    {negative_three, ninety_seven});
    m.f.RequireOk(pow);
    const auto output = m.f.Virtual(pow.value.ref, "toString", "()Ljava/lang/String;");
    m.f.RequireOk(output);
    CHECK(m.f.vm.StringUtf8(output.value.ref) == "52");
}

TEST_CASE("NativeBN primality and constrained prime generation stay within bounded test sizes") {
    MathVm m;
    for (const auto& [value, prime] :
         std::array{std::pair{"0", false}, std::pair{"1", false}, std::pair{"2", true}, std::pair{"104729", true},
                    std::pair{"104730", false}, std::pair{"561", false}}) {
        const auto n = m.Number(value);
        CHECK(m.Call("BN_is_prime_ex", "(JIJ)Z", {n, VmValue::Int(1), VmValue::Long(0)}).AsInt() == prime);
    }
    const auto p = m.Number("99");
    m.Call("BN_generate_prime_ex", "(JIZJJJ)V",
           {p, VmValue::Int(256), VmValue::Int(0), VmValue::Long(0), VmValue::Long(0), VmValue::Long(0)});
    CHECK(m.Call("bitLength", "(J)I", {p}).AsInt() == 256);
    CHECK(m.Call("BN_is_prime_ex", "(JIJ)Z", {p, VmValue::Int(64), VmValue::Long(0)}).AsInt() == 1);
    // add aliases r: generation must consume the original 12, then commit.
    const auto add = m.Number("12"), rem = m.Number("11");
    m.Call("BN_generate_prime_ex", "(JIZJJJ)V", {add, VmValue::Int(64), VmValue::Int(0), add, rem, VmValue::Long(0)});
    CHECK(m.Call("BN_mod_word", "(JI)I", {add, VmValue::Int(12)}).AsInt() == 11);
    CHECK(m.Call("BN_is_prime_ex", "(JIJ)Z", {add, VmValue::Int(0), VmValue::Long(0)}).AsInt() == 1);
    m.Call("BN_generate_prime_ex", "(JIZJJJ)V",
           {p, VmValue::Int(64), VmValue::Int(1), VmValue::Long(0), VmValue::Long(0), VmValue::Long(0)});
    CHECK(m.Call("BN_is_prime_ex", "(JIJ)Z", {p, VmValue::Int(0), VmValue::Long(0)}).AsInt() == 1);
    const auto saved = m.Text(p);
    m.Exception(m.Try("BN_generate_prime_ex", "(JIZJJJ)V",
                      {p, VmValue::Int(1), VmValue::Int(0), VmValue::Long(0), VmValue::Long(0), VmValue::Long(0)}),
                "Ljava/lang/ArithmeticException;");
    CHECK(m.Text(p) == saved);
    m.Exception(
        m.Try("BN_generate_prime_ex", "(JIZJJJ)V",
              {p, VmValue::Int(1000000), VmValue::Int(0), VmValue::Long(0), VmValue::Long(0), VmValue::Long(0)}),
        "Ljava/lang/UnsupportedOperationException;");
    CHECK(m.Text(p) == saved);
}

TEST_CASE("NativeBN handle diagnostics zero normalization and new operation budgets preserve targets") {
    MathVm m;
    const auto n = m.Number("0"), one = m.Number("1"), r = m.Number("99"), huge = m.Number("0");
    for (const auto* name : {"BN_set_negative", "putULongInt"}) {
        if (std::string_view(name) == "BN_set_negative")
            m.Call(name, "(JI)V", {n, VmValue::Int(1)});
        else
            m.Call(name, "(JJZ)V", {n, VmValue::Long(0), VmValue::Int(1)});
        CHECK(m.Call("sign", "(J)I", {n}).AsInt() == 0);
    }
    CHECK_FALSE(m.Call("bn2litEndInts", "(J)[I", {n}).ref.IsValid());
    const auto limbs = m.Call("bn2litEndInts", "(J)[I", {r}).ref;
    CHECK(m.f.model.ArrayLength(limbs) == 1);
    CHECK(m.f.model.GetPrimitiveElement(limbs, 0) == 99);
    constexpr std::array messages{"Mandatory handle (first) passed as null", "Mandatory handle (second) passed as null",
                                  "Mandatory handle (third) passed as null",
                                  "Mandatory handle (fourth) passed as null"};
    for (std::size_t i = 0; i < 4; ++i) {
        std::vector<VmValue> handles(4, one);
        handles[i] = VmValue::Long(0);
        m.Exception(m.Try("BN_mod_exp", "(JJJJ)V", handles), "Ljava/lang/NullPointerException;", messages[i]);
    }
    m.Exception(m.Try("BN_div", "(JJJJ)V", {VmValue::Long(0), VmValue::Long(0), one, one}),
                "Ljava/lang/IllegalArgumentException;");
    m.Call("BN_shift", "(JJI)V", {huge, one, VmValue::Int(1048576)});
    for (const auto* op : {"BN_gcd", "BN_mod_inverse", "BN_nnmod", "BN_mod_exp"}) {
        const auto result = std::string_view(op) == "BN_mod_exp" ? m.Try(op, "(JJJJ)V", {r, huge, huge, huge})
                                                                 : m.Try(op, "(JJJ)V", {r, huge, huge});
        m.Exception(result, "Ljava/lang/UnsupportedOperationException;");
        CHECK(m.Text(r) == "99");
    }
    m.Exception(m.Try("BN_generate_prime_ex", "(JIZJJJ)V",
                      {r, VmValue::Int(64), VmValue::Int(0), huge, VmValue::Long(0), VmValue::Long(0)}),
                "Ljava/lang/UnsupportedOperationException;");
    CHECK(m.Text(r) == "99");
    m.Exception(m.Try("BN_is_prime_ex", "(JIJ)Z", {huge, VmValue::Int(64), VmValue::Long(0)}),
                "Ljava/lang/UnsupportedOperationException;");
}

TEST_CASE("NativeBN hex BigInteger key completes Conscrypt RSA no-padding encryption") {
    using ogplay::test::native_library::OrchestratedApp;
    for (auto backend : ogplay::test::InterpreterBackends()) {
        OrchestratedApp app("fixture.LauncherActivity", true, false, {}, {}, true, backend);
        app.app->StartApplication();
        app.RunOnMainThread([&] {
            auto& vm = app.app->DexVm().Vm();
            auto& linker = vm.Linker();
            struct ScopedRoots {
                std::vector<Interpreter::RootScope> scopes;
                ~ScopedRoots() {
                    // RootScope restores a stack depth; release in reverse nesting order.
                    while (!scopes.empty())
                        scopes.pop_back();
                }
            } roots;
            const auto keep = [&](VmValue value) {
                if (value.kind == VmValue::Kind::ref && value.ref.IsValid())
                    roots.scopes.push_back(vm.ProtectReferences(std::array{value.ref}));
                return value;
            };
            const auto checked = [&](const VmCallOutcome& result) {
                Dvm87Vm::RequireOk(result);
                return keep(result.value);
            };
            const auto direct = [&](const char* owner, const char* name, const char* signature,
                                    std::vector<VmValue> args) {
                const auto method = linker.FindDirectMethod(linker.ResolveDescriptor(owner), name, signature);
                REQUIRE(method);
                return checked(vm.Call(*method, args));
            };
            const auto invoke = [&](VmValue object, const char* name, const char* signature,
                                    std::vector<VmValue> args) {
                const auto type = vm.Model().ObjectClass(object.ref);
                const auto slot = linker.FindVtableIndex(type, name, signature);
                REQUIRE(slot);
                args.insert(args.begin(), object);
                return checked(vm.Call(linker.Class(type).vtable[*slot], args));
            };
            const auto text = [&](const char* value) { return keep(VmValue::Ref(vm.NewStringUtf8(value))); };
            const auto construct = [&](const char* owner, const char* signature, std::vector<VmValue> args) {
                const auto object = keep(VmValue::Ref(vm.NewIntrinsicInstance(owner)));
                args.insert(args.begin(), object);
                direct(owner, "<init>", signature, args);
                return object;
            };
            const auto modulus =
                construct("Ljava/math/BigInteger;", "(Ljava/lang/String;I)V", {text(kInMobiModulus), VmValue::Int(16)});
            const auto exponent =
                construct("Ljava/math/BigInteger;", "(Ljava/lang/String;I)V", {text("10001"), VmValue::Int(16)});
            CHECK(invoke(modulus, "bitLength", "()I", {}).AsInt() == 512);
            const auto spec = construct("Ljava/security/spec/RSAPublicKeySpec;",
                                        "(Ljava/math/BigInteger;Ljava/math/BigInteger;)V", {modulus, exponent});
            const auto factory = direct("Ljava/security/KeyFactory;", "getInstance",
                                        "(Ljava/lang/String;)Ljava/security/KeyFactory;", {text("RSA")});
            const auto key =
                invoke(factory, "generatePublic", "(Ljava/security/spec/KeySpec;)Ljava/security/PublicKey;", {spec});
            const auto cipher = direct("Ljavax/crypto/Cipher;", "getInstance",
                                       "(Ljava/lang/String;)Ljavax/crypto/Cipher;", {text("RSA/ECB/nopadding")});
            const auto provider = invoke(cipher, "getProvider", "()Ljava/security/Provider;", {});
            CHECK(vm.StringUtf8(invoke(provider, "getName", "()Ljava/lang/String;", {}).ref) == "AndroidOpenSSL");
            invoke(cipher, "init", "(ILjava/security/Key;)V", {VmValue::Int(1), key});
            const auto input = keep(
                VmValue::Ref(vm.Model().NewPrimitiveArray(linker.ResolveDescriptor("[B"), JniPrimitiveKind::byte, 64)));
            vm.Model().SetPrimitiveElement(input.ref, 62, 0x12);
            vm.Model().SetPrimitiveElement(input.ref, 63, 0x34);
            const auto encrypted = invoke(cipher, "doFinal", "([B)[B", {input});
            const auto bytes = vm.Model().ReadByteRegion(encrypted.ref, 0, vm.Model().ArrayLength(encrypted.ref));
            // Python pow(0x1234, 65537, int(InMobi modulus,16)).to_bytes(64,'big').
            constexpr std::string_view expected =
                "17852be8f05ee49daf966664c42541e443bfc03a7c45c3d9015eea6de5bfc506ddbf904f5d17ab1f50faa79fa997fbed94c98592de58cf1b6f8dee321401721b";
            REQUIRE(bytes.size() == 64);
            constexpr auto digits = "0123456789abcdef";
            std::string encoded;
            for (auto b : bytes) {
                const auto value = std::to_integer<unsigned>(b);
                encoded += digits[value >> 4];
                encoded += digits[value & 15];
            }
            CHECK(encoded == expected);
        });
    }
}
