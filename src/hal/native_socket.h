#pragma once
// Native socket layer under the system HostNetwork (host_network.cpp), private to the HAL. Winsock lives in
// hal/windows and BSD sockets in hal/posix; the cancellable resolver is per host (macos, linux, android, windows).

#include "ogplay/hal/host_network.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string_view>

#if defined(_WIN32)
#include "windows/native_socket.h"
#else
#include "posix/native_socket.h"
#endif

namespace ogplay::hal::detail {

// Linux errno values: the guest ABI the callers forward unchanged.
inline constexpr int kLinuxEintr = 4;
inline constexpr int kLinuxEio = 5;
inline constexpr int kLinuxEbadf = 9;
inline constexpr int kLinuxEagain = 11;
inline constexpr int kLinuxEnomem = 12;
inline constexpr int kLinuxEacces = 13;
inline constexpr int kLinuxEfault = 14;
inline constexpr int kLinuxEinval = 22;
inline constexpr int kLinuxEmfile = 24;
inline constexpr int kLinuxEpipe = 32;
inline constexpr int kLinuxEmsgsize = 90;
inline constexpr int kLinuxEnoprotoopt = 92;
inline constexpr int kLinuxEopnotsupp = 95;
inline constexpr int kLinuxEafnosupport = 97;
inline constexpr int kLinuxEaddrinuse = 98;
inline constexpr int kLinuxEaddrnotavail = 99;
inline constexpr int kLinuxEnetdown = 100;
inline constexpr int kLinuxEnetunreach = 101;
inline constexpr int kLinuxEnetreset = 102;
inline constexpr int kLinuxEconnaborted = 103;
inline constexpr int kLinuxEconnreset = 104;
inline constexpr int kLinuxEnobufs = 105;
inline constexpr int kLinuxEisconn = 106;
inline constexpr int kLinuxEnotconn = 107;
inline constexpr int kLinuxEshutdown = 108;
inline constexpr int kLinuxEtimedout = 110;
inline constexpr int kLinuxEconnrefused = 111;
inline constexpr int kLinuxEhostdown = 112;
inline constexpr int kLinuxEhostunreach = 113;
inline constexpr int kLinuxEalready = 114;
inline constexpr int kLinuxEinprogress = 115;

// Starts the host socket library once per process; false when it cannot start (Winsock only).
[[nodiscard]] bool NativeNetworkReady();
// The calling thread's last socket error, in host terms.
[[nodiscard]] int LastError();
// A host socket error (LastError or SO_ERROR) as a Linux errno.
[[nodiscard]] int ToLinux(int error);
void CloseNative(NativeSocket socket);
// Nonblocking and not inherited by child processes.
[[nodiscard]] bool SetNonBlockingNative(NativeSocket socket);
// Hosts without a SIGPIPE-suppressing send flag set it on the socket instead.
void SuppressSigpipeNative(NativeSocket socket);
// The host's shutdown() mode for a Linux SHUT_RD/SHUT_WR/SHUT_RDWR value.
[[nodiscard]] int ShutdownMode(int how);
[[nodiscard]] std::optional<std::size_t> AvailableNative(NativeSocket socket);
[[nodiscard]] HostReadiness WaitNative(NativeSocket socket, bool read, bool write, std::chrono::milliseconds timeout);
// After a failed recvfrom: the host truncated the datagram and copied its prefix (Winsock WSAEMSGSIZE).
[[nodiscard]] bool LastReceiveTruncated();

// Defined in host_network.cpp, for the per-host waiter and resolver.
[[nodiscard]] std::optional<HostSocketAddress> FromNative(const sockaddr* address);
// The native socket behind a waiter item; throws invalid_argument for sockets of another HostNetwork.
[[nodiscard]] NativeSocket NativeOf(const HostWaitItem& item);

// Classifies a getaddrinfo (EAI_*) error.
[[nodiscard]] HostResolveFailure ResolveFailureOf(int error);
// getaddrinfo on a detached thread that owns its request, for hosts without a cancellable resolver.
[[nodiscard]] HostResolveResult ResolveDetached(std::string_view name, const std::function<bool()>& cancelled);

// The host's cancellable resolver.
[[nodiscard]] HostResolveResult ResolveCancellableNative(std::string_view name, const std::function<bool()>& cancelled);

}  // namespace ogplay::hal::detail
