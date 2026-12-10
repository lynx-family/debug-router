// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_COMMON_DEBUG_ROUTER_H_
#define DEBUGROUTER_COMMON_DEBUG_ROUTER_H_

#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "debug_router/common/debug_router_export.h"
#include "debug_router/common/debug_router_global_handler.h"
#include "debug_router/common/debug_router_session_handler.h"
#include "debug_router/common/debug_router_slot.h"

namespace debugrouter {

namespace base {
template <typename T>
class NoDestructor;
}

namespace common {

typedef enum { Unknown = -1, WebSocket = 0, USB } ConnectionType;

class DebugRouterStateListener {
 public:
  DebugRouterStateListener() = default;
  virtual ~DebugRouterStateListener() = default;
  virtual void OnOpen(ConnectionType type) = 0;
  virtual void OnClose(int32_t code, const std::string &reason) = 0;
  virtual void OnMessage(const std::string &message) = 0;
  virtual void OnError(const std::string &error) = 0;
};

typedef enum { DISCONNECTED = 0, CONNECTING, CONNECTED } ConnectionState;

class DebugRouterSlot;
class DebugRouterGlobalHandlerDelegate;
class DebugRouterTargetHandlerDelegate;

// DebugRouter for Common
class DEBUG_ROUTER_EXPORT DebugRouter {
 public:
  static DebugRouter &GetInstance();

  void ConnectAsync(const std::string &url, const std::string &room);

  void DisconnectAsync();

  void SendAsync(const std::string &message);

  // Deprecated: broadcasts target-bound Customized payloads to all connections;
  // prefer session-scoped APIs.
  void SendDataAsync(const std::string &data, const std::string &type,
                     int32_t target_id);

  // Deprecated: broadcasts target-bound Customized payloads to all connections;
  // prefer session-scoped APIs.
  void SendDataAsync(const std::string &data, const std::string &type,
                     int32_t target_id, bool is_object);

  int32_t Plug(const std::shared_ptr<DebugRouterSlot> &target);

  void Pull(int32_t target_id);

  void AddGlobalHandler(DebugRouterGlobalHandler *handler);

  bool RemoveGlobalHandler(DebugRouterGlobalHandler *handler);

  // Obsoleted legacy protocol: Session APIs operate on Targets.
  void AddSessionHandler(DebugRouterSessionHandler *handler);

  bool RemoveSessionHandler(DebugRouterSessionHandler *handler);

  bool IsValidSchema(const std::string &schema);

  bool HandleSchema(const std::string &schema);

  // Deprecated: returns whether any connection is active; prefer per-connection
  // / session state.
  bool IsConnected();

  void SetAppInfo(const std::unordered_map<std::string, std::string> &app_info);

  void SetAppInfo(const std::string &key, const std::string &value);

  std::string GetAppInfoByKey(const std::string &key);

  // Deprecated: global state listener aggregates events across connections;
  // prefer per-connection / session state.
  void AddStateListener(
      const std::shared_ptr<DebugRouterStateListener> &listener);

  // Obsoleted legacy protocol: Session APIs operate on Targets.
  void EnableAllSessions();
  // target_id must be > 0.
  void EnableSingleSession(int32_t target_id);
  void EnableDebugChannel();
  void DisableDebugChannel();
  bool IsDebugChannelEnabled();

  DebugRouter(const DebugRouter &) = delete;
  DebugRouter &operator=(const DebugRouter &) = delete;
  DebugRouter(DebugRouter &&) = delete;
  DebugRouter &operator=(DebugRouter &&) = delete;

 private:
  friend class base::NoDestructor<DebugRouter>;
  DebugRouter();

  std::map<DebugRouterGlobalHandler *, int> global_handlers_map_;
  std::map<DebugRouterSessionHandler *, int> target_handlers_map_;
};

}  // namespace common
}  // namespace debugrouter

#endif  // DEBUGROUTER_COMMON_DEBUG_ROUTER_H_
