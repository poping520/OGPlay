#include "ogplay/hal/host_network.h"
#include "native_socket.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace ogplay::hal {
namespace detail {

std::optional<HostSocketAddress> FromNative(const sockaddr* address) {
    HostSocketAddress result;
    if (address->sa_family == AF_INET) {
        const auto* inet = reinterpret_cast<const sockaddr_in*>(address);
        result.family = HostAddressFamily::inet;
        result.port = ntohs(inet->sin_port);
        std::memcpy(result.address.data(), &inet->sin_addr, 4);
        return result;
    }
    if (address->sa_family == AF_INET6) {
        const auto* inet6 = reinterpret_cast<const sockaddr_in6*>(address);
        result.family = HostAddressFamily::inet6;
        result.port = ntohs(inet6->sin6_port);
        std::memcpy(result.address.data(), &inet6->sin6_addr, 16);
        result.scope_id = inet6->sin6_scope_id;
        return result;
    }
    return std::nullopt;
}

}  // namespace detail

namespace {

using namespace detail;

int Failure() {
    return -ToLinux(LastError());
}

std::size_t ToNative(const HostSocketAddress& address, sockaddr_storage& storage) {
    std::memset(&storage, 0, sizeof(storage));
    if (address.family == HostAddressFamily::inet) {
        auto* inet = reinterpret_cast<sockaddr_in*>(&storage);
        inet->sin_family = AF_INET;
        inet->sin_port = htons(address.port);
        std::memcpy(&inet->sin_addr, address.address.data(), 4);
        return sizeof(sockaddr_in);
    }
    auto* inet6 = reinterpret_cast<sockaddr_in6*>(&storage);
    inet6->sin6_family = AF_INET6;
    inet6->sin6_port = htons(address.port);
    std::memcpy(&inet6->sin6_addr, address.address.data(), 16);
    inet6->sin6_scope_id = address.scope_id;
    return sizeof(sockaddr_in6);
}

TransferLength ClampSize(const std::size_t size) {
    return static_cast<TransferLength>(
        std::min<std::size_t>(size, static_cast<std::size_t>(std::numeric_limits<int>::max())));
}

class SystemSocket final : public HostSocket {
public:
    explicit SystemSocket(const NativeSocket socket) : socket_(socket) {}

    ~SystemSocket() override { CloseNative(socket_); }

    SystemSocket(const SystemSocket&) = delete;
    SystemSocket& operator=(const SystemSocket&) = delete;

    int Connect(const HostSocketAddress& address) override {
        sockaddr_storage storage{};
        const auto length = ToNative(address, storage);
        if (::connect(socket_, reinterpret_cast<const sockaddr*>(&storage), static_cast<AddressLength>(length)) == 0)
            return 0;
        const auto error = ToLinux(LastError());
        // Winsock reports a pending non-blocking connect as WSAEWOULDBLOCK.
        if (error == kLinuxEagain) return -kLinuxEinprogress;
        return -error;
    }

    int TakeError() override {
        int value{};
        AddressLength length = sizeof(value);
        if (::getsockopt(socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&value), &length) != 0)
            return Failure();
        return value == 0 ? 0 : -ToLinux(value);
    }

    int Bind(const HostSocketAddress& address) override {
        sockaddr_storage storage{};
        const auto length = ToNative(address, storage);
        return ::bind(socket_, reinterpret_cast<const sockaddr*>(&storage), static_cast<AddressLength>(length)) == 0
                   ? 0
                   : Failure();
    }

    std::int64_t Send(const std::span<const std::byte> bytes) override {
        const auto sent =
            ::send(socket_, reinterpret_cast<const char*>(bytes.data()), ClampSize(bytes.size()), kSendFlags);
        return sent < 0 ? Failure() : static_cast<std::int64_t>(sent);
    }

    std::int64_t SendTo(const std::span<const std::byte> bytes, const HostSocketAddress& to) override {
        sockaddr_storage storage{};
        const auto length = ToNative(to, storage);
        const auto sent =
            ::sendto(socket_, reinterpret_cast<const char*>(bytes.data()), ClampSize(bytes.size()), kSendFlags,
                     reinterpret_cast<const sockaddr*>(&storage), static_cast<AddressLength>(length));
        return sent < 0 ? Failure() : static_cast<std::int64_t>(sent);
    }

    std::int64_t Receive(const std::span<std::byte> bytes, const bool peek) override {
        const auto received =
            ::recv(socket_, reinterpret_cast<char*>(bytes.data()), ClampSize(bytes.size()), peek ? MSG_PEEK : 0);
        return received < 0 ? Failure() : static_cast<std::int64_t>(received);
    }

    std::int64_t ReceiveFrom(const std::span<std::byte> bytes, const bool peek, HostSocketAddress& from) override {
        sockaddr_storage storage{};
        AddressLength length = sizeof(storage);
        const auto received = ::recvfrom(socket_, reinterpret_cast<char*>(bytes.data()), ClampSize(bytes.size()),
                                         peek ? MSG_PEEK : 0, reinterpret_cast<sockaddr*>(&storage), &length);
        if (received < 0 && LastReceiveTruncated()) {
            if (const auto address = FromNative(reinterpret_cast<const sockaddr*>(&storage))) from = *address;
            return static_cast<std::int64_t>(ClampSize(bytes.size()));
        }
        if (received < 0) return Failure();
        if (const auto address = FromNative(reinterpret_cast<const sockaddr*>(&storage))) from = *address;
        return static_cast<std::int64_t>(received);
    }

    int Shutdown(const int how) override { return ::shutdown(socket_, ShutdownMode(how)) == 0 ? 0 : Failure(); }

    int LocalAddress(HostSocketAddress& address) override { return Name(address, false); }

    int PeerAddress(HostSocketAddress& address) override { return Name(address, true); }

    int SetOption(const HostSocketOption option, const int value) override {
        int level = SOL_SOCKET;
        int name{};
        switch (option) {
        case HostSocketOption::no_delay:
            level = IPPROTO_TCP;
            name = TCP_NODELAY;
            break;
        case HostSocketOption::keep_alive: name = SO_KEEPALIVE; break;
        case HostSocketOption::receive_buffer: name = SO_RCVBUF; break;
        case HostSocketOption::send_buffer: name = SO_SNDBUF; break;
        case HostSocketOption::broadcast: name = SO_BROADCAST; break;
        case HostSocketOption::reuse_address: name = SO_REUSEADDR; break;
        case HostSocketOption::ttl:
            level = IPPROTO_IP;
            name = IP_TTL;
            break;
        }
        return ::setsockopt(socket_, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) == 0
                   ? 0
                   : Failure();
    }

    std::optional<std::size_t> Available() override { return AvailableNative(socket_); }

    HostReadiness Wait(const bool read, const bool write, const std::chrono::milliseconds timeout) override {
        return WaitNative(socket_, read, write, timeout);
    }

    [[nodiscard]] NativeSocket Native() const { return socket_; }

private:
    int Name(HostSocketAddress& address, const bool peer) {
        sockaddr_storage storage{};
        AddressLength length = sizeof(storage);
        const auto result = peer ? ::getpeername(socket_, reinterpret_cast<sockaddr*>(&storage), &length)
                                 : ::getsockname(socket_, reinterpret_cast<sockaddr*>(&storage), &length);
        if (result != 0) return Failure();
        const auto converted = FromNative(reinterpret_cast<const sockaddr*>(&storage));
        if (!converted) return -kLinuxEafnosupport;
        address = *converted;
        return 0;
    }

    NativeSocket socket_;
};

class LoopbackListener final : public HostLoopbackListener {
public:
    LoopbackListener(NativeSocket socket, std::uint16_t port) : socket_(socket), port_(port) {}

    ~LoopbackListener() override { CloseNative(socket_); }

    std::uint16_t Port() const override { return port_; }

    [[nodiscard]] NativeSocket Native() const { return socket_; }

    std::unique_ptr<HostSocket> Accept(int* error) override {
        sockaddr_storage peer{};
        AddressLength length = sizeof(peer);
        auto socket = ::accept(socket_, reinterpret_cast<sockaddr*>(&peer), &length);
        if (socket == kInvalidSocket) {
            if (error) *error = Failure();
            return {};
        }
        const auto address = FromNative(reinterpret_cast<sockaddr*>(&peer));
        if (!address || address->family != HostAddressFamily::inet || address->address[0] != 127 ||
            !SetNonBlockingNative(socket)) {
            CloseNative(socket);
            if (error) *error = -kLinuxEacces;
            return {};
        }
        SuppressSigpipeNative(socket);
        if (error) *error = 0;
        return std::make_unique<SystemSocket>(socket);
    }

private:
    NativeSocket socket_;
    std::uint16_t port_;
};

HostResolveResult ResolveNative(const std::string& name) {
    HostResolveResult result;
    if (!NativeNetworkReady()) return result;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    addrinfo* list{};
    if (const auto error = ::getaddrinfo(name.c_str(), nullptr, &hints, &list); error != 0) {
        result.failure = ResolveFailureOf(error);
        return result;
    }
    for (auto* entry = list; entry != nullptr; entry = entry->ai_next) {
        if (entry->ai_canonname != nullptr && result.canonical_name.empty())
            result.canonical_name = entry->ai_canonname;
        if (entry->ai_addr == nullptr) continue;
        if (auto address = FromNative(entry->ai_addr)) {
            address->port = 0;
            if (std::find(result.addresses.begin(), result.addresses.end(), *address) == result.addresses.end())
                result.addresses.push_back(*address);
        }
    }
    if (list != nullptr) ::freeaddrinfo(list);
    result.found = !result.addresses.empty();
    result.failure = HostResolveFailure::no_address;
    return result;
}

std::optional<std::string> ReverseLookupNative(const HostSocketAddress& address) {
    sockaddr_storage storage{};
    const auto length = ToNative(address, storage);
    char host[NI_MAXHOST]{};
    if (::getnameinfo(reinterpret_cast<const sockaddr*>(&storage), static_cast<AddressLength>(length), host,
                      sizeof(host), nullptr, 0, NI_NAMEREQD) != 0)
        return std::nullopt;
    return std::string(host);
}

// Runs a blocking resolver call that the system cannot cancel. `work` owns
// everything it uses, so after cancellation it just finishes on its thread.
template <typename Work>
auto RunDetached(Work work, const std::function<bool()>& cancelled) -> decltype(work()) {
    using Result = decltype(work());
    if (cancelled()) return Result{};
    std::packaged_task<Result()> task(std::move(work));
    auto result = task.get_future();
    try {
        std::thread(std::move(task)).detach();
    } catch (const std::system_error&) {
        return Result{};
    }
    while (result.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready)
        if (cancelled()) return Result{};
    return cancelled() ? Result{} : result.get();
}

class SystemNetwork final : public HostNetwork {
public:
    std::unique_ptr<HostSocket> Open(const HostAddressFamily family, const HostSocketType type, int* error) override {
        if (!NativeNetworkReady()) {
            if (error != nullptr) *error = -kLinuxEnetdown;
            return nullptr;
        }
        const int domain = family == HostAddressFamily::inet ? AF_INET : AF_INET6;
        const int kind = type == HostSocketType::stream ? SOCK_STREAM : SOCK_DGRAM;
        const auto socket = ::socket(domain, kind, 0);
        if (socket == kInvalidSocket) {
            if (error != nullptr) *error = Failure();
            return nullptr;
        }
        if (!SetNonBlockingNative(socket)) {
            const auto failure = Failure();
            CloseNative(socket);
            if (error != nullptr) *error = failure;
            return nullptr;
        }
        SuppressSigpipeNative(socket);
        if (error != nullptr) *error = 0;
        return std::make_unique<SystemSocket>(socket);
    }

    HostResolveResult ResolveCancellable(std::string_view name, const std::function<bool()>& cancelled) override {
        return ResolveCancellableNative(name, cancelled);
    }

    HostResolveResult Resolve(const std::string_view name) override { return ResolveNative(std::string(name)); }

    std::optional<std::string> ReverseLookup(const HostSocketAddress& address) override {
        return ReverseLookupNative(address);
    }

    std::optional<std::string> ReverseLookupCancellable(const HostSocketAddress& address,
                                                        const std::function<bool()>& cancelled) override {
        return RunDetached([address] { return ReverseLookupNative(address); }, cancelled);
    }
};

}  // namespace

namespace detail {

HostResolveFailure ResolveFailureOf(const int error) {
#ifdef EAI_NODATA
    if (error == EAI_NODATA) return HostResolveFailure::no_address;
#endif
    return error == EAI_NONAME ? HostResolveFailure::unknown_name : HostResolveFailure::temporary;
}

HostResolveResult ResolveDetached(const std::string_view name, const std::function<bool()>& cancelled) {
    return RunDetached([text = std::string(name)] { return ResolveNative(text); }, cancelled);
}

NativeSocket NativeOf(const HostWaitItem& item) {
    if (item.listener != nullptr && item.socket == nullptr)
        if (const auto* listener = dynamic_cast<const LoopbackListener*>(item.listener)) return listener->Native();
    if (item.socket != nullptr && item.listener == nullptr)
        if (const auto* socket = dynamic_cast<const SystemSocket*>(&item.socket->ReadinessTarget()))
            return socket->Native();
    throw std::invalid_argument("HostWaiter item is not a socket of this HAL");
}

}  // namespace detail

std::unique_ptr<HostLoopbackListener> CreateHostLoopbackListener(int* error,
                                                                 std::array<std::uint8_t, 4> listen_address) {
    if (listen_address[0] != 127) {
        if (error) *error = -kLinuxEinval;
        return {};
    }
    if (!NativeNetworkReady()) {
        if (error) *error = -kLinuxEnetdown;
        return {};
    }
    auto socket = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket == kInvalidSocket) {
        if (error) *error = Failure();
        return {};
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    std::memcpy(&address.sin_addr.s_addr, listen_address.data(), listen_address.size());
    AddressLength length = sizeof(address);
    if (!SetNonBlockingNative(socket) || ::bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(socket, SOMAXCONN) != 0 ||
        ::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        if (error) *error = Failure();
        CloseNative(socket);
        return {};
    }
    if (error) *error = 0;
    return std::make_unique<LoopbackListener>(socket, ntohs(address.sin_port));
}

std::unique_ptr<HostNetwork> CreateSystemHostNetwork() {
    return std::make_unique<SystemNetwork>();
}

}  // namespace ogplay::hal
