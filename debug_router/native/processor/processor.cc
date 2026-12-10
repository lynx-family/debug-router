// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/processor/processor.h"

#include <utility>

#include "debug_router/native/log/logging.h"
#include "debug_router/native/protocol/events.h"
#include "json/reader.h"

namespace debugrouter {
namespace processor {

namespace {
std::shared_ptr<protocol::CustomData4TargetList> BuildTargetListData(
    const std::unordered_map<int, std::string> &targets) {
  auto target_list = std::make_shared<protocol::CustomData4TargetList>();
  Json::Reader reader;
  Json::Value info;
  for (const auto &pair : targets) {
    auto target_info = std::make_shared<protocol::TargetInfo>();
    target_info->target_id_ = pair.first;
    std::string url;
    if (reader.parse(pair.second, info)) {
      target_info->type_ = info["type"].asString();
      url = info["url"].asString();
    } else {
      url = pair.second;
    }
    if (url == protocol::kInvalidTempalteUrl) {
      continue;
    }
    target_info->url_ = url;
    target_list->list_.push_back(target_info);
  }
  return target_list;
}
}  // namespace

const char *kDebugRouterErrorMessage = "DebugRouterError";
const int kDebugRouterErrorCode = -3;

Processor::Processor(core::MessageTransceiverPtr connection,
                     MessageHandler *message_handler)
    : connection_(std::move(connection)), message_handler_(message_handler) {}

void Processor::Process(const std::string &message) {
  Json::Reader reader;
  Json::Value root;
#if __cpp_exceptions >= 199711L
  try {
#endif
    reader.parse(message, root);
    process(root);
#if __cpp_exceptions >= 199711L
  } catch (const std::exception &e) {
    std::string error_message;
    error_message.append(e.what()).append(":").append(message);
    LOGE("ProcessMessage failed:" << error_message);
    reportError(error_message);
    throw std::runtime_error(error_message);
  }
#endif
}

void Processor::process(const Json::Value &root) {
  std::shared_ptr<protocol::RemoteDebugProtocolBody> body =
      protocol::RemoteDebugProtocol::Parse(root, IsSessionProtocol());
  if (!body) {
    return;
  }

  if (body->IsProtocolBody4Init()) {
    auto init_data = body->AsInit();
    client_id_ = init_data->client_id_;
    negotiated_version_ = init_data->negotiated_version_;
    if (init_data->client_id_ > 0) {
      LOGI("registerDevice");
      registerDevice(*init_data);
      initialized_ = true;
      if (message_handler_) {
        message_handler_->OnConnectionInitialized(connection_);
      }
    }
  } else if (body->IsProtocolBody4Registered()) {
    LOGI("joinRoom");
    joinRoom();
  } else if (body->IsProtocolBody4RoomJoined()) {
    LOGI("get targetList");
    FlushTargetList();
  } else if (body->IsProtocolBody4ChangeRoomServer()) {
    LOGI("changeRoomServer");
    auto server_data = body->AsChangeRoomServer();
    changeRoomServer(server_data->url_, server_data->room_id_);
  } else if (body->IsProtocolBody4Custom()) {
    auto custom = body->AsCustom();
    if (custom->Is4OpenCard()) {
      openCard(custom->AsOpenCardData()->url);
    } else if (custom->Is4MessageHandler()) {
      HandleAppAction(custom);
    } else if (IsSessionProtocol()) {
      processSessionProtocolCustom(custom);
    } else {
      processLegacyProtocolCustom(custom);
    }
  }
}

void Processor::processSessionProtocolCustom(
    const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
        &custom) {
  if (custom->Is4ListTargets()) {
    sendTargetList();
  } else if (custom->Is4CreateSession()) {
    createSession(custom->AsCreateSession());
  } else if (custom->Is4DestroySession()) {
    destroySession(custom->AsDestroySession());
  } else if (custom->Is4SessionCreated() || custom->Is4SessionDestroyed()) {
    return;
  } else if (custom->Is4CDP()) {
    const auto cdp = custom->AsCDP();
    if (cdp->client_id_ == client_id_) {
      if (cdp->use_target_id_key_) {
        processMessage(custom->type_, cdp->target_id_, cdp->message_);
      } else {
        processSessionMessage(custom->type_, cdp->target_id_, cdp->message_);
      }
    }
  } else {
    const auto ext = custom->AsExtension();
    if (ext && ext->client_id_ == client_id_) {
      processMessage(custom->type_, ext->target_id_, ext->message_);
    }
  }
}

void Processor::processLegacyProtocolCustom(
    const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
        &custom) {
  if (custom->Is4LegacyListSessions()) {
    sendLegacySessionList();
  } else if (custom->Is4CDP()) {
    const auto cdp = custom->AsCDP();
    if (cdp->client_id_ == client_id_) {
      if (cdp->target_id_ > 0 && message_handler_) {
        message_handler_->OnLegacyCDPMessage(connection_, cdp->target_id_,
                                             cdp->message_);
      } else if (cdp->target_id_ == protocol::kGlobalTargetId) {
        processMessage("CDP", cdp->target_id_, cdp->message_);
      }
    }
  } else if (custom->Is4D2RStopAtEntry()) {
    if (custom->client_id_ == client_id_) {
      processMessage(custom->type_, -1,
                     custom->AsD2RStopAtEntry() ? "true" : "false");
    }
  } else if (custom->Is4D2RStopLepusAtEntry()) {
    if (custom->client_id_ == client_id_) {
      processMessage(custom->type_, -1,
                     custom->AsD2RStopLepusAtEntry() ? "true" : "false");
    }
  } else {
    const auto ext = custom->AsExtension();
    if (ext && ext->client_id_ == client_id_) {
      processMessage(custom->type_, ext->target_id_, ext->message_);
    }
  }
}

std::string Processor::WrapSessionMessage(const std::string &type,
                                          int32_t session_id,
                                          const std::string &message,
                                          bool is_object) {
  return wrapMessage(type, session_id, /*use_target_id_key=*/false, message, -1,
                     is_object);
}

std::string Processor::WrapTargetMessage(const std::string &type,
                                         int32_t target_id,
                                         const std::string &message,
                                         bool is_object) {
  return wrapMessage(type, target_id, /*use_target_id_key=*/true, message, -1,
                     is_object);
}

std::string Processor::WrapLegacyCustomizedMessage(const std::string &type,
                                                   int target_id,
                                                   const std::string &message,
                                                   int mark, bool is_object) {
  if (type == protocol::kRemoteDebugProtocolBodyData4Custom4R2DStopAtEntry ||
      type ==
          protocol::kRemoteDebugProtocolBodyData4Custom4R2DStopLepusAtEntry) {
    auto body = protocol::RemoteDebugProtocol::CreateProtocolBody4Custom(
        type, client_id_, message == "true");
    return protocol::RemoteDebugProtocol::Stringify(body, mark);
  }
  return wrapMessage(type, target_id, /*use_target_id_key=*/false, message,
                     mark, is_object);
}

std::string Processor::wrapMessage(const std::string &type, int32_t route_id,
                                   bool use_target_id_key,
                                   const std::string &message, int mark,
                                   bool is_object) {
  auto data = std::make_shared<protocol::CustomData4CDP>();
  data->client_id_ = client_id_;
  data->target_id_ = route_id;
  data->use_target_id_key_ = use_target_id_key;
  data->message_ = message;
  data->is_object_ = is_object;
  auto body = protocol::RemoteDebugProtocol::CreateProtocolBody4Custom(
      type, client_id_, data);
  return protocol::RemoteDebugProtocol::Stringify(body, mark);
}

void Processor::SendSessionDestroyed(int32_t session_id) {
  auto data = std::make_shared<protocol::CustomData4SessionDestroyed>();
  data->client_id_ = client_id_;
  data->session_id_ = session_id;
  auto body =
      protocol::RemoteDebugProtocol::CreateProtocolBody4SessionDestroyed(
          client_id_, data);
  connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));
}

void Processor::FlushTargetList() {
  if (IsSessionProtocol()) {
    sendTargetList();
  } else {
    sendLegacySessionList();
  }
}

void Processor::registerDevice(
    const protocol::RemoteDebugProtocolBodyData4Init &init) {
  if (message_handler_) {
    std::shared_ptr<protocol::RemoteDebugProtocolBody> body =
        protocol::RemoteDebugProtocol::CreateProtocolBody4Register(
            init.client_id_, message_handler_->GetClientInfo(), false,
            init.negotiated_version_);
    connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));
  }
}

bool Processor::IsSessionProtocol() const {
  return negotiated_version_.has_value() &&
         *negotiated_version_ >= protocol::ProtocolVersion{1, 0};
}

void Processor::createSession(
    const std::shared_ptr<protocol::CustomData4CreateSession> &create_data) {
  const auto client_id = client_id_;
  if (create_data->client_id_ != client_id) {
    return;
  }
  const auto result =
      message_handler_
          ? message_handler_->CreateSession(connection_,
                                            create_data->target_id_)
          : CreateSessionResult{-1, -1, "message handler unavailable"};
  auto created_data = std::make_shared<protocol::CustomData4SessionCreated>();
  created_data->client_id_ = client_id;
  created_data->target_id_ = create_data->target_id_;
  created_data->session_id_ = result.session_id;
  created_data->request_id_ = create_data->request_id_;
  created_data->error_code_ = result.error_code;
  created_data->error_message_ = result.error_message;
  auto body = protocol::RemoteDebugProtocol::CreateProtocolBody4SessionCreated(
      client_id, created_data);
  connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));
}

void Processor::destroySession(
    const std::shared_ptr<protocol::CustomData4DestroySession> &destroy_data) {
  if (destroy_data->client_id_ != client_id_) {
    return;
  }
  if (message_handler_) {
    message_handler_->DestroySession(connection_, destroy_data->session_id_);
  }
}

void Processor::joinRoom() {
  std::shared_ptr<protocol::RemoteDebugProtocolBody> body =
      protocol::RemoteDebugProtocol::CreateProtocolBody4JoinRoom(
          connection_->GetRoomId());
  connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));
}

void Processor::reportError(const std::string &error) {
  if (message_handler_) {
    LOGI("reportError:" << error);
    message_handler_->ReportError(error);
  }
}

void Processor::sendTargetList() {
  if (message_handler_) {
    auto body = protocol::RemoteDebugProtocol::CreateProtocolBody4Custom(
        protocol::kRemoteDebugProtocolBodyData4Custom4TargetList, client_id_,
        BuildTargetListData(message_handler_->GetTargetList()));
    connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));
  }
}

void Processor::sendLegacySessionList() {
  if (message_handler_) {
    auto body = protocol::RemoteDebugProtocol::CreateProtocolBody4Custom(
        protocol::kRemoteDebugProtocolBodyData4Custom4LegacySessionList,
        client_id_, BuildTargetListData(message_handler_->GetTargetList()));
    connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));
  }
}

void Processor::changeRoomServer(const std::string &url,
                                 const std::string &room) {
  if (message_handler_) {
    std::shared_ptr<protocol::RemoteDebugProtocolBody> body =
        protocol::RemoteDebugProtocol::CreateProtocolBody4ChangeRoomServerAck(
            client_id_);
    connection_->Send(protocol::RemoteDebugProtocol::Stringify(body));

    message_handler_->ChangeRoomServer(url, room);
  }
}

void Processor::openCard(const std::string &url) {
  if (message_handler_) {
    message_handler_->OpenCard(url);
  }
}

void Processor::HandleAppAction(
    const std::shared_ptr<protocol::RemoteDebugProtocolBodyData4Custom>
        custom_data) {
  std::string result = kDebugRouterErrorMessage;
  auto app_message_data = custom_data->app_protocol_data_->app_message_data_;
  if (message_handler_) {
    result = message_handler_->HandleAppAction(app_message_data->method_,
                                               app_message_data->params_);
    LOGI("MessageHandler: sync result:" << result);
  }
  const std::string method =
      (app_message_data ? app_message_data->method_ : "");
  const int32_t id = (app_message_data ? app_message_data->id_ : -1);

  std::shared_ptr<protocol::AppMessageData> app_message_data_result;
  if (result.find(kDebugRouterErrorMessage) == std::string::npos) {
    app_message_data_result = std::make_shared<protocol::AppMessageData>(
        method, id, result, protocol::kResult);
  } else {
    Json::Value error(Json::objectValue);
    error[protocol::kKeyCode] = kDebugRouterErrorCode;
    error[protocol::kKeyMessage] = kDebugRouterErrorMessage;
    app_message_data_result = std::make_shared<protocol::AppMessageData>(
        method, id, error.toStyledString(), protocol::kError);
  }
  auto app_protocol_data = std::make_shared<protocol::AppProtocolData>(
      client_id_, app_message_data_result);
  auto body_result =
      protocol::RemoteDebugProtocol::CreateProtocolBody4AppMessage(
          protocol::kRemoteDebugProtocolBodyData4Custom4MessageHandler,
          custom_data->client_id_, app_protocol_data);

  connection_->Send(protocol::RemoteDebugProtocol::Stringify(body_result));
}

void Processor::processMessage(const std::string &type, int target_id,
                               const std::string &message) {
  if (message_handler_) {
    message_handler_->OnMessage(connection_, type, target_id, message);
  }
}

void Processor::processSessionMessage(const std::string &type,
                                      int32_t session_id,
                                      const std::string &message) {
  if (message_handler_) {
    message_handler_->OnSessionMessage(connection_, type, session_id, message);
  }
}

}  // namespace processor
}  // namespace debugrouter
