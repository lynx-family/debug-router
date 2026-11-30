// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_NET_TRANSPORT_MANAGER_H_
#define DEBUGROUTER_NATIVE_NET_TRANSPORT_MANAGER_H_

#include "debug_router/native/core/message_transceiver.h"
#include "debug_router/native/socket/socket_server_api.h"

namespace debugrouter {
namespace net {

#if ENABLE_MESSAGE_IMPL
class TransportManager {
 public:
  void Init(core::MessageTransceiverDelegate *delegate);

  void StartTcpServer() { socket_server_->StartServer(); }
  void StopTcpServer(
      // intermediate state, need to be deleted after connection is refactored
      bool invalidate_listening_port = false) {
    socket_server_->StopServer(invalidate_listening_port);
  }

  int32_t GetTcpListeningPort() const {
    return socket_server_ ? socket_server_->GetListeningPort()
                          : socket_server::kInvalidPort;
  }

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
  bool SetTcpStartPort(int32_t start_port) {
    return socket_server_ && socket_server_->SetStartPort(start_port);
  }

  // intermediate state, need to be deleted after connection is refactored
  void RestartTcpServerWithStartPort(int32_t start_port, bool should_run) {
    StopTcpServer(/*invalidate_listening_port=*/true);
    SetTcpStartPort(start_port);
    if (should_run) {
      StartTcpServer();
    }
  }
#endif

 private:
  std::shared_ptr<socket_server::SocketServerConnectionListener> listener_;
  std::shared_ptr<socket_server::SocketServer> socket_server_;
};
#else
class TransportManager {
 public:
  void Init(core::MessageTransceiverDelegate *) {}

  void StartTcpServer() {}
  void StopTcpServer(
      // intermediate state, need to be deleted after connection is refactored
      bool = false) {}

  int32_t GetTcpListeningPort() const { return socket_server::kInvalidPort; }

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
  bool SetTcpStartPort(int32_t) { return false; }

  // intermediate state, need to be deleted after connection is refactored
  void RestartTcpServerWithStartPort(int32_t, bool) {}
#endif
};
#endif

}  // namespace net
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_NET_TRANSPORT_MANAGER_H_
