// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_PROCESSOR_MESSAGE_HANDLER_H_
#define DEBUGROUTER_NATIVE_PROCESSOR_MESSAGE_HANDLER_H_

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

#include "debug_router/native/core/message_transceiver.h"

namespace debugrouter {
namespace processor {

struct CreateSessionResult {
  int32_t session_id = -1;
  std::optional<int32_t> error_code;
  std::optional<std::string> error_message;
};

class MessageHandler {
 public:
  virtual ~MessageHandler() {}
  virtual std::unordered_map<std::string, std::string> GetClientInfo() = 0;
  virtual std::unordered_map<int, std::string> GetTargetList() = 0;
  virtual void OnConnectionInitialized(
      const core::MessageTransceiverPtr &source) {}
  virtual CreateSessionResult CreateSession(
      const core::MessageTransceiverPtr &source, int32_t target_id) = 0;
  // Routes extensions by target and global CDP by connection.
  virtual void OnMessage(const core::MessageTransceiverPtr &source,
                         const std::string &type, int target_id,
                         const std::string &message) = 0;
  // Legacy CDP carries the target ID in the session_id field.
  virtual void OnLegacyCDPMessage(const core::MessageTransceiverPtr &source,
                                  int32_t target_id,
                                  const std::string &message) = 0;
  // Routes CDP by the session_id returned by CreateSession on this connection.
  virtual void OnSessionMessage(const core::MessageTransceiverPtr &source,
                                const std::string &type, int32_t session_id,
                                const std::string &message) = 0;
  virtual void DestroySession(const core::MessageTransceiverPtr &source,
                              int32_t session_id) = 0;
  virtual void OpenCard(const std::string &url) = 0;
  virtual std::string HandleAppAction(const std::string &method,
                                      const std::string &params) = 0;
  virtual void ChangeRoomServer(const std::string &url,
                                const std::string &room) = 0;
  virtual void ReportError(const std::string &error) = 0;
};

}  // namespace processor
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_PROCESSOR_MESSAGE_HANDLER_H_
