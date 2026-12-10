// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_CORE_H_
#define DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_CORE_H_

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "debug_router/native/core/debug_router_global_handler.h"
#include "debug_router/native/core/debug_router_message_handler.h"
#include "debug_router/native/core/debug_router_state_listener.h"
#include "debug_router/native/core/debug_router_target_handler.h"
#include "debug_router/native/core/debug_session_handler.h"
#include "debug_router/native/core/message_transceiver.h"
#include "debug_router/native/core/native_target.h"
#include "debug_router/native/net/transport_manager.h"
#include "debug_router/native/report/debug_router_native_report.h"

namespace debugrouter {
namespace thread {
class DebugRouterExecutor;
}
namespace processor {
struct CreateSessionResult;
class MessageHandler;
class Processor;
}  // namespace processor

namespace core {

#ifdef TESTING
class DebugRouterCoreConcurrencyTest;
#endif

typedef enum { DISCONNECTED = -1, CONNECTING, CONNECTED } ConnectionState;
class DebugRouterCore : public MessageTransceiverDelegate {
 public:
  friend class MessageHandlerCore;
#ifdef TESTING
  friend class DebugRouterCoreConcurrencyTest;
#endif

  static DebugRouterCore &GetInstance();
  DebugRouterCore();

  // Transport callbacks run on DebugRouterExecutor.
  virtual void OnOpen(const MessageTransceiverPtr &transceiver) override;
  virtual void OnClosed(const MessageTransceiverPtr &transceiver) override;
  virtual void OnFailure(const MessageTransceiverPtr &transceiver,
                         const std::string &error_message,
                         int error_code) override;
  virtual void OnMessage(const std::string &message,
                         const MessageTransceiverPtr &transceiver) override;

#ifdef TESTING
  void ProcessMessageForTest(const MessageTransceiverPtr &source,
                             const std::string &message);
  size_t SessionCountForTest() const;
#endif

  void Connect(const std::string &url, const std::string &room);
  void ConnectAsync(const std::string &url, const std::string &room);

  // May execute synchronously when called on DebugRouter's executor thread. Do
  // not call from DebugSessionHandler::OnCreateSession(); use
  // DisconnectAsync() instead.
  void Disconnect();
  void DisconnectAsync();

  // Sends a fully wrapped protocol message without applying target filtering.
  // Callers that send target-bound Customized payloads must use SendData /
  // SendDataAsync so active-target filtering is enforced centrally.
  void Send(const std::string &message);

  // Async variant of Send(). This is also a raw bypass and does not apply
  // target filtering.
  void SendAsync(const std::string &message);

  // Deprecated: broadcasts target-bound Customized payloads to all connections
  // (with active-target filtering for target_id > 0). Prefer
  // SendSessionDataAsync() for session-scoped replies.
  void SendData(const std::string &data, const std::string &type,
                int32_t target_id, int32_t mark, bool is_object);

  // Deprecated: async variant of SendData(). Prefer SendSessionDataAsync() for
  // session-scoped replies.
  void SendDataAsync(const std::string &data, const std::string &type,
                     int32_t target_id, int32_t mark, bool is_object);

  void SendSessionDataAsync(int32_t session_id, const std::string &type,
                            const std::string &data, bool is_object = false);

  // Must not be called synchronously from DebugRouterTargetHandler callbacks.
  int32_t Plug(const std::shared_ptr<core::NativeTarget> &target);

  int32_t GetUSBPort();

#if defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
  bool SetUSBStartPort(int32_t start_port);
#endif

  // Must not be called synchronously from DebugRouterTargetHandler callbacks.
  void Pull(int32_t target_id);

  // Registers the single DebugSessionHandler once. Null or subsequent calls
  // after registration are ignored (replacement is not supported).
  void SetDebugSessionHandler(
      const std::shared_ptr<DebugSessionHandler> &handler);

  std::string GetRoomId();
  std::string GetServerUrl();

  // Deprecated: aggregate state across active connections; prefer
  // per-connection / session state.
  ConnectionState GetConnectionState();

  void Report(const std::string &eventName, const std::string &category,
              const std::string &metric, const std::string &extra);

  int AddGlobalHandler(DebugRouterGlobalHandler *handler);
  int AddGlobalHandler(
      const std::shared_ptr<DebugRouterGlobalHandler> &handler);
  bool RemoveGlobalHandler(int handler_id);

  void AddMessageHandler(DebugRouterMessageHandler *handler);
  void AddMessageHandler(
      const std::shared_ptr<DebugRouterMessageHandler> &handler);
  bool RemoveMessageHandler(const std::string &handler_name);

  int AddTargetHandler(DebugRouterTargetHandler *handler);
  int AddTargetHandler(
      const std::shared_ptr<DebugRouterTargetHandler> &handler);
  bool RemoveTargetHandler(int handler_id);

  bool IsValidSchema(const std::string &schema);

  bool HandleSchema(const std::string &schema);

  // Deprecated: returns whether any connection is active; prefer per-connection
  // / session state.
  bool IsConnected();

  void SetAppInfo(const std::unordered_map<std::string, std::string> &app_info);

  void SetAppInfo(const std::string &key, const std::string &value);

  std::string GetAppInfoByKey(const std::string &key);

  void SetReportDelegate(
      std::unique_ptr<report::DebugRouterNativeReport> report);

  // Deprecated: global state listener aggregates events across connections;
  // prefer per-connection / session state.
  void AddStateListener(
      const std::shared_ptr<core::DebugRouterStateListener> &listener);

  // these two methods are conflictive, only one of them can be enabled
  void EnableAllTargets();
  // Activates a single plugged target by target_id. This does not
  // affect whether the local server stays available. target_id must be > 0.
  void EnableSingleTarget(int32_t target_id);
  // Debug channel only controls whether the server should stay available.
  // It does not bypass target filtering or alter message routing semantics.
  void EnableDebugChannel();
  void DisableDebugChannel();
  bool IsDebugChannelEnabled();

  DebugRouterCore(const DebugRouterCore &) = delete;
  DebugRouterCore &operator=(const DebugRouterCore &) = delete;
  DebugRouterCore(DebugRouterCore &&) = delete;
  DebugRouterCore &operator=(DebugRouterCore &&) = delete;

  virtual ~DebugRouterCore();

 protected:
  // Keep registry operations short. Release before callbacks or destruction.
  mutable std::mutex registry_mutex_;
  std::unordered_map<int32_t, std::shared_ptr<core::NativeTarget> >
      active_targets_;
  std::unordered_map<int32_t, std::shared_ptr<core::NativeTarget> >
      inactive_targets_;
  std::unordered_map<std::string, std::shared_ptr<DebugRouterMessageHandler> >
      message_handlers_;
  std::unordered_map<std::string, std::string> app_info_;

  // Track global and target handlers for registration and removal.
  std::unordered_map<int, std::shared_ptr<DebugRouterGlobalHandler> >
      global_handler_map_;
  std::unordered_map<int, std::shared_ptr<DebugRouterTargetHandler> >
      target_handler_map_;

 private:
  void SetupGlobalSession(const MessageTransceiverPtr &source);
  void SetDebugSessionHandlerOnExecutor(
      const std::shared_ptr<DebugSessionHandler> &handler);
  void DispatchGlobalSessionMessage(const MessageTransceiverPtr &source,
                                    const std::string &type,
                                    const std::string &message);
  void DispatchLegacyCDPMessage(const MessageTransceiverPtr &source,
                                int32_t target_id, const std::string &message);
  processor::CreateSessionResult CreateSession(
      const MessageTransceiverPtr &source, int32_t target_id);
  void DestroySession(const MessageTransceiverPtr &source, int32_t session_id);
  void DispatchSessionMessage(const MessageTransceiverPtr &source,
                              const std::string &type, int32_t session_id,
                              const std::string &message);
  void DispatchGlobalMessage(const std::string &type,
                             const std::string &message);
  bool RemoveConnection(const MessageTransceiverPtr &transceiver);
  void PostConnect(const std::string &url, const std::string &room,
                   bool run_now = true);
  void SendOnExecutor(const std::string &message);
  void SendDataOnExecutor(const std::string &data, const std::string &type,
                          int32_t target_id, int32_t mark, bool is_object);
  void SendSessionDataOnExecutor(int32_t session_id, const std::string &type,
                                 const std::string &data, bool is_object);
  bool ShouldServerRun() const;
  void UpdateServerState();
  bool HasActiveConnection() const;
  void FlushTargetListToAllConnections();
  void FlushTargetListOnExecutor();
  net::TransportManager transport_manager_;
  int32_t max_target_id_{0};
  int handler_count_{1};
  std::shared_ptr<report::DebugRouterNativeReport> report_;
  std::vector<std::shared_ptr<core::DebugRouterStateListener> >
      state_listeners_;
  std::atomic<size_t> active_connection_count_{0};

  // Connection, Processor and session state is owned by DebugRouterExecutor.
  std::unique_ptr<debugrouter::processor::MessageHandler> message_handler_;
  std::unordered_map<MessageTransceiverPtr,
                     std::shared_ptr<debugrouter::processor::Processor> >
      connections_;
  int32_t next_session_id_{1};
  std::unordered_map<int32_t, SessionRoute> sessions_;
  std::shared_ptr<DebugSessionHandler> debug_session_handler_;
  // Deprecated: broadcasts legacy global DebugRouter.State notifications.
  void NotifyConnectStateByMessage(ConnectionState state);
  // Caches the last server state requested by UpdateServerState().
  std::atomic<bool> server_running_{false};

  std::atomic<bool> enable_all_targets_{false};
  std::atomic<bool> debug_channel_enabled_{false};
};

}  // namespace core
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_CORE_H_
