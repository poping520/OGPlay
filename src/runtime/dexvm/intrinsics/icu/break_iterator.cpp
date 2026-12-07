#include "runtime.h"
#include "shared.h"

#include <array>
#include <memory>
#include <type_traits>
#include <utility>
#include <unicode/brkiter.h>
#include <unicode/locid.h>
#include <unicode/utext.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
namespace {
using Iterator = icu_51::BreakIterator;

struct BreakIterator final : IcuRuntime::Resource {
    explicit BreakIterator(std::unique_ptr<Iterator> iterator)
        : Resource(IcuRuntime::Kind::break_iterator), value(std::move(iterator)) {
        if (!value) throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "ICU BreakIterator allocation failed"};
    }

    std::unique_ptr<Iterator> value;
};

// Mirrors API19 BreakIteratorAccessor. Java owns the String; each native
// invocation borrows its stable UTF-16 backing without copying or keeping roots.
template <class Action>
VmValue WithText(IntrinsicContext& context, bool reset, Action action) {
    IntrinsicCall call(context);
    const auto peer = call.Vm().ICU().Get<BreakIterator>(call.Long(0));
    const auto input = call.Ref(1);
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<UText, decltype(&utext_close)> text(nullptr, utext_close);
    if (input.IsValid()) {
        const auto chars = call.Vm().Model().StringChars(input);
        // ICU51 uses wchar_t on Windows; require compatible UTF-16 storage, not type identity.
        static_assert(sizeof(UChar) == sizeof(char16_t));
        static_assert(alignof(char16_t) >= alignof(UChar));
        static_assert(std::is_unsigned_v<UChar>);
        text.reset(utext_openUChars(nullptr, reinterpret_cast<const UChar*>(chars.data()),
                                    static_cast<std::int64_t>(chars.size()), &status));
        CheckIcu("utext_openUChars", status);
        if (reset)
            peer->value->setText(text.get(), status);
        else
            peer->value->refreshInputText(text.get(), status);
        CheckIcu(reset ? "setText" : "refreshInputText", status);
    }
    return action(*peer->value);
}
}  // namespace

void AddBreakIterator(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    constexpr auto native = kAccPrivate | kAccStatic | kAccNative;
    constexpr auto synchronized = native | kAccSynchronized;
    using Factory = Iterator* (*)(const icu_51::Locale&, UErrorCode&);
    for (const auto& [name, factory] :
         std::array{std::pair<const char*, Factory>{"getCharacterInstanceImpl", Iterator::createCharacterInstance},
                    std::pair<const char*, Factory>{"getWordInstanceImpl", Iterator::createWordInstance},
                    std::pair<const char*, Factory>{"getLineInstanceImpl", Iterator::createLineInstance},
                    std::pair<const char*, Factory>{"getSentenceInstanceImpl", Iterator::createSentenceInstance}}) {
        b.StaticMethod(
            name, "(Ljava/lang/String;)J",
            [factory, provider = services.icu_common_data](IntrinsicContext& c) {
                IntrinsicCall call(c);
                const auto locale = call.Vm().StringUtf8(call.NonNullRef(0, "locale"));
                auto& runtime = call.Vm().ICU();
                runtime.Initialize(provider);
                UErrorCode status = U_ZERO_ERROR;
                std::unique_ptr<Iterator> iterator(factory(icu_51::Locale::createFromName(locale.c_str()), status));
                CheckIcu("ubrk_open", status);
                auto peer = std::make_shared<BreakIterator>(std::move(iterator));
                return VmValue::Long(runtime.Add(std::move(peer)));
            },
            native);
    }
    b.StaticMethod(
        "cloneImpl", "(J)J",
        [](IntrinsicContext& c) {
            const auto peer = c.vm.ICU().Get<BreakIterator>(c.arguments[0].AsLong());
            return VmValue::Long(
                c.vm.ICU().Add(std::make_shared<BreakIterator>(std::unique_ptr<Iterator>(peer->value->clone()))));
        },
        synchronized);
    b.StaticMethod(
        "closeImpl", "(J)V",
        [](IntrinsicContext& c) {
            // delete nullptr in the original native is a no-op.
            if (const auto token = c.arguments[0].AsLong()) c.vm.ICU().Free<BreakIterator>(token);
            return VmValue::Void();
        },
        synchronized);
    using Navigation = std::int32_t (Iterator::*)();
    for (const auto& [name, method] :
         std::array{std::pair<const char*, Navigation>{"firstImpl", &Iterator::first},
                    std::pair<const char*, Navigation>{"lastImpl", &Iterator::last},
                    std::pair<const char*, Navigation>{"previousImpl", &Iterator::previous}}) {
        b.StaticMethod(
            name, "(JLjava/lang/String;)I",
            [method](IntrinsicContext& c) {
                return WithText(c, false, [method](Iterator& it) { return VmValue::Int((it.*method)()); });
            },
            synchronized);
    }
    b.StaticMethod(
        "currentImpl", "(JLjava/lang/String;)I",
        [](IntrinsicContext& c) { return WithText(c, false, [](Iterator& it) { return VmValue::Int(it.current()); }); },
        synchronized);
    for (const auto& [name, method] : std::array{std::pair{"followingImpl", &Iterator::following},
                                                 std::pair{"precedingImpl", &Iterator::preceding}}) {
        b.StaticMethod(
            name, "(JLjava/lang/String;I)I",
            [method](IntrinsicContext& c) {
                return WithText(c, false,
                                [&](Iterator& it) { return VmValue::Int((it.*method)(c.arguments[2].AsInt())); });
            },
            synchronized);
    }
    b.StaticMethod(
        "isBoundaryImpl", "(JLjava/lang/String;I)Z",
        [](IntrinsicContext& c) {
            return WithText(c, false,
                            [&](Iterator& it) { return VmValue::Int(it.isBoundary(c.arguments[2].AsInt())); });
        },
        synchronized);
    b.StaticMethod(
        "nextImpl", "(JLjava/lang/String;I)I",
        [](IntrinsicContext& c) {
            return WithText(c, false, [&](Iterator& it) {
                auto n = c.arguments[2].AsInt();
                // Preserve API19's loops, including negative and zero next(n).
                if (n < 0) {
                    while (n++ < -1)
                        it.previous();
                    return VmValue::Int(it.previous());
                }
                if (n == 0) return VmValue::Int(it.current());
                while (n-- > 1)
                    it.next();
                return VmValue::Int(it.next());
            });
        },
        synchronized);
    b.StaticMethod(
        "setTextImpl", "(JLjava/lang/String;)V",
        [](IntrinsicContext& c) { return WithText(c, true, [](Iterator&) { return VmValue::Void(); }); }, synchronized);
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
