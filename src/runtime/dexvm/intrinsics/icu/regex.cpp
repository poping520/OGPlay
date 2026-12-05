// API19 Pattern/Matcher protocol, migrated from the audited ICU51 C bridge.
#include "access.h"
#include <unicode/uregex.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
namespace {
struct Pattern final : IcuRuntime::Resource {
    explicit Pattern(std::unique_ptr<URegularExpression, decltype(&uregex_close)> resource)
        : Resource(IcuRuntime::Kind::pattern), regex(std::move(resource)) {}

    std::unique_ptr<URegularExpression, decltype(&uregex_close)> regex;
};

struct Matcher final : IcuRuntime::Resource {
    explicit Matcher(std::unique_ptr<URegularExpression, decltype(&uregex_close)> resource)
        : Resource(IcuRuntime::Kind::matcher), regex(std::move(resource)) {}

    // ICU retains input. Close the regex before releasing its UTF-16 buffer.
    std::unique_ptr<std::u16string> input;
    std::unique_ptr<URegularExpression, decltype(&uregex_close)> regex;
};

void Check(UErrorCode s) {
    if (U_FAILURE(s))
        throw VmJavaThrow{s == U_MEMORY_ALLOCATION_ERROR   ? "Ljava/lang/OutOfMemoryError;"
                          : s == U_INDEX_OUTOFBOUNDS_ERROR ? "Ljava/lang/IndexOutOfBoundsException;"
                                                           : "Ljava/lang/IllegalArgumentException;",
                          u_errorName(s)};
}

std::shared_ptr<Matcher> Peer(IntrinsicContext& c) {
    return c.vm.ICU().Get<Matcher>(c.arguments[0].AsLong());
}

VmValue Match(IntrinsicContext& c, int operation) {
    auto e = Peer(c);
    UErrorCode s = U_ZERO_ERROR;
    auto r = e->regex.get();
    auto found = operation == 0   ? uregex_find(r, c.arguments[2].AsInt(), &s)
                 : operation == 1 ? uregex_findNext(r, &s)
                 : operation == 2 ? uregex_matches(r, -1, &s)
                                  : uregex_lookingAt(r, -1, &s);
    Check(s);
    if (!found) return VmValue::Int(0);
    auto count = uregex_groupCount(r, &s) + 1;
    Check(s);
    auto offsets = Elements<int32_t>(c.vm, c.arguments[operation == 0 ? 3 : 2].ref);
    if (offsets.size() / 2 < static_cast<std::size_t>(count))
        throw VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "regex offsets too short"};
    for (int32_t i = 0; i < count; ++i) {
        offsets[static_cast<std::size_t>(2 * i)] = uregex_start(r, i, &s);
        offsets[static_cast<std::size_t>(2 * i + 1)] = uregex_end(r, i, &s);
        Check(s);
    }
    return VmValue::Int(1);
}
}  // namespace

void AddPattern(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    Bind(b, services, "compileImpl", "(Ljava/lang/String;I)J", [](IntrinsicContext& c) {
        auto text = Text(c, 0);
        UParseError error{};
        error.offset = -1;
        UErrorCode s = U_ZERO_ERROR;
        auto r = MakePeer<Pattern, uregex_close>(
            uregex_open(Units(text), text.empty() ? -1 : static_cast<int32_t>(text.size()),
                        static_cast<uint32_t>(c.arguments[1].AsInt()) | UREGEX_ERROR_ON_UNKNOWN_ESCAPES, &error, &s));
        if (U_FAILURE(s)) {
            auto message = c.vm.NewStringUtf8(u_errorName(s));
            auto root = c.vm.ProtectReferences(std::array{message});
            auto exception =
                New(c.vm, "Ljava/util/regex/PatternSyntaxException;", "(Ljava/lang/String;Ljava/lang/String;I)V",
                    {VmValue::Ref(message), c.arguments[0], VmValue::Int(error.offset)});
            throw VmJavaThrow{"Ljava/util/regex/PatternSyntaxException;", u_errorName(s), exception};
        }
        return VmValue::Long(c.vm.ICU().Add(r));
    });
    Bind(b, services, "closeImpl", "(J)V", [](IntrinsicContext& c) {
        if (auto t = c.arguments[0].AsLong()) c.vm.ICU().Free<Pattern>(t);
        return VmValue::Void();
    });
}

void AddMatcher(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    Bind(b, services, "openImpl", "(J)J", [](IntrinsicContext& c) {
        auto p = c.vm.ICU().Get<Pattern>(c.arguments[0].AsLong());
        UErrorCode s = U_ZERO_ERROR;
        auto r = MakePeer<Matcher, uregex_close>(uregex_clone(p->regex.get(), &s));
        Check(s);
        return VmValue::Long(c.vm.ICU().Add(r));
    });
    Bind(b, services, "closeImpl", "(J)V", [](IntrinsicContext& c) {
        if (auto t = c.arguments[0].AsLong()) c.vm.ICU().Free<Matcher>(t);
        return VmValue::Void();
    });
    Bind(b, services, "setInputImpl", "(JLjava/lang/String;II)V", [](IntrinsicContext& c) {
        auto e = Peer(c);
        auto text = std::make_unique<std::u16string>(Text(c, 1));
        auto start = c.arguments[2].AsInt(), end = c.arguments[3].AsInt();
        if (start < 0 || end < start || static_cast<std::size_t>(end) > text->size())
            throw VmJavaThrow{"Ljava/lang/IndexOutOfBoundsException;", "invalid regex region"};
        UErrorCode s = U_ZERO_ERROR;
        uregex_setText(e->regex.get(), Units(*text), static_cast<int32_t>(text->size()), &s);
        Check(s);
        e->input = std::move(text);
        uregex_setRegion(e->regex.get(), start, end, &s);
        Check(s);
        return VmValue::Void();
    });
    for (auto [name, operation] : std::array{std::pair{"findImpl", 0}, std::pair{"findNextImpl", 1},
                                             std::pair{"matchesImpl", 2}, std::pair{"lookingAtImpl", 3}})
        Bind(b, services, name, operation == 0 ? "(JLjava/lang/String;I[I)Z" : "(JLjava/lang/String;[I)Z",
             [operation](IntrinsicContext& c) { return Match(c, operation); });
    Bind(b, services, "groupCountImpl", "(J)I", [](IntrinsicContext& c) {
        UErrorCode s = U_ZERO_ERROR;
        auto n = uregex_groupCount(Peer(c)->regex.get(), &s);
        Check(s);
        return VmValue::Int(n);
    });
    for (auto [name, fn] :
         std::array{std::pair{"hitEndImpl", &uregex_hitEnd}, std::pair{"requireEndImpl", &uregex_requireEnd}})
        Bind(b, services, name, "(J)Z", [fn](IntrinsicContext& c) {
            UErrorCode s = U_ZERO_ERROR;
            auto n = fn(Peer(c)->regex.get(), &s);
            Check(s);
            return VmValue::Int(n);
        });
    for (auto [name, fn] : std::array{std::pair{"useAnchoringBoundsImpl", &uregex_useAnchoringBounds},
                                      std::pair{"useTransparentBoundsImpl", &uregex_useTransparentBounds}})
        Bind(b, services, name, "(JZ)V", [fn](IntrinsicContext& c) {
            UErrorCode s = U_ZERO_ERROR;
            fn(Peer(c)->regex.get(), static_cast<UBool>(c.arguments[1].AsInt()), &s);
            Check(s);
            return VmValue::Void();
        });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
