#pragma once
// BSD socket types of the HAL's native socket layer (see ../native_socket.h).

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <cstddef>

namespace ogplay::hal::detail {

using NativeSocket = int;
inline constexpr NativeSocket kInvalidSocket = -1;
using AddressLength = socklen_t;
using TransferLength = std::size_t;
// SIGPIPE suppressed per send where the host has the flag; SuppressSigpipeNative covers SO_NOSIGPIPE hosts.
#if defined(MSG_NOSIGNAL)
inline constexpr int kSendFlags = MSG_NOSIGNAL;
#else
inline constexpr int kSendFlags = 0;
#endif

}  // namespace ogplay::hal::detail
