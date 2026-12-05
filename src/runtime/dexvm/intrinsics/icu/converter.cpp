// NativeConverter protocol from API19 libcore and the audited guest ICU51 bridge.
#include "access.h"
#include <unicode/ucnv.h>
#include <unicode/ucnv_cb.h>
#include <unicode/uenum.h>
#include <unicode/uset.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
namespace {
struct Converter final : IcuRuntime::Resource {
    explicit Converter(std::unique_ptr<UConverter, decltype(&ucnv_close)> resource)
        : Resource(IcuRuntime::Kind::converter), value(std::move(resource)) {}

    std::array<int, 2> encode{}, decode{};
    std::string bytes;
    std::u16string chars;
    // Closing ICU sends a CLOSE callback; callback state must still be alive.
    std::unique_ptr<UConverter, decltype(&ucnv_close)> value;
};

void Check(UErrorCode s) {
    if (U_FAILURE(s))
        throw VmJavaThrow{s == U_ILLEGAL_ARGUMENT_ERROR    ? "Ljava/lang/IllegalArgumentException;"
                          : s == U_MEMORY_ALLOCATION_ERROR ? "Ljava/lang/OutOfMemoryError;"
                                                           : "Ljava/lang/RuntimeException;",
                          u_errorName(s)};
}

std::shared_ptr<Converter> Peer(IntrinsicContext& c) {
    return c.vm.ICU().Get<Converter>(c.arguments[0].AsLong());
}

void U_CALLCONV EncodeCallback(const void* context, UConverterFromUnicodeArgs* args, const UChar*, int32_t, UChar32,
                               UConverterCallbackReason reason, UErrorCode* s) {
    if (reason < UCNV_UNASSIGNED || reason > UCNV_IRREGULAR) return;
    auto& peer = *static_cast<const Converter*>(context);
    auto action = peer.encode[reason == UCNV_UNASSIGNED];
    if (action != 0) *s = U_ZERO_ERROR;
    if (action == 2) ucnv_cbFromUWriteBytes(args, peer.bytes.data(), static_cast<int32_t>(peer.bytes.size()), 0, s);
}

void U_CALLCONV DecodeCallback(const void* context, UConverterToUnicodeArgs* args, const char*, int32_t,
                               UConverterCallbackReason reason, UErrorCode* s) {
    if (reason < UCNV_UNASSIGNED || reason > UCNV_IRREGULAR) return;
    auto& peer = *static_cast<const Converter*>(context);
    auto action = peer.decode[reason == UCNV_UNASSIGNED];
    if (action != 0) *s = U_ZERO_ERROR;
    if (action == 2) ucnv_cbToUWriteUChars(args, Units(peer.chars), static_cast<int32_t>(peer.chars.size()), 0, s);
}

std::string Canonical(const std::string& name) {
    for (auto standard : {"MIME", "IANA", ""}) {
        UErrorCode s = U_ZERO_ERROR;
        if (auto p = ucnv_getCanonicalName(name.c_str(), standard, &s)) return p;
    }
    UErrorCode s = U_ZERO_ERROR;
    if (auto p = ucnv_getAlias(name.c_str(), 0, &s)) return p;
    return name.starts_with("x-") ? name.substr(2) : std::string{};
}

std::string JavaName(const char* name) {
    for (auto standard : {"MIME", "IANA"}) {
        UErrorCode s = U_ZERO_ERROR;
        if (auto p = ucnv_getStandardName(name, standard, &s)) return p;
    }
    UErrorCode s = U_ZERO_ERROR;
    auto count = ucnv_countAliases(name, &s);
    for (uint16_t i = 0; i < count; ++i) {
        if (auto p = ucnv_getAlias(name, i, &s); p && std::string_view(p).starts_with("x-")) return p;
    }
    s = U_ZERO_ERROR;
    auto p = ucnv_getStandardName(name, "UTR22", &s);
    if (!p && std::strchr(name, ',')) p = ucnv_getAlias(name, 1, &s);
    return "x-" + std::string(p ? p : name);
}

VmValue Convert(IntrinsicContext& c, bool encode) {
    auto peer = Peer(c);
    auto in = IntrinsicCall(c).NonNullRef(1, "input"), out = IntrinsicCall(c).NonNullRef(3, "output");
    auto data = Elements<int32_t>(c.vm, c.arguments[5].ref);
    if (data.size() < 3) throw VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "converter data too short"};
    auto in_end = c.arguments[2].AsInt(), out_end = c.arguments[4].AsInt();
    if (data[0] < 0 || data[0] > in_end || in_end > c.vm.Model().ArrayLength(in) || data[1] < 0 || data[1] > out_end ||
        out_end > c.vm.Model().ArrayLength(out))
        Check(U_ILLEGAL_ARGUMENT_ERROR);
    UErrorCode s = U_ZERO_ERROR;
    auto flush = static_cast<UBool>(c.arguments[6].AsInt());
    if (encode) {
        auto input = Elements<UChar>(c.vm, in);
        auto output = Elements<char>(c.vm, out);
        const auto* from = input.data() + data[0];
        auto to = output.data() + data[1];
        auto input_start = from;
        auto output_start = to;
        ucnv_fromUnicode(peer->value.get(), &to, output.data() + out_end, &from, input.data() + in_end, nullptr, flush,
                         &s);
        data[0] = static_cast<int32_t>(from - input_start);
        data[1] = static_cast<int32_t>(to - output_start);
        data[2] = 0;
        if (s == U_INVALID_CHAR_FOUND || s == U_ILLEGAL_CHAR_FOUND) {
            UChar invalid[32];
            int8_t n = 32;
            UErrorCode detail = U_ZERO_ERROR;
            ucnv_getInvalidUChars(peer->value.get(), invalid, &n, &detail);
            if (U_SUCCESS(detail)) data[2] = n;
        }
    } else {
        auto input = Elements<char>(c.vm, in);
        auto output = Elements<UChar>(c.vm, out);
        const auto* from = input.data() + data[0];
        auto to = output.data() + data[1];
        auto input_start = from;
        auto output_start = to;
        ucnv_toUnicode(peer->value.get(), &to, output.data() + out_end, &from, input.data() + in_end, nullptr, flush,
                       &s);
        data[0] = static_cast<int32_t>(from - input_start);
        data[1] = static_cast<int32_t>(to - output_start);
        data[2] = 0;
        if (s == U_INVALID_CHAR_FOUND || s == U_ILLEGAL_CHAR_FOUND) {
            char invalid[32];
            int8_t n = 32;
            UErrorCode detail = U_ZERO_ERROR;
            ucnv_getInvalidChars(peer->value.get(), invalid, &n, &detail);
            if (U_SUCCESS(detail)) data[2] = n;
        }
    }
    if (s != U_BUFFER_OVERFLOW_ERROR &&
        (flush ? s != U_TRUNCATED_CHAR_FOUND : s != U_INVALID_CHAR_FOUND && s != U_ILLEGAL_CHAR_FOUND))
        Check(s);
    return VmValue::Int(s);
}
}  // namespace

void AddConverter(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    auto bind = [&](const char* name, const char* sig, IntrinsicHandler h) {
        auto flags = kAccStatic | kAccNative;
        flags |= std::string_view(name).starts_with("setCallback") ? kAccPrivate : kAccPublic;
        Bind(b, services, name, sig, std::move(h), flags);
    };
    bind("openConverter", "(Ljava/lang/String;)J", [](IntrinsicContext& c) {
        auto name = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "name"));
        UErrorCode s = U_ZERO_ERROR;
        auto p = MakePeer<Converter, ucnv_close>(ucnv_open(name.c_str(), &s));
        Check(s);
        return VmValue::Long(c.vm.ICU().Add(p));
    });
    bind("closeConverter", "(J)V", [](IntrinsicContext& c) {
        if (auto token = c.arguments[0].AsLong()) c.vm.ICU().Free<Converter>(token);
        return VmValue::Void();
    });
    for (auto [name, encode] : std::array{std::pair{"encode", true}, std::pair{"decode", false}})
        bind(name, encode ? "(J[CI[BI[IZ)I" : "(J[BI[CI[IZ)I",
             [encode](IntrinsicContext& c) { return Convert(c, encode); });
    for (auto [name, encode] : std::array{std::pair{"resetCharToByte", true}, std::pair{"resetByteToChar", false}})
        bind(name, "(J)V", [encode](IntrinsicContext& c) {
            auto p = Peer(c);
            if (encode)
                ucnv_resetFromUnicode(p->value.get());
            else
                ucnv_resetToUnicode(p->value.get());
            return VmValue::Void();
        });
    bind("getMaxBytesPerChar", "(J)I",
         [](IntrinsicContext& c) { return VmValue::Int(ucnv_getMaxCharSize(Peer(c)->value.get())); });
    bind("getMinBytesPerChar", "(J)I",
         [](IntrinsicContext& c) { return VmValue::Int(ucnv_getMinCharSize(Peer(c)->value.get())); });
    bind("getAveBytesPerChar", "(J)F", [](IntrinsicContext& c) {
        auto p = Peer(c);
        return VmValue::Float((static_cast<float>(ucnv_getMaxCharSize(p->value.get())) +
                               static_cast<float>(ucnv_getMinCharSize(p->value.get()))) *
                              0.5f);
    });
    bind("getAveCharsPerByte", "(J)F", [](IntrinsicContext& c) {
        return VmValue::Float(1.0f / static_cast<float>(ucnv_getMaxCharSize(Peer(c)->value.get())));
    });
    bind("getSubstitutionBytes", "(J)[B", [](IntrinsicContext& c) {
        char bytes[32];
        int8_t n = 32;
        UErrorCode s = U_ZERO_ERROR;
        ucnv_getSubstChars(Peer(c)->value.get(), bytes, &n, &s);
        if (U_FAILURE(s)) n = 0;
        auto a = Array(c.vm, "[B", JniPrimitiveKind::byte, static_cast<std::size_t>(n));
        c.vm.Model().WriteByteRegion(a, 0, std::as_bytes(std::span(bytes, static_cast<std::size_t>(n))));
        return VmValue::Ref(a);
    });
    for (auto [name, encode] : std::array{std::pair{"setCallbackEncode", true}, std::pair{"setCallbackDecode", false}})
        bind(name, encode ? "(JII[B)V" : "(JIILjava/lang/String;)V", [encode](IntrinsicContext& c) {
            auto p = Peer(c);
            auto malformed = c.arguments[1].AsInt(), unmappable = c.arguments[2].AsInt();
            auto size = encode ? c.vm.Model().ArrayLength(IntrinsicCall(c).NonNullRef(3, "replacement"))
                               : static_cast<int32_t>(Text(c, 3).size());
            if (malformed < 0 || malformed > 2 || unmappable < 0 || unmappable > 2 || size > 32)
                Check(U_ILLEGAL_ARGUMENT_ERROR);
            UErrorCode s = U_ZERO_ERROR;
            if (encode) {
                auto bytes = Elements<char>(c.vm, c.arguments[3].ref);
                p->bytes.assign(bytes.data(), bytes.size());
                p->encode = {malformed, unmappable};
                ucnv_setFromUCallBack(p->value.get(), EncodeCallback, p.get(), nullptr, nullptr, &s);
            } else {
                p->chars = Text(c, 3);
                p->decode = {malformed, unmappable};
                ucnv_setToUCallBack(p->value.get(), DecodeCallback, p.get(), nullptr, nullptr, &s);
            }
            Check(s);
            return VmValue::Void();
        });
    bind("charsetForName", "(Ljava/lang/String;)Ljava/nio/charset/Charset;", [](IntrinsicContext& c) {
        auto requested = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "name"));
        auto name = Canonical(requested);
        if (name.empty()) return VmValue::Ref(VmObjectRef{});
        UErrorCode s = U_ZERO_ERROR;
        std::unique_ptr<UConverter, decltype(&ucnv_close)> probe(ucnv_open(name.c_str(), &s), ucnv_close);
        if (!probe || U_FAILURE(s)) return VmValue::Ref(VmObjectRef{});
        std::vector<std::u16string> aliases;
        for (auto standard : {"IANA", "MIME", "JAVA", "WINDOWS"}) {
            s = U_ZERO_ERROR;
            std::unique_ptr<UEnumeration, decltype(&uenum_close)> names(
                ucnv_openStandardNames(name.c_str(), standard, &s), uenum_close);
            Check(s);
            if (!names) continue;
            while (auto alias = uenum_next(names.get(), nullptr, &s)) {
                if (std::strpbrk(alias, "+,")) continue;
                std::string text = alias;
                aliases.emplace_back(text.begin(), text.end());
            }
            Check(s);
        }
        auto canonical = c.vm.NewStringUtf8(JavaName(name.c_str()));
        auto root = c.vm.ProtectReferences(std::array{canonical});
        auto array = Strings(c.vm, aliases);
        auto array_root = c.vm.ProtectReferences(std::array{array});
        auto icu_name = c.vm.NewStringUtf8(name);
        return VmValue::Ref(New(c.vm, "Ljava/nio/charset/CharsetICU;",
                                "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)V",
                                {VmValue::Ref(canonical), VmValue::Ref(icu_name), VmValue::Ref(array)}));
    });
    bind("getAvailableCharsetNames", "()[Ljava/lang/String;", [](IntrinsicContext& c) {
        std::vector<std::u16string> names;
        for (int32_t i = 0; i < ucnv_countAvailable(); ++i) {
            auto name = JavaName(ucnv_getAvailableName(i));
            names.emplace_back(name.begin(), name.end());
        }
        return VmValue::Ref(Strings(c.vm, names));
    });
    bind("contains", "(Ljava/lang/String;Ljava/lang/String;)Z", [](IntrinsicContext& c) {
        auto a = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "name"));
        auto b = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(1, "name"));
        UErrorCode s = U_ZERO_ERROR;
        std::unique_ptr<UConverter, decltype(&ucnv_close)> left(ucnv_open(a.c_str(), &s), ucnv_close),
            right(ucnv_open(b.c_str(), &s), ucnv_close);
        if (U_FAILURE(s) || !left || !right) return VmValue::Int(0);
        std::unique_ptr<USet, decltype(&uset_close)> ls(uset_openEmpty(), uset_close), rs(uset_openEmpty(), uset_close);
        ucnv_getUnicodeSet(left.get(), ls.get(), UCNV_ROUNDTRIP_SET, &s);
        ucnv_getUnicodeSet(right.get(), rs.get(), UCNV_ROUNDTRIP_SET, &s);
        return VmValue::Int(U_SUCCESS(s) && uset_containsAll(ls.get(), rs.get()));
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
