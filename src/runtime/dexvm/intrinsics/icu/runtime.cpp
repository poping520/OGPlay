#include "runtime.h"
#include "shared.h"

#include <algorithm>
#include <exception>
#include <string>
#include <unicode/uclean.h>
#include <unicode/udata.h>
#include <unicode/uloc.h>
#include <unicode/ucal.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
// API19 libcore luni/src/main/native/IcuUtilities.cpp::maybeThrowIcuException.
void CheckIcu(const char* operation, UErrorCode status) {
    if (U_SUCCESS(status)) return;
    const char* type = "Ljava/lang/RuntimeException;";
    if (status == U_ILLEGAL_ARGUMENT_ERROR)
        type = "Ljava/lang/IllegalArgumentException;";
    else if (status == U_INDEX_OUTOFBOUNDS_ERROR || status == U_BUFFER_OVERFLOW_ERROR)
        type = "Ljava/lang/ArrayIndexOutOfBoundsException;";
    else if (status == U_UNSUPPORTED_ERROR)
        type = "Ljava/lang/UnsupportedOperationException;";
    throw VmJavaThrow{type, std::string(operation) + " failed: " + u_errorName(status)};
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu

namespace ogplay::runtime::dexvm {
void IcuRuntime::Initialize(const std::function<IcuCommonData()>& provider) {
    if (data_verified_) return;
    if (!provider)
        throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "ICU common data provider is unavailable"};
    const auto mapping = provider();
    const auto bytes = mapping.bytes;
    if (!mapping.owner || bytes.size() != kIcu51CommonDataSize ||
        reinterpret_cast<std::uintptr_t>(bytes.data()) % 16U != 0)
        throw VmJavaThrow{"Ljava/lang/UnsatisfiedLinkError;", "unexpected pinned ICU data size"};

    static std::once_flag once;
    static const std::byte* common_data{};
    static std::exception_ptr failure;
    std::call_once(once, [&] {
        try {
            // ICU retains this pointer globally. It deliberately outlives all
            // VMs and static destructors; never call u_cleanup or free it.
            static_cast<void>(new std::shared_ptr<const void>(mapping.owner));
            common_data = bytes.data();
            UErrorCode status = U_ZERO_ERROR;
            udata_setFileAccess(UDATA_NO_FILES, &status);
            intrinsics::icu::CheckIcu("udata_setFileAccess", status);
            udata_setCommonData(common_data, &status);
            intrinsics::icu::CheckIcu("udata_setCommonData", status);
            u_init(&status);
            intrinsics::icu::CheckIcu("u_init", status);
            // Measured uloc_getDefault_51 in the same guest VM: en_US_POSIX
            // for both en_US and zh_CN device configurations (Bionic C locale).
            uloc_setDefault("en_US_POSIX", &status);
            intrinsics::icu::CheckIcu("uloc_setDefault", status);
            const UChar timezone[] = {'U', 'T', 'C', 0};
            ucal_setDefaultTimeZone(timezone, &status);
            intrinsics::icu::CheckIcu("ucal_setDefaultTimeZone", status);
        } catch (...) {
            // A partial global installation cannot be retried with new data.
            failure = std::current_exception();
        }
    });
    if (failure) std::rethrow_exception(failure);
    if (!std::equal(bytes.begin(), bytes.end(), common_data))
        throw VmJavaThrow{"Ljava/lang/UnsatisfiedLinkError;", "ICU common data differs between VMs"};
    data_verified_ = true;
}
}  // namespace ogplay::runtime::dexvm
