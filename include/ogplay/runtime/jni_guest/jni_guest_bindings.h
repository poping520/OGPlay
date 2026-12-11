#pragma once

#include <cstddef>
#include <functional>
#include <string_view>

#include "ogplay/runtime/jni_guest/jni_guest_dispatch.h"
#include "ogplay/runtime/execution/guest_thread_runner.h"

namespace ogplay::memory {
class AddressSpace;
}

namespace ogplay::runtime {

struct JniDirectBufferHooks final {
    // The VM owner publishes the local reference before releasing its GC lock.
    std::function<JniReference(std::uint64_t, memory::GuestAddress, std::int32_t)> create;
    std::function<memory::GuestAddress(std::uint64_t, JniObjectIdentity)> address;
    std::function<std::int64_t(std::uint64_t, JniObjectIdentity)> capacity;
};

struct JniGuestHeapHooks final {
    std::function<void(std::uint64_t, memory::GuestAddress)> free;
};

class JniEnvironment;
class JniClassRegistry;
class JniFieldStore;
class JniInvocationEngine;
class JniJavaVm;
class JniGuestObjectRegistry;
class JniNativeRegistry;
class JniPrimitiveArrayStore;
class JniStringBackend;

struct JniGuestStringLimits final {
    std::size_t maximum_modified_utf8_bytes{3U * 1024U * 1024U};
    std::size_t maximum_utf16_code_units{1024U * 1024U};
    // MUTF-8 copies only; budget counts mapped slab and page-rounded large-block bytes.
    std::size_t maximum_copy_bytes{16U * 1024U * 1024U};
};

using JniGuestStringObserver =
    std::function<void(const JniGuestCallFrame&, std::size_t encoded_bytes, std::size_t utf16_units)>;

struct JniGuestBindingContext final {
    JniEnvironment& environment;
    JniClassRegistry& classes;
    JniInvocationEngine& invocations;
    JniFieldStore& fields;
    JniStringBackend& strings;
    JniPrimitiveArrayStore& arrays;
    JniJavaVm& java_vm;
    JniGuestObjectRegistry& objects;
    memory::AddressSpace& address_space;
    JniNativeRegistry* natives{};
    JniDirectBufferHooks* direct_buffers{};
    JniGuestHeapHooks* guest_heap{};
    JniGuestStringLimits string_limits{};
    JniGuestStringObserver string_observer{};
    base::Logger* logger{};
};

class JniGuestBindingError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void BindJniGuestCoreSlots(JniGuestCallDispatcher& dispatcher, JniEnvironment& environment, JniClassRegistry& classes,
                           JniStringBackend& strings, JniPrimitiveArrayStore& arrays,
                           memory::AddressSpace& address_space, JniGuestStringLimits limits = {},
                           JniGuestStringObserver observer = {}, JniFieldStore* fields = nullptr);

void BindJniGuestJavaVmSlots(JniGuestCallDispatcher& dispatcher, JniJavaVm& java_vm,
                             memory::AddressSpace& address_space);

void BindJniGuestNativeRegistrationSlots(JniGuestCallDispatcher& dispatcher, JniEnvironment& environment,
                                         JniClassRegistry& classes, JniNativeRegistry& natives,
                                         memory::AddressSpace& address_space, base::Logger* logger = nullptr);

[[nodiscard]] A32GuestCallFrame ResolveJniRegisteredNativeCall(const JniNativeRegistry& natives,
                                                               JniObjectIdentity java_class, std::string_view name,
                                                               std::string_view descriptor, A32GuestCallFrame frame);

void BindJniGuestSlots(JniGuestCallDispatcher& dispatcher, JniGuestBindingContext& context);

}  // namespace ogplay::runtime
