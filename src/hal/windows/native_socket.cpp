// Winsock implementation of the HAL's native socket layer, its waiter, and the resolver default.
#include "../native_socket.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

namespace ogplay::hal {
namespace detail {
namespace {

class WinsockSession final {
public:
    WinsockSession() {
        WSADATA data{};
        ready_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }

    ~WinsockSession() {
        if (ready_) WSACleanup();
    }

    WinsockSession(const WinsockSession&) = delete;
    WinsockSession& operator=(const WinsockSession&) = delete;

    [[nodiscard]] bool Ready() const { return ready_; }

private:
    bool ready_{};
};

// Waits on WSA events bound to each socket plus one manual-reset wake event.
// WSAEventSelect records an already-satisfied condition when it is armed,
// so the zero-time WSAPoll sample before arming does not race the wait.
class WindowsWaiter final : public HostWaiter {
public:
    explicit WindowsWaiter(HANDLE wake) : wake_(wake) {}

    ~WindowsWaiter() override { CloseHandle(wake_); }

    WindowsWaiter(const WindowsWaiter&) = delete;
    WindowsWaiter& operator=(const WindowsWaiter&) = delete;

    void Wake() override { SetEvent(wake_); }

    bool Wait(std::span<HostWaitItem> items, std::optional<std::chrono::milliseconds> timeout) override {
        if (items.size() + 1 > MAXIMUM_WAIT_OBJECTS) throw std::invalid_argument("HostWaiter has too many items");
        std::vector<NativeSocket> natives;
        natives.reserve(items.size());
        for (const auto& item : items)
            natives.push_back(NativeOf(item));
        const auto sample = [&] {
            bool any{};
            if (items.empty()) return any;
            std::vector<WSAPOLLFD> entries(items.size());
            for (std::size_t i = 0; i < items.size(); ++i) {
                entries[i].fd = natives[i];
                entries[i].events =
                    static_cast<SHORT>((items[i].read ? POLLRDNORM : 0) | (items[i].write ? POLLWRNORM : 0));
            }
            const auto result = WSAPoll(entries.data(), static_cast<ULONG>(entries.size()), 0);
            for (std::size_t i = 0; i < items.size(); ++i) {
                const auto revents = result > 0 ? entries[i].revents : 0;
                auto& ready = items[i].ready;
                ready = {};
                ready.readable = (revents & (POLLRDNORM | POLLRDBAND)) != 0;
                ready.writable = (revents & POLLWRNORM) != 0;
                ready.error = (revents & (POLLERR | POLLNVAL)) != 0;
                ready.hangup = (revents & POLLHUP) != 0;
                any = any || ready.readable || ready.writable || ready.error || ready.hangup;
            }
            return any;
        };
        bool woken = WaitForSingleObject(wake_, 0) == WAIT_OBJECT_0;
        if (!woken && !sample()) {
            std::vector<HANDLE> handles{wake_};
            std::vector<WSAEVENT> events;
            for (std::size_t i = 0; i < items.size(); ++i) {
                auto event = WSACreateEvent();
                if (event == WSA_INVALID_EVENT) break;
                long mask = FD_CLOSE;
                if (items[i].read) mask |= FD_READ | FD_ACCEPT;
                if (items[i].write) mask |= FD_WRITE | FD_CONNECT;
                WSAEventSelect(natives[i], event, mask);
                events.push_back(event);
                handles.push_back(event);
            }
            const DWORD milliseconds =
                timeout ? static_cast<DWORD>(std::clamp<std::int64_t>(timeout->count(), 0, INFINITE - 1)) : INFINITE;
            WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, milliseconds);
            for (std::size_t i = 0; i < events.size(); ++i) {
                WSAEventSelect(natives[i], nullptr, 0);
                WSACloseEvent(events[i]);
            }
            woken = WaitForSingleObject(wake_, 0) == WAIT_OBJECT_0;
            sample();
        }
        if (woken) ResetEvent(wake_);
        return woken;
    }

private:
    HANDLE wake_;
};

}  // namespace

bool NativeNetworkReady() {
    static WinsockSession session;
    return session.Ready();
}

int LastError() {
    return WSAGetLastError();
}

int ToLinux(const int error) {
    switch (error) {
    case WSAEINTR: return kLinuxEintr;
    case WSAEBADF:
    case WSAENOTSOCK: return kLinuxEbadf;
    case WSAEACCES: return kLinuxEacces;
    case WSAEFAULT: return kLinuxEfault;
    case WSAEINVAL: return kLinuxEinval;
    case WSAEMFILE: return kLinuxEmfile;
    case WSAEWOULDBLOCK: return kLinuxEagain;
    case WSAEINPROGRESS: return kLinuxEinprogress;
    case WSAEALREADY: return kLinuxEalready;
    case WSAEMSGSIZE: return kLinuxEmsgsize;
    case WSAENOPROTOOPT: return kLinuxEnoprotoopt;
    case WSAEOPNOTSUPP: return kLinuxEopnotsupp;
    case WSAEAFNOSUPPORT: return kLinuxEafnosupport;
    case WSAEADDRINUSE: return kLinuxEaddrinuse;
    case WSAEADDRNOTAVAIL: return kLinuxEaddrnotavail;
    case WSAENETDOWN: return kLinuxEnetdown;
    case WSAENETUNREACH: return kLinuxEnetunreach;
    case WSAENETRESET: return kLinuxEnetreset;
    case WSAECONNABORTED: return kLinuxEconnaborted;
    case WSAECONNRESET: return kLinuxEconnreset;
    case WSAENOBUFS: return kLinuxEnobufs;
    case WSAEISCONN: return kLinuxEisconn;
    case WSAENOTCONN: return kLinuxEnotconn;
    case WSAESHUTDOWN: return kLinuxEshutdown;
    case WSAETIMEDOUT: return kLinuxEtimedout;
    case WSAECONNREFUSED: return kLinuxEconnrefused;
    case WSAEHOSTDOWN: return kLinuxEhostdown;
    case WSAEHOSTUNREACH: return kLinuxEhostunreach;
    default: return kLinuxEio;
    }
}

void CloseNative(const NativeSocket socket) {
    closesocket(socket);
}

bool SetNonBlockingNative(const NativeSocket socket) {
    u_long enabled = 1;
    return ioctlsocket(socket, FIONBIO, &enabled) == 0;
}

void SuppressSigpipeNative(NativeSocket) {}

int ShutdownMode(const int how) {
    return how == 0 ? SD_RECEIVE : how == 1 ? SD_SEND : SD_BOTH;
}

std::optional<std::size_t> AvailableNative(const NativeSocket socket) {
    u_long count{};
    if (ioctlsocket(socket, FIONREAD, &count) != 0) return std::nullopt;
    return static_cast<std::size_t>(count);
}

HostReadiness WaitNative(const NativeSocket socket, const bool read, const bool write,
                         const std::chrono::milliseconds timeout) {
    WSAPOLLFD entry{};
    entry.fd = socket;
    entry.events = static_cast<SHORT>((read ? POLLRDNORM : 0) | (write ? POLLWRNORM : 0));
    const auto result = WSAPoll(&entry, 1, static_cast<INT>(timeout.count()));
    HostReadiness readiness;
    if (result <= 0) return readiness;
    readiness.readable = (entry.revents & (POLLRDNORM | POLLRDBAND)) != 0;
    readiness.writable = (entry.revents & POLLWRNORM) != 0;
    readiness.error = (entry.revents & (POLLERR | POLLNVAL)) != 0;
    readiness.hangup = (entry.revents & POLLHUP) != 0;
    return readiness;
}

bool LastReceiveTruncated() {
    return WSAGetLastError() == WSAEMSGSIZE;
}

HostResolveResult ResolveCancellableNative(HostNetwork& network, const std::string_view name,
                                           const std::function<bool()>& cancelled) {
    return network.HostNetwork::ResolveCancellable(name, cancelled);
}

}  // namespace detail

std::unique_ptr<HostWaiter> CreateHostWaiter(int* error) {
    auto wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (wake == nullptr) {
        if (error) *error = -detail::kLinuxEnomem;
        return {};
    }
    if (error) *error = 0;
    return std::make_unique<detail::WindowsWaiter>(wake);
}

}  // namespace ogplay::hal
