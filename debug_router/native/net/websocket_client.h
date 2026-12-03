// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_NET_WEBSOCKET_CLIENT_H_
#define DEBUGROUTER_NATIVE_NET_WEBSOCKET_CLIENT_H_

#include <atomic>
#include <vector>

#if !defined(_WIN32)
#include <netinet/in.h>
#endif

#include "debug_router/native/base/socket_guard.h"
#include "debug_router/native/core/message_transceiver.h"

namespace debugrouter {
namespace net {

class WebSocketTask;
class WebSocketClientListener;

// One physical connection attempt. Reconnection creates a new client.
class WebSocketClient : public core::MessageTransceiver {
 public:
  // Lifecycle state machine (kClosed is strictly terminal):
  //
  //   kNew -Connect()-> kConnecting -TCP-> kHandshake -101-> kOpen
  //    |                     |                 |               |
  //    | Disconnect()        +-----------------+---------------+ Disconnect()
  //    |                                                       v
  //    +---------------------------------> kClosed <-Finish()- kClosing
  //                                           ^
  //   kConnecting / kHandshake / kOpen -------+ Finish() (error/EOF/Stop)
  enum class State { kNew, kConnecting, kHandshake, kOpen, kClosing, kClosed };

  WebSocketClient(const std::shared_ptr<WebSocketTask> &task, std::string url,
                  std::string room = {});
  virtual ~WebSocketClient();

  bool Connect(const std::string &url) override;
  void Disconnect() override;
  void Send(const std::string &data) override;
  core::ConnectionType GetType() override;
  void SetListener(WebSocketClientListener *listener) { listener_ = listener; }

  const std::string &GetServerUrl() const { return url_; }
  std::string GetRoomId() const override { return room_; }
  State GetState() const { return state_.load(); }

 private:
  friend class WebSocketTask;
  bool TryTransition(State from, State to) {
    return state_.compare_exchange_strong(from, to);
  }
  bool IsClosingOrClosed() const {
    State state = GetState();
    return state == State::kClosing || state == State::kClosed;
  }
  void OnOpen();
  void OnClosed(State from);
  void OnFailure(State from, int32_t code, const std::string &info);

  WebSocketClientListener *listener_ = nullptr;
  std::weak_ptr<WebSocketTask> task_;
  const std::string url_;
  const std::string room_;
  std::atomic<State> state_{State::kNew};

  // The shared WebSocketTask thread exclusively accesses network resources.
  std::unique_ptr<base::SocketGuard> socket_;
  std::vector<sockaddr_in> addresses_;
  size_t next_address_ = 0;
  std::string receive_buffer_;
  std::string send_buffer_;
  size_t send_offset_ = 0;
  bool received_status_ = false;
};

class WebSocketClientListener {
 public:
  virtual ~WebSocketClientListener() = default;
  virtual void OnOpen(const std::shared_ptr<WebSocketClient> &client) = 0;
  virtual void OnClosed(const std::shared_ptr<WebSocketClient> &client,
                        WebSocketClient::State from) = 0;
  virtual void OnFailure(const std::shared_ptr<WebSocketClient> &client,
                         WebSocketClient::State from, int32_t code,
                         const std::string &info) = 0;
  virtual void OnMessage(const std::shared_ptr<WebSocketClient> &client,
                         const std::string &message) = 0;
};

}  // namespace net
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_NET_WEBSOCKET_CLIENT_H_
