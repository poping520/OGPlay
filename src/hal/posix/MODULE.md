# 模块：hal/posix

## 职责

macOS、Linux、Android 共用的 POSIX 宿主实现，避免同一份 BSD socket 代码在 `hal/macos` 与 `hal/linux`
各复制一遍。只放三者行为一致的实现；行为有差异的部分留在各自平台目录。

## 依赖与边界

- 可依赖公开 HAL 接口与 POSIX/BSD socket API，不使用某个宿主独有的 API。
- `native_socket.h/.cpp`：实现 `hal/native_socket.h` 声明的 socket 原语——非阻塞 + close-on-exec、
  宿主 errno 到 Linux errno 的换算、poll 单 socket 就绪、FIONREAD，以及 `CreateHostWaiter` 的
  poll + 非阻塞 self-pipe 等待器。SIGPIPE 在有 MSG_NOSIGNAL 的宿主按每次发送抑制，有 SO_NOSIGPIPE 的
  宿主在 socket 上设置。
- 可取消解析不在本目录：macOS、Linux、Android 各自实现。

## 测试

由 `tests/hal/host_network_tests.cpp` 的 host socket 与等待器契约测试覆盖。
