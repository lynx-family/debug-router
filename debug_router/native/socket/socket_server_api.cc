// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <chrono>
#include <future>
#include <utility>

#include "debug_router/native/socket/socket_server_type.h"
#ifdef _WIN32
#include "debug_router/native/socket/win/socket_server_win.h"
#else
#include "debug_router/native/socket/posix/socket_server_posix.h"
#endif
#include "debug_router/native/core/util.h"
#include "debug_router/native/thread/debug_router_executor.h"

namespace debugrouter {
namespace socket_server {

std::shared_ptr<SocketServer> SocketServer::CreateSocketServer(
    const std::shared_ptr<SocketServerConnectionListener> &listener) {
#ifdef _WIN32
  return std::make_shared<SocketServerWin>(listener);
#else
  return std::make_shared<SocketServerPosix>(listener);
#endif
}

SocketServer::SocketServer(
    const std::shared_ptr<SocketServerConnectionListener> &listener)
    : listener_(listener) {
  clean_executor_.init();
}

void SocketServer::ScheduleClientStop(
    const std::shared_ptr<UsbClient> &client) {
  clean_executor_.submit([client]() { client->Stop(); });
}

bool SocketServer::Send(const std::shared_ptr<UsbClient> &client,
                        const std::string &message) {
  {
    std::lock_guard<std::mutex> lock(client_lock_);
    if (active_clients_.count(client) == 0) {
      return false;
    }
  }
  return client->Send(message);
}

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
bool SocketServer::SetStartPort(int32_t start_port) {
  if (start_port <= 0 || start_port > UINT16_MAX - kTryPortCount + 1) {
    return false;
  }
  start_port_.store(static_cast<PORT_TYPE>(start_port),
                    std::memory_order_relaxed);
  return true;
}

PORT_TYPE SocketServer::GetStartPort() {
  return start_port_.load(std::memory_order_relaxed);
}
#endif

void SocketServer::AcceptClient(SocketType accept_socket_fd) {
  auto client = std::make_shared<UsbClient>(accept_socket_fd);
  // A client must be fully initialized before Stop/Disconnect can find it.
  client->Init();
  std::lock_guard<std::mutex> lock(client_lock_);
  pending_clients_.insert(client);
  client->StartUp(std::make_shared<ClientListener>(shared_from_this()));
}

void SocketServer::HandleOnOpenStatus(std::shared_ptr<UsbClient> client,
                                      int32_t code, const std::string &reason) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [weak_self = weak_from_this(), client, code, reason]() {
        auto self = weak_self.lock();
        if (!self) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(self->client_lock_);
          if (self->pending_clients_.erase(client) == 0) {
            return;
          }
          self->active_clients_.insert(client);
        }
        if (auto listener = self->listener_.lock()) {
          listener->OnStatusChanged(client, kConnected, code, reason);
        }
      });
}

void SocketServer::HandleOnMessageStatus(std::shared_ptr<UsbClient> client,
                                         const std::string &message) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [weak_self = weak_from_this(), client, message]() {
        auto self = weak_self.lock();
        if (!self) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(self->client_lock_);
          if (self->active_clients_.count(client) == 0) {
            return;
          }
        }
        if (auto listener = self->listener_.lock()) {
          listener->OnMessage(client, message);
        }
      });
}

void SocketServer::HandleOnTerminationStatus(std::shared_ptr<UsbClient> client,
                                             ConnectionStatus status,
                                             int32_t code,
                                             const std::string &reason) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [weak_self = weak_from_this(), client, status, code, reason]() {
        auto self = weak_self.lock();
        if (!self) {
          return;
        }
        bool was_active;
        {
          std::lock_guard<std::mutex> lock(self->client_lock_);
          was_active = self->active_clients_.erase(client) > 0;
          if (!was_active && self->pending_clients_.erase(client) == 0) {
            return;
          }
        }
        self->ScheduleClientStop(client);
        if (was_active) {
          if (auto listener = self->listener_.lock()) {
            listener->OnStatusChanged(client, status, code, reason);
          }
        }
      });
}

void SocketServer::NotifyInit(int32_t code, const std::string &info) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [weak_listener = listener_, code, info]() {
        if (auto listener = weak_listener.lock()) {
          listener->OnInit(code, info);
        }
      });
}

int32_t SocketServer::GetListeningPort() const {
  return listening_port_.load(std::memory_order_relaxed);
}

void SocketServer::SetListeningPort(int32_t port) {
  listening_port_.store(port, std::memory_order_relaxed);
}

void SocketServer::StartServer() {
  LOGI("SocketServer::StartServer");
  // notify only when transition from false to true
  bool should_notify = false;
  {
    std::lock_guard<std::mutex> lock(server_state_mutex_);
    should_notify = !is_running_;
    is_running_ = true;
  }
  if (should_notify) {
    running_condition_.notify_one();
  }
}

void SocketServer::StopServer() {
  LOGI("SocketServer::StopServer");
  SocketType socket_fd;
  {
    std::lock_guard<std::mutex> lock(server_state_mutex_);
    is_running_ = false;
    listening_port_.store(kInvalidPort, std::memory_order_relaxed);
    socket_fd = socket_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
  }
  // Close socket if it's valid
  if (socket_fd != kInvalidSocket) {
#ifdef _WIN32
    shutdown(socket_fd, SD_BOTH);
#else
    shutdown(socket_fd, SHUT_RDWR);
#endif
    CloseSocket(socket_fd);
  }

  {
    std::unique_lock<std::mutex> lock(server_state_mutex_);
    serving_condition_.wait(lock, [this]() { return !is_serving_; });
  }
  ClientSet active, pending;
  {
    std::lock_guard<std::mutex> lock(client_lock_);
    active.swap(active_clients_);
    pending.swap(pending_clients_);
  }
  // Client workers only post executor callbacks, so joining them here also
  // works when StopServer itself runs on the DebugRouter executor.
  for (const auto &client : active) {
    client->Stop();
  }
  for (const auto &client : pending) {
    client->Stop();
  }
  NotifyDisconnected(std::move(active), "server stopped");
}

SocketType SocketServer::GetValidSocket() {
  SocketType socket_fd = socket_fd_.load(std::memory_order_acquire);
  if (socket_fd == kInvalidSocket) {
    const int32_t port = InitSocket();
    if (port == kInvalidPort) {
      return kInvalidSocket;
    }
    NotifyInit(0, "port:" + std::to_string(port));
    socket_fd = socket_fd_.load(std::memory_order_acquire);
  }
  return socket_fd;
}

void SocketServer::ThreadFunc(std::shared_ptr<SocketServer> socket_server) {
  int count = 0;
  while (true) {
    SocketType socket_fd;
    {
      std::unique_lock state_lock(socket_server->server_state_mutex_);
      socket_server->running_condition_.wait(
          state_lock, [=]() { return socket_server->is_running_; });
      socket_fd = socket_server->GetValidSocket();
      if (socket_fd == kInvalidSocket) {
        // wait for 1 second before retrying
        socket_server->running_condition_.wait_for(
            state_lock, std::chrono::milliseconds(1000));
        continue;
      }
      socket_server->is_serving_ = true;
    }
    LOGI("Init start:" << count);
    socket_server->Start(socket_fd);
    {
      std::lock_guard<std::mutex> lock(socket_server->server_state_mutex_);
      socket_server->is_serving_ = false;
    }
    socket_server->serving_condition_.notify_all();
    count++;
  }
}

void SocketServer::Init() {
  std::thread listen_thread(ThreadFunc, shared_from_this());
  listen_thread.detach();
}

// close server socket
void SocketServer::Close() {
  SocketType socket_fd =
      socket_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
  LOGI("SocketServer::Close server socket_fd_:" << socket_fd);
  // The atomic exchange above is the only cross-thread double-close guard we
  // need here. Backend-specific CloseSocket() keeps the kInvalidSocket check so
  // all close validation remains centralized in one place.
  CloseSocket(socket_fd);
}

void SocketServer::Disconnect(const std::shared_ptr<UsbClient> &client) {
  HandleOnTerminationStatus(client, kDisconnected, -1, "disconnect");
}

void SocketServer::DisconnectAllClients() {
  ClientSet active, pending;
  {
    std::lock_guard<std::mutex> lock(client_lock_);
    active.swap(active_clients_);
    pending.swap(pending_clients_);
  }
  for (const auto &client : active) {
    ScheduleClientStop(client);
  }
  for (const auto &client : pending) {
    ScheduleClientStop(client);
  }
  NotifyDisconnected(std::move(active), "disconnect");
}

void SocketServer::NotifyDisconnected(ClientSet active, std::string reason) {
  if (active.empty()) {
    return;
  }
  thread::DebugRouterExecutor::GetInstance().Post(
      [weak_listener = listener_, active = std::move(active),
       reason = std::move(reason)]() {
        if (auto listener = weak_listener.lock()) {
          for (const auto &client : active) {
            listener->OnStatusChanged(client, kDisconnected, -1, reason);
          }
        }
      });
}

SocketServer::~SocketServer() {
  for (const auto &client : active_clients_) {
    client->Stop();
  }
  for (const auto &client : pending_clients_) {
    client->Stop();
  }
  // WorkThreadExecutor::shutdown discards queued work. Finish already
  // scheduled stops before shutting it down, even if listeners retain clients.
  std::promise<void> drained;
  auto done = drained.get_future();
  clean_executor_.submit([&drained] { drained.set_value(); });
  done.wait();
  clean_executor_.shutdown();
}

}  // namespace socket_server
}  // namespace debugrouter
