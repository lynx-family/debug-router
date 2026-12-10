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
  void SendSessionDestroyed(int32_t session_id);
  std::string WrapSessionMessage(const std::string &type, int32_t session_id,
                                 const std::string &message,
                                 bool is_object = false);
  std::string WrapTargetMessage(const std::string &type, int32_t target_id,
                                const std::string &message,
                                bool is_object = false);
  std::string WrapLegacyCustomizedMessage(const std::string &type,
                                          int target_id,
                                          const std::string &message, int mark,
                                          bool is_object = false);
  void FlushTargetList();
  bool IsSessionProtocol() const;
  bool IsInitialized() const { return initialized_; }

 private:
  void registerDevice(const protocol::RemoteDebugProtocolBodyData4Init &init);
  void createSession(
      const std::shared_ptr<protocol::CustomData4CreateSession> &create_data);
  void destroySession(
      const std::shared_ptr<protocol::CustomData4DestroySession> &destroy_data);
  void joinRoom();
  void reportError(const std::string &error);
  void processSessionProtocolCustom(
      const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
          &custom);
  void processLegacyProtocolCustom(
      const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
          &custom);
  void sendTargetList();
  void sendLegacySessionList();
  void changeRoomServer(const std::string &url, const std::string &room);
  void openCard(const std::string &url);
  void processMessage(const std::string &type, int target_id,
                      const std::string &message);
  void processSessionMessage(const std::string &type, int32_t session_id,
                             const std::string &message);
  void HandleAppAction(
      const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
          custom_data);
  std::string wrapMessage(const std::string &type, int32_t route_id,
                          bool use_target_id_key, const std::string &message,
                          int mark, bool is_object);

  const core::MessageTransceiverPtr connection_;
  MessageHandler *const message_handler_;
  protocol::RemoteDebugPrococolClientId client_id_{0};
  bool initialized_{false};
  std::optional<protocol::ProtocolVersion> negotiated_version_;

  void process(const Json::Value &root);
};

}  // namespace processor
}  // namespace debugrouter

#endif  // DEBUGROUTER_NATIVE_PROCESSOR_PROCESSOR_H_
