// API19 ICU/LocaleData native protocol over the pinned ICU51 resources.
#include "access.h"
#include <unicode/ucal.h>
#include <unicode/ucurr.h>
#include <unicode/udat.h>
#include <unicode/udatpg.h>
#include <unicode/uloc.h>
#include <unicode/ulocdata.h>
#include <unicode/unum.h>
#include <unicode/ures.h>
#include <unicode/uversion.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
namespace {
template <class T, auto Free>
using Owned = std::unique_ptr<T, decltype(Free)>;
using Resource = Owned<UResourceBundle, ures_close>;

Resource OpenResource(const char* locale, UErrorCode& s, const char* package = nullptr) {
    return Resource(ures_open(package, locale, &s), ures_close);
}

Resource Key(UResourceBundle* r, const char* key, UErrorCode& s) {
    return Resource(ures_getByKey(r, key, nullptr, &s), ures_close);
}

std::u16string Currency(const std::string& country) {
    UErrorCode s = U_ZERO_ERROR;
    Resource root(ures_openDirect("icudt51l-curr", "supplementalData", &s), ures_close);
    auto map = Key(root.get(), "CurrencyMap", s);
    auto currencies = Key(map.get(), country.c_str(), s);
    Resource current(ures_getByIndex(currencies.get(), 0, nullptr, &s), ures_close);
    if (U_FAILURE(s)) return {};
    UErrorCode end = U_ZERO_ERROR;
    auto to = Key(current.get(), "to", end);
    if (U_SUCCESS(end)) return {};
    s = U_ZERO_ERROR;
    int32_t n = 0;
    auto id = ures_getStringByKey(current.get(), "id", &n, &s);
    return U_SUCCESS(s) && n == 3 ? std::u16string(reinterpret_cast<const char16_t*>(id), 3) : std::u16string{};
}

VmValue CurrencyName(IntrinsicContext& c, UCurrNameStyle style) {
    auto locale = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "locale"));
    std::u16string code(Text(c, 1));
    UBool choice = 0;
    int32_t n = 0;
    UErrorCode s = U_ZERO_ERROR;
    auto name = ucurr_getName(Units(code), locale.c_str(), style, &choice, &n, &s);
    if (s == U_USING_DEFAULT_WARNING) {
        if (style == UCURR_LONG_NAME) return VmValue::Ref(c.arguments[1].ref);
        UErrorCode available = U_ZERO_ERROR;
        if (!ucurr_isAvailable(Units(code), -8.64e15, 8.64e15, &available)) {
            CheckIcu("ucurr_isAvailable", available);
            return VmValue::Ref(VmObjectRef{});
        }
    }
    CheckIcu("ucurr_getName", s);
    return String(c.vm, name, n);
}

void SetText(Interpreter& vm, VmObjectRef object, const char* field, std::u16string_view text) {
    Field(vm, object, field, "Ljava/lang/String;", VmValue::Ref(vm.Model().NewString(text)));
}

std::u16string ResourceString(const UChar* value, int32_t n, UErrorCode s) {
    CheckIcu("ICU resource", s);
    return {reinterpret_cast<const char16_t*>(value), static_cast<std::size_t>(n)};
}

VmValue LocaleData(IntrinsicContext& c) {
    auto& vm = c.vm;
    auto locale = vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "locale"));
    auto data = IntrinsicCall(c).NonNullRef(1, "localeData");
    UErrorCode s = U_ZERO_ERROR;
    auto root = OpenResource(locale.c_str(), s);
    auto calendar = Key(root.get(), "calendar", s);
    auto gregorian = Key(calendar.get(), "gregorian", s);
    auto patterns = Key(gregorian.get(), "DateTimePatterns", s);
    constexpr const char* names[] = {"fullTimeFormat", "longTimeFormat", "mediumTimeFormat", "shortTimeFormat",
                                     "fullDateFormat", "longDateFormat", "mediumDateFormat", "shortDateFormat"};
    for (int32_t i = 0; i < 8; ++i) {
        int32_t n = 0;
        auto v = ures_getStringByIndex(patterns.get(), i, &n, &s);
        SetText(vm, data, names[i], ResourceString(v, n, s));
    }
    for (auto [name, style] :
         std::array{std::pair{"numberPattern", UNUM_DECIMAL}, std::pair{"currencyPattern", UNUM_CURRENCY},
                    std::pair{"percentPattern", UNUM_PERCENT}}) {
        s = U_ZERO_ERROR;
        Owned<UNumberFormat, unum_close> number(unum_open(style, nullptr, 0, locale.c_str(), nullptr, &s), unum_close);
        CheckIcu("unum_open", s);
        SetText(vm, data, name, Buffer("unum_toPattern", [&](UChar* p, int32_t n, UErrorCode* e) {
                    return unum_toPattern(number.get(), false, p, n, e);
                }));
    }
    s = U_ZERO_ERROR;
    Owned<UDateFormat, udat_close> date(udat_open(UDAT_NONE, UDAT_MEDIUM, locale.c_str(), nullptr, 0, nullptr, 0, &s),
                                        udat_close);
    CheckIcu("udat_open", s);
    for (auto [name, type] : std::array{
             std::pair{"amPm", UDAT_AM_PMS}, std::pair{"eras", UDAT_ERAS}, std::pair{"longMonthNames", UDAT_MONTHS},
             std::pair{"shortMonthNames", UDAT_SHORT_MONTHS}, std::pair{"tinyMonthNames", UDAT_NARROW_MONTHS},
             std::pair{"longWeekdayNames", UDAT_WEEKDAYS}, std::pair{"shortWeekdayNames", UDAT_SHORT_WEEKDAYS},
             std::pair{"tinyWeekdayNames", UDAT_NARROW_WEEKDAYS},
             std::pair{"longStandAloneMonthNames", UDAT_STANDALONE_MONTHS},
             std::pair{"shortStandAloneMonthNames", UDAT_STANDALONE_SHORT_MONTHS},
             std::pair{"tinyStandAloneMonthNames", UDAT_STANDALONE_NARROW_MONTHS},
             std::pair{"longStandAloneWeekdayNames", UDAT_STANDALONE_WEEKDAYS},
             std::pair{"shortStandAloneWeekdayNames", UDAT_STANDALONE_SHORT_WEEKDAYS},
             std::pair{"tinyStandAloneWeekdayNames", UDAT_STANDALONE_NARROW_WEEKDAYS}}) {
        std::vector<std::u16string> values;
        for (int32_t i = 0; i < udat_countSymbols(date.get(), type); ++i)
            values.push_back(Buffer("udat_getSymbols", [&](UChar* p, int32_t n, UErrorCode* e) {
                return udat_getSymbols(date.get(), type, i, p, n, e);
            }));
        Field(vm, data, name, "[Ljava/lang/String;", VmValue::Ref(Strings(vm, values)));
    }
    s = U_ZERO_ERROR;
    Owned<UNumberFormat, unum_close> number(unum_open(UNUM_DECIMAL, nullptr, 0, locale.c_str(), nullptr, &s),
                                            unum_close);
    CheckIcu("unum_open", s);
    for (auto [name, symbol] :
         std::array{std::pair{"zeroDigit", 4}, std::pair{"decimalSeparator", 0}, std::pair{"groupingSeparator", 1},
                    std::pair{"patternSeparator", 2}, std::pair{"percent", 3}, std::pair{"perMill", 12},
                    std::pair{"monetarySeparator", 10}, std::pair{"minusSign", 6}, std::pair{"exponentSeparator", 11},
                    std::pair{"infinity", 14}, std::pair{"NaN", 15}}) {
        auto value = Buffer("unum_getSymbol", [&](UChar* p, int32_t n, UErrorCode* e) {
            return unum_getSymbol(number.get(), static_cast<UNumberFormatSymbol>(symbol), p, n, e);
        });
        if (symbol == 11 || symbol == 14 || symbol == 15)
            SetText(vm, data, name, value);
        else
            Field(vm, data, name, "C", VmValue::Int(value.empty() ? 0 : value[0]));
    }
    s = U_ZERO_ERROR;
    Owned<UCalendar, ucal_close> cal(ucal_open(nullptr, 0, locale.c_str(), UCAL_DEFAULT, &s), ucal_close);
    CheckIcu("ucal_open", s);
    for (auto [name, attribute] : std::array{std::pair{"firstDayOfWeek", UCAL_FIRST_DAY_OF_WEEK},
                                             std::pair{"minimalDaysInFirstWeek", UCAL_MINIMAL_DAYS_IN_FIRST_WEEK}}) {
        auto boxed = Call(vm, VmObjectRef{}, "Ljava/lang/Integer;", "valueOf", "(I)Ljava/lang/Integer;",
                          {VmValue::Int(ucal_getAttribute(cal.get(), attribute))});
        Field(vm, data, name, "Ljava/lang/Integer;", boxed);
    }
    char country[16]{};
    s = U_ZERO_ERROR;
    uloc_getCountry(locale.c_str(), country, sizeof(country), &s);
    CheckIcu("uloc_getCountry", s);
    auto code = Currency(country);
    if (code.empty()) code = u"XXX";
    SetText(vm, data, "internationalCurrencySymbol", code);
    UBool choice = 0;
    int32_t n = 0;
    s = U_ZERO_ERROR;
    auto symbol = ucurr_getName(Units(code), locale.c_str(), UCURR_SYMBOL_NAME, &choice, &n, &s);
    SetText(vm, data, "currencySymbol", ResourceString(symbol, n, s));
    for (auto [field, key] :
         std::array{std::pair{"yesterday", "-1"}, std::pair{"today", "0"}, std::pair{"tomorrow", "1"}}) {
        auto current = locale;
        for (;;) {
            s = U_ZERO_ERROR;
            auto res = OpenResource(current.c_str(), s);
            auto fields = Key(res.get(), "fields", s);
            auto day = Key(fields.get(), "day", s);
            auto relative = Key(day.get(), "relative", s);
            int32_t length = 0;
            auto value = ures_getStringByKey(relative.get(), key, &length, &s);
            if (U_SUCCESS(s)) {
                SetText(vm, data, field, ResourceString(value, length, s));
                break;
            }
            if (current.empty()) {
                CheckIcu("relative day", s);
                break;
            }
            char parent[ULOC_FULLNAME_CAPACITY];
            s = U_ZERO_ERROR;
            uloc_getParent(current.c_str(), parent, sizeof(parent), &s);
            CheckIcu("uloc_getParent", s);
            current = parent;
        }
    }
    return VmValue::Int(1);
}
}  // namespace

void AddLocale(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    auto bind = [&](const char* name, const char* sig, IntrinsicHandler h) {
        const std::string_view method = name;
        auto flags = kAccStatic | kAccNative;
        if (method == "initLocaleDataNative") {
        } else if (method == "getBestDateTimePatternNative" || method == "getISOLanguagesNative" ||
                   method == "getISOCountriesNative" || method == "getAvailableLocalesNative")
            flags |= kAccPrivate;
        else
            flags |= kAccPublic;
        Bind(b, services, name, sig, std::move(h), flags);
    };
    for (auto [name, reader] : std::array{std::pair{"getDisplayLanguageNative", &uloc_getDisplayLanguage},
                                          std::pair{"getDisplayCountryNative", &uloc_getDisplayCountry},
                                          std::pair{"getDisplayVariantNative", &uloc_getDisplayVariant}})
        bind(name, "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", [reader](IntrinsicContext& c) {
            auto a = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "locale"));
            auto d = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(1, "display"));
            return VmValue::Ref(
                c.vm.Model().NewString(Buffer("locale display", [&](UChar* p, int32_t n, UErrorCode* s) {
                    return reader(a.c_str(), d.c_str(), p, n, s);
                })));
        });
    for (auto [name, reader] : std::array{std::pair{"getISO3LanguageNative", &uloc_getISO3Language},
                                          std::pair{"getISO3CountryNative", &uloc_getISO3Country}})
        bind(name, "(Ljava/lang/String;)Ljava/lang/String;", [reader](IntrinsicContext& c) {
            auto a = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "locale"));
            return VmValue::Ref(c.vm.NewStringUtf8(reader(a.c_str())));
        });
    for (auto [name, reader] : std::array{std::pair{"getISOLanguagesNative", &uloc_getISOLanguages},
                                          std::pair{"getISOCountriesNative", &uloc_getISOCountries}})
        bind(name, "()[Ljava/lang/String;", [reader](IntrinsicContext& c) {
            std::vector<std::u16string> values;
            for (auto p = reader(); *p; ++p) {
                std::u16string v;
                for (auto x = *p; *x; ++x)
                    v += static_cast<char16_t>(*x);
                values.push_back(v);
            }
            return VmValue::Ref(Strings(c.vm, values));
        });
    bind("getAvailableLocalesNative", "()[Ljava/lang/String;", [](IntrinsicContext& c) {
        std::vector<std::u16string> values;
        for (int32_t i = 0; i < uloc_countAvailable(); ++i) {
            std::string name = uloc_getAvailable(i);
            values.emplace_back(name.begin(), name.end());
        }
        return VmValue::Ref(Strings(c.vm, values));
    });
    for (auto [name, script] : std::array{std::pair{"addLikelySubtags", false}, std::pair{"getScript", true}})
        bind(name, "(Ljava/lang/String;)Ljava/lang/String;", [script](IntrinsicContext& c) {
            auto a = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "locale"));
            char result[ULOC_FULLNAME_CAPACITY];
            UErrorCode s = U_ZERO_ERROR;
            if (script)
                uloc_getScript(a.c_str(), result, sizeof(result), &s);
            else
                uloc_addLikelySubtags(a.c_str(), result, sizeof(result), &s);
            return VmValue::Ref(U_FAILURE(s) ? (script ? VmObjectRef{} : c.arguments[0].ref)
                                             : c.vm.NewStringUtf8(result));
        });
    for (auto [name, upper] : std::array{std::pair{"toLowerCase", false}, std::pair{"toUpperCase", true}})
        bind(name, "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", [upper](IntrinsicContext& c) {
            auto text = Text(c, 0);
            auto locale = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(1, "locale"));
            auto result = Buffer("case mapping", [&](UChar* p, int32_t n, UErrorCode* s) {
                return upper ? u_strToUpper(p, n, Units(text), static_cast<int32_t>(text.size()), locale.c_str(), s)
                             : u_strToLower(p, n, Units(text), static_cast<int32_t>(text.size()), locale.c_str(), s);
            });
            return VmValue::Ref(c.vm.Model().NewString(result));
        });
    bind("getCurrencyCode", "(Ljava/lang/String;)Ljava/lang/String;", [](IntrinsicContext& c) {
        auto code = Currency(c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "country")));
        return VmValue::Ref(code.empty() ? VmObjectRef{} : c.vm.Model().NewString(code));
    });
    bind("getCurrencyDisplayName", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
         [](IntrinsicContext& c) { return CurrencyName(c, UCURR_LONG_NAME); });
    bind("getCurrencySymbol", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
         [](IntrinsicContext& c) { return CurrencyName(c, UCURR_SYMBOL_NAME); });
    bind("getCurrencyFractionDigits", "(Ljava/lang/String;)I", [](IntrinsicContext& c) {
        std::u16string code(Text(c, 0));
        if (code == u"XXX") return VmValue::Int(-1);
        UErrorCode s = U_ZERO_ERROR;
        auto n = ucurr_getDefaultFractionDigits(Units(code), &s);
        CheckIcu("ucurr_getDefaultFractionDigits", s);
        return VmValue::Int(n);
    });
    bind("getBestDateTimePatternNative", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
         [](IntrinsicContext& c) {
             auto skeleton = Text(c, 0);
             auto locale = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(1, "locale"));
             UErrorCode s = U_ZERO_ERROR;
             Owned<UDateTimePatternGenerator, udatpg_close> generator(udatpg_open(locale.c_str(), &s), udatpg_close);
             CheckIcu("udatpg_open", s);
             return VmValue::Ref(
                 c.vm.Model().NewString(Buffer("udatpg_getBestPattern", [&](UChar* p, int32_t n, UErrorCode* e) {
                     return udatpg_getBestPattern(generator.get(), Units(skeleton),
                                                  static_cast<int32_t>(skeleton.size()), p, n, e);
                 })));
         });
    bind("initLocaleDataNative", "(Ljava/lang/String;Llibcore/icu/LocaleData;)Z", LocaleData);
    for (auto [name, kind] :
         std::array{std::pair{"getIcuVersion", 0}, std::pair{"getUnicodeVersion", 1}, std::pair{"getCldrVersion", 2}})
        bind(name, "()Ljava/lang/String;", [kind](IntrinsicContext& c) {
            UVersionInfo version;
            UErrorCode s = U_ZERO_ERROR;
            if (kind == 0)
                u_getVersion(version);
            else if (kind == 1)
                u_getUnicodeVersion(version);
            else
                ulocdata_getCLDRVersion(version, &s);
            CheckIcu("ICU version", s);
            std::size_t end = 4;
            while (end > 2 && version[end - 1] == 0)
                --end;
            std::string text;
            for (std::size_t i = 0; i < end; ++i) {
                if (i) text += '.';
                text += std::to_string(version[i]);
            }
            return VmValue::Ref(c.vm.NewStringUtf8(text));
        });
}

void AddTimeZoneNames(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    Bind(b, services, "fillZoneStrings", "(Ljava/lang/String;[[Ljava/lang/String;)V", [](IntrinsicContext& c) {
        auto locale = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "locale"));
        auto rows = IntrinsicCall(c).NonNullRef(1, "rows");
        for (JniSize i = 0; i < c.vm.Model().ArrayLength(rows); ++i) {
            auto row = c.vm.Model().GetObjectElement(rows, i);
            if (!row.IsValid() || c.vm.Model().ArrayLength(row) < 5)
                throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "invalid zone strings row"};
            auto id = c.vm.Model().StringValue(c.vm.Model().GetObjectElement(row, 0));
            if (id != u"GMT" && id != u"UTC")
                throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                  "named time-zone database is outside the audited closure"};
            UErrorCode s = U_ZERO_ERROR;
            Owned<UCalendar, ucal_close> calendar(
                ucal_open(Units(id), static_cast<int32_t>(id.size()), locale.c_str(), UCAL_DEFAULT, &s), ucal_close);
            CheckIcu("ucal_open", s);
            for (int32_t col = 1; col < 5; ++col) {
                auto style = col == 1   ? UCAL_STANDARD
                             : col == 2 ? UCAL_SHORT_STANDARD
                             : col == 3 ? UCAL_DST
                                        : UCAL_SHORT_DST;
                auto text = Buffer("ucal_getTimeZoneDisplayName", [&](UChar* p, int32_t n, UErrorCode* e) {
                    return ucal_getTimeZoneDisplayName(calendar.get(), style, locale.c_str(), p, n, e);
                });
                c.vm.Model().SetObjectElement(row, col, c.vm.Model().NewString(text));
            }
        }
        return VmValue::Void();
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
