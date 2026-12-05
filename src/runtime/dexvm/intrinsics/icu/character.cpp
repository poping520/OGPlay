// Native Character behavior follows API19 java_lang_Character.cpp.
#include "access.h"
#include <cmath>
#include <unicode/uchar.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
void AddCharacter(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    Bind(
        b, services, "getTypeImpl", "(I)I",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_charType(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "getDirectionalityImpl", "(I)B",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_charDirection(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isMirroredImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isMirrored(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isDefinedImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isdefined(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isDigitImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isdigit(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isIdentifierIgnorableImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isIDIgnorable(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isLetterImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isalpha(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isLetterOrDigitImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isalnum(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isSpaceCharImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isJavaSpaceChar(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isTitleCaseImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_istitle(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isUnicodeIdentifierPartImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isIDPart(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isUnicodeIdentifierStartImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isIDStart(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isWhitespaceImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isWhitespace(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "toLowerCaseImpl", "(I)I",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_tolower(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "toTitleCaseImpl", "(I)I",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_totitle(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "toUpperCaseImpl", "(I)I",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_toupper(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isUpperCaseImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_isupper(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isLowerCaseImpl", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_islower(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "ofImpl", "(I)I",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(ublock_getCode(code_point));
        },
        kAccPrivate | kAccStatic | kAccNative);
    Bind(
        b, services, "isAlphabetic", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_hasBinaryProperty(code_point, UCHAR_ALPHABETIC));
        },
        kAccPublic | kAccStatic | kAccNative);
    Bind(
        b, services, "isIdeographic", "(I)Z",
        [](IntrinsicContext& c) {
            auto code_point = c.arguments[0].AsInt();
            return VmValue::Int(u_hasBinaryProperty(code_point, UCHAR_IDEOGRAPHIC));
        },
        kAccPublic | kAccStatic | kAccNative);
    Bind(b, services, "digitImpl", "(II)I", [](IntrinsicContext& c) {
        return VmValue::Int(u_digit(c.arguments[0].AsInt(), static_cast<int8_t>(c.arguments[1].AsInt())));
    });
    Bind(b, services, "forNameImpl", "(Ljava/lang/String;)I", [](IntrinsicContext& c) {
        auto name = c.vm.StringUtf8(IntrinsicCall(c).NonNullRef(0, "name"));
        return VmValue::Int(u_getPropertyValueEnum(UCHAR_BLOCK, name.c_str()));
    });
    Bind(b, services, "getNumericValueImpl", "(I)I", [](IntrinsicContext& c) {
        auto v = u_getNumericValue(c.arguments[0].AsInt());
        return VmValue::Int(v == U_NO_NUMERIC_VALUE             ? -1
                            : v < 0 || std::floor(v + 0.5) != v ? -2
                                                                : static_cast<int32_t>(v));
    });
    Bind(b, services, "getNameImpl", "(I)Ljava/lang/String;", [](IntrinsicContext& c) {
        auto cp = c.arguments[0].AsInt();
        char buffer[8192];
        UErrorCode status = U_ZERO_ERROR;
        auto n = u_charName(cp, cp <= 0x1f || (cp >= 0x7f && cp <= 0x9f) ? U_EXTENDED_CHAR_NAME : U_UNICODE_CHAR_NAME,
                            buffer, sizeof(buffer), &status);
        return VmValue::Ref(U_FAILURE(status) || n == 0 ? VmObjectRef{}
                                                        : c.vm.NewStringUtf8({buffer, static_cast<std::size_t>(n)}));
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
