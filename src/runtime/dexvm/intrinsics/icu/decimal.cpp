// API19 NativeDecimalFormat protocol, preserving the audited guest bridge behavior.
#include "access.h"
#include <unicode/unum.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
namespace {
struct Decimal final : IcuRuntime::Resource {
    explicit Decimal(std::unique_ptr<UNumberFormat, decltype(&unum_close)> resource)
        : Resource(IcuRuntime::Kind::decimal), format(std::move(resource)) {}

    std::unique_ptr<UNumberFormat, decltype(&unum_close)> format;
};

std::shared_ptr<Decimal> Peer(IntrinsicContext& c) {
    return c.vm.ICU().Get<Decimal>(c.arguments[0].AsLong());
}

void Symbols(IntrinsicContext& c, UNumberFormat* f, std::size_t base) {
    for (auto [symbol, offset] :
         std::array{std::pair{8, 0}, std::pair{11, 3}, std::pair{14, 5}, std::pair{9, 6}, std::pair{15, 9}}) {
        auto text = Text(c, base + static_cast<std::size_t>(offset));
        UErrorCode s = U_ZERO_ERROR;
        unum_setSymbol(f, static_cast<UNumberFormatSymbol>(symbol), Units(text), static_cast<int32_t>(text.size()), &s);
        CheckIcu("unum_setSymbol", s);
    }
    for (auto [symbol, offset] :
         std::array{std::pair{0, 1}, std::pair{5, 2}, std::pair{1, 4}, std::pair{17, 4}, std::pair{6, 7},
                    std::pair{10, 8}, std::pair{2, 10}, std::pair{3, 11}, std::pair{12, 12}}) {
        auto value = static_cast<UChar>(c.arguments[base + static_cast<std::size_t>(offset)].AsInt());
        UErrorCode s = U_ZERO_ERROR;
        unum_setSymbol(f, static_cast<UNumberFormatSymbol>(symbol), &value, 1, &s);
        CheckIcu("unum_setSymbol", s);
    }
    for (int i = 0; i < 10; ++i) {
        UChar value = static_cast<UChar>(c.arguments[base + 13].AsInt() + i);
        UErrorCode s = U_ZERO_ERROR;
        unum_setSymbol(f, static_cast<UNumberFormatSymbol>(i == 0 ? 4 : 17 + i), &value, 1, &s);
        CheckIcu("unum_setSymbol digit", s);
    }
}

VmValue Format(IntrinsicContext& c, int kind) {
    auto peer = Peer(c);
    std::string digits;
    if (kind == 2) digits = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(1, "digits"));
    auto format = [&](UChar* p, int32_t n, UFieldPosition* field, UErrorCode* s) {
        if (kind == 1) return unum_formatDouble(peer->format.get(), c.arguments[1].AsDouble(), p, n, field, s);
        if (kind == 2) return unum_formatDecimal(peer->format.get(), digits.c_str(), -1, p, n, field, s);
        return unum_formatInt64(peer->format.get(), c.arguments[1].AsLong(), p, n, field, s);
    };
    auto text = Buffer("unum_format", [&](UChar* p, int32_t n, UErrorCode* s) { return format(p, n, nullptr, s); });
    auto iterator = c.arguments[2].ref;
    if (iterator.IsValid()) {
        std::vector<int32_t> fields;
        auto scratch = text;
        scratch.resize(text.size() + 1);
        int32_t begin = 0, end = static_cast<int32_t>(text.size());
        for (int32_t field = 0; field < UNUM_FIELD_COUNT; ++field) {
            if (field == UNUM_GROUPING_SEPARATOR_FIELD) continue;
            UFieldPosition position{field, 0, 0};
            UErrorCode s = U_ZERO_ERROR;
            format(reinterpret_cast<UChar*>(scratch.data()), static_cast<int32_t>(scratch.size()), &position, &s);
            CheckIcu("unum_format field", s);
            if (position.endIndex > position.beginIndex) {
                if (field == UNUM_INTEGER_FIELD) {
                    begin = position.beginIndex;
                    end = position.endIndex;
                }
                fields.insert(fields.end(), {field, position.beginIndex, position.endIndex});
            }
        }
        auto grouping = Buffer("unum_getSymbol", [&](UChar* p, int32_t n, UErrorCode* s) {
            return unum_getSymbol(peer->format.get(), UNUM_GROUPING_SEPARATOR_SYMBOL, p, n, s);
        });
        if (!grouping.empty())
            for (auto at = begin; static_cast<std::size_t>(at) + grouping.size() <= static_cast<std::size_t>(end);
                 ++at) {
                if (text.compare(static_cast<std::size_t>(at), grouping.size(), grouping) == 0) {
                    fields.insert(fields.end(),
                                  {UNUM_GROUPING_SEPARATOR_FIELD, at, at + static_cast<int32_t>(grouping.size())});
                    at += static_cast<int32_t>(grouping.size()) - 1;
                }
            }
        auto array = fields.empty() ? VmObjectRef{} : Array(c.vm, "[I", JniPrimitiveKind::integer, fields.size());
        auto root = c.vm.ProtectReferences(std::array{array});
        if (array.IsValid()) std::copy(fields.begin(), fields.end(), Elements<int32_t>(c.vm, array).begin());
        Call(c.vm, iterator, nullptr, "setData", "([I)V", {VmValue::Ref(array)});
    }
    auto array = Array(c.vm, "[C", JniPrimitiveKind::character, text.size());
    c.vm.Model().WriteCharArray(array, text);
    return VmValue::Ref(array);
}
}  // namespace

void AddDecimal(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    auto bind = [&](const char* name, const char* sig, IntrinsicHandler h) {
        Bind(b, services, name, sig, std::move(h));
    };
    bind(
        "open",
        "(Ljava/lang/String;Ljava/lang/String;CCLjava/lang/String;CLjava/lang/String;Ljava/lang/String;CCLjava/lang/String;CCCC)J",
        [](IntrinsicContext& c) {
            auto text = Text(c, 0);
            UErrorCode s = U_ZERO_ERROR;
            UParseError error{};
            auto peer = MakePeer<Decimal, unum_close>(
                unum_open(UNUM_PATTERN_DECIMAL, Units(text), static_cast<int32_t>(text.size()), "", &error, &s));
            CheckIcu("unum_open", s);
            Symbols(c, peer->format.get(), 1);
            return VmValue::Long(c.vm.ICU().Add(peer));
        });
    bind("close", "(J)V", [](IntrinsicContext& c) {
        c.vm.ICU().Free<Decimal>(c.arguments[0].AsLong());
        return VmValue::Void();
    });
    bind("cloneImpl", "(J)J", [](IntrinsicContext& c) {
        UErrorCode s = U_ZERO_ERROR;
        auto peer = MakePeer<Decimal, unum_close>(unum_clone(Peer(c)->format.get(), &s));
        CheckIcu("unum_clone", s);
        return VmValue::Long(c.vm.ICU().Add(peer));
    });
    bind("setDecimalFormatSymbols",
         "(JLjava/lang/String;CCLjava/lang/String;CLjava/lang/String;Ljava/lang/String;CCLjava/lang/String;CCCC)V",
         [](IntrinsicContext& c) {
             Symbols(c, Peer(c)->format.get(), 1);
             return VmValue::Void();
         });
    bind("applyPatternImpl", "(JZLjava/lang/String;)V", [](IntrinsicContext& c) {
        auto peer = Peer(c);
        auto text = Text(c, 2);
        UErrorCode s = U_ZERO_ERROR;
        UParseError error{};
        unum_applyPattern(peer->format.get(), static_cast<UBool>(c.arguments[1].AsInt()), Units(text),
                          static_cast<int32_t>(text.size()), &error, &s);
        CheckIcu("unum_applyPattern", s);
        return VmValue::Void();
    });
    bind("toPatternImpl", "(JZ)Ljava/lang/String;", [](IntrinsicContext& c) {
        auto peer = Peer(c);
        return VmValue::Ref(c.vm.Model().NewString(Buffer("unum_toPattern", [&](UChar* p, int32_t n, UErrorCode* s) {
            return unum_toPattern(peer->format.get(), static_cast<UBool>(c.arguments[1].AsInt()), p, n, s);
        })));
    });
    for (auto [name, kind] :
         std::array{std::pair{"formatLong", 0}, std::pair{"formatDouble", 1}, std::pair{"formatDigitList", 2}})
        bind(name,
             kind == 0   ? "(JJLlibcore/icu/NativeDecimalFormat$FieldPositionIterator;)[C"
             : kind == 1 ? "(JDLlibcore/icu/NativeDecimalFormat$FieldPositionIterator;)[C"
                         : "(JLjava/lang/String;Llibcore/icu/NativeDecimalFormat$FieldPositionIterator;)[C",
             [kind](IntrinsicContext& c) { return Format(c, kind); });
    bind("getAttribute", "(JI)I", [](IntrinsicContext& c) {
        return VmValue::Int(
            unum_getAttribute(Peer(c)->format.get(), static_cast<UNumberFormatAttribute>(c.arguments[1].AsInt())));
    });
    bind("setAttribute", "(JII)V", [](IntrinsicContext& c) {
        unum_setAttribute(Peer(c)->format.get(), static_cast<UNumberFormatAttribute>(c.arguments[1].AsInt()),
                          c.arguments[2].AsInt());
        return VmValue::Void();
    });
    bind("setRoundingMode", "(JID)V", [](IntrinsicContext& c) {
        auto peer = Peer(c);
        unum_setAttribute(peer->format.get(), UNUM_ROUNDING_MODE, c.arguments[1].AsInt());
        unum_setDoubleAttribute(peer->format.get(), UNUM_ROUNDING_INCREMENT, c.arguments[2].AsDouble());
        return VmValue::Void();
    });
    bind("setSymbol", "(JILjava/lang/String;)V", [](IntrinsicContext& c) {
        auto peer = Peer(c);
        auto text = Text(c, 2);
        UErrorCode s = U_ZERO_ERROR;
        unum_setSymbol(peer->format.get(), static_cast<UNumberFormatSymbol>(c.arguments[1].AsInt()), Units(text),
                       static_cast<int32_t>(text.size()), &s);
        CheckIcu("unum_setSymbol", s);
        return VmValue::Void();
    });
    bind("setTextAttribute", "(JILjava/lang/String;)V", [](IntrinsicContext& c) {
        auto peer = Peer(c);
        auto text = Text(c, 2);
        UErrorCode s = U_ZERO_ERROR;
        unum_setTextAttribute(peer->format.get(), static_cast<UNumberFormatTextAttribute>(c.arguments[1].AsInt()),
                              Units(text), static_cast<int32_t>(text.size()), &s);
        CheckIcu("unum_setTextAttribute", s);
        return VmValue::Void();
    });
    bind("getTextAttribute", "(JI)Ljava/lang/String;", [](IntrinsicContext& c) {
        auto peer = Peer(c);
        return VmValue::Ref(
            c.vm.Model().NewString(Buffer("unum_getTextAttribute", [&](UChar* p, int32_t n, UErrorCode* s) {
                return unum_getTextAttribute(peer->format.get(),
                                             static_cast<UNumberFormatTextAttribute>(c.arguments[1].AsInt()), p, n, s);
            })));
    });
    bind("parse", "(JLjava/lang/String;Ljava/text/ParsePosition;Z)Ljava/lang/Number;", [](IntrinsicContext& c) {
        if (c.arguments[3].AsInt())
            throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "BigDecimal parsing is outside the audited ICU closure"};
        auto peer = Peer(c);
        auto position = IntrinsicCall(c).NonNullRef(2, "position");
        auto index = Call(c.vm, position, nullptr, "getIndex", "()I").AsInt();
        auto text = Text(c, 1);
        if (index < 0 || static_cast<std::size_t>(index) > text.size()) return VmValue::Ref(VmObjectRef{});
        UErrorCode ds = U_ZERO_ERROR, is = U_ZERO_ERROR;
        auto de = index, ie = index;
        auto dv = unum_parseDouble(peer->format.get(), Units(text), static_cast<int32_t>(text.size()), &de, &ds);
        auto iv = unum_parseInt64(peer->format.get(), Units(text), static_cast<int32_t>(text.size()), &ie, &is);
        if (U_FAILURE(ds) || de == index) {
            Call(c.vm, position, nullptr, "setErrorIndex", "(I)V", {VmValue::Int(std::max(index, de))});
            return VmValue::Ref(VmObjectRef{});
        }
        Call(c.vm, position, nullptr, "setIndex", "(I)V", {VmValue::Int(de)});
        if (U_SUCCESS(is) && ie == de && static_cast<double>(iv) == dv)
            return Call(c.vm, VmObjectRef{}, "Ljava/lang/Long;", "valueOf", "(J)Ljava/lang/Long;", {VmValue::Long(iv)});
        return Call(c.vm, VmObjectRef{}, "Ljava/lang/Double;", "valueOf", "(D)Ljava/lang/Double;",
                    {VmValue::Double(dv)});
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
