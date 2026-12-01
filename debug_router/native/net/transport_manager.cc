// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/net/transport_manager.h"

#if ENABLE_MESSAGE_IMPL

#include <condition_variable>
#include <utility>

#include "debug_router/native/core/debug_router_config.h"
#include "debug_router/native/log/logging.h"
#include "debug_router/native/net/socket_server_client.h"
#include "debug_router/native/net/websocket_task.h"
#include "debug_router/native/thread/debug_router_executor.h"
#include "json/value.h"

namespace debugrouter {
namespace net {
namespace {

class UsbConnectionListener final
    : public socket_server::SocketServerConnectionListener {
 public:
  explicit UsbConnectionListener(core::MessageTransceiverDelegate *delegate)
      : delegate_(delegate) {}

  void SetServer(const std::shared_ptr<socket_server::SocketServer> &server) {
    server_ = server;
  }

  void OnInit(int32_t code, const std::string &info) override {
    LOGI("OnInit: code :" << code << ", info:" << info);
  }

  void OnStatusChanged(const std::shared_ptr<socket_server::UsbClient> &client,
                       socket_server::ConnectionStatus status, int32_t code,
                       const std::string &info) override {
    if (status == socket_server::kConnected) {
      auto server = server_.lock();
      if (server && client) {
        LOGI("OnOpen: code :" << code << ", info:" << info);
        auto connection = std::make_shared<SocketServerClient>(server, client);
        connection->SetDelegate(delegate_);
        client->SetTransceiver(connection);
        delegate_->OnOpen(connection);
      }
    } else {
      auto connection = client->GetTransceiver();
      if (!connection) {
        return;
      }
      if (status == socket_server::kDisconnected) {
        LOGI("OnClose: code :" << code << ", info:" << info);
        delegate_->OnClosed(connection);
      } else if (status == socket_server::kError) {
        LOGI("OnError: code :" << code << ", info:" << info);
        delegate_->OnFailure(connection, info, code);
      }
    }
  }

  void OnMessage(const std::shared_ptr<socket_server::UsbClient> &client,
                 const std::string &message) override {
    if (auto connection = client->GetTransceiver()) {
      delegate_->OnMessage(message, connection);
    }
  }

 private:
  core::MessageTransceiverDelegate *delegate_;
  std::weak_ptr<socket_server::SocketServer> server_;
};

}  // namespace

class TransportManager::WebSocketConnectionListener final
    : public WebSocketClientListener,
      public std::enable_shared_from_this<WebSocketConnectionListener> {
 public:
  WebSocketConnectionListener(TransportManager &manager,
                              core::MessageTransceiverDelegate *delegate)
      : manager_(manager), delegate_(delegate) {}

  void DetachAndWait() {
    std::unique_lock<std::mutex> lock(callback_mutex_);
    detached_ = true;
    callback_cv_.wait(lock, [this]() { return active_callbacks_ == 0; });
  }

  void PostToExecutor(std::function<void()> task) {
    std::weak_ptr<WebSocketConnectionListener> weak_self = weak_from_this();
    thread::DebugRouterExecutor::GetInstance().Post(
        [weak_self, task = std::move(task)]() mutable {
          auto self = weak_self.lock();
          if (!self) {
            return;
          }
          {
            std::lock_guard<std::mutex> lock(self->callback_mutex_);
            if (self->detached_) {
              return;
            }
            ++self->active_callbacks_;
          }
          struct CallbackGuard {
            WebSocketConnectionListener *listener;
            ~CallbackGuard() {
              std::lock_guard<std::mutex> lock(listener->callback_mutex_);
              if (--listener->active_callbacks_ == 0) {
                listener->callback_cv_.notify_all();
              }
            }
          } guard{self.get()};
          task();
        });
  }

  void OnMessage(const std::shared_ptr<WebSocketClient> &connection,
                 const std::string &message) override {
    auto dial = manager_.FindWebSocketDial(connection);
    if (!dial || !dial->opened_delivered ||
        connection->GetState() != WebSocketClient::State::kOpen) {
      return;
    }
    PostToExecutor([this, connection, message]() {
      delegate_->OnMessage(message, connection);
    });
  }

  struct TerminationScope {
    TransportManager &manager;
    TerminationScope(TransportManager &mgr,
                     const core::MessageTransceiver *client, bool should_notify)
        : manager(mgr) {
      std::lock_guard lock(manager.mutex_);
      manager.active_termination_client_ = client;
      manager.active_termination_notify_ = should_notify;
    }
    ~TerminationScope() {
      std::lock_guard lock(manager.mutex_);
      manager.active_termination_client_ = nullptr;
    }
  };

  void OnOpen(const std::shared_ptr<WebSocketClient> &connection) override {
    auto dial = manager_.FindWebSocketDial(connection);
    if (!dial || connection->GetState() != WebSocketClient::State::kOpen) {
      return;
    }
    Json::Value category;
    category["connect_type"] = "websocket";
    category["is_first_connect"] = dial->first_connect ? "true" : "false";
    dial->first_connect = false;
    manager_.ReportWebSocketEvent("OnOpen", category.toStyledString());
    {
      std::lock_guard lock(manager_.mutex_);
      if (manager_.websocket_shutting_down_ || dial->cancelled ||
          connection->GetState() != WebSocketClient::State::kOpen) {
        return;
      }
      dial->opened_delivered = true;
    }
    PostToExecutor([this, connection]() {
      LOGI("WebSocketConnectionListener::OnOpen");
      delegate_->OnOpen(connection);
    });
  }

  void OnClosed(const std::shared_ptr<WebSocketClient> &connection,
                WebSocketClient::State from, bool failed) {
    auto dial = manager_.FindWebSocketDial(connection, true);
    if (!dial) {
      return;
    }
    const bool opened = from == WebSocketClient::State::kOpen;
    const bool local_close = from == WebSocketClient::State::kClosing;
    bool notify_close = false;
    bool should_notify = false;
    {
      std::lock_guard lock(manager_.mutex_);
      if (local_close) {
        dial->cancelled = true;
      }
      notify_close = dial->opened_delivered;
      dial->opened_delivered = false;
      if (!failed) {
        dial->notify_termination = dial->retry_times >= 3;
      }
      should_notify = dial->cancelled || dial->notify_termination;
    }
    if (notify_close) {
      PostToExecutor([this, connection, should_notify]() {
        LOGI("WebSocketConnectionListener::OnClosed");
        TerminationScope scope(manager_, connection.get(), should_notify);
        delegate_->OnClosed(connection);
      });
    }
    if (!failed && opened) {
      manager_.RetryWebSocket(dial, true);
    }
    {
      std::lock_guard lock(manager_.mutex_);
      if (!dial->retry_pending || manager_.websocket_shutting_down_ ||
          dial->cancelled) {
        manager_.websocket_dials_.erase(dial->id);
      }
    }
  }

  void OnClosed(const std::shared_ptr<WebSocketClient> &connection,
                WebSocketClient::State from) override {
    OnClosed(connection, from, /*failed=*/false);
  }

  void OnFailure(const std::shared_ptr<WebSocketClient> &connection,
                 WebSocketClient::State from, int32_t code,
                 const std::string &message) override {
    auto dial = manager_.FindWebSocketDial(connection);
    if (!dial) {
      OnClosed(connection, from, /*failed=*/false);
      return;
    }
    {
      std::lock_guard lock(manager_.mutex_);
      dial->notify_termination = dial->retry_times >= 3;
    }
    const bool opened = from == WebSocketClient::State::kOpen;
    Json::Value category;
    category["connect_type"] = opened ? "websocket" : "none";
    category["error_code"] = code;
    category["error_msg"] = message;
    if (!opened && dial->first_connect) {
      category["is_websocket_first_connect"] = "true";
      dial->first_connect = false;
    }
    manager_.ReportWebSocketEvent("OnFailure", category.toStyledString());
    bool active = false;
    bool should_notify = false;
    {
      std::lock_guard lock(manager_.mutex_);
      active = !manager_.websocket_shutting_down_ &&
               manager_.websocket_dials_.find(dial->id) !=
                   manager_.websocket_dials_.end() &&
               !dial->cancelled;
      if (active) {
        should_notify = dial->notify_termination;
      }
    }
    if (active) {
      PostToExecutor([this, connection, message, code, should_notify]() {
        LOGI("WebSocketConnectionListener::OnFailure: code="
             << code << ", info=" << message);
        TerminationScope scope(manager_, connection.get(), should_notify);
        delegate_->OnFailure(connection, message, code);
      });
      manager_.RetryWebSocket(dial, false);
    }
    OnClosed(connection, from, /*failed=*/true);
  }

  TransportManager &manager_;
  core::MessageTransceiverDelegate *delegate_;
  std::mutex callback_mutex_;
  std::condition_variable callback_cv_;
  bool detached_ = false;
  int active_callbacks_ = 0;
};

TransportManager::~TransportManager() {
  ShutdownWebSockets();
  if (websocket_listener_) {
    websocket_listener_->DetachAndWait();
  }
}

void TransportManager::Init(
    core::MessageTransceiverDelegate *delegate, TransportReportCallback report,
    std::function<void(bool)> websocket_connecting_state_changed) {
  report_ = std::move(report);
  websocket_connecting_state_changed_ =
      std::move(websocket_connecting_state_changed);
  websocket_listener_ =
      std::make_shared<WebSocketConnectionListener>(*this, delegate);
  websocket_task_ = std::make_shared<WebSocketTask>();
  if (!websocket_task_->Start()) {
    LOGE("TransportManager: failed to start shared WebSocket worker");
  }

  auto listener = std::make_shared<UsbConnectionListener>(delegate);
  listener_ = listener;
  socket_server_ = socket_server::SocketServer::CreateSocketServer(listener);
  listener->SetServer(socket_server_);
  socket_server_->Init();
}

void TransportManager::ShutdownWebSockets() {
  {
    std::lock_guard lock(mutex_);
    websocket_shutting_down_ = true;
  }
  // Stop() joins the worker (or requests shutdown if called from a worker
  // report callback) while retaining dial records for queued close callbacks.
  if (websocket_task_) {
    websocket_task_->Stop();
  }
}

uint64_t TransportManager::ConnectWebSocket(const std::string &url,
                                            const std::string &room) {
  auto dial = std::make_shared<WebSocketDial>();
  dial->client = std::make_shared<WebSocketClient>(websocket_task_, url, room);
  dial->client->SetListener(websocket_listener_.get());
  {
    std::lock_guard lock(mutex_);
    if (websocket_shutting_down_) {
      LOGW("ConnectWebSocket ignored: transport is shutting down");
      return 0;
    }
    dial->id = ++next_websocket_dial_id_;
    websocket_dials_.emplace(dial->id, dial);
    latest_websocket_dial_ = dial;
  }
  Json::Value category;
  category["url"] = url;
  category["room"] = room;
  ReportWebSocketEvent("Connect", category.toStyledString());
  if (!IsWebSocketDialActive(dial)) {
    return 0;
  }
  if (websocket_connecting_state_changed_) {
    websocket_connecting_state_changed_(true);
    if (!IsWebSocketDialActive(dial)) {
      return 0;
    }
  }
  if (!websocket_task_->Post(
          [this, dial]() { StartWebSocketAttempt(dial, false); })) {
    RejectWebSocketAttempt(dial);
    return 0;
  }
  return dial->id;
}

void TransportManager::StartWebSocketAttempt(
    const std::shared_ptr<WebSocketDial> &dial, bool reconnect) {
  std::shared_ptr<WebSocketClient> client;
  {
    std::lock_guard lock(mutex_);
    auto it = websocket_dials_.find(dial->id);
    if (websocket_shutting_down_ || it == websocket_dials_.end() ||
        dial->cancelled) {
      return;
    }
    if (reconnect) {
      dial->client = std::make_shared<WebSocketClient>(
          websocket_task_, dial->client->GetServerUrl(),
          dial->client->GetRoomId());
      dial->client->SetListener(websocket_listener_.get());
    }
    client = dial->client;
    dial->retry_pending = false;
    dial->opened_delivered = false;
    dial->notify_termination = false;
  }
  if (reconnect) {
    Json::Value category;
    category["url"] = client->GetServerUrl();
    category["room"] = client->GetRoomId();
    ReportWebSocketEvent("Reconnect", category.toStyledString());
    bool should_notify_connecting = false;
    {
      std::lock_guard lock(mutex_);
      if (websocket_shutting_down_ ||
          websocket_dials_.find(dial->id) == websocket_dials_.end() ||
          dial->cancelled) {
        return;
      }
      should_notify_connecting =
          websocket_connecting_state_changed_ && latest_websocket_dial_ == dial;
    }
    if (should_notify_connecting) {
      PostConnectingStateChanged(dial, true, true);
    }
  }
  if (!client->Connect(client->GetServerUrl())) {
    RejectWebSocketAttempt(dial, true);
  }
}

bool TransportManager::IsWebSocketDialActive(
    const std::shared_ptr<WebSocketDial> &dial) const {
  std::lock_guard lock(mutex_);
  return !websocket_shutting_down_ &&
         websocket_dials_.find(dial->id) != websocket_dials_.end() &&
         !dial->cancelled;
}

void TransportManager::RejectWebSocketAttempt(
    const std::shared_ptr<WebSocketDial> &dial, bool on_worker,
    bool erase_dial) {
  bool notify = false;
  {
    std::lock_guard lock(mutex_);
    auto it = websocket_dials_.find(dial->id);
    if (it != websocket_dials_.end()) {
      notify = !dial->cancelled && latest_websocket_dial_ == dial;
      dial->retry_pending = false;
      if (erase_dial) {
        websocket_dials_.erase(it);
      }
    }
  }
  LOGW("WebSocket connection attempt rejected: shared worker unavailable");
  if (!notify || !websocket_connecting_state_changed_) {
    return;
  }
  if (on_worker) {
    PostConnectingStateChanged(dial, false, false);
  } else {
    websocket_connecting_state_changed_(false);
  }
}

void TransportManager::PostConnectingStateChanged(
    const std::shared_ptr<WebSocketDial> &dial, bool connecting,
    bool require_in_map) {
  websocket_listener_->PostToExecutor(
      [this, dial, connecting, require_in_map]() {
        {
          std::lock_guard lock(mutex_);
          if (websocket_shutting_down_ || dial->cancelled ||
              latest_websocket_dial_ != dial ||
              (require_in_map &&
               websocket_dials_.find(dial->id) == websocket_dials_.end())) {
            return;
          }
        }
        websocket_connecting_state_changed_(connecting);
      });
}

void TransportManager::ScheduleWebSocketDialClose(
    uint64_t dial_id, const std::shared_ptr<WebSocketClient> &client) {
  client->Disconnect();
  // Close runs first: an opened client delivers its one close callback,
  // while a pre-open cancellation is removed without a callback.
  // A stopped worker rejects cleanup; keep the record until pending callbacks
  // or owner destruction instead of losing OnClosed.
  websocket_task_->Post([this, dial_id]() {
    std::lock_guard lock(mutex_);
    websocket_dials_.erase(dial_id);
  });
}

void TransportManager::CancelWebSocketDial(uint64_t dial_id) {
  std::shared_ptr<WebSocketClient> client;
  {
    std::lock_guard lock(mutex_);
    auto it = websocket_dials_.find(dial_id);
    if (it == websocket_dials_.end() || it->second->cancelled) {
      return;
    }
    it->second->cancelled = true;
    client = it->second->client;
  }
  ScheduleWebSocketDialClose(dial_id, client);
}

void TransportManager::Disconnect(
    const std::shared_ptr<core::MessageTransceiver> &connection) {
  auto dial = FindWebSocketDial(connection);
  if (dial) {
    CancelWebSocketDial(dial->id);
  } else {
    connection->Disconnect();
  }
}

void TransportManager::DisconnectAll() {
  std::vector<std::pair<uint64_t, std::shared_ptr<WebSocketClient>>> dials;
  {
    std::lock_guard lock(mutex_);
    for (const auto &entry : websocket_dials_) {
      if (!entry.second->cancelled) {
        entry.second->cancelled = true;
        dials.emplace_back(entry.first, entry.second->client);
      }
    }
  }
  for (const auto &entry : dials) {
    ScheduleWebSocketDialClose(entry.first, entry.second);
  }
  socket_server_->DisconnectAllClients();
}

void TransportManager::CancelLatestWebSocketDial(bool clear_latest) {
  uint64_t id = 0;
  {
    std::lock_guard lock(mutex_);
    if (latest_websocket_dial_) {
      id = latest_websocket_dial_->id;
      if (clear_latest) {
        latest_websocket_dial_.reset();
      }
    }
  }
  if (id != 0) {
    CancelWebSocketDial(id);
  }
}

std::shared_ptr<WebSocketClient> TransportManager::GetLatestWebSocketClient()
    const {
  std::lock_guard lock(mutex_);
  return latest_websocket_dial_ ? latest_websocket_dial_->client : nullptr;
}

std::shared_ptr<TransportManager::WebSocketDial>
TransportManager::FindWebSocketDial(
    const std::shared_ptr<core::MessageTransceiver> &connection,
    bool include_cancelled) const {
  std::lock_guard lock(mutex_);
  if (websocket_shutting_down_ && !include_cancelled) {
    return nullptr;
  }
  for (const auto &entry : websocket_dials_) {
    if (entry.second->client == connection &&
        (include_cancelled || !entry.second->cancelled)) {
      return entry.second;
    }
  }
  return nullptr;
}

bool TransportManager::ShouldNotifyWebSocketTermination(
    const std::shared_ptr<core::MessageTransceiver> &connection) const {
  std::lock_guard lock(mutex_);
  if (active_termination_client_ == connection.get()) {
    return active_termination_notify_;
  }
  for (const auto &entry : websocket_dials_) {
    if (entry.second->client == connection) {
      return entry.second->cancelled || entry.second->notify_termination;
    }
  }
  return true;
}

void TransportManager::RetryWebSocket(
    const std::shared_ptr<WebSocketDial> &dial, bool closed) {
  bool forbidden =
      closed && core::DebugRouterConfigs::GetInstance().GetConfig(
                    core::kForbidReconnectWhenClose, "false") == "true";
  {
    std::lock_guard lock(mutex_);
    auto it = websocket_dials_.find(dial->id);
    if (it == websocket_dials_.end()) {
      return;
    }
    if (websocket_shutting_down_ || forbidden || dial->cancelled ||
        dial->retry_times >= 3 || dial->client->GetServerUrl().empty() ||
        dial->client->GetRoomId().empty()) {
      return;
    }
    ++dial->retry_times;
    dial->retry_pending = true;
  }
  LOGI("try to reconnect: " << dial->retry_times);
  if (!websocket_task_->PostDelayed(
          [this, dial]() { StartWebSocketAttempt(dial, true); },
          std::chrono::milliseconds(2000))) {
    RejectWebSocketAttempt(dial, true, false);
  }
}

void TransportManager::ReportWebSocketEvent(const std::string &event,
                                            const std::string &category) {
  if (report_) {
    report_(event, category);
  }
}

}  // namespace net
}  // namespace debugrouter

#endif  // ENABLE_MESSAGE_IMPL
