#include "ogplay/runtime/jni/jni_native_registry.h"

#include <atomic>
#include <compare>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>

#include "ogplay/runtime/jni/jni_signature.h"

namespace ogplay::runtime {
namespace {

struct ClassKey final {
    JniObjectDomain domain{JniObjectDomain::host};
    std::uint64_t value{};
    auto operator<=>(const ClassKey&) const = default;
};

struct MethodKey final {
    std::string name;
    std::string descriptor;
    auto operator<=>(const MethodKey&) const = default;
};

[[noreturn]] void Fail(const JniNativeRegistryErrorReason reason,
                       std::string message) {
    throw JniNativeRegistryError(reason, std::move(message));
}

void ValidateClass(const JniObjectIdentity java_class) {
    if (java_class.value == 0) {
        Fail(JniNativeRegistryErrorReason::invalid_class,
             "RegisterNatives class identity cannot be null");
    }
}

void ValidateMethod(const JniNativeMethod& method) {
    if (method.name.empty() || method.name.find('\0') != std::string::npos) {
        Fail(JniNativeRegistryErrorReason::invalid_name,
             "RegisterNatives method name is empty or contains NUL");
    }
    try {
        static_cast<void>(ParseJniMethodDescriptor(method.descriptor));
    } catch (const JniSignatureError& error) {
        Fail(JniNativeRegistryErrorReason::invalid_descriptor,
             std::string("invalid RegisterNatives descriptor: ") + error.what());
    }
    if (method.target.IsNull()) {
        Fail(JniNativeRegistryErrorReason::invalid_target,
             "RegisterNatives target cannot be null");
    }
}

[[nodiscard]] ClassKey ToKey(const JniObjectIdentity identity) {
    return {identity.domain, identity.value};
}

}  // namespace

JniNativeRegistryError::JniNativeRegistryError(
    const JniNativeRegistryErrorReason reason, std::string message)
    : std::runtime_error(std::move(message)), reason_(reason) {}

JniNativeRegistryErrorReason JniNativeRegistryError::Reason() const noexcept {
    return reason_;
}

class JniNativeRegistry::Impl final {
public:
    [[nodiscard]] std::uint64_t Generation() const noexcept { return generation_.load(std::memory_order_acquire); }

    void Register(const JniObjectIdentity java_class,
                  const std::span<const JniNativeMethod> methods) {
        ValidateClass(java_class);
        for (const auto& method : methods) {
            ValidateMethod(method);
        }

        std::scoped_lock lock(mutex_);
        auto& destination = classes_[ToKey(java_class)];
        for (const auto& method : methods) {
            static_cast<void>(Upsert(destination, method));
        }
    }

    [[nodiscard]] std::optional<memory::GuestAddress> RegisterOne(const JniObjectIdentity java_class,
                                                                  const JniNativeMethod& method) {
        ValidateClass(java_class);
        ValidateMethod(method);
        std::scoped_lock lock(mutex_);
        return Upsert(classes_[ToKey(java_class)], method);
    }

    [[nodiscard]] std::size_t Unregister(
        const JniObjectIdentity java_class) {
        ValidateClass(java_class);
        std::scoped_lock lock(mutex_);
        const auto found = classes_.find(ToKey(java_class));
        if (found == classes_.end()) return 0;
        const auto count = found->second.size();
        classes_.erase(found);
        generation_.fetch_add(1, std::memory_order_release);
        return count;
    }

    [[nodiscard]] std::optional<memory::GuestAddress> Resolve(
        const JniObjectIdentity java_class, const std::string& name,
        const std::string& descriptor) const {
        ValidateClass(java_class);
        ValidateMethod({name, descriptor, memory::GuestAddress{1}});
        std::scoped_lock lock(mutex_);
        const auto found_class = classes_.find(ToKey(java_class));
        if (found_class == classes_.end()) return std::nullopt;
        const auto found_method =
            found_class->second.find(MethodKey{name, descriptor});
        if (found_method == found_class->second.end()) return std::nullopt;
        return found_method->second;
    }

    [[nodiscard]] std::vector<JniNativeMethod> Declarations(
        const JniObjectIdentity java_class) const {
        ValidateClass(java_class);
        std::scoped_lock lock(mutex_);
        std::vector<JniNativeMethod> result;
        const auto found = classes_.find(ToKey(java_class));
        if (found == classes_.end()) return result;
        result.reserve(found->second.size());
        for (const auto& [key, target] : found->second) {
            result.push_back({key.name, key.descriptor, target});
        }
        return result;
    }

private:
    using MethodMap = std::map<MethodKey, memory::GuestAddress>;

    std::optional<memory::GuestAddress> Upsert(MethodMap& destination, const JniNativeMethod& method) {
        const auto [entry, inserted] =
            destination.try_emplace(MethodKey{method.name, method.descriptor}, method.target);
        std::optional<memory::GuestAddress> previous;
        if (!inserted) {
            previous = entry->second;
            entry->second = method.target;
        }
        // Publish every write, including the successful prefix of a failed batch.
        generation_.fetch_add(1, std::memory_order_release);
        return previous;
    }

    std::atomic<std::uint64_t> generation_{};
    mutable std::mutex mutex_;
    std::map<ClassKey, MethodMap> classes_;
};

JniNativeRegistry::JniNativeRegistry() : impl_(std::make_unique<Impl>()) {}
JniNativeRegistry::~JniNativeRegistry() = default;
JniNativeRegistry::JniNativeRegistry(JniNativeRegistry&&) noexcept = default;
JniNativeRegistry& JniNativeRegistry::operator=(
    JniNativeRegistry&&) noexcept = default;

std::uint64_t JniNativeRegistry::Generation() const noexcept {
    return impl_->Generation();
}

void JniNativeRegistry::RegisterNatives(
    const JniObjectIdentity java_class,
    const std::span<const JniNativeMethod> methods) {
    impl_->Register(java_class, methods);
}

std::optional<memory::GuestAddress> JniNativeRegistry::RegisterNative(const JniObjectIdentity java_class,
                                                                      const JniNativeMethod& method) {
    return impl_->RegisterOne(java_class, method);
}

std::size_t JniNativeRegistry::UnregisterNatives(
    const JniObjectIdentity java_class) {
    return impl_->Unregister(java_class);
}

std::optional<memory::GuestAddress> JniNativeRegistry::Resolve(
    const JniObjectIdentity java_class, const std::string& name,
    const std::string& descriptor) const {
    return impl_->Resolve(java_class, name, descriptor);
}

std::vector<JniNativeMethod> JniNativeRegistry::Declarations(
    const JniObjectIdentity java_class) const {
    return impl_->Declarations(java_class);
}

}  // namespace ogplay::runtime
