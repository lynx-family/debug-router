// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_TEST_LOOPBACK_TCP_CLIENT_H_
#define DEBUGROUTER_NATIVE_TEST_LOOPBACK_TCP_CLIENT_H_

#ifndef _WIN32

#include <arpa/inet.h>
#include <poll.h>

#include <chrono>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>

#include "debug_router/native/base/socket_guard.h"
#include "debug_router/native/core/util.h"

namespace debugrouter {
namespace test {

// A real TCP peer using the same PTFrame wire format as a USB connector.
class LoopbackTcpClient {
 public:
  explicit LoopbackTcpClient(int32_t port) : socket_(Connect(port)) {}

  bool IsValid() { return socket_.Get() != socket_server::kInvalidSocket; }
  void Close() { socket_.ShutdownAndReset(); }

  bool Send(std::string_view message) { return SendFrames({message}); }

  bool SendFrames(std::initializer_list<std::string_view> messages) {
    std::string frame;
    for (auto message : messages) {
      const uint32_t size = static_cast<uint32_t>(message.size());
      const uint32_t header[] = {htonl(socket_server::kFrameProtocolVersion),
                                 htonl(socket_server::kPTFrameTypeTextMessage),
                                 htonl(socket_server::kFrameDefaultTag),
                                 htonl(size + 4), htonl(size)};
      frame.append(reinterpret_cast<const char*>(header), sizeof(header));
      frame.append(message);
    }
    size_t sent = 0;
    while (sent < frame.size()) {
      pollfd fd{socket_.Get(), POLLOUT, 0};
      if (poll(&fd, 1, 3000) != 1) {
        return false;
      }
      auto count =
          base::SendNoSigPipe(fd.fd, frame.data() + sent, frame.size() - sent);
      if (count <= 0) {
        return false;
      }
      sent += static_cast<size_t>(count);
    }
    return true;
  }

  bool Read(std::string& message) {
    char header[20];
    if (!ReadBytes(header, sizeof(header)) ||
        !util::CheckHeaderThreeBytes(header)) {
      return false;
    }
    const auto size = util::DecodePayloadSize(header + 16, 4);
    if (size > 1024 * 1024) {
      return false;
    }
    message.resize(size);
    return ReadBytes(message.data(), message.size());
  }

  // Also detects unexpected wire events left after the expected replies.
  bool WaitForClose() {
    pollfd fd{socket_.Get(), POLLIN, 0};
    char byte;
    return poll(&fd, 1, 3000) == 1 && recv(fd.fd, &byte, 1, 0) == 0;
  }

 private:
  static int Connect(int32_t port) {
    if (port <= 0 || port > UINT16_MAX) {
      return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return -1;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
        0) {
      close(fd);
      return -1;
    }
    return fd;
  }

  bool ReadBytes(char* buffer, size_t size) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    size_t received = 0;
    while (received < size) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0) {
        return false;
      }
      pollfd fd{socket_.Get(), POLLIN, 0};
      if (poll(&fd, 1, static_cast<int>(remaining.count())) != 1) {
        return false;
      }
      auto count = recv(fd.fd, buffer + received, size - received, 0);
      if (count <= 0) {
        return false;
      }
      received += static_cast<size_t>(count);
    }
    return true;
  }

  base::SocketGuard socket_;
};

template <typename Predicate>
bool PollUntil(Predicate predicate) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  do {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  } while (std::chrono::steady_clock::now() < deadline);
  return predicate();
}

}  // namespace test
}  // namespace debugrouter

#endif  // _WIN32
#endif  // DEBUGROUTER_NATIVE_TEST_LOOPBACK_TCP_CLIENT_H_
