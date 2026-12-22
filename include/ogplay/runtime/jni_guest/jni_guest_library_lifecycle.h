#pragma once

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ogplay/loader/link_namespace.h"
#include "ogplay/runtime/execution/guest_thread_runner.h"
#include "ogplay/runtime/jni/jni.h"

namespace ogplay::runtime {

struct JniGuestLibraryOnLoad final {
    std::size_t module_index{};
    std::string module_name;
    A32GuestCallFrame call;
};

[[nodiscard]] std::optional<JniGuestLibraryOnLoad>
BuildJniGuestLibraryOnLoad(
    const loader::Elf32LinkNamespace& link_namespace,
    std::string_view root_module, memory::GuestAddress java_vm);

class JniGuestOnLoadError final : public std::runtime_error {
public:
    enum class Reason { jni_err, unsupported_version, pending_exception };

    JniGuestOnLoadError(Reason cause, const std::string& message,
                        std::optional<JniObjectIdentity> throwable = std::nullopt)
        : std::runtime_error(message), reason(cause), pending(throwable) {}

    const Reason reason;
    const std::optional<JniObjectIdentity> pending;
};

void ValidateJniGuestLibraryOnLoadResult(std::uint32_t result,
                                         std::optional<JniObjectIdentity> new_pending = std::nullopt);

}  // namespace ogplay::runtime
