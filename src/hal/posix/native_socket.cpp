// BSD socket implementation of the HAL's native socket layer and its self-pipe waiter (macOS, Linux, Android).
#include "../native_socket.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace ogplay::hal {
namespace detail {
namespace {

// poll(2) over the sockets and the read end of a nonblocking self-pipe.
class PipeWaiter final : public HostWaiter {
public:
    PipeWaiter(int read, int write) : read_(read), write_(write) {}

    ~PipeWaiter() override {
        ::close(read_);
        ::close(write_);
    }

    PipeWaiter(const PipeWaiter&) = delete;
    PipeWaiter& operator=(const PipeWaiter&) = delete;

    void Wake() override {
        const char byte = 1;
        while (::write(write_, &byte, 1) < 0 && errno == EINTR) {
        }
    }

    bool Wait(std::span<HostWaitItem> items, std::optional<std::chrono::milliseconds> timeout) override {
        std::vector<pollfd> entries(items.size() + 1);
        entries[0].fd = read_;
        entries[0].events = POLLIN;
        for (std::size_t i = 0; i < items.size(); ++i) {
            entries[i + 1].fd = NativeOf(items[i]);
            entries[i + 1].events = static_cast<short>((items[i].read ? POLLIN : 0) | (items[i].write ? POLLOUT : 0));
        }
        const int milliseconds =
            timeout ? static_cast<int>(std::clamp<std::int64_t>(timeout->count(), 0, std::numeric_limits<int>::max()))
                    : -1;
        // EINTR returns early; callers re-check their state and wait again.
        const auto result = ::poll(entries.data(), static_cast<nfds_t>(entries.size()), milliseconds);
        const bool woken = result > 0 && (entries[0].revents & POLLIN) != 0;
        if (woken) {
            std::array<char, 64> drain{};
            while (::read(read_, drain.data(), drain.size()) > 0) {
            }
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto revents = result > 0 ? entries[i + 1].revents : 0;
            auto& ready = items[i].ready;
            ready = {};
            ready.readable = (revents & POLLIN) != 0;
            ready.writable = (revents & POLLOUT) != 0;
            ready.error = (revents & (POLLERR | POLLNVAL)) != 0;
            ready.hangup = (revents & POLLHUP) != 0;
        }
        return woken;
    }

private:
    int read_;
    int write_;
};

}  // namespace

bool NativeNetworkReady() {
    return true;
}

int LastError() {
    return errno;
}

int ToLinux(const int error) {
    // if-chain, not switch: hosts alias some names (EWOULDBLOCK == EAGAIN).
    if (error == EINTR) return kLinuxEintr;
    if (error == EBADF || error == ENOTSOCK) return kLinuxEbadf;
    if (error == EAGAIN || error == EWOULDBLOCK) return kLinuxEagain;
    if (error == ENOMEM) return kLinuxEnomem;
    if (error == EACCES || error == EPERM) return kLinuxEacces;
    if (error == EFAULT) return kLinuxEfault;
    if (error == EINVAL) return kLinuxEinval;
    if (error == EMFILE || error == ENFILE) return kLinuxEmfile;
    if (error == EPIPE) return kLinuxEpipe;
    if (error == EMSGSIZE) return kLinuxEmsgsize;
    if (error == ENOPROTOOPT) return kLinuxEnoprotoopt;
    if (error == EOPNOTSUPP) return kLinuxEopnotsupp;
    if (error == EAFNOSUPPORT) return kLinuxEafnosupport;
    if (error == EADDRINUSE) return kLinuxEaddrinuse;
    if (error == EADDRNOTAVAIL) return kLinuxEaddrnotavail;
    if (error == ENETDOWN) return kLinuxEnetdown;
    if (error == ENETUNREACH) return kLinuxEnetunreach;
    if (error == ENETRESET) return kLinuxEnetreset;
    if (error == ECONNABORTED) return kLinuxEconnaborted;
    if (error == ECONNRESET) return kLinuxEconnreset;
    if (error == ENOBUFS) return kLinuxEnobufs;
    if (error == EISCONN) return kLinuxEisconn;
    if (error == ENOTCONN) return kLinuxEnotconn;
    if (error == ESHUTDOWN) return kLinuxEshutdown;
    if (error == ETIMEDOUT) return kLinuxEtimedout;
    if (error == ECONNREFUSED) return kLinuxEconnrefused;
    if (error == EHOSTDOWN) return kLinuxEhostdown;
    if (error == EHOSTUNREACH) return kLinuxEhostunreach;
    if (error == EALREADY) return kLinuxEalready;
    if (error == EINPROGRESS) return kLinuxEinprogress;
    return kLinuxEio;
}

void CloseNative(const NativeSocket socket) {
    ::close(socket);
}

bool SetNonBlockingNative(const NativeSocket socket) {
    const auto flags = fcntl(socket, F_GETFL, 0);
    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0 && fcntl(socket, F_SETFD, FD_CLOEXEC) == 0;
}

void SuppressSigpipeNative([[maybe_unused]] const NativeSocket socket) {
#if defined(SO_NOSIGPIPE)
    const int enabled = 1;
    ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
}

int ShutdownMode(const int how) {
    return how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR;
}

std::optional<std::size_t> AvailableNative(const NativeSocket socket) {
    int count{};
    if (::ioctl(socket, FIONREAD, &count) != 0 || count < 0) return std::nullopt;
    return static_cast<std::size_t>(count);
}

HostReadiness WaitNative(const NativeSocket socket, const bool read, const bool write,
                         const std::chrono::milliseconds timeout) {
    pollfd entry{};
    entry.fd = socket;
    entry.events = static_cast<short>((read ? POLLIN : 0) | (write ? POLLOUT : 0));
    const auto result = ::poll(&entry, 1, static_cast<int>(timeout.count()));
    HostReadiness readiness;
    if (result <= 0) return readiness;
    readiness.readable = (entry.revents & POLLIN) != 0;
    readiness.writable = (entry.revents & POLLOUT) != 0;
    readiness.error = (entry.revents & (POLLERR | POLLNVAL)) != 0;
    readiness.hangup = (entry.revents & POLLHUP) != 0;
    return readiness;
}

bool LastReceiveTruncated() {
    return false;
}

}  // namespace detail

std::unique_ptr<HostWaiter> CreateHostWaiter(int* error) {
    int ends[2]{};
    if (::pipe(ends) != 0) {
        if (error) *error = -detail::ToLinux(detail::LastError());
        return {};
    }
    for (const auto end : ends)
        if (fcntl(end, F_SETFL, fcntl(end, F_GETFL, 0) | O_NONBLOCK) != 0 || fcntl(end, F_SETFD, FD_CLOEXEC) != 0) {
            const auto failure = -detail::ToLinux(detail::LastError());
            ::close(ends[0]);
            ::close(ends[1]);
            if (error) *error = failure;
            return {};
        }
    if (error) *error = 0;
    return std::make_unique<detail::PipeWaiter>(ends[0], ends[1]);
}

}  // namespace ogplay::hal
