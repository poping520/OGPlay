#include "zlib_internal.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <system_error>

extern "C" voidpf ogplay_z_zcalloc(voidpf, unsigned, unsigned);
extern "C" void ogplay_z_zcfree(voidpf, voidpf);

namespace ogplay::runtime::zlib_boundary {
namespace {
thread_local std::vector<const void*> active;
thread_local Stream* allocating;

void* Allocate(voidpf opaque, uInt items, uInt size) noexcept {
    auto& peer = allocating ? *allocating : *static_cast<Stream*>(opaque);
    try {
        // Original ELF: inflateInit2_ @0xa20c passes #7116; deflateInit2_
        // @0x5e64 passes #5828. Only state structs vary between ARM32 and host.
        const auto guest_size = peer.first_allocation ? (peer.inflating ? 7116U : 5828U) : size;
        peer.first_allocation = false;
        const std::array args{peer.user.Address().Value(), items, guest_size};
        const auto pointer = peer.hooks->invoke(peer.tid, peer.alloc.Address(), args);
        if (pointer == 0) return nullptr;
        void* memory = std::calloc(items, size);
        if (!memory) {
            const std::array free_args{peer.user.Address().Value(), pointer};
            peer.hooks->invoke(peer.tid, peer.free.Address(), free_args);
            return nullptr;
        }
        try {
            peer.allocations.emplace(memory, Pointer(Address(pointer)));
        } catch (...) {
            std::free(memory);
            const std::array free_args{peer.user.Address().Value(), pointer};
            peer.hooks->invoke(peer.tid, peer.free.Address(), free_args);
            throw;
        }
        return memory;
    } catch (...) {
        peer.failure = std::current_exception();
        return nullptr;
    }
}

void Release(voidpf opaque, voidpf memory) noexcept {
    auto& peer = allocating && allocating->allocations.contains(memory) ? *allocating : *static_cast<Stream*>(opaque);
    const auto found = peer.allocations.find(memory);
    if (found != peer.allocations.end()) {
        const auto pointer = found->second;
        peer.allocations.erase(found);
        if (peer.retiring) {
            std::free(memory);
            return;
        }
        try {
            const std::array args{peer.user.Address().Value(), pointer.Address().Value()};
            peer.hooks->invoke(peer.tid, peer.free.Address(), args);
        } catch (...) {
            peer.failure = std::current_exception();
        }
    }
    std::free(memory);
}

template <class Action>
auto Io(Gzip& peer, Action action, decltype(action()) failure) noexcept {
    try {
        return action();
    } catch (const std::system_error& error) {
        try {
            peer.error = peer.hooks->io_error ? peer.hooks->io_error(peer.tid, error.code().value()) : error.what();
        } catch (...) {
            peer.failure = std::current_exception();
        }
        return failure;
    } catch (const std::exception& error) {
        peer.error = error.what();
        return failure;
    } catch (...) {
        peer.failure = std::current_exception();
        return failure;
    }
}
}  // namespace

Active::Active(const void* peer) {
    if (std::find(active.begin(), active.end(), peer) != active.end())
        throw std::logic_error("reentrant zlib operation on the same stream");
    active.push_back(peer);
}

Active::~Active() {
    active.pop_back();
}

AllocationScope::AllocationScope(Stream& peer) : previous_(allocating) {
    allocating = &peer;
}

AllocationScope::~AllocationScope() {
    allocating = previous_;
}

void ConfigureAllocators(Stream& peer) {
    // A default guest thunk is represented by the host's own allocator. Custom
    // allocators must execute at the same engine allocation/free points.
    if (!peer.custom) {
        peer.z.zalloc = ogplay_z_zcalloc;
        peer.z.zfree = ogplay_z_zcfree;
        peer.z.opaque = nullptr;
    } else {
        peer.z.zalloc = Allocate;
        peer.z.zfree = Release;
        peer.z.opaque = &peer;
    }
}

Stream::~Stream() {
    if (initialized) {
        if (inflating)
            inflateEnd(&z);
        else
            deflateEnd(&z);
    }
}

Gzip::~Gzip() {
    if (file) gzclose(file);
}

void ConfigureIo(Gzip& peer) {
    peer.io.opaque = &peer;
    peer.io.open_file = +[](void* p, const char* path, int flags, unsigned mode) {
        auto& s = *static_cast<Gzip*>(p);
        return Io(s, [&] { return s.hooks->open(path, static_cast<std::uint32_t>(flags), mode); }, -1);
    };
    peer.io.read_file = +[](void* p, int fd, void* out, unsigned size) {
        auto& s = *static_cast<Gzip*>(p);
        return Io(s, [&] { return static_cast<int>(s.hooks->read(fd, {static_cast<std::byte*>(out), size})); }, -1);
    };
    peer.io.write_file = +[](void* p, int fd, const void* in, unsigned size) {
        auto& s = *static_cast<Gzip*>(p);
        return Io(
            s, [&] { return static_cast<int>(s.hooks->write(fd, {static_cast<const std::byte*>(in), size})); }, -1);
    };
    peer.io.seek_file = +[](void* p, int fd, std::int64_t offset, int whence) {
        auto& s = *static_cast<Gzip*>(p);
        return Io(s, [&] { return s.hooks->seek(fd, offset, whence); }, INT64_C(-1));
    };
    peer.io.close_file = +[](void* p, int fd) {
        auto& s = *static_cast<Gzip*>(p);
        return Io(
            s,
            [&] {
                s.hooks->close(fd);
                return 0;
            },
            -1);
    };
    peer.io.error_message = +[](void* p) { return static_cast<Gzip*>(p)->error.c_str(); };
}
}  // namespace ogplay::runtime::zlib_boundary
