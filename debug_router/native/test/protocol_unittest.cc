// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/protocol/protocol.h"

#include <initializer_list>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "json/reader.h"

namespace debugrouter {
namespace protocol {
namespace {

TEST(ProtocolVersionTest, NegotiatesLegacyAndCompatibleVersions) {
  Json::Value init(Json::objectValue);
  init["event"] = "Initialize";
  init["data"] = 12;

  auto legacy = RemoteDebugProtocol::Parse(init);
  ASSERT_NE(legacy, nullptr);
  EXPECT_FALSE(legacy->AsInit()->negotiated_version_);
  EXPECT_EQ(legacy->AsInit()->client_id_, 12u);

  const std::pair<std::string, ProtocolVersion> versions[] = {
      {"connector_1_0", {1, 0}},
      {"connector_2_0", {1, 0}},
      {"connector_0_9", {0, 9}},
  };
  for (const auto& [version, expected] : versions) {
    init["connector_version"] = version;
    auto body = RemoteDebugProtocol::Parse(init);
    ASSERT_NE(body, nullptr);
    ASSERT_TRUE(body->AsInit()->negotiated_version_);
    EXPECT_EQ(*body->AsInit()->negotiated_version_, expected);
  }
}

TEST(ProtocolVersionTest, RejectsInvalidConnectorVersions) {
  Json::Value init(Json::objectValue);
  init["event"] = "Initialize";
  init["data"] = 12;

  for (const auto& version :
       {"", "connector_1_x", "connector_4294967296_0", "connector_1_0_extra"}) {
    init["connector_version"] = version;
    EXPECT_EQ(RemoteDebugProtocol::Parse(init), nullptr);
  }

  init["connector_version"] = Json::Value();
  EXPECT_EQ(RemoteDebugProtocol::Parse(init), nullptr);
}

TEST(ProtocolVersionTest, OmitsUnnegotiatedVersionAndPreservesRegisterData) {
  auto body = RemoteDebugProtocol::CreateProtocolBody4Register(
      12, {{"App", "demo"}}, true);
  Json::Value message;
  ASSERT_TRUE(
      Json::Reader().parse(RemoteDebugProtocol::Stringify(body), message));

  EXPECT_EQ(message["event"].asString(), "Register");
  EXPECT_FALSE(message.isMember("sdk_version"));
  Json::Value expected_data(Json::objectValue);
  expected_data["id"] = 12;
  expected_data["type"] = "runtime";
  expected_data["reconnect"] = true;
  expected_data["info"]["App"] = "demo";
  EXPECT_EQ(message["data"], expected_data);
}

Json::Value ParseJson(const std::string& json) {
  Json::Value value;
  EXPECT_TRUE(Json::Reader().parse(json, value));
  return value;
}

Json::Value Customized(const char* type, const Json::Value& payload) {
  Json::Value message;
  message["event"] = "Customized";
  message["data"]["sender"] = 91;
  message["data"]["type"] = type;
  message["data"]["data"] = payload;
  return message;
}

Json::Value Encode(const std::shared_ptr<RemoteDebugProtocolBody>& body) {
  return ParseJson(RemoteDebugProtocol::Stringify(body));
}

TEST(SessionProtocolTest, CreateSessionRoundTripsOptionalRequestId) {
  const std::optional<std::string> request_ids[] = {std::nullopt, "", "req-1"};
  for (const auto& request_id : request_ids) {
    auto payload = ParseJson(R"({"client_id":23,"target_id":-1})");
    if (request_id) {
      payload["request_id"] = *request_id;
    }
    auto wire = Customized("CreateSession", payload);
    EXPECT_EQ(RemoteDebugProtocol::Parse(wire, false), nullptr);
    auto body = RemoteDebugProtocol::Parse(wire, true);
    ASSERT_NE(body, nullptr);
    auto custom = body->AsCustom();
    ASSERT_TRUE(custom->Is4CreateSession());
    auto data = custom->AsCreateSession();
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(custom->client_id_, 91u);
    EXPECT_EQ(data->client_id_, 23u);
    EXPECT_EQ(data->target_id_, -1);
    EXPECT_EQ(data->request_id_, request_id);
    EXPECT_EQ(Encode(RemoteDebugProtocol::CreateProtocolBody4CreateSession(
                  custom->client_id_, data)),
              wire);
  }
}

TEST(SessionProtocolTest, SessionCreatedRoundTripsSuccessAndFailure) {
  auto payload = ParseJson(R"({"client_id":23,"target_id":7,"session_id":12})");
  const std::optional<std::string> request_ids[] = {std::nullopt, "req-1"};
  for (const auto& request_id : request_ids) {
    auto success = payload;
    if (request_id) {
      success["request_id"] = *request_id;
    }
    auto wire = Customized("SessionCreated", success);
    auto body = RemoteDebugProtocol::Parse(wire, true);
    ASSERT_NE(body, nullptr);
    auto custom = body->AsCustom();
    ASSERT_TRUE(custom->Is4SessionCreated());
    auto data = custom->AsSessionCreated();
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(data->client_id_, 23u);
    EXPECT_EQ(data->target_id_, 7);
    EXPECT_EQ(data->session_id_, 12);
    EXPECT_EQ(data->request_id_, request_id);
    EXPECT_FALSE(data->error_code_);
    EXPECT_FALSE(data->error_message_);
    EXPECT_EQ(Encode(RemoteDebugProtocol::CreateProtocolBody4SessionCreated(
                  custom->client_id_, data)),
              wire);
  }

  payload["session_id"] = -1;
  payload["request_id"] = "req-2";
  payload["error"] = ParseJson(R"({"code":0,"message":"target missing"})");
  auto failure = Customized("SessionCreated", payload);
  auto body = RemoteDebugProtocol::Parse(failure, true);
  ASSERT_NE(body, nullptr);
  auto data = body->AsCustom()->AsSessionCreated();
  ASSERT_NE(data, nullptr);
  EXPECT_EQ(data->session_id_, -1);
  EXPECT_EQ(data->error_code_, 0);
  EXPECT_EQ(data->error_message_, "target missing");
  EXPECT_EQ(Encode(body), failure);

  data->error_message_.reset();
  failure["data"]["data"]["error"]["message"] = "";
  EXPECT_EQ(Encode(body), failure);
}

TEST(SessionProtocolTest, DestroySessionAndSessionDestroyedRoundTrip) {
  auto payload = ParseJson(R"({"client_id":23,"session_id":12})");
  auto destroy = Customized("DestroySession", payload);
  auto request = RemoteDebugProtocol::Parse(destroy, true);
  ASSERT_NE(request, nullptr);
  ASSERT_TRUE(request->AsCustom()->Is4DestroySession());
  auto request_data = request->AsCustom()->AsDestroySession();
  ASSERT_NE(request_data, nullptr);
  EXPECT_EQ(request_data->session_id_, 12);
  EXPECT_EQ(Encode(RemoteDebugProtocol::CreateProtocolBody4DestroySession(
                request->AsCustom()->client_id_, request_data)),
            destroy);

  auto destroyed = Customized("SessionDestroyed", payload);
  auto reply = RemoteDebugProtocol::Parse(destroyed, true);
  ASSERT_NE(reply, nullptr);
  ASSERT_TRUE(reply->AsCustom()->Is4SessionDestroyed());
  auto reply_data = reply->AsCustom()->AsSessionDestroyed();
  ASSERT_NE(reply_data, nullptr);
  EXPECT_EQ(reply_data->session_id_, 12);
  EXPECT_EQ(Encode(RemoteDebugProtocol::CreateProtocolBody4SessionDestroyed(
                reply->AsCustom()->client_id_, reply_data)),
            destroyed);
}

TEST(SessionProtocolTest, RejectsMalformedControlPayloads) {
  // Include a message so an invalid control could otherwise parse as an
  // extension.
  const auto payload = ParseJson(
      R"({"client_id":23,"session_id":12,"target_id":7,"message":"data"})");
  auto check_ids = [&](const char* type,
                       std::initializer_list<const char*> ids) {
    SCOPED_TRACE(type);
    EXPECT_EQ(
        RemoteDebugProtocol::Parse(Customized(type, Json::Value(1)), true),
        nullptr);
    for (const char* id : ids) {
      SCOPED_TRACE(id);
      auto invalid = payload;
      invalid.removeMember(id);
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, invalid), true),
                nullptr);
      invalid[id] = "7";
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, invalid), true),
                nullptr);
    }
  };
  check_ids("CreateSession", {"client_id", "target_id"});
  check_ids("SessionCreated", {"client_id", "target_id", "session_id"});
  check_ids("DestroySession", {"client_id", "session_id"});
  check_ids("SessionDestroyed", {"client_id", "session_id"});

  for (const char* type : {"CreateSession", "SessionCreated"}) {
    for (const auto& request_id : {Json::Value(), Json::Value(1)}) {
      auto invalid = payload;
      invalid["request_id"] = request_id;
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, invalid), true),
                nullptr);
    }
  }
  for (const char* error :
       {"null", "[]", R"({"code":4})", R"({"message":"bad"})",
        R"({"code":"4","message":"bad"})", R"({"code":4,"message":0})"}) {
    SCOPED_TRACE(error);
    auto invalid = payload;
    invalid["error"] = ParseJson(error);
    EXPECT_EQ(
        RemoteDebugProtocol::Parse(Customized("SessionCreated", invalid), true),
        nullptr);
  }
}

TEST(SessionProtocolTest,
     MalformedControlMessagesNeverFallThroughToExtensions) {
  const auto payload = ParseJson(
      R"({"client_id":23,"session_id":12,"target_id":7,"message":{}})");
  for (bool modern : {false, true}) {
    SCOPED_TRACE(modern);
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("App", payload), modern),
              nullptr);
    for (const char* key : {"url", "type"}) {
      SCOPED_TRACE(key);
      auto card = payload;
      card["url"] = "app://demo";
      card["type"] = "page";
      card.removeMember(key);
      EXPECT_EQ(
          RemoteDebugProtocol::Parse(Customized("OpenCard", card), modern),
          nullptr);
      card[key] = 1;
      EXPECT_EQ(
          RemoteDebugProtocol::Parse(Customized("OpenCard", card), modern),
          nullptr);
    }
  }

  for (const char* type : {"D2RStopAtEntry", "D2RStopLepusAtEntry"}) {
    SCOPED_TRACE(type);
    auto stop = payload;
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, stop), false),
              nullptr);
    stop["stop_at_entry"] = "true";
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, stop), false),
              nullptr);
    const auto legacy = ParseJson(R"({"client_id":23,"stop_at_entry":true})");
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, legacy), true),
              nullptr);
  }
}

TEST(SessionProtocolTest, SessionListSignsTheAdvertisedTargetFields) {
  auto data = std::make_shared<CustomData4TargetList>();
  data->list_.push_back(
      std::make_shared<TargetInfo>(TargetInfo{7, "app://demo", "page"}));
  auto body =
      RemoteDebugProtocol::CreateProtocolBody4Custom("SessionList", 91, data);
  auto expected =
      ParseJson(R"([{"session_id":7,"type":"page","url":"app://demo"}])");

  auto legacy = Encode(body);
  EXPECT_EQ(legacy["data"]["data"], expected);
  EXPECT_EQ(legacy["data"]["signature"].asString(),
            "72aef98e7e92d8be1470e98350eec4f7");

  body = RemoteDebugProtocol::CreateProtocolBody4Custom("TargetList", 91, data);
  auto modern = Encode(body);
  EXPECT_EQ(modern["data"]["type"], "TargetList");
  EXPECT_EQ(modern["data"]["data"],
            ParseJson(R"([{"target_id":7,"type":"page","url":"app://demo"}])"));
  EXPECT_FALSE(modern["data"].isMember("signature"));
}

TEST(SessionProtocolTest, ParsesNewAndLegacyListRequestsDistinctly) {
  auto payload = ParseJson(R"({"client_id":23})");
  for (const bool modern : {false, true}) {
    const char* type = modern ? "ListTarget" : "ListSession";
    auto wire = Customized(type, payload);
    EXPECT_EQ(RemoteDebugProtocol::Parse(wire, !modern), nullptr);
    auto body = RemoteDebugProtocol::Parse(wire, modern);
    ASSERT_NE(body, nullptr);
    auto custom = body->AsCustom();
    EXPECT_EQ(custom->Is4ListTargets(), modern);
    EXPECT_EQ(custom->Is4LegacyListSessions(), !modern);
    EXPECT_EQ(custom->list_targets_data_->client_id_, 23u);
  }
}

TEST(SessionProtocolTest, ExtensionUsesTargetIdInModernAndSessionIdInLegacy) {
  const auto base = ParseJson(R"({"client_id":23,"message":"data"})");
  for (const bool modern : {false, true}) {
    const char* key = modern ? "target_id" : "session_id";
    auto payload = base;
    EXPECT_EQ(
        RemoteDebugProtocol::Parse(Customized("xdb_jsb", payload), modern),
        nullptr);
    payload[modern ? "session_id" : "target_id"] = 7;
    EXPECT_EQ(
        RemoteDebugProtocol::Parse(Customized("xdb_jsb", payload), modern),
        nullptr);
    payload = base;
    payload[key] = "invalid";
    EXPECT_EQ(
        RemoteDebugProtocol::Parse(Customized("xdb_jsb", payload), modern),
        nullptr);
    for (int32_t id : {7, kGlobalTargetId}) {
      payload[key] = id;
      auto wire = Customized("xdb_jsb", payload);
      auto body = RemoteDebugProtocol::Parse(wire, modern);
      ASSERT_NE(body, nullptr);
      EXPECT_EQ(body->AsCustom()->AsExtension()->use_target_id_key_, modern);
      EXPECT_EQ(body->AsCustom()->AsExtension()->target_id_, id);
      EXPECT_EQ(Encode(body), wire);
    }
  }
}

TEST(SessionProtocolTest, CDPStrictlyRequiresIntegerSessionId) {
  for (const bool modern : {false, true}) {
    auto payload =
        ParseJson(R"({"client_id":23,"target_id":7,"message":"data"})");
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("CDP", payload), modern),
              nullptr);
    for (const auto& invalid :
         {Json::Value(), Json::Value("12"), Json::Value(true)}) {
      payload["session_id"] = invalid;
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("CDP", payload), modern),
                nullptr);
    }
    payload["session_id"] = 12;
    auto body = RemoteDebugProtocol::Parse(Customized("CDP", payload), modern);
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(body->AsCustom()->AsCDP()->target_id_, 12);
    EXPECT_FALSE(body->AsCustom()->AsCDP()->use_target_id_key_);
    payload.removeMember("target_id");
    EXPECT_EQ(Encode(body), Customized("CDP", payload));

    auto global =
        ParseJson(R"({"client_id":23,"target_id":-1,"message":"data"})");
    auto wire = Customized("CDP", global);
    auto global_body = RemoteDebugProtocol::Parse(wire, modern);
    ASSERT_EQ(global_body != nullptr, modern);
    if (modern) {
      EXPECT_EQ(global_body->AsCustom()->AsCDP()->target_id_, kGlobalTargetId);
      EXPECT_TRUE(global_body->AsCustom()->AsCDP()->use_target_id_key_);
      EXPECT_EQ(Encode(global_body), wire);
    }
    global["session_id"] = "invalid";
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("CDP", global), modern),
              nullptr);
  }
}

}  // namespace
}  // namespace protocol
}  // namespace debugrouter
