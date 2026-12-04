// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_SESSION_HANDLER_H_
#define DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_SESSION_HANDLER_H_

#include <cstdint>
#include <string>

namespace debugrouter {
namespace core {

class DebugRouterSessionHandler {
 public:
  virtual ~DebugRouterSessionHandler() = default;
  virtual bool OnCreateSession(int32_t target_id, int32_t session_id) = 0;
  virtual void OnDestroySession(int32_t session_id) = 0;
  virtual void OnSessionMessage(int32_t session_id, const std::string &type,
                                const std::string &message) = 0;
};

}  // namespace core
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_SESSION_HANDLER_H_
