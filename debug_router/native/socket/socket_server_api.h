// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_SOCKET_SOCKET_SERVER_API_H
#define DEBUGROUTER_NATIVE_SOCKET_SOCKET_SERVER_API_H

#include <unordered_set>

#include "debug_router/native/log/logging.h"
#include "debug_router/native/socket/socket_server_type.h"
#include "debug_router/native/socket/usb_client_listener.h"
#include "debug_router/native/socket/work_thread_executor.h"

namespace debugrouter {
namespace socket_server {

class SocketServerConnectionListener {
 public:
  virtual void OnInit(int32_t code, const std::string &info) = 0;
  virtual void OnStatusChanged(const std::shared_ptr<UsbClient> &client,
                               ConnectionStatus status, int32_t code,
                               const std::string &info) = 0;
  virtual void OnMessage(const std::shared_ptr<UsbClient> &client,
                         const std::string &message) = 0;
};

class SocketServer : public std::enable_shared_from_this<SocketServer> {
 public:
  explicit SocketServer(
      const std::shared_ptr<SocketServerConnectionListener> &listener);
  virtual ~SocketServer();

  void Init();
  bool Send(const std::shared_ptr<UsbClient> &client,
            const std::string &message);
  void Disconnect(const std::shared_ptr<UsbClient> &client);
  void DisconnectAllClients();

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
  bool SetStartPort(int32_t start_port);
#endif

  void HandleOnOpenStatus(std::shared_ptr<UsbClient> client, int32_t code,
                          const std::string &reason);
  void HandleOnMessageStatus(std::shared_ptr<UsbClient> client,
                             const std::string &message);
  void HandleOnTerminationStatus(std::shared_ptr<UsbClient> client,
                                 ConnectionStatus status, int32_t code,
                                 const std::string &reason);

  static std::shared_ptr<SocketServer> CreateSocketServer(
      const std::shared_ptr<SocketServerConnectionListener> &listener);

  void StartServer();
  void StopServer();
  int32_t GetListeningPort() const;

 protected:
  static void ThreadFunc(std::shared_ptr<SocketServer> socket_server);

  virtual int32_t InitSocket() = 0;
  virtual void Start(SocketType socket_fd) = 0;
  virtual int GetErrorMessage() = 0;
  virtual void CloseSocket(SocketType socket_fd) = 0;
  void AcceptClient(SocketType accept_socket_fd);
  void Close();
  void NotifyInit(int32_t code, const std::string &info);
  SocketType GetValidSocket();
#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
  PORT_TYPE GetStartPort();
#endif

  void SetListeningPort(int32_t port);

  std::weak_ptr<SocketServerConnectionListener> listener_;
  std::mutex client_lock_;
  debugrouter::base::WorkThreadExecutor clean_executor_;
  using ClientSet = std::unordered_set<std::shared_ptr<UsbClient>>;
  ClientSet pending_clients_;
  ClientSet active_clients_;

  std::atomic<SocketType> socket_fd_{kInvalidSocket};

 private:
  void ScheduleClientStop(const std::shared_ptr<UsbClient> &client);
  void NotifyDisconnected(ClientSet active, std::string reason);

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
  std::atomic<PORT_TYPE> start_port_{kStartPort};
#endif
  std::atomic<int32_t> listening_port_{kInvalidPort};
  bool is_running_{false};
  bool is_serving_{false};
  std::mutex server_state_mutex_;  // Protects is_running_ and is_serving_
  std::condition_variable running_condition_;
  std::condition_variable serving_condition_;
};

// ClientListener
class ClientListener : public UsbClientListener {
 public:
  ClientListener(std::shared_ptr<SocketServer> socket_server)
      : socket_server_(socket_server) {}

  virtual ~ClientListener() = default;

  void OnOpen(std::shared_ptr<UsbClient> client, int32_t code,
              const std::string &reason) override {
    client->SetConnectStatus(USBConnectStatus::CONNECTED);
    if (auto socket_server = socket_server_.lock()) {
      socket_server->HandleOnOpenStatus(client, code, reason);
    }
  }

  void OnMessage(std::shared_ptr<UsbClient> client,
                 const std::string &message) override {
    if (auto socket_server = socket_server_.lock()) {
      socket_server->HandleOnMessageStatus(client, message);
    }
  }

  void OnClose(std::shared_ptr<UsbClient> client, int32_t code,
               const std::string &reason) override {
    if (auto socket_server = socket_server_.lock()) {
      socket_server->HandleOnTerminationStatus(
          client, ConnectionStatus::kDisconnected, code, reason);
    }
    client->SetConnectStatus(USBConnectStatus::DISCONNECTED);
  }

  void OnError(std::shared_ptr<UsbClient> client, int32_t code,
               const std::string &message) override {
    if (auto socket_server = socket_server_.lock()) {
      socket_server->HandleOnTerminationStatus(client, ConnectionStatus::kError,
                                               code, message);
    }
    client->SetConnectStatus(USBConnectStatus::DISCONNECTED);
  }

 private:
  std::weak_ptr<SocketServer> socket_server_;
};

}  // namespace socket_server
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_SOCKET_SOCKET_SERVER_API_H
