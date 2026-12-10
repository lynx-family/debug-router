// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_CORE_DEBUG_SESSION_HANDLER_H_
#define DEBUGROUTER_NATIVE_CORE_DEBUG_SESSION_HANDLER_H_

#include <cstdint>
#include <string>

namespace debugrouter {
namespace core {

// A debug session represents a single debugging attachment between one
// frontend connection and one debug target, identified by a positive
// session_id allocated by DebugRouterCore:
// - Unlike the legacy protocol (where session_id identified a target), a
//   target can have multiple concurrent sessions across connections, and
//   outbound messages sent via SendSessionDataAsync(session_id, ...) are
//   routed exclusively back to that session's originating connection.
// - Target sessions (target_id > 0) are created on frontend CreateSession
//   requests and destroyed on DestroySession, target Pull, or disconnect.
// - Implicit global sessions (target_id == -1) are created 1:1 per
//   initialized connection for global/app-level messages and are destroyed
//   only when that connection closes.
//
// All callbacks are invoked on DebugRouter's executor thread.
class DebugSessionHandler {
 public:
  virtual ~DebugSessionHandler() = default;
  // Must not synchronously call DebugRouterCore::Disconnect() (use
  // DisconnectAsync() instead).
  virtual bool OnCreateSession(int32_t target_id, int32_t session_id) = 0;
  virtual void OnDestroySession(int32_t session_id) = 0;
  virtual void OnMessage(int32_t session_id, const std::string &type,
                         const std::string &message) = 0;
};

}  // namespace core
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_CORE_DEBUG_SESSION_HANDLER_H_
