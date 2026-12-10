#pragma once
// Winsock types of the HAL's native socket layer (see ../native_socket.h).

#include <winsock2.h>
#include <ws2tcpip.h>

namespace ogplay::hal::detail {

using NativeSocket = SOCKET;
inline constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
using AddressLength = int;
using TransferLength = int;
// Windows has no SIGPIPE.
inline constexpr int kSendFlags = 0;

}  // namespace ogplay::hal::detail
