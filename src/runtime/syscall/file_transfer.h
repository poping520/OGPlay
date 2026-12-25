#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <new>
#include <vector>

#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/syscall/syscall.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::runtime::syscall_detail {

inline constexpr std::size_t kFileTransferChunk = 64U * 1024U;
inline constexpr std::uint32_t kMaxRwCount = 0x7ffff000U;

inline A32SyscallOutcome TransferError(const VfsError& error, std::uint32_t completed = 0) {
    if (completed) return static_cast<std::int32_t>(completed);
    if (error.IsRestartableInterrupt()) return A32SyscallOutcome::Interrupted(SyscallRestart::if_sa_restart);
    return -error.ErrorNumber();
}

// ReadAt stages without consuming input. Only bytes accepted by the output
// advance pos, so a short socket/pipe write cannot drop the staged remainder.
inline A32SyscallOutcome SendFile(VirtualFileSystem& vfs, std::int32_t out_fd, std::int32_t in_fd, std::int64_t& pos,
                                  bool explicit_offset, std::uint32_t requested, std::int64_t max) {
    std::uint32_t completed{};
    try {
        if (!vfs.DescriptorStatus(in_fd).read) return -9;
        bool regular{}, directory{};
        if (!vfs.StreamEndpoint(in_fd)) {
            const auto input = vfs.DescriptorInfo(in_fd);
            directory = input.is_directory;
            regular = (input.Mode() & 0170000U) == 0100000U && !vfs.PipePollEvents(in_fd).has_value();
        }
        if (explicit_offset && !regular && !directory) return -29;
        if (!explicit_offset && regular) pos = static_cast<std::int64_t>(vfs.Seek(in_fd, 0, VfsSeekWhence::current));
        auto count = std::min(requested, kMaxRwCount);
        if (pos < 0 || static_cast<std::uint64_t>(pos) > std::uint64_t{INT64_MAX} - count) return -22;
        if (!vfs.DescriptorStatus(out_fd).write) return -9;
        if (static_cast<std::uint64_t>(pos) + count > static_cast<std::uint64_t>(max)) {
            if (pos >= max) return -75;
            count = static_cast<std::uint32_t>(max - pos);
        }
        // splice_direct_to_actor in Linux 3.4 rejects non-regular/non-block inputs.
        if (!regular) return -22;
        const bool append = vfs.IsAppend(out_fd);
        std::array<std::byte, kFileTransferChunk> scratch;
        while (completed < count) {
            const auto bytes = std::span{scratch}.first(std::min<std::size_t>(scratch.size(), count - completed));
            const auto got = vfs.ReadAt(in_fd, static_cast<std::uint64_t>(pos), bytes);
            if (!got) break;
            if (append) return -22;
            const auto sent = vfs.Write(out_fd, bytes.first(got));
            completed += static_cast<std::uint32_t>(sent);
            pos += static_cast<std::int64_t>(sent);
            if (!explicit_offset) static_cast<void>(vfs.Seek(in_fd, pos, VfsSeekWhence::begin));
            if (sent < got || got < bytes.size()) break;
        }
    } catch (const VfsError& error) {
        return TransferError(error, completed);
    } catch (const std::bad_alloc&) {
        return completed ? static_cast<std::int32_t>(completed) : -12;
    }
    return static_cast<std::int32_t>(completed);
}

// Bound host scratch, not the guest request. Stop on short IO and preserve
// completed bytes if a subsequent transfer fails.
inline A32SyscallOutcome TransferFile(VirtualFileSystem& vfs, memory::AddressSpace& memory,
                                      const A32SyscallFrame& frame, bool write,
                                      const std::optional<std::uint64_t> offset = std::nullopt) {
    const auto count = std::min(frame.arguments[2], kMaxRwCount);
    std::array<std::byte, kFileTransferChunk> scratch;
    std::uint32_t completed{};
    try {
        const auto fd = std::bit_cast<std::int32_t>(frame.arguments[0]);
        // Record objects must see empty writes too (eventfd requires 8 bytes).
        if (write && !offset && count == 0 && vfs.DescriptorObject(fd))
            return static_cast<std::int32_t>(vfs.Write(fd, {}));
        if (!write && !offset && vfs.DescriptorObject(fd)) {
            const auto address = memory::GuestAddress{frame.arguments[1]};
            auto bytes = std::span(scratch).first(std::min<std::size_t>(count, scratch.size()));
            if (!bytes.empty()) memory.Validate({address, bytes.size()}, memory::AccessType::write, frame.thread_id);
            const auto actual = vfs.Read(fd, bytes);
            if (actual != 0) memory.Write(address, bytes.first(actual), frame.thread_id);
            return static_cast<std::int32_t>(actual);
        }
        // Append records must not be split across independent node-locked
        // writes. Large append requests stage once within the shared budget;
        // ordinary positioned/sequential IO keeps its bounded chunk path.
        if (write && count > scratch.size() && vfs.IsAppend(fd)) {
            const auto address = memory::GuestAddress{frame.arguments[1]};
            memory.Validate({address, count}, memory::AccessType::read, frame.thread_id);
            const auto reservation = vfs.ReserveResourceMemory(count);
            std::vector<std::byte> payload(count);
            memory.Read(address, payload, frame.thread_id);
            return static_cast<std::int32_t>(offset
                ? vfs.WriteAt(fd, *offset, payload) : vfs.Write(fd, payload));
        }
        while (completed < count) {
            const auto address = memory::GuestAddress{frame.arguments[1]}.Add(completed);
            const auto size = std::min<std::size_t>(scratch.size(), count - completed);
            auto bytes = std::span(scratch).first(size);
            memory.Validate({address, size}, write ? memory::AccessType::read
                                                  : memory::AccessType::write,
                            frame.thread_id);
            std::size_t actual{};
            if (write) {
                memory.Read(address, bytes, frame.thread_id);
                actual = offset.has_value()
                             ? vfs.WriteAt(fd, *offset + completed, bytes)
                             : vfs.Write(fd, bytes);
            } else {
                actual = offset.has_value()
                             ? vfs.ReadAt(fd, *offset + completed, bytes)
                             : vfs.Read(fd, bytes);
                memory.Write(address, bytes.first(actual), frame.thread_id);
            }
            completed += static_cast<std::uint32_t>(actual);
            if (actual < size) break;
        }
    } catch (const memory::MemoryFault&) {
        return completed != 0U ? static_cast<std::int32_t>(completed) : -14;
    } catch (const std::overflow_error&) {
        return completed != 0U ? static_cast<std::int32_t>(completed) : -14;
    } catch (const VfsError& error) {
        return TransferError(error, completed);
    } catch (const std::bad_alloc&) {
        return completed != 0U ? static_cast<std::int32_t>(completed) : -12;
    }
    return static_cast<std::int32_t>(completed);
}
}  // namespace ogplay::runtime::syscall_detail
