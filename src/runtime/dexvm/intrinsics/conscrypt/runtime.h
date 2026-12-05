#pragma once
#include <atomic>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>
#include <memory>
#include <unordered_map>
#include <utility>
#include "ogplay/runtime/dexvm/interpreter.h"

namespace ogplay::runtime::dexvm {
// All lookups/mutations require the VM execution lock. Blocking operations keep
// a shared lease; deleting a token cannot destroy a live operation's resource.
class ConscryptRuntime final {
public:
    bool RecordDefaultProtocolUpgrade() { return !std::exchange(default_protocol_upgrade_recorded_, true); }

    struct Resource {
        virtual ~Resource() = default;

        virtual void VisitRoots(const VmRootVisitor&) const {}
    };

    void VisitRoots(const VmRootVisitor& visitor) const {
        for (const auto& [token, value] : values_)
            value->VisitRoots(visitor);
    }

    template <class T>
    std::int64_t Add(std::shared_ptr<T> value) {
        // Globally unique numbers prevent accidental acceptance across VMs as
        // well as ABA; the table and ownership are strictly per VM.
        static_assert(std::is_base_of_v<Resource, T>);
        const auto token = next_.fetch_add(1);
        if (token > std::numeric_limits<std::int32_t>::max())
            throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "native token space exhausted"};
        values_.emplace(token, std::move(value));
        return static_cast<std::int64_t>(token);
    }

    template <class T>
    std::int64_t Intern(const std::string& name, std::shared_ptr<T> value) {
        auto found = algorithms_.find(name);
        if (found != algorithms_.end()) return found->second;
        auto token = Add(std::move(value));
        algorithms_.emplace(name, token);
        return token;
    }

    template <class T>
    std::shared_ptr<T> Get(std::int64_t token, const char* message) const {
        const auto found = values_.find(token);
        auto value = found == values_.end() ? nullptr : std::dynamic_pointer_cast<T>(found->second);
        if (!value)
            throw VmJavaThrow{token ? "Ljava/lang/IllegalStateException;" : "Ljava/lang/NullPointerException;",
                              message};
        return value;
    }

    template <class T>
    void Free(std::int64_t token, const char* message) {
        Get<T>(token, message);
        values_.erase(token);
    }

private:
    bool default_protocol_upgrade_recorded_{};
    inline static std::atomic<std::uint64_t> next_{1};
    std::unordered_map<std::int64_t, std::shared_ptr<Resource>> values_;
    std::unordered_map<std::string, std::int64_t> algorithms_;
};
}  // namespace ogplay::runtime::dexvm
