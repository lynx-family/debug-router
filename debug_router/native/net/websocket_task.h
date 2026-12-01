// Copyright 2025 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_NET_WEBSOCKET_TASK_H_
#define DEBUGROUTER_NATIVE_NET_WEBSOCKET_TASK_H_

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <thread>
#include <vector>

#include "debug_router/native/base/socket_guard.h"

namespace debugrouter {
namespace net {

class WebSocketClient;

extern const int kParseUrlErrorCode;
extern const int kUnexpectedOpcode;
extern const int kUnexpectedMaskPayloadLen;
extern const int kDeflatedMessageUnimplemented;

// One network I/O thread shared by all WebSocket connections in a manager.
class WebSocketTask {
 public:
  WebSocketTask();
  // The owner must destroy the task outside its network thread.
  ~WebSocketTask();

  // Can be called once; a stopped task cannot be restarted.
  bool Start();
  bool Post(std::function<void()> command);
  bool PostDelayed(std::function<void()> command,
                   std::chrono::milliseconds delay);

  // On the network thread this only requests shutdown. The owner subsequently
  // calls Stop (or destroys the task) on another thread to join it.
  void Stop();

  // For WebSocketClient
  bool Connect(const std::shared_ptr<WebSocketClient> &client);
  void Send(const std::shared_ptr<WebSocketClient> &client,
            const std::string &data);
  void Close(const std::shared_ptr<WebSocketClient> &client);
#ifdef TESTING
  static bool IsValidWebSocketUrlForTest(const std::string &url);
  static std::string GetRequestTargetForTest(const std::string &url);
#endif

 private:
  using Clock = std::chrono::steady_clock;
  using Client = std::shared_ptr<WebSocketClient>;

  bool InitWakeSockets();
  void Wake();
  void Run();
  void ConnectInternal(const Client &client);
  void ConnectNextAddress(const Client &client, int error_code);
  void HandleEvents(const Client &client, short events);
  void Read(const Client &client);
  void Write(const Client &client);
  bool ParseHandshake(const Client &client);
  bool ParseFrames(const Client &client);
  void Finish(Client client, const std::string &error = {}, int error_code = 0);

  std::atomic<bool> stopping_{false};
  std::mutex commands_mutex_;
  std::multimap<Clock::time_point, std::function<void()>> commands_;
  std::mutex stop_mutex_;
  std::thread worker_;
  std::thread::id worker_id_;
  SocketType wake_read_ = socket_server::kInvalidSocket;
  SocketType wake_write_ = socket_server::kInvalidSocket;
#ifdef _WIN32
  bool winsock_initialized_ = false;
#endif
  // Includes accepted attempts whose connect command has not run yet.
  // Protected by commands_mutex_; connection resources remain worker-owned.
  std::vector<Client> clients_;
};

}  // namespace net
}  // namespace debugrouter
#endif  // DEBUGROUTER_NATIVE_NET_WEBSOCKET_TASK_H_
