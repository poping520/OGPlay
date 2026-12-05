#pragma once

#include <atomic>
#include <algorithm>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "ogplay/runtime/dexvm/interpreter.h"

namespace ogplay::runtime::dexvm {
inline constexpr std::size_t kIcu51CommonDataSize = 14146832;

// Interpreter-owned peers. ROM native monitors serialize peer operations;
// this mutex protects only the token table, never an ICU call.
class IcuRuntime final {
public:
    enum class Kind { break_iterator, pattern, matcher, decimal, converter };

    struct Resource {
        explicit Resource(Kind kind) : kind(kind) {}

        virtual ~Resource() = default;
        const Kind kind;
    };

    void Initialize(const std::function<std::vector<std::byte>()>& provider);

    template <class T>
    std::int64_t Add(std::shared_ptr<T> value) {
        static_assert(std::is_base_of_v<Resource, T>);
        const auto token = next_.fetch_add(1);
        if (token > std::numeric_limits<std::int32_t>::max())
            throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "ICU token space exhausted"};
        const std::lock_guard lock(mutex_);
        values_.emplace(static_cast<std::int64_t>(token), std::move(value));
        return static_cast<std::int64_t>(token);
    }

    template <class T>
    std::shared_ptr<T> Get(std::int64_t token) const {
        const std::lock_guard lock(mutex_);
        const auto found = values_.find(token);
        const auto value = found == values_.end() ? nullptr : std::dynamic_pointer_cast<T>(found->second);
        if (!value)
            throw VmJavaThrow{token ? "Ljava/lang/IllegalStateException;" : "Ljava/lang/NullPointerException;",
                              "invalid ICU token"};
        return value;
    }

    template <class T>
    void Free(std::int64_t token) {
        // Keep destruction outside the table lock.
        auto value = Get<T>(token);
        const std::lock_guard lock(mutex_);
        values_.erase(token);
    }

    [[nodiscard]] std::size_t Size(std::optional<Kind> kind = std::nullopt) const {
        const std::lock_guard lock(mutex_);
        if (!kind) return values_.size();
        return static_cast<std::size_t>(std::count_if(values_.begin(), values_.end(),
                                                      [&](const auto& item) { return item.second->kind == *kind; }));
    }

private:
    bool data_verified_{};
    inline static std::atomic<std::uint64_t> next_{1};
    mutable std::mutex mutex_;
    std::unordered_map<std::int64_t, std::shared_ptr<Resource>> values_;
};
}  // namespace ogplay::runtime::dexvm
