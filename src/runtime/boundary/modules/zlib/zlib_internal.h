#pragma once

#include <array>
#include <bit>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "ogplay/memory/address_space.h"
#include "ogplay_zlib.h"
#include "ogplay_gz_io.h"
#include "zlib_module.h"
#include "zlib_abi.h"

namespace ogplay::runtime {
namespace zlib_boundary {
using Address = memory::GuestAddress;
using Pointer = GuestPtr<std::byte>;
constexpr auto rw = memory::PageProtection::read | memory::PageProtection::write;
constexpr std::uint32_t kFileStride = 65536;
constexpr std::uint32_t kMaximumFiles = 256;
constexpr std::uint32_t kErrorCapacity = kFileStride - 16;

template <const auto& L>
struct Record final {
    std::array<std::byte, L.size> bytes{};

    std::uint32_t Get(std::size_t f) const {
        const auto o = L.offsets[f];
        std::uint32_t v = 0;
        for (std::size_t b = 0; b < 4; ++b)
            v |= std::uint32_t(std::to_integer<unsigned char>(bytes[o + b])) << (8 * b);
        return v;
    }

    void Set(std::size_t f, std::uint32_t v) {
        for (std::size_t b = 0; b < 4; ++b)
            bytes[L.offsets[f] + b] = static_cast<std::byte>(v >> (8 * b));
    }

    Pointer Ptr(std::size_t f) const { return Pointer(Address(Get(f))); }
};

using StreamRecord = Record<stream_layout>;
using HeaderRecord = Record<header_layout>;

struct Header final {
    std::mutex mutex;
    Pointer address;
    gz_header value{};
    HeaderRecord record;
    std::vector<Bytef> extra, name, comment;
};

struct Stream final {
    explicit Stream(bool inflate) : inflating(inflate) {}

    ~Stream();
    bool inflating{}, initialized{}, custom{};
    // Set at module teardown: guest code must not run while peers are released.
    bool retiring{};
    std::mutex mutex;
    z_stream z{};
    ZlibBoundaryHooks* hooks{};
    std::uint64_t tid{};
    Pointer alloc, free, user;
    bool first_allocation{true};
    std::unordered_map<void*, Pointer> allocations;
    std::exception_ptr failure;
    std::shared_ptr<Header> header{std::make_shared<Header>()};
};

struct Gzip final {
    ~Gzip();
    std::mutex mutex;
    gzFile file{};
    ogplay_z_gz_io io{};
    ZlibBoundaryHooks* hooks{};
    std::string error;
    std::exception_ptr failure;
    Address address;
    std::uint64_t tid{};
};

// Reentrant callbacks are detected before acquiring a peer lock, including
// A -> B -> A recursion. Other host threads serialize on the peer mutex.
class Active final {
public:
    explicit Active(const void* peer);
    ~Active();
};

class AllocationScope final {
public:
    explicit AllocationScope(Stream& peer);
    ~AllocationScope();

private:
    Stream* previous_;
};

class IoScope final {
public:
    explicit IoScope(Gzip& peer) : previous_(ogplay_z_gz_set_io(&peer.io)) {}

    ~IoScope() { ogplay_z_gz_set_io(previous_); }

private:
    const ogplay_z_gz_io* previous_;
};

void ConfigureAllocators(Stream& peer);
void ConfigureIo(Gzip& peer);
}  // namespace zlib_boundary

class ZlibModule::Impl final {
public:
    Impl(BoundaryCallServices& services, const ZlibBoundaryHooks& hooks);
    ~Impl();
    BoundaryCallServices& services;
    ZlibBoundaryHooks hooks;
    std::mutex registry;
    std::uint32_t next_token{};
    std::unordered_map<std::uint32_t, std::shared_ptr<zlib_boundary::Stream>> streams;
    std::array<std::shared_ptr<zlib_boundary::Gzip>, zlib_boundary::kMaximumFiles> files;
    std::map<std::string, memory::GuestAddress, std::less<>> strings;
    memory::GuestAddress crc_table, default_alloc, default_free;
    std::uint32_t Add(std::shared_ptr<zlib_boundary::Stream> peer);
    std::shared_ptr<zlib_boundary::Stream> Get(std::uint32_t token, bool inflate);
    void Erase(std::uint32_t token);
    std::shared_ptr<zlib_boundary::Gzip> File(zlib_boundary::Pointer address);
    std::uint32_t AddFile(std::shared_ptr<zlib_boundary::Gzip> peer);
    void EraseFile(memory::GuestAddress address);
    memory::GuestAddress String(std::string_view text) const;
    std::string ReadString(zlib_boundary::Pointer p, std::size_t maximum = 65536) const;
    std::vector<std::byte> Read(zlib_boundary::Pointer p, std::uint32_t size) const;
    std::vector<std::byte> Output(zlib_boundary::Pointer p, std::uint32_t size) const;
    std::uint32_t Prefix(zlib_boundary::Pointer p, std::uint32_t size, memory::AccessType access) const;
    [[noreturn]] void OutputFault(zlib_boundary::Pointer p, std::uint32_t length, std::uint64_t tid) const;
    // Checked direct backing for one synchronous engine call; never retained.
    Bytef* Direct(zlib_boundary::Pointer p, std::uint32_t size, memory::AccessType access) const;
    void Write(zlib_boundary::Pointer p, std::span<const std::byte> data) const;
    void SyncIn(zlib_boundary::Stream& peer, const zlib_boundary::StreamRecord& record);
    void SyncOut(zlib_boundary::Stream& peer, zlib_boundary::StreamRecord& record, std::uint32_t token);
    void ReadHeader(zlib_boundary::Stream& peer, bool inflate);
    void WriteHeader(zlib_boundary::Stream& peer);
    void WriteFile(zlib_boundary::Gzip& peer);
    void Unsupported(std::string_view name);
};
}  // namespace ogplay::runtime
