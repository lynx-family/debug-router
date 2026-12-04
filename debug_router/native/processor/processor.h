// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEBUGROUTER_NATIVE_PROCESSOR_PROCESSOR_H_
#define DEBUGROUTER_NATIVE_PROCESSOR_PROCESSOR_H_

#include <memory>
#include <optional>
#include <string>

#include "debug_router/native/processor/message_handler.h"
#include "debug_router/native/protocol/protocol.h"

namespace debugrouter {
namespace processor {

extern const char *kDebugRouterErrorMessage;
extern const int kDebugRouterErrorCode;

// All Processor methods must run on DebugRouterExecutor.
class Processor {
 public:
  Processor(core::MessageTransceiverPtr connection,
            MessageHandler *message_handler);
  void Process(const std::string &message);
  std::string WrapCustomizedMessage(const std::string &type, int target_id,
                                    const std::string &message, int mark,
                                    bool isObject = false);
  void FlushTargetList();

 private:
  void registerDevice(const protocol::RemoteDebugProtocolBodyData4Init &init);
  bool IsSessionProtocol() const;
  void createSession(
      const std::shared_ptr<protocol::CustomData4CreateSession> &create_data);
  void joinRoom();
  void reportError(const std::string &error);
  void targetList();
  void changeRoomServer(const std::string &url, const std::string &room);
  void openCard(const std::string &url);
  void processMessage(const std::string &type, int target_id,
                      const std::string &message);
  void HandleAppAction(
      const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
          custom_data);
  std::string wrapStopAtEntryMessage(const std::string &type,
                                     const std::string &message) const;

  const core::MessageTransceiverPtr connection_;
  MessageHandler *const message_handler_;
  protocol::RemoteDebugPrococolClientId client_id_{0};
  std::optional<protocol::ProtocolVersion> negotiated_version_;

  void process(const Json::Value &root);
};

}  // namespace processor
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_PROCESSOR_PROCESSOR_H_
