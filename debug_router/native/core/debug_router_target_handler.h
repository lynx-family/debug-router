// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_TARGET_HANDLER_H_
#define DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_TARGET_HANDLER_H_

#include <string>

namespace debugrouter {
namespace core {

// Observes target lifecycle events and target-scoped messages (non-CDP
// extensions in the session protocol, and legacy target messages).
// OnTargetCreate() / OnTargetDestroy() run synchronously on the Plug() / Pull()
// caller thread; OnMessage() runs on DebugRouter's executor thread.
// Implementations must not synchronously call target lifecycle APIs (such as
// DebugRouterCore::Plug(), Pull(), EnableAllTargets(), or
// EnableSingleTarget()) from these callbacks.
class DebugRouterTargetHandler {
 public:
  virtual void OnTargetCreate(int target_id, const std::string &url) = 0;
  virtual void OnTargetDestroy(int target_id) = 0;
  virtual void OnMessage(const std::string &message, const std::string &type,
                         int target_id) = 0;
};

}  // namespace core
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_CORE_DEBUG_ROUTER_TARGET_HANDLER_H_
