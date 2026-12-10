// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/protocol/protocol.h"

#include <algorithm>
#include <sstream>

#include "debug_router/native/log/logging.h"

namespace debugrouter {
namespace protocol {

namespace {

constexpr uint32_t kProtocolMajorVersion = 1;
constexpr uint32_t kProtocolMinorVersion = 0;

int ParseVersionNumber(const std::string &text) {
  int value = -1;
  std::istringstream input(text);
  return (input >> value) ? value : -1;
}

bool ParseProtocolVersion(const std::string &text, ProtocolVersion &version) {
  const size_t first_spliter = text.find('_');
  const size_t second_spliter = first_spliter == std::string::npos
                                    ? std::string::npos
                                    : text.find('_', first_spliter + 1);
  if (second_spliter == std::string::npos ||
      text.find('_', second_spliter + 1) != std::string::npos) {
    return false;
  }

  const std::string major =
      text.substr(first_spliter + 1, second_spliter - first_spliter - 1);
  const std::string minor = text.substr(second_spliter + 1);
  const int parsed_major = ParseVersionNumber(major);
  const int parsed_minor = ParseVersionNumber(minor);
  if (parsed_major < 0 || parsed_minor < 0) {
    return false;
  }
  version = {static_cast<uint32_t>(parsed_major),
             static_cast<uint32_t>(parsed_minor)};
  return true;
}

bool NegotiateProtocolVersion(const std::string &peer,
                              ProtocolVersion &version) {
  ProtocolVersion parsed_peer;
  if (!ParseProtocolVersion(peer, parsed_peer)) {
    return false;
  }
  auto current_version =
      std::make_pair(kProtocolMajorVersion, kProtocolMinorVersion);
  version = std::min(parsed_peer, current_version);
  return true;
}

bool HasValidSessionTargetFields(const Json::Value &payload) {
  return payload.isObject() && payload[kKeyClientId].isInt() &&
         payload[kKeyTargetId].isInt() &&
         (!payload.isMember(kKeyRequestId) ||
          payload[kKeyRequestId].isString());
}

std::shared_ptr<RemoteDebugProtocolBody> MakeSessionBody(
    const char *type, RemoteDebugPrococolClientId sender_client_id) {
  auto custom = std::make_shared<RemoteDebugProtocolBodyData4Custom>();
  custom->type_ = type;
  custom->client_id_ = sender_client_id;
  return std::make_shared<RemoteDebugProtocolBody>(
      kRemoteDebugServerEvent4Custom, custom);
}

}  // namespace

const char *kRemoteDebugServerEvent4Unknow = "unknown";
const char *kRemoteDebugServerEvent4Init = "Initialize";
const char *kRemoteDebugServerEvent4Registered = "Registered";
const char *kRemoteDebugServerEvent4Register = "Register";
const char *kRemoteDebugServerEvent4JoinRoom = "JoinRoom";
const char *kRemoteDebugServerEvent4RoomJoined = "RoomJoined";
const char *kRemoteDebugServerEvent4ChangeRoomServer = "ChangeRoomServer";
const char *kRemoteDebugServerEvent4ChangeRoomServerAck = "ChangeRoomServerAck";
const char *kRemoteDebugServerEvent4Custom = "Customized";

const char *kRemoteDebugProtocolBodyData4CDP = "CDP";

const char *kRemoteDebugProtocolBodyData4Custom4ListTargets = "ListTarget";
const char *kRemoteDebugProtocolBodyData4Custom4TargetList = "TargetList";
// Obsoleted legacy protocol: Target-list request name.
const char *kRemoteDebugProtocolBodyData4Custom4LegacyListSessions =
    "ListSession";
const char *kRemoteDebugProtocolBodyData4Custom4MessageHandler = "App";
// Obsoleted legacy protocol: Target-list event name.
const char *kRemoteDebugProtocolBodyData4Custom4LegacySessionList =
    "SessionList";
// Obsoleted legacy protocol: historical messages, not new Session APIs.
const char *kRemoteDebugProtocolBodyData4Custom4OpenSession = "OpenSession";
const char *kRemoteDebugProtocolBodyData4Custom4CloseSession = "CloseSession";
const char *kRemoteDebugProtocolBodyData4Custom4CreateSession = "CreateSession";
const char *kRemoteDebugProtocolBodyData4Custom4SessionCreated =
    "SessionCreated";
const char *kRemoteDebugProtocolBodyData4Custom4DestroySession =
    "DestroySession";
const char *kRemoteDebugProtocolBodyData4Custom4SessionDestroyed =
    "SessionDestroyed";
const char *kRemoteDebugProtocolBodyData4Custom4D2RStopAtEntry =
    "D2RStopAtEntry";
const char *kRemoteDebugProtocolBodyData4Custom4R2DStopAtEntry =
    "R2DStopAtEntry";
const char *kRemoteDebugProtocolBodyData4Custom4D2RStopLepusAtEntry =
    "D2RStopLepusAtEntry";
const char *kRemoteDebugProtocolBodyData4Custom4R2DStopLepusAtEntry =
    "R2DStopLepusAtEntry";
const char *kRemoteDebugProtocolBodyData4Custom4OpenCard = "OpenCard";
const char *kRemoteDebugProtocolBodyData4Custom4OpenType4Url = "url";

const char *kKeyId = "id";
const char *kKeyRoom = "room";
const char *kKeyType = "type";
const char *kKeyInfo = "info";
const char *kKeyClientId = "client_id";
// Legacy target messages carry the target ID in the session_id field.
const char *kLegacyTargetId = "session_id";
const char *kKeyTargetId = "target_id";
const char *kKeyRequestId = "request_id";
const char *kKeyUrl = "url";
const char *kKeyCode = "code";
const char *kKeyMessage = "message";
const char *kKeyMethod = "method";
const char *kKeyResult = "result";
const char *kKeyParams = "params";
const char *kKeyError = "error";
const char *kKeySender = "sender";
const char *kKeyData = "data";
const char *kKeyEvent = "event";
const char *kKeyStopAtEntry = "stop_at_entry";
const char *kKeySignature = "signature";
const char *kKeyMark = "mark";
const char *kKeyReconnect = "reconnect";

const char *kRuntimeType = "runtime";

const char *kSignatureSalt = "OGJjNmMyYWFhOWE5ZjE3ZDlkZTllY2E1OTZkOTA3ZjI";

void CustomData4CreateSession::Stringify(Json::Value &data) {
  data = Json::Value(Json::objectValue);
  data[kKeyClientId] = client_id_;
  data[kKeyTargetId] = target_id_;
  if (request_id_.has_value()) {
    data[kKeyRequestId] = *request_id_;
  }
}

std::shared_ptr<CustomData4CreateSession> CustomData4CreateSession::Parse(
    const Json::Value &payload) {
  if (!HasValidSessionTargetFields(payload)) {
    return nullptr;
  }
  auto data = std::make_shared<CustomData4CreateSession>();
  data->client_id_ = payload[kKeyClientId].asInt();
  data->target_id_ = payload[kKeyTargetId].asInt();
  if (payload.isMember(kKeyRequestId)) {
    data->request_id_ = payload[kKeyRequestId].asString();
  }
  return data;
}

void CustomData4SessionCreated::Stringify(Json::Value &data) {
  data = Json::Value(Json::objectValue);
  data[kKeyClientId] = client_id_;
  data[kKeyTargetId] = target_id_;
  data[kLegacyTargetId] = session_id_;
  if (request_id_.has_value()) {
    data[kKeyRequestId] = *request_id_;
  }
  if (error_code_.has_value()) {
    auto &error = data[kKeyError];
    error[kKeyCode] = *error_code_;
    error[kKeyMessage] = error_message_.value_or("");
  }
}

std::shared_ptr<CustomData4SessionCreated> CustomData4SessionCreated::Parse(
    const Json::Value &payload) {
  if (!HasValidSessionTargetFields(payload) ||
      !payload[kLegacyTargetId].isInt()) {
    return nullptr;
  }
  auto data = std::make_shared<CustomData4SessionCreated>();
  if (payload.isMember(kKeyError)) {
    const auto &error = payload[kKeyError];
    if (!error.isObject() || !error[kKeyCode].isInt() ||
        !error[kKeyMessage].isString()) {
      return nullptr;
    }
    data->error_code_ = error[kKeyCode].asInt();
    data->error_message_ = error[kKeyMessage].asString();
  }
  data->client_id_ = payload[kKeyClientId].asInt();
  data->target_id_ = payload[kKeyTargetId].asInt();
  data->session_id_ = payload[kLegacyTargetId].asInt();
  if (payload.isMember(kKeyRequestId)) {
    data->request_id_ = payload[kKeyRequestId].asString();
  }
  return data;
}

void CustomData4SessionId::Stringify(Json::Value &data) {
  data = Json::Value(Json::objectValue);
  data[kKeyClientId] = client_id_;
  data[kLegacyTargetId] = session_id_;
}

std::shared_ptr<CustomData4SessionId> CustomData4SessionId::Parse(
    const Json::Value &payload) {
  if (!payload.isObject() || !payload[kKeyClientId].isInt() ||
      !payload[kLegacyTargetId].isInt()) {
    return nullptr;
  }
  auto data = std::make_shared<CustomData4SessionId>();
  data->client_id_ = payload[kKeyClientId].asInt();
  data->session_id_ = payload[kLegacyTargetId].asInt();
  return data;
}

bool RemoteDebugProtocolBody::IsProtocolBody4Init() {
  return event_.compare(kRemoteDebugServerEvent4Init) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4Init>
RemoteDebugProtocolBody::AsInit() {
  return init_data_;
}

bool RemoteDebugProtocolBody::IsProtocolBody4Custom() {
  return event_.compare(kRemoteDebugServerEvent4Custom) == 0;
}

bool RemoteDebugProtocolBody::IsProtocolBody4Register() {
  return event_.compare(kRemoteDebugServerEvent4Register) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4Register>
RemoteDebugProtocolBody::AsRegister() {
  return register_data_;
}

bool RemoteDebugProtocolBody::IsProtocolBody4Registered() {
  return event_.compare(kRemoteDebugServerEvent4Registered) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4Registered>
RemoteDebugProtocolBody::AsRegistered() {
  return registered_data_;
}

bool RemoteDebugProtocolBody::IsProtocolBody4JoinRoom() {
  return event_.compare(kRemoteDebugServerEvent4JoinRoom) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4JoinRoom>
RemoteDebugProtocolBody::AsJoinRoom() {
  return join_room_data_;
}

bool RemoteDebugProtocolBody::IsProtocolBody4RoomJoined() {
  return event_.compare(kRemoteDebugServerEvent4RoomJoined) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4RoomJoined>
RemoteDebugProtocolBody::AsRoomJoined() {
  return room_joined_data_;
}

bool RemoteDebugProtocolBody::IsProtocolBody4ChangeRoomServer() {
  return event_.compare(kRemoteDebugServerEvent4ChangeRoomServer) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4ChangeRoomServer>
RemoteDebugProtocolBody::AsChangeRoomServer() {
  return change_room_server_data_;
}

bool RemoteDebugProtocolBody::IsProtocolBody4ChangeRoomServerAck() {
  return event_.compare(kRemoteDebugServerEvent4ChangeRoomServerAck) == 0;
}

std::shared_ptr<RemoteDebugProtocolBodyData4ChangeRoomServerAck>
RemoteDebugProtocolBody::AsChangeRoomServerAck() {
  return change_room_server_ack_data_;
}

std::shared_ptr<RemoteDebugProtocolBodyData4Custom>
RemoteDebugProtocolBody::AsCustom() {
  return custom_data_;
}

namespace RemoteDebugProtocol {

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4CreateSession(
    RemoteDebugPrococolClientId sender_client_id,
    std::shared_ptr<CustomData4CreateSession> data) {
  auto body = MakeSessionBody(kRemoteDebugProtocolBodyData4Custom4CreateSession,
                              sender_client_id);
  body->AsCustom()->create_session_data_ = std::move(data);
  return body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4SessionCreated(
    RemoteDebugPrococolClientId sender_client_id,
    std::shared_ptr<CustomData4SessionCreated> data) {
  auto body = MakeSessionBody(
      kRemoteDebugProtocolBodyData4Custom4SessionCreated, sender_client_id);
  body->AsCustom()->session_created_data_ = std::move(data);
  return body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4DestroySession(
    RemoteDebugPrococolClientId sender_client_id,
    std::shared_ptr<CustomData4DestroySession> data) {
  auto body = MakeSessionBody(
      kRemoteDebugProtocolBodyData4Custom4DestroySession, sender_client_id);
  body->AsCustom()->session_id_data_ = std::move(data);
  return body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4SessionDestroyed(
    RemoteDebugPrococolClientId sender_client_id,
    std::shared_ptr<CustomData4SessionDestroyed> data) {
  auto body = MakeSessionBody(
      kRemoteDebugProtocolBodyData4Custom4SessionDestroyed, sender_client_id);
  body->AsCustom()->session_id_data_ = std::move(data);
  return body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Init(
    const RemoteDebugPrococolClientId client_id,
    const std::optional<std::string> &connector_version) {
  std::shared_ptr<RemoteDebugProtocolBodyData4Init> init_data =
      std::make_shared<RemoteDebugProtocolBodyData4Init>();
  init_data->client_id_ = client_id;
  if (connector_version) {
    ProtocolVersion negotiated;
    if (!NegotiateProtocolVersion(*connector_version, negotiated)) {
      LOGW("Protocol negotiation failed: invalid connector_version");
      return nullptr;
    }
    init_data->negotiated_version_ = negotiated;
  }
  std::shared_ptr<RemoteDebugProtocolBody> init_body =
      std::make_shared<RemoteDebugProtocolBody>(kRemoteDebugServerEvent4Init,
                                                init_data);
  return init_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Register(
    RemoteDebugPrococolClientId client_id,
    std::unordered_map<std::string, std::string> client_info, bool is_reconnect,
    const std::optional<ProtocolVersion> &negotiated_version) {
  std::shared_ptr<RemoteDebugProtocolBodyData4Register> register_data =
      std::make_shared<RemoteDebugProtocolBodyData4Register>();
  register_data->client_id_ = client_id;
  register_data->client_info_ = client_info;
  register_data->is_reconnect_ = is_reconnect;
  register_data->negotiated_version_ = negotiated_version;
  std::shared_ptr<RemoteDebugProtocolBody> register_body =
      std::make_shared<RemoteDebugProtocolBody>(
          kRemoteDebugServerEvent4Register, register_data);
  return register_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4JoinRoom(
    RemoteDebugProtocolRoomId room_id) {
  std::shared_ptr<RemoteDebugProtocolBodyData4JoinRoom> join_room_data =
      std::make_shared<RemoteDebugProtocolBodyData4JoinRoom>();
  join_room_data->room_id_ = room_id;
  std::shared_ptr<RemoteDebugProtocolBody> join_room_body =
      std::make_shared<RemoteDebugProtocolBody>(
          kRemoteDebugServerEvent4JoinRoom, join_room_data);
  return join_room_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4RoomJoined(
    const char *room_id, RemoteDebugPrococolClientId client_id) {
  std::shared_ptr<RemoteDebugProtocolBodyData4RoomJoined> join_room_data =
      std::make_shared<RemoteDebugProtocolBodyData4RoomJoined>();
  join_room_data->room_id_ = room_id;
  std::shared_ptr<RemoteDebugProtocolBody> room_joined_body =
      std::make_shared<RemoteDebugProtocolBody>(
          kRemoteDebugServerEvent4RoomJoined, join_room_data);
  return room_joined_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Registerd() {
  std::shared_ptr<RemoteDebugProtocolBodyData4Registered> registered_data =
      std::make_shared<RemoteDebugProtocolBodyData4Registered>();
  std::shared_ptr<RemoteDebugProtocolBody> registered_body =
      std::make_shared<RemoteDebugProtocolBody>(
          kRemoteDebugServerEvent4Registered, registered_data);
  return registered_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4ChangeRoomServer(
    RemoteDebugPrococolClientId client_id, RemoteDebugProtocolRoomId room_id,
    const std::string &url) {
  std::shared_ptr<RemoteDebugProtocolBodyData4ChangeRoomServer>
      change_room_server_data =
          std::make_shared<RemoteDebugProtocolBodyData4ChangeRoomServer>();
  change_room_server_data->client_id_ = client_id;
  change_room_server_data->room_id_ = room_id;
  change_room_server_data->url_ = url;
  std::shared_ptr<RemoteDebugProtocolBody> change_room_server_body =
      std::make_shared<RemoteDebugProtocolBody>(
          kRemoteDebugServerEvent4ChangeRoomServer, change_room_server_data);
  return change_room_server_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4ChangeRoomServerAck(
    RemoteDebugPrococolClientId client_id) {
  std::shared_ptr<RemoteDebugProtocolBodyData4ChangeRoomServerAck>
      change_room_server_ack_data =
          std::make_shared<RemoteDebugProtocolBodyData4ChangeRoomServerAck>();
  change_room_server_ack_data->client_id_ = client_id;
  std::shared_ptr<RemoteDebugProtocolBody> change_room_server_ack_body =
      std::make_shared<RemoteDebugProtocolBody>(
          kRemoteDebugServerEvent4ChangeRoomServerAck,
          change_room_server_ack_data);
  return change_room_server_ack_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Custom(
    std::string type, RemoteDebugPrococolClientId client_id,
    std::shared_ptr<CustomData4CDP> cdp_data) {
  std::shared_ptr<RemoteDebugProtocolBodyData4Custom> custom_content =
      std::make_shared<RemoteDebugProtocolBodyData4Custom>();
  custom_content->type_ = type;
  custom_content->client_id_ = client_id;
  custom_content->cdp_data_ = cdp_data;
  std::shared_ptr<RemoteDebugProtocolBody> custom_body =
      std::make_shared<RemoteDebugProtocolBody>(kRemoteDebugServerEvent4Custom,
                                                custom_content);
  return custom_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4AppMessage(
    std::string type, RemoteDebugPrococolClientId client_id,
    std::shared_ptr<AppProtocolData> app_protocol_data) {
  std::shared_ptr<RemoteDebugProtocolBodyData4Custom> custom_content =
      std::make_shared<RemoteDebugProtocolBodyData4Custom>();
  custom_content->type_ = type;
  custom_content->client_id_ = client_id;
  custom_content->app_protocol_data_ = app_protocol_data;
  std::shared_ptr<RemoteDebugProtocolBody> custom_body =
      std::make_shared<RemoteDebugProtocolBody>(kRemoteDebugServerEvent4Custom,
                                                custom_content);
  return custom_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Custom(
    std::string type, RemoteDebugPrococolClientId client_id,
    std::shared_ptr<CustomData4TargetList> target_list_data) {
  std::shared_ptr<RemoteDebugProtocolBodyData4Custom> custom_content =
      std::make_shared<RemoteDebugProtocolBodyData4Custom>();
  custom_content->type_ = type;
  custom_content->client_id_ = client_id;
  custom_content->target_data_list_ = target_list_data;
  std::shared_ptr<RemoteDebugProtocolBody> custom_body =
      std::make_shared<RemoteDebugProtocolBody>(kRemoteDebugServerEvent4Custom,
                                                custom_content);
  return custom_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Custom(
    std::string type, RemoteDebugPrococolClientId client_id,
    bool should_stop_at_entry) {
  std::shared_ptr<RemoteDebugProtocolBodyData4Custom> custom_content =
      std::make_shared<RemoteDebugProtocolBodyData4Custom>();
  custom_content->type_ = type;
  custom_content->client_id_ = client_id;
  if (custom_content->Is4R2DStopAtEntry() ||
      custom_content->Is4D2RStopAtEntry()) {
    custom_content->should_stop_at_entry_ = should_stop_at_entry;
  } else if (custom_content->Is4R2DStopLepusAtEntry() ||
             custom_content->Is4D2RStopLepusAtEntry()) {
    custom_content->should_stop_lepus_at_entry_ = should_stop_at_entry;
  }
  std::shared_ptr<RemoteDebugProtocolBody> custom_body =
      std::make_shared<RemoteDebugProtocolBody>(kRemoteDebugServerEvent4Custom,
                                                custom_content);
  return custom_body;
}

std::shared_ptr<RemoteDebugProtocolBody> CreateProtocolBody4Custom(
    const std::string &type, const std::string &open_type,
    const std::string &open_url) {
  std::unique_ptr<RemoteDebugProtocolBodyData4Custom> custom_content =
      std::make_unique<RemoteDebugProtocolBodyData4Custom>();
  custom_content->type_ = type;
  std::unique_ptr<CustomData4OpenCard> open_card =
      std::make_unique<CustomData4OpenCard>();
  open_card->type = open_type;
  open_card->url = open_url;
  custom_content->open_card_data_ = std::move(open_card);
  std::shared_ptr<RemoteDebugProtocolBody> custom_body =
      std::make_shared<RemoteDebugProtocolBody>(kRemoteDebugServerEvent4Custom,
                                                std::move(custom_content));
  return custom_body;
}

std::shared_ptr<RemoteDebugProtocolBody> ParseListTargetsPayload(
    const std::string &event_str, const std::string &type, int32_t sender,
    const Json::Value &payload) {
  auto custom_data = std::make_shared<RemoteDebugProtocolBodyData4Custom>();
  auto list_targets = std::make_shared<CustomData4ListTargets>();
  if (payload.isObject()) {
    const Json::Value &client_id = payload[kKeyClientId];
    if (client_id.isInt()) {
      list_targets->client_id_ = client_id.asInt();
    }
  }
  custom_data->list_targets_data_ = list_targets;
  custom_data->type_ = type;
  custom_data->client_id_ = sender;
  return std::make_shared<RemoteDebugProtocolBody>(event_str, custom_data);
}

std::shared_ptr<RemoteDebugProtocolBody> ParseRoutedCustomPayload(
    const std::string &type, int32_t sender, const Json::Value &payload,
    bool use_target_id_key) {
  if (!payload.isObject()) {
    return nullptr;
  }
  const auto &route_id =
      payload[use_target_id_key ? kKeyTargetId : kLegacyTargetId];
  const auto &client_id = payload[kKeyClientId];
  const auto &message = payload[kKeyMessage];
  if (!client_id.isInt() || !route_id.isInt() ||
      !(message.isString() || message.isObject())) {
    return nullptr;
  }
  auto cdp = std::make_shared<CustomData4CDP>();
  cdp->client_id_ = client_id.asInt();
  cdp->target_id_ = route_id.asInt();
  cdp->use_target_id_key_ = use_target_id_key;
  if (message.isString()) {
    cdp->message_ = message.asString();
  } else {
    Json::FastWriter fastWriter;
    cdp->message_ = fastWriter.write(message);
  }
  return CreateProtocolBody4Custom(type, sender, cdp);
}

std::shared_ptr<RemoteDebugProtocolBody> Parse(const Json::Value &value,
                                               bool is_session_protocol) {
  const Json::Value &event = value[kKeyEvent];
  if (event.isString()) {
    std::string eventStr = event.asString();
    if (eventStr.compare(kRemoteDebugServerEvent4Init) == 0) {
      const Json::Value &data = value[kKeyData];
      if (data.isInt()) {
        int client_id = data.asInt();
        std::optional<std::string> connector_version;
        if (value.isMember("connector_version")) {
          const Json::Value &version_value = value["connector_version"];
          connector_version =
              version_value.isString() ? version_value.asString() : "";
        }
        return CreateProtocolBody4Init(client_id, connector_version);
      }
    }
    if (eventStr.compare(kRemoteDebugServerEvent4Registered) == 0) {
      return CreateProtocolBody4Registerd();
    }
    if (eventStr.compare(kRemoteDebugServerEvent4RoomJoined) == 0) {
      const Json::Value &data = value[kKeyData];
      if (data.isObject()) {
        const Json::Value &join_client_id = data[kKeyId];
        const Json::Value &join_room_id = data[kKeyRoom];
        if (join_client_id.isInt() && join_room_id.isString()) {
          return CreateProtocolBody4RoomJoined(join_room_id.asCString(),
                                               join_client_id.asInt());
        }
      }
    }
    if (eventStr.compare(kRemoteDebugServerEvent4ChangeRoomServer) == 0) {
      const Json::Value &data = value[kKeyData];
      if (data.isObject()) {
        const Json::Value &client_id = data[kKeyId];
        const Json::Value &room_id = data[kKeyRoom];
        const Json::Value &url = data[kKeyUrl];
        if (client_id.isInt() && room_id.isString() && url.isString()) {
          return CreateProtocolBody4ChangeRoomServer(
              client_id.asInt(), room_id.asString(), url.asString());
        }
      }
    }
    if (eventStr.compare(kRemoteDebugServerEvent4Custom) == 0) {
      const Json::Value &data = value[kKeyData];
      if (data.isObject()) {
        const Json::Value &message_type = data[kKeyType];
        const Json::Value &sender = data[kKeySender];
        const Json::Value &payload = data[kKeyData];
        if (message_type.isString() && sender.isInt()) {
          const std::string type = message_type.asString();

          // Shared by session (>= 1.0) and legacy protocols: OpenCard and App.
          if (type == kRemoteDebugProtocolBodyData4Custom4OpenCard) {
            if (payload.isObject()) {
              const Json::Value &open_type = payload[kKeyType];
              const Json::Value &open_url = payload[kKeyUrl];
              if (open_type.isString() && open_url.isString()) {
                return CreateProtocolBody4Custom(
                    kRemoteDebugProtocolBodyData4Custom4OpenCard,
                    open_type.asString(), open_url.asString());
              }
            }
            return nullptr;
          }

          if (type == kRemoteDebugProtocolBodyData4Custom4MessageHandler) {
            if (payload.isObject()) {
              const Json::Value &client_id = payload[kKeyClientId];
              const Json::Value &message = payload[kKeyMessage];
              const Json::Value &method = message[kKeyMethod];
              const Json::Value &params = message[kKeyParams];
              const Json::Value &message_id = message[kKeyId];
              if ((!method.isString()) || (!params.isObject()) ||
                  (!client_id.isInt()) || (!message_id.isInt())) {
                LOGW("App protocol: method, params or message_id is not valid");
                return nullptr;
              }
              std::string params_string = params.toStyledString();
              std::shared_ptr<AppMessageData> app_message_data =
                  std::make_shared<AppMessageData>(method.asString(),
                                                   message_id.asInt(),
                                                   params_string, kParams);
              auto app_protocol_data = std::make_shared<AppProtocolData>(
                  client_id.asInt(), app_message_data);
              return CreateProtocolBody4AppMessage(type, sender.asInt(),
                                                   app_protocol_data);
            }
            return nullptr;
          }

          if (is_session_protocol) {
            if (type == kRemoteDebugProtocolBodyData4Custom4ListTargets) {
              return ParseListTargetsPayload(eventStr, type, sender.asInt(),
                                             payload);
            }
            if (type == kRemoteDebugProtocolBodyData4Custom4CreateSession) {
              auto session = CustomData4CreateSession::Parse(payload);
              return session ? CreateProtocolBody4CreateSession(sender.asInt(),
                                                                session)
                             : nullptr;
            }
            if (type == kRemoteDebugProtocolBodyData4Custom4SessionCreated) {
              auto session = CustomData4SessionCreated::Parse(payload);
              return session ? CreateProtocolBody4SessionCreated(sender.asInt(),
                                                                 session)
                             : nullptr;
            }
            if (type == kRemoteDebugProtocolBodyData4Custom4DestroySession) {
              auto session = CustomData4DestroySession::Parse(payload);
              return session ? CreateProtocolBody4DestroySession(sender.asInt(),
                                                                 session)
                             : nullptr;
            }
            if (type == kRemoteDebugProtocolBodyData4Custom4SessionDestroyed) {
              auto session = CustomData4SessionDestroyed::Parse(payload);
              return session ? CreateProtocolBody4SessionDestroyed(
                                   sender.asInt(), session)
                             : nullptr;
            }
            if (type == kRemoteDebugProtocolBodyData4CDP) {
              if (!payload.isObject()) {
                return nullptr;
              }
              const bool is_global_target =
                  !payload.isMember(kLegacyTargetId) &&
                  payload[kKeyTargetId].isInt() &&
                  payload[kKeyTargetId].asInt() == kGlobalTargetId;
              return ParseRoutedCustomPayload(type, sender.asInt(), payload,
                                              is_global_target);
            }
            return ParseRoutedCustomPayload(type, sender.asInt(), payload,
                                            /*use_target_id_key=*/true);
          }

          // Legacy protocol: StopAtEntry, ListSession, CDP and extensions.
          if (type == kRemoteDebugProtocolBodyData4Custom4D2RStopAtEntry ||
              type == kRemoteDebugProtocolBodyData4Custom4D2RStopLepusAtEntry) {
            if (payload.isObject()) {
              const Json::Value &client_id = payload[kKeyClientId];
              const Json::Value &stop_at_entry = payload[kKeyStopAtEntry];
              if (client_id.isInt() && stop_at_entry.isBool()) {
                return CreateProtocolBody4Custom(type, client_id.asInt(),
                                                 stop_at_entry.asBool());
              }
            }
            return nullptr;
          }
          if (type == kRemoteDebugProtocolBodyData4Custom4LegacyListSessions) {
            return ParseListTargetsPayload(eventStr, type, sender.asInt(),
                                           payload);
          }
          return ParseRoutedCustomPayload(type, sender.asInt(), payload,
                                          /*use_target_id_key=*/false);
        }
      }
    }
  }
  return nullptr;
}

std::string Stringify(const std::shared_ptr<RemoteDebugProtocolBody> body) {
  return Stringify(body, -1);
}

std::string Stringify(const std::shared_ptr<RemoteDebugProtocolBody> body,
                      int mark) {
  Json::Value root;
  if (mark > -1) {
    root[kKeyMark] = mark;
  }
  root[kKeyEvent] = body->event_;
  if (body->IsProtocolBody4Init()) {
    body->AsInit()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4Register()) {
    body->AsRegister()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4Registered()) {
    body->AsRegistered()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4RoomJoined()) {
    body->AsRoomJoined()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4JoinRoom()) {
    body->AsJoinRoom()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4ChangeRoomServer()) {
    body->AsChangeRoomServer()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4ChangeRoomServerAck()) {
    body->AsChangeRoomServerAck()->Stringify(root[kKeyData]);
  }
  if (body->IsProtocolBody4Custom()) {
    body->AsCustom()->Stringify(root[kKeyData]);
  }
  std::string str = root.toStyledString();
  return str;
}

}  // namespace RemoteDebugProtocol
}  // namespace protocol
}  // namespace debugrouter
