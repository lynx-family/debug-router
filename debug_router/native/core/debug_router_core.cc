// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/core/debug_router_core.h"

#ifdef TESTING
#include <future>
#endif

#include "debug_router/native/base/no_destructor.h"
#include "debug_router/native/core/debug_router_message_handler.h"
#include "debug_router/native/core/debug_router_state_listener.h"
#include "debug_router/native/core/debug_session_handler.h"
#include "debug_router/native/core/native_target.h"
#include "debug_router/native/core/util.h"
#include "debug_router/native/log/logging.h"
#include "debug_router/native/processor/message_handler.h"
#include "debug_router/native/processor/processor.h"
#include "debug_router/native/socket/socket_server_type.h"
#include "debug_router/native/thread/debug_router_executor.h"
#include "json/value.h"

namespace debugrouter {

namespace core {
namespace {
using SessionMap = std::unordered_map<int32_t, SessionRoute>;

template <typename Handler>
std::vector<std::shared_ptr<Handler>> SnapshotHandlers(
    const std::unordered_map<int, std::shared_ptr<Handler>>& handlers) {
  std::vector<std::shared_ptr<Handler>> snapshot;
  snapshot.reserve(handlers.size());
  for (const auto& entry : handlers) {
    snapshot.push_back(entry.second);
  }
  return snapshot;
}

int32_t FindSessionId(const SessionMap& sessions,
                      const MessageTransceiverPtr& source, int32_t target_id) {
  for (const auto& [session_id, route] : sessions) {
    if (route.connection == source && route.target_id == target_id) {
      return session_id;
    }
  }
  return -1;
}

template <typename Predicate>
SessionMap ExtractSessions(SessionMap& sessions, Predicate matches) {
  SessionMap removed;
  for (auto it = sessions.begin(); it != sessions.end();) {
    if (matches(it->second)) {
      removed.insert(sessions.extract(it++));
    } else {
      ++it;
    }
  }
  return removed;
}

std::string GetConnectionStateMsg(ConnectionState state) {
  if (state == CONNECTED) {
    return "{\"id\":-1,\"method\":\"DebugRouter.State\","
           "\"params\":{\"ConnectState\":1}}\n";
  } else if (state == DISCONNECTED) {
    return "{\"id\":-1,\"method\":\"DebugRouter.State\","
           "\"params\":{\"ConnectState\":0}}\n";
  } else {
    return "";
  }
}

void NotifySessionDestroyed(std::shared_ptr<DebugSessionHandler> handler,
                            const SessionMap& removed) {
  if (!handler) {
    return;
  }
  for (const auto& [session_id, route] : removed) {
    handler->OnDestroySession(session_id);
  }
}
}  // namespace

// Legacy handler callbacks do not yet receive the source connection.
// intermediate state, need to be deleted after connection is refactored
class MessageHandlerCore : public processor::MessageHandler {
 public:
  MessageHandlerCore() {}

  std::unordered_map<std::string, std::string> GetClientInfo() override {
    auto& core = DebugRouterCore::GetInstance();
    std::lock_guard lock(core.registry_mutex_);
    return core.app_info_;
  }

  void OnConnectionInitialized(const MessageTransceiverPtr& source) override {
    DebugRouterCore::GetInstance().SetupGlobalSession(source);
  }

  processor::CreateSessionResult CreateSession(
      const MessageTransceiverPtr& source, int32_t target_id) override {
    return DebugRouterCore::GetInstance().CreateSession(source, target_id);
  }

  void DestroySession(const MessageTransceiverPtr& source,
                      int32_t session_id) override {
    DebugRouterCore::GetInstance().DestroySession(source, session_id);
  }

  void OnSessionMessage(const MessageTransceiverPtr& source,
                        const std::string& type, int32_t session_id,
                        const std::string& message) override {
    DebugRouterCore::GetInstance().DispatchSessionMessage(source, type,
                                                          session_id, message);
  }

  void OnLegacyCDPMessage(const MessageTransceiverPtr& source,
                          int32_t target_id,
                          const std::string& message) override {
    DebugRouterCore::GetInstance().DispatchLegacyCDPMessage(source, target_id,
                                                            message);
  }

  std::unordered_map<int, std::string> GetTargetList() override {
    std::vector<std::pair<int32_t, std::shared_ptr<NativeTarget>>> targets;
    auto& core = DebugRouterCore::GetInstance();
    {
      std::lock_guard lock(core.registry_mutex_);
      targets.reserve(core.active_targets_.size());
      for (const auto& target : core.active_targets_) {
        targets.push_back(target);
      }
    }

    std::unordered_map<int, std::string> target_list;
    for (const auto& target : targets) {
      Json::Value target_info;
      target_info["type"] = target.second->GetType();
      target_info["url"] = target.second->GetUrl();
      target_list[target.first] = target_info.toStyledString();
    }
    return target_list;
  }

  std::string HandleAppAction(const std::string& method,
                              const std::string& params) override {
    std::shared_ptr<DebugRouterMessageHandler> handler;
    {
      auto& core = DebugRouterCore::GetInstance();
      std::lock_guard lock(core.registry_mutex_);
      auto it = core.message_handlers_.find(method);
      if (it != core.message_handlers_.end()) {
        handler = it->second;
      }
    }
    if (handler) {
      return handler->Handle(params);
    } else {
      LOGW("DebugRouterCore: handler not found, method=" << method);
      return "{\"code\":-2,\"message\":\"not implemented\"}";
    }
  }

  void OnMessage(const MessageTransceiverPtr& source, const std::string& type,
                 int target_id, const std::string& message) override {
    auto& core = DebugRouterCore::GetInstance();
    if (target_id < 0) {
      if (target_id == protocol::kGlobalTargetId) {
        core.DispatchGlobalSessionMessage(source, type, message);
      }
      core.DispatchGlobalMessage(type, message);
      return;
    }

    std::vector<std::shared_ptr<DebugRouterTargetHandler>> handlers;
    std::shared_ptr<core::NativeTarget> target;
    {
      std::lock_guard lock(core.registry_mutex_);
      auto it = core.active_targets_.find(target_id);
      if (it == core.active_targets_.end()) {
        return;
      }
      target = it->second;
      handlers = SnapshotHandlers(core.target_handler_map_);
    }
    for (const auto& handler : handlers) {
      handler->OnMessage(message, type, target_id);
    }
    target->OnMessage(message, type);
  }

  void OpenCard(const std::string& url) override {
    std::vector<std::shared_ptr<DebugRouterGlobalHandler>> handlers;
    {
      auto& core = DebugRouterCore::GetInstance();
      std::lock_guard lock(core.registry_mutex_);
      handlers = SnapshotHandlers(core.global_handler_map_);
    }
    for (const auto& handler : handlers) {
      handler->OpenCard(url);
    }
  }

  void ChangeRoomServer(const std::string& url,
                        const std::string& room) override {
    DebugRouterCore::GetInstance().Connect(url, room);
  }

  void ReportError(const std::string& error) override {}
};

DebugRouterCore& DebugRouterCore::GetInstance() {
  static base::NoDestructor<DebugRouterCore> instance;
  return *instance;
}

DebugRouterCore::DebugRouterCore()
    : message_handler_(std::make_unique<MessageHandlerCore>()) {
  transport_manager_.Init(
      this, [this](const std::string& event, const std::string& category) {
        Report(event, category, "", "");
      });
  thread::DebugRouterExecutor::GetInstance().Start();
}

void DebugRouterCore::SetReportDelegate(
    std::unique_ptr<report::DebugRouterNativeReport> report) {
  std::shared_ptr<report::DebugRouterNativeReport> replacement(
      std::move(report));
  std::lock_guard lock(registry_mutex_);
  report_.swap(replacement);
}

void DebugRouterCore::Connect(const std::string& url, const std::string& room) {
  PostConnect(url, room);
}

void DebugRouterCore::ConnectAsync(const std::string& url,
                                   const std::string& room) {
  PostConnect(url, room, /*run_now=*/false);
}

void DebugRouterCore::PostConnect(const std::string& url,
                                  const std::string& room, bool run_now) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this, url, room]() { transport_manager_.ConnectWebSocket(url, room); },
      run_now);
}

bool DebugRouterCore::HasActiveConnection() const {
  return active_connection_count_.load(std::memory_order_acquire) > 0;
}

void DebugRouterCore::FlushTargetListToAllConnections() {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this]() { FlushTargetListOnExecutor(); });
}

void DebugRouterCore::FlushTargetListOnExecutor() {
  for (const auto& entry : connections_) {
    entry.second->FlushTargetList();
  }
}

ConnectionState DebugRouterCore::GetConnectionState() {
  if (HasActiveConnection()) {
    return CONNECTED;
  }
  if (transport_manager_.HasActiveWebSocketDial()) {
    return CONNECTING;
  }
  return DISCONNECTED;
}

void DebugRouterCore::Disconnect() {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this]() { transport_manager_.DisconnectAll(); });
}

void DebugRouterCore::DisconnectAsync() {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this]() { transport_manager_.DisconnectAll(); }, /*run_now=*/false);
}

bool DebugRouterCore::RemoveConnection(
    const MessageTransceiverPtr& transceiver) {
  if (connections_.erase(transceiver) == 0) {
    return false;
  }
  active_connection_count_.store(connections_.size(),
                                 std::memory_order_release);
  const bool became_disconnected = connections_.empty();
  const auto removed =
      ExtractSessions(sessions_, [&](const SessionRoute& route) {
        return route.connection == transceiver;
      });
  NotifySessionDestroyed(debug_session_handler_, removed);
  if (became_disconnected) {
    NotifyConnectStateByMessage(DISCONNECTED);
  }
  return true;
}

void DebugRouterCore::Send(const std::string& message) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this, message]() { SendOnExecutor(message); });
}

void DebugRouterCore::SendAsync(const std::string& message) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this, message]() { SendOnExecutor(message); }, /*run_now=*/false);
}

void DebugRouterCore::SendOnExecutor(const std::string& message) {
  for (const auto& entry : connections_) {
    entry.first->Send(message);
  }
}

void DebugRouterCore::SendData(const std::string& data, const std::string& type,
                               int32_t target_id, int32_t mark,
                               bool is_object) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [=]() { SendDataOnExecutor(data, type, target_id, mark, is_object); });
}

void DebugRouterCore::SendDataAsync(const std::string& data,
                                    const std::string& type, int32_t target_id,
                                    int32_t mark, bool is_object) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [=]() { SendDataOnExecutor(data, type, target_id, mark, is_object); },
      /*run_now=*/false);
}

void DebugRouterCore::SendDataOnExecutor(const std::string& data,
                                         const std::string& type,
                                         int32_t target_id, int32_t mark,
                                         bool is_object) {
  if (target_id > 0) {
    std::lock_guard lock(registry_mutex_);
    if (active_targets_.count(target_id) == 0) {
      return;
    }
  }
  for (const auto& [connection, processor] : connections_) {
    if (target_id > 0 && type != protocol::kRemoteDebugProtocolBodyData4CDP &&
        processor->IsSessionProtocol()) {
      connection->Send(
          processor->WrapTargetMessage(type, target_id, data, is_object));
    } else {
      connection->Send(processor->WrapLegacyCustomizedMessage(
          type, target_id, data, mark, is_object));
    }
  }
}

void DebugRouterCore::SendSessionDataAsync(int32_t session_id,
                                           const std::string& type,
                                           const std::string& data,
                                           bool is_object) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [=]() { SendSessionDataOnExecutor(session_id, type, data, is_object); },
      /*run_now=*/false);
}

void DebugRouterCore::SendSessionDataOnExecutor(int32_t session_id,
                                                const std::string& type,
                                                const std::string& data,
                                                bool is_object) {
  auto it = sessions_.find(session_id);
  if (it == sessions_.end()) {
    return;
  }
  const auto connection = it->second.connection;
  auto conn_it = connections_.find(connection);
  if (conn_it == connections_.end()) {
    return;
  }
  const auto& processor = conn_it->second;
  if (!processor->IsSessionProtocol()) {
    connection->Send(processor->WrapLegacyCustomizedMessage(
        type, it->second.target_id, data, -1, is_object));
  } else if (it->second.target_id == protocol::kGlobalTargetId) {
    connection->Send(processor->WrapTargetMessage(
        type, protocol::kGlobalTargetId, data, is_object));
  } else {
    connection->Send(
        processor->WrapSessionMessage(type, session_id, data, is_object));
  }
}

int32_t DebugRouterCore::Plug(
    const std::shared_ptr<core::NativeTarget>& target) {
  std::unique_lock lock(registry_mutex_);
  const int32_t target_id = ++max_target_id_;
  const bool is_active = enable_all_targets_.load(std::memory_order_relaxed);
  if (is_active) {
    active_targets_[target_id] = target;
  } else {
    inactive_targets_[target_id] = target;
  }
  const auto handlers = SnapshotHandlers(target_handler_map_);
  lock.unlock();

  LOGI("plug target: " << target_id);
  if (is_active) {
    FlushTargetListToAllConnections();
  }
  NotifyConnectStateByMessage(GetConnectionState());
  for (const auto& handler : handlers) {
    handler->OnTargetCreate(target_id, target->GetUrl());
  }
  return target_id;
}

int32_t DebugRouterCore::GetUSBPort() {
  return transport_manager_.GetTcpListeningPort();
}

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
bool DebugRouterCore::SetUSBStartPort(int32_t start_port) {
  if (start_port <= 0 ||
      start_port > UINT16_MAX - socket_server::kTryPortCount + 1) {
    LOGW("SetUSBStartPort ignored invalid start port: " << start_port);
    return false;
  }
  LOGI("SetUSBStartPort: " << start_port);
  if (!transport_manager_.HasTcpServer()) {
    LOGW("SetUSBStartPort ignored because usb server is unavailable.");
    return false;
  }
  if (server_running_.load(std::memory_order_relaxed)) {
    thread::DebugRouterExecutor::GetInstance().Post([this, start_port]() {
      const bool should_run = ShouldServerRun();
      transport_manager_.RestartTcpServerWithStartPort(start_port, should_run);
    });
  } else {
    transport_manager_.SetTcpStartPort(start_port);
  }
  return true;
}
#endif

void DebugRouterCore::Pull(int32_t target_id) {
  if (target_id == protocol::kGlobalTargetId) {
    return;
  }
  LOGI("pull target: " << target_id);
  std::vector<std::shared_ptr<DebugRouterTargetHandler>> handlers;
  decltype(active_targets_)::node_type removed;
  bool was_active;
  {
    std::lock_guard lock(registry_mutex_);
    handlers = SnapshotHandlers(target_handler_map_);
    removed = active_targets_.extract(target_id);
    was_active = !removed.empty();
    if (!was_active) {
      removed = inactive_targets_.extract(target_id);
    }
  }

  thread::DebugRouterExecutor::GetInstance().Post(
      [this, target_id, was_active]() {
        const auto sessions =
            ExtractSessions(sessions_, [target_id](const SessionRoute& route) {
              return route.target_id == target_id;
            });
        for (const auto& [session_id, route] : sessions) {
          auto it = connections_.find(route.connection);
          if (it != connections_.end() && it->second->IsSessionProtocol()) {
            const auto processor = it->second;
            processor->SendSessionDestroyed(session_id);
          }
        }
        if (was_active) {
          FlushTargetListOnExecutor();
        }
        NotifySessionDestroyed(debug_session_handler_, sessions);
      });
  for (const auto& handler : handlers) {
    handler->OnTargetDestroy(target_id);
  }
}

void DebugRouterCore::SetDebugSessionHandler(
    const std::shared_ptr<DebugSessionHandler>& handler) {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this, handler]() { SetDebugSessionHandlerOnExecutor(handler); },
      /*run_now=*/false);
}

void DebugRouterCore::SetDebugSessionHandlerOnExecutor(
    const std::shared_ptr<DebugSessionHandler>& handler) {
  if (!handler || debug_session_handler_) {
    LOGW("SetDebugSessionHandler ignored.");
    return;
  }
  debug_session_handler_ = handler;
  for (const auto& [conn, processor] : connections_) {
    if (processor->IsInitialized()) {
      SetupGlobalSession(conn);
    }
  }
}

void DebugRouterCore::SetupGlobalSession(const MessageTransceiverPtr& source) {
  const auto handler = debug_session_handler_;
  if (!handler ||
      FindSessionId(sessions_, source, protocol::kGlobalTargetId) > 0) {
    return;
  }
  const int32_t session_id = next_session_id_++;
  if (handler->OnCreateSession(protocol::kGlobalTargetId, session_id)) {
    sessions_[session_id] = {source, protocol::kGlobalTargetId};
  }
}

void DebugRouterCore::DispatchGlobalSessionMessage(
    const MessageTransceiverPtr& source, const std::string& type,
    const std::string& message) {
  const int32_t session_id =
      FindSessionId(sessions_, source, protocol::kGlobalTargetId);
  if (session_id <= 0) {
    return;
  }
  if (const auto handler = debug_session_handler_) {
    handler->OnMessage(session_id, type, message);
  }
}

processor::CreateSessionResult DebugRouterCore::CreateSession(
    const MessageTransceiverPtr& source, int32_t target_id) {
  if (target_id == protocol::kGlobalTargetId) {
    return {-1, -1, "global target does not support explicit session"};
  }
  {
    std::lock_guard lock(registry_mutex_);
    if (active_targets_.count(target_id) == 0) {
      if (inactive_targets_.count(target_id) == 0) {
        return {-1, -1, "target not found"};
      }
      return {-1, -1, "target not active"};
    }
  }
  const auto handler = debug_session_handler_;
  if (!handler) {
    return {-1, -1, "session handler not registered"};
  }
  const int32_t session_id = next_session_id_++;
  if (!handler->OnCreateSession(target_id, session_id)) {
    return {-1, -1, "create session rejected"};
  }
  bool target_active = false;
  {
    std::lock_guard lock(registry_mutex_);
    target_active = active_targets_.count(target_id) > 0;
  }
  if (target_active) {
    sessions_[session_id] = {source, target_id};
    return {session_id, std::nullopt, std::nullopt};
  }
  handler->OnDestroySession(session_id);
  return {-1, -1, "target closed"};
}

// Legacy protocol identifies CDP traffic only by target_id (in wire
// session_id), so each legacy connection has at most one compat session per
// target: lazily created on the first CDP message and reused until target Pull
// or disconnect.
void DebugRouterCore::DispatchLegacyCDPMessage(
    const MessageTransceiverPtr& source, int32_t target_id,
    const std::string& message) {
  const int32_t existing_session_id =
      FindSessionId(sessions_, source, target_id);
  const int32_t session_id = existing_session_id > 0
                                 ? existing_session_id
                                 : CreateSession(source, target_id).session_id;
  if (session_id > 0 && debug_session_handler_) {
    debug_session_handler_->OnMessage(
        session_id, protocol::kRemoteDebugProtocolBodyData4CDP, message);
  }
}

void DebugRouterCore::DispatchSessionMessage(
    const MessageTransceiverPtr& source, const std::string& type,
    int32_t session_id, const std::string& message) {
  auto it = sessions_.find(session_id);
  if (it == sessions_.end() || it->second.connection != source) {
    LOGW("Dropping message for unknown session on this connection: "
         << session_id);
    return;
  }
  if (const auto handler = debug_session_handler_) {
    handler->OnMessage(session_id, type, message);
  }
}

void DebugRouterCore::DestroySession(const MessageTransceiverPtr& source,
                                     int32_t session_id) {
  auto it = sessions_.find(session_id);
  if (it == sessions_.end() || it->second.connection != source ||
      it->second.target_id == protocol::kGlobalTargetId) {
    LOGW("Ignoring destroy for unknown session on this connection: "
         << session_id);
    return;
  }
  sessions_.erase(it);
  const auto processor = connections_.find(source)->second;
  processor->SendSessionDestroyed(session_id);
  if (const auto handler = debug_session_handler_) {
    handler->OnDestroySession(session_id);
  }
}

void DebugRouterCore::Report(const std::string& eventName,
                             const std::string& category,
                             const std::string& metric,
                             const std::string& extra) {
  std::shared_ptr<report::DebugRouterNativeReport> report;
  {
    std::lock_guard lock(registry_mutex_);
    report = report_;
  }
  if (report) {
    report->report(eventName, category, metric, extra);
  }
}

void DebugRouterCore::OnOpen(const MessageTransceiverPtr& transceiver) {
  if (connections_.count(transceiver) > 0) {
    return;
  }
  connections_[transceiver] = std::make_shared<processor::Processor>(
      transceiver, message_handler_.get());
  active_connection_count_.store(connections_.size(),
                                 std::memory_order_release);
  if (connections_.size() == 1) {
    NotifyConnectStateByMessage(CONNECTED);
  }
  LOGI("DebugRouterCore: onOpen.");
  const ConnectionType connect_type = transceiver->GetType();
  if (connect_type == ConnectionType::kUsb) {
    Json::Value catagaryJson;
    catagaryJson["connect_type"] = "usb";
    std::string catagary = catagaryJson.toStyledString();
    Report("OnOpen", catagary, "", "");
  }

  std::vector<std::shared_ptr<DebugRouterStateListener>> listeners;
  {
    std::lock_guard lock(registry_mutex_);
    listeners = state_listeners_;
  }

  for (const auto& listener : listeners) {
    listener->OnOpen(connect_type);
  }
}

void DebugRouterCore::OnClosed(const MessageTransceiverPtr& transceiver) {
  if (!RemoveConnection(transceiver)) {
    return;
  }
  LOGI("DebugRouterCore: onClosed.");
  if (transceiver->GetType() == ConnectionType::kUsb ||
      transport_manager_.ShouldNotifyWebSocketTermination(transceiver)) {
    std::vector<std::shared_ptr<DebugRouterStateListener>> listeners;
    {
      std::lock_guard lock(registry_mutex_);
      listeners = state_listeners_;
    }

    for (const auto& listener : listeners) {
      listener->OnClose(-1, "unknown reason");
    }
  }
}

void DebugRouterCore::OnFailure(const MessageTransceiverPtr& transceiver,
                                const std::string& error_message,
                                int error_code) {
  const bool removed = RemoveConnection(transceiver);
  LOGI("DebugRouterCore: onFailure. errorcode: " << error_code);
  const ConnectionType connect_type = transceiver->GetType();
  if (connect_type == ConnectionType::kUsb) {
    if (!removed) {
      return;
    }
    Json::Value catagaryJson;
    catagaryJson["connect_type"] = "usb";
    catagaryJson["error_code"] = error_code;
    catagaryJson["error_msg"] = error_message;
    std::string catagary = catagaryJson.toStyledString();
    Report("OnFailure", catagary, "", "");
  }
  if (connect_type == ConnectionType::kUsb ||
      transport_manager_.ShouldNotifyWebSocketTermination(transceiver)) {
    std::vector<std::shared_ptr<DebugRouterStateListener>> listeners;
    {
      std::lock_guard lock(registry_mutex_);
      listeners = state_listeners_;
    }

    for (const auto& listener : listeners) {
      // TODO(zhoumingsong.smile): add more details
      listener->OnError(error_message);
    }
  }
}

void DebugRouterCore::OnMessage(const std::string& message,
                                const MessageTransceiverPtr& transceiver) {
  // Keep the processor alive while Process() invokes application callbacks.
  auto it = connections_.find(transceiver);
  if (it == connections_.end()) {
    return;
  }
  const auto processor = it->second;
  processor->Process(message);

  std::vector<std::shared_ptr<DebugRouterStateListener>> listeners;
  {
    std::lock_guard lock(registry_mutex_);
    listeners = state_listeners_;
  }

  for (const auto& listener : listeners) {
    listener->OnMessage(message);
  }
}

#ifdef TESTING
size_t DebugRouterCore::SessionCountForTest() const {
  std::promise<size_t> count;
  auto result = count.get_future();
  thread::DebugRouterExecutor::GetInstance().Post(
      [this, &count]() { count.set_value(sessions_.size()); });
  return result.get();
}

void DebugRouterCore::ProcessMessageForTest(const MessageTransceiverPtr& source,
                                            const std::string& message) {
  processor::Processor(source, message_handler_.get()).Process(message);
}
#endif

DebugRouterCore::~DebugRouterCore() { transport_manager_.ShutdownWebSockets(); }

int DebugRouterCore::AddGlobalHandler(DebugRouterGlobalHandler* handler) {
  return AddGlobalHandler(std::shared_ptr<DebugRouterGlobalHandler>(
      handler, [](DebugRouterGlobalHandler*) {}));
}

int DebugRouterCore::AddGlobalHandler(
    const std::shared_ptr<DebugRouterGlobalHandler>& handler) {
  if (!handler) {
    return -1;
  }
  std::lock_guard lock(registry_mutex_);
  for (const auto& key : global_handler_map_) {
    if (key.second.get() == handler.get()) {
      return key.first;
    }
  }
  int handler_id = handler_count_++;
  global_handler_map_[handler_id] = handler;
  return handler_id;
}

bool DebugRouterCore::RemoveGlobalHandler(int handler_id) {
  std::shared_ptr<DebugRouterGlobalHandler> removed_handler;
  {
    std::lock_guard lock(registry_mutex_);
    auto it = global_handler_map_.find(handler_id);
    if (it == global_handler_map_.end()) {
      return false;
    }
    removed_handler = std::move(it->second);
    global_handler_map_.erase(it);
  }
  return true;
}

void DebugRouterCore::AddMessageHandler(DebugRouterMessageHandler* handler) {
  AddMessageHandler(std::shared_ptr<DebugRouterMessageHandler>(
      handler, [](DebugRouterMessageHandler*) {}));
}

void DebugRouterCore::AddMessageHandler(
    const std::shared_ptr<DebugRouterMessageHandler>& handler) {
  if (!handler) {
    return;
  }
  std::string handler_name = handler->GetName();
  std::shared_ptr<DebugRouterMessageHandler> replaced_handler;
  {
    std::lock_guard lock(registry_mutex_);
    auto it = message_handlers_.find(handler_name);
    if (it != message_handlers_.end()) {
      replaced_handler = std::move(it->second);
      it->second = handler;
    } else {
      message_handlers_.emplace(handler_name, handler);
    }
  }
  if (replaced_handler) {
    LOGW("DebugRouterCore: " << handler_name << " handler has been override.");
  }
}

bool DebugRouterCore::RemoveMessageHandler(const std::string& handler_name) {
  std::shared_ptr<DebugRouterMessageHandler> removed_handler;
  {
    std::lock_guard lock(registry_mutex_);
    auto it = message_handlers_.find(handler_name);
    if (it == message_handlers_.end()) {
      return false;
    }
    removed_handler = std::move(it->second);
    message_handlers_.erase(it);
  }
  return true;
}

int DebugRouterCore::AddTargetHandler(DebugRouterTargetHandler* handler) {
  return AddTargetHandler(std::shared_ptr<DebugRouterTargetHandler>(
      handler, [](DebugRouterTargetHandler*) {}));
}

int DebugRouterCore::AddTargetHandler(
    const std::shared_ptr<DebugRouterTargetHandler>& handler) {
  if (!handler) {
    return -1;
  }
  std::lock_guard lock(registry_mutex_);
  for (const auto& key : target_handler_map_) {
    if (key.second.get() == handler.get()) {
      return key.first;
    }
  }
  int handler_id = handler_count_++;
  target_handler_map_[handler_id] = handler;
  return handler_id;
}

bool DebugRouterCore::RemoveTargetHandler(int handler_id) {
  std::shared_ptr<DebugRouterTargetHandler> removed_handler;
  {
    std::lock_guard lock(registry_mutex_);
    auto it = target_handler_map_.find(handler_id);
    if (it == target_handler_map_.end()) {
      return false;
    }
    removed_handler = std::move(it->second);
    target_handler_map_.erase(it);
  }
  return true;
}

bool DebugRouterCore::IsValidSchema(const std::string& schema) {
  return schema.find("remote_debug_lynx") != std::string::npos;
}

std::string DebugRouterCore::GetRoomId() {
  return transport_manager_.GetLatestWebSocketRoomId();
}

std::string DebugRouterCore::GetServerUrl() {
  return transport_manager_.GetLatestWebSocketServerUrl();
}

bool DebugRouterCore::HandleSchema(const std::string& encode_schema) {
  std::string url, room;
  std::string schema = util::decodeURIComponent(encode_schema);
  Json::Value catagaryJson;
  catagaryJson["schema"] = schema;
  std::string catagary = catagaryJson.toStyledString();
  Report("HandleSchema", catagary, "", "");
  size_t query_index = schema.find('?');
  if (query_index == std::string::npos) {
    catagaryJson["attribution"] = "User Incorrect Useage";
    catagary = catagaryJson.toStyledString();
    Report("InvalidSchema", catagary, "", "");
    LOGE("Invalid schema:" << schema);
    return false;
  }
  std::string path = schema.substr(0, query_index);
  size_t cmd_index = path.find_last_of('/');
  if (cmd_index == std::string::npos) {
    catagaryJson["attribution"] = "User Incorrect Useage";
    catagary = catagaryJson.toStyledString();
    Report("InvalidSchema", catagary, "", "");
    LOGE("Invalid schema:" << schema);
    return false;
  }
  std::string cmd = path.substr(cmd_index + 1, path.size() - cmd_index - 1);
  if (!cmd.compare("enable")) {
    std::string query =
        schema.substr(query_index + 1, schema.size() - query_index - 1);
    bool break_flag = true;
    while (break_flag) {
      size_t param_index = query.find('&');
      if (param_index == std::string::npos) {
        param_index = query.find('#');
        if (param_index == std::string::npos) {
          param_index = query.size();
        } else {
          param_index = 0;
        }
        break_flag = false;
      }

      std::string param = query.substr(0, param_index);
      size_t key_index = param.find('=');
      if (key_index != std::string::npos) {
        std::string key = param.substr(0, key_index);
        std::string value =
            param.substr(key_index + 1, param.size() - key_index - 1);
        if (!key.compare("url")) {
          url = std::move(value);
        } else if (!key.compare("room")) {
          room = std::move(value);
        }
      }
      if (param_index + 1 < query.size()) {
        query = query.substr(param_index + 1, query.size() - param_index - 1);
      }
    }

    if (url.empty()) {
      catagaryJson["attribution"] = "User Incorrect Useage";
      catagary = catagaryJson.toStyledString();
      Report("InvalidSchema", catagary, "", "");
      LOGE("invalid schema" << schema);
      return false;
    }
    ConnectAsync(url, room);
    return true;
  } else if (!cmd.compare("disable")) {
    DisconnectAsync();
    return true;
  } else {
    catagaryJson["attribution"] = "User Incorrect Useage";
    catagary = catagaryJson.toStyledString();
    Report("InvalidSchema", catagary, "", "");
    return false;
  }
}

void DebugRouterCore::AddStateListener(
    const std::shared_ptr<DebugRouterStateListener>& listener) {
  if (listener == nullptr) {
    return;
  }
  std::lock_guard lock(registry_mutex_);
  state_listeners_.push_back(listener);
}

bool DebugRouterCore::IsConnected() { return HasActiveConnection(); }

void DebugRouterCore::SetAppInfo(
    const std::unordered_map<std::string, std::string>& app_info) {
  std::lock_guard lock(registry_mutex_);
  for (auto it = app_info.begin(); it != app_info.end(); ++it) {
    app_info_[it->first] = it->second;
  }
}

void DebugRouterCore::SetAppInfo(const std::string& key,
                                 const std::string& value) {
  std::lock_guard lock(registry_mutex_);
  app_info_[key] = value;
}

std::string DebugRouterCore::GetAppInfoByKey(const std::string& key) {
  std::lock_guard lock(registry_mutex_);
  auto it = app_info_.find(key);
  if (it != app_info_.end()) {
    return it->second;
  }
  return "";
}

void DebugRouterCore::NotifyConnectStateByMessage(ConnectionState state) {
  std::string state_msg = GetConnectionStateMsg(state);
  if (state_msg.empty()) {
    return;
  }
  DispatchGlobalMessage("DebugRouter", state_msg);
}

void DebugRouterCore::DispatchGlobalMessage(const std::string& type,
                                            const std::string& message) {
  std::vector<std::shared_ptr<DebugRouterGlobalHandler>> handlers;
  {
    std::lock_guard lock(registry_mutex_);
    handlers = SnapshotHandlers(global_handler_map_);
  }
  for (const auto& handler : handlers) {
    handler->OnMessage(message, type);
  }
}

bool DebugRouterCore::ShouldServerRun() const {
  return enable_all_targets_.load(std::memory_order_relaxed) ||
         debug_channel_enabled_.load(std::memory_order_relaxed);
}

void DebugRouterCore::UpdateServerState() {
  thread::DebugRouterExecutor::GetInstance().Post(
      [this]() {
        const bool should_run = ShouldServerRun();
        if (server_running_.exchange(should_run, std::memory_order_relaxed) !=
            should_run) {
          if (should_run) {
            transport_manager_.StartTcpServer();
          } else {
            transport_manager_.StopTcpServer();
          }
        }
      },
      /*run_now=*/false);
}

void DebugRouterCore::EnableAllTargets() {
  {
    std::lock_guard lock(registry_mutex_);
    if (enable_all_targets_.load(std::memory_order_relaxed)) {
      return;
    }
    enable_all_targets_.store(true, std::memory_order_relaxed);
    // Extract nodes to avoid the unordered_map::merge() bug in libstdc++ 7.5
    // when _GLIBCXX_DEBUG is enabled.
    for (auto it = inactive_targets_.begin(); it != inactive_targets_.end();) {
      auto current = it++;
      if (active_targets_.count(current->first) == 0) {
        active_targets_.insert(inactive_targets_.extract(current));
      }
    }
  }
  LOGI("enableAllTargets");
  // Preserve prior behavior: intentionally do not flush the target list here.
  UpdateServerState();
}

void DebugRouterCore::EnableSingleTarget(int32_t target_id) {
  // If all targets are enabled, there is no need to enable a single target.
  if (enable_all_targets_.load(std::memory_order_relaxed)) {
    return;
  }
  if (target_id <= 0) {
    LOGW("enableSingleTarget ignored invalid target id: " << target_id);
    return;
  }
  LOGI("enableSingleTarget: " << target_id);
  bool newly_enabled = false;
  {
    std::lock_guard lock(registry_mutex_);
    if (!enable_all_targets_.load(std::memory_order_relaxed)) {
      auto node = inactive_targets_.extract(target_id);
      if (node) {
        active_targets_.insert(std::move(node));
        newly_enabled = true;
      }
    }
  }
  // Visibility only flips here in single-target mode: Plug()'s flush runs
  // before enable and GetTargetList() filters out not-yet-enabled ids.
  // Push the list when connected, mirroring Pull()'s flush on removal.
  if (newly_enabled) {
    FlushTargetListToAllConnections();
  }
}

void DebugRouterCore::EnableDebugChannel() {
  if (debug_channel_enabled_.exchange(true, std::memory_order_relaxed)) {
    return;
  }
  LOGI("EnableDebugChannel");
  UpdateServerState();
}

void DebugRouterCore::DisableDebugChannel() {
  if (!debug_channel_enabled_.exchange(false, std::memory_order_relaxed)) {
    return;
  }
  LOGI("DisableDebugChannel");
  UpdateServerState();
}

bool DebugRouterCore::IsDebugChannelEnabled() {
  return debug_channel_enabled_.load(std::memory_order_relaxed);
}

}  // namespace core
}  // namespace debugrouter
