#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay_zlib.h"

namespace ogplay::runtime::dexvm {

class ZipNativeRuntime final {
public:
    enum class Kind { deflater, inflater };

    struct Stream {
        explicit Stream(Kind kind) : kind(kind) {}

        virtual ~Stream();
        const Kind kind;
        std::mutex mutex;
        z_stream z{};
        bool initialized{};
        std::vector<std::byte> input;
    };

    struct Deflater final : Stream {
        Deflater() : Stream(Kind::deflater) {}
    };

    struct Inflater final : Stream {
        Inflater() : Stream(Kind::inflater) {}
    };

    template <class T>
    std::int64_t Add(std::shared_ptr<T> stream) {
        const auto token = next_.fetch_add(1);
        if (token > std::numeric_limits<std::int32_t>::max())
            throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "ZIP token space exhausted"};
        const std::lock_guard lock(mutex_);
        streams_.emplace(static_cast<std::int64_t>(token), std::move(stream));
        return static_cast<std::int64_t>(token);
    }

    template <class T>
    std::shared_ptr<T> Get(std::int64_t token) const {
        const std::lock_guard lock(mutex_);
        const auto found = streams_.find(token);
        auto stream = found == streams_.end() ? nullptr : std::dynamic_pointer_cast<T>(found->second);
        if (!stream) throw VmJavaThrow{"Ljava/lang/IllegalStateException;", "invalid or closed ZIP stream token"};
        return stream;
    }

    template <class T>
    void Free(std::int64_t token, bool strict = true) {
        std::shared_ptr<Stream> stream;
        {
            const std::lock_guard lock(mutex_);
            const auto found = streams_.find(token);
            if (found != streams_.end() && std::dynamic_pointer_cast<T>(found->second)) {
                stream = std::move(found->second);
                streams_.erase(found);
            } else if (strict) {
                throw VmJavaThrow{"Ljava/lang/IllegalStateException;", "invalid or closed ZIP stream token"};
            }
        }
        // Destruction happens outside the table lock and after every active lease.
    }

    [[nodiscard]] std::size_t Size() const {
        const std::lock_guard lock(mutex_);
        return streams_.size();
    }

private:
    inline static std::atomic<std::uint64_t> next_{1};
    mutable std::mutex mutex_;
    std::unordered_map<std::int64_t, std::shared_ptr<Stream>> streams_;
};
}  // namespace ogplay::runtime::dexvm
