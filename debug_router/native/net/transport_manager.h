// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_NET_TRANSPORT_MANAGER_H_
#define DEBUGROUTER_NATIVE_NET_TRANSPORT_MANAGER_H_

#include "debug_router/native/core/message_transceiver.h"
#include "debug_router/native/socket/socket_server_api.h"

#if ENABLE_MESSAGE_IMPL
#include "debug_router/native/net/websocket_client.h"
#endif

namespace debugrouter {
namespace net {

using TransportReportCallback =
    std::function<void(const std::string &, const std::string &)>;

#if ENABLE_MESSAGE_IMPL
class TransportManager {
 public:
  ~TransportManager();
  void Init(core::MessageTransceiverDelegate *delegate,
            TransportReportCallback report = {},
            // true starts a connection attempt; false rolls back a rejected
            // attempt when the shared worker cannot accept it.
            std::function<void(bool)> websocket_connecting_state_changed = {});
  void ShutdownWebSockets();
  uint64_t ConnectWebSocket(const std::string &url, const std::string &room);
  void CancelWebSocketDial(uint64_t dial_id);
  void Disconnect(const std::shared_ptr<core::MessageTransceiver> &connection);
  void DisconnectAll();

  // intermediate state, need to be deleted after connection is refactored
  // The legacy SDK API still selects the latest WebSocket dial.
  void CancelLatestWebSocketDial(bool clear_latest = false);
  std::shared_ptr<WebSocketClient> GetLatestWebSocketClient() const;
  bool ShouldNotifyWebSocketTermination(
      const std::shared_ptr<core::MessageTransceiver> &connection) const;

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
  class WebSocketConnectionListener;

  struct WebSocketDial {
    uint64_t id;
    std::shared_ptr<WebSocketClient> client;
    int retry_times = 0;
    bool first_connect = true;
    bool retry_pending = false;
    bool cancelled = false;
    bool opened_delivered = false;
    bool notify_termination = false;
  };

  void StartWebSocketAttempt(const std::shared_ptr<WebSocketDial> &dial,
                             bool reconnect);
  void RejectWebSocketAttempt(const std::shared_ptr<WebSocketDial> &dial,
                              bool on_worker = false, bool erase_dial = true);
  void PostConnectingStateChanged(const std::shared_ptr<WebSocketDial> &dial,
                                  bool connecting, bool require_in_map);
  void ScheduleWebSocketDialClose(
      uint64_t dial_id, const std::shared_ptr<WebSocketClient> &client);
  bool IsWebSocketDialActive(const std::shared_ptr<WebSocketDial> &dial) const;
  void RetryWebSocket(const std::shared_ptr<WebSocketDial> &dial, bool closed);
  std::shared_ptr<WebSocketDial> FindWebSocketDial(
      const std::shared_ptr<core::MessageTransceiver> &connection,
      bool include_cancelled = false) const;
  void ReportWebSocketEvent(const std::string &event,
                            const std::string &category);

  mutable std::mutex mutex_;
  bool websocket_shutting_down_ = false;
  uint64_t next_websocket_dial_id_ = 0;
  std::unordered_map<uint64_t, std::shared_ptr<WebSocketDial>> websocket_dials_;
  // intermediate state, need to be deleted after connection is refactored
  // Points to the latest request; older dials remain active.
  std::shared_ptr<WebSocketDial> latest_websocket_dial_;
  std::shared_ptr<WebSocketConnectionListener> websocket_listener_;
  std::shared_ptr<WebSocketTask> websocket_task_;
  TransportReportCallback report_;
  std::function<void(bool)> websocket_connecting_state_changed_;
  const core::MessageTransceiver *active_termination_client_ = nullptr;
  bool active_termination_notify_ = true;
  std::shared_ptr<socket_server::SocketServerConnectionListener> listener_;
  std::shared_ptr<socket_server::SocketServer> socket_server_;
};
#else  // empty implementation of TransportManager

class WebSocketClient;

class TransportManager {
 public:
  void Init(core::MessageTransceiverDelegate *, TransportReportCallback = {},
            std::function<void(bool)> = {}) {}
  void ShutdownWebSockets() {}
  void CancelWebSocketDial(uint64_t) {}
  void Disconnect(const std::shared_ptr<core::MessageTransceiver> &) {}
  void DisconnectAll() {}

  uint64_t ConnectWebSocket(const std::string &, const std::string &) {
    return 0;
  }
  void CancelLatestWebSocketDial(bool = false) {}
  std::shared_ptr<WebSocketClient> GetLatestWebSocketClient() const {
    return nullptr;
  }
  bool ShouldNotifyWebSocketTermination(
      const std::shared_ptr<core::MessageTransceiver> &) const {
    return true;
  }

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
