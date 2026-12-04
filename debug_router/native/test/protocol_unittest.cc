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
    auto body = RemoteDebugProtocol::Parse(wire);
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
    auto body = RemoteDebugProtocol::Parse(wire);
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
  auto body = RemoteDebugProtocol::Parse(failure);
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
  auto request = RemoteDebugProtocol::Parse(destroy);
  ASSERT_NE(request, nullptr);
  ASSERT_TRUE(request->AsCustom()->Is4DestroySession());
  auto request_data = request->AsCustom()->AsDestroySession();
  ASSERT_NE(request_data, nullptr);
  EXPECT_EQ(request_data->session_id_, 12);
  EXPECT_EQ(Encode(RemoteDebugProtocol::CreateProtocolBody4DestroySession(
                request->AsCustom()->client_id_, request_data)),
            destroy);

  auto destroyed = Customized("SessionDestroyed", payload);
  auto reply = RemoteDebugProtocol::Parse(destroyed);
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
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, Json::Value(1))),
              nullptr);
    for (const char* id : ids) {
      SCOPED_TRACE(id);
      auto invalid = payload;
      invalid.removeMember(id);
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, invalid)), nullptr);
      invalid[id] = "7";
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, invalid)), nullptr);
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
      EXPECT_EQ(RemoteDebugProtocol::Parse(Customized(type, invalid)), nullptr);
    }
  }
  for (const char* error :
       {"null", "[]", R"({"code":4})", R"({"message":"bad"})",
        R"({"code":"4","message":"bad"})", R"({"code":4,"message":0})"}) {
    SCOPED_TRACE(error);
    auto invalid = payload;
    invalid["error"] = ParseJson(error);
    EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("SessionCreated", invalid)),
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

  data->include_target_id_ = true;
  expected[0]["target_id"] = 7;
  auto expanded = Encode(body);
  EXPECT_EQ(expanded["data"]["data"], expected);
  EXPECT_EQ(expanded["data"]["signature"].asString(),
            "a8eda7c36ce0fa69f4bdd13ea6846049");
}

TEST(SessionProtocolTest, SessionControlTypesCanUseGenericCdpPayload) {
  const auto data =
      ParseJson(R"({"client_id":23,"session_id":12,"message":"data"})");
  auto cdp = std::make_shared<CustomData4CDP>();
  cdp->target_id_ = 12;
  cdp->client_id_ = 23;
  cdp->message_ = "data";

  for (const char* type : {"CreateSession", "SessionCreated", "DestroySession",
                           "SessionDestroyed"}) {
    SCOPED_TRACE(type);
    auto body = RemoteDebugProtocol::CreateProtocolBody4Custom(type, 91, cdp);
    EXPECT_EQ(Encode(body), Customized(type, data));
  }
}

TEST(SessionProtocolTest, ExtensionRoundTripsTargetKeyAndPrefersTargetId) {
  auto payload = ParseJson(R"({"client_id":23,"message":"data"})");
  for (const std::string key : {"target_id", "session_id"}) {
    auto input = payload;
    input[key] = 7;
    auto wire = Customized("xdb_jsb", input);
    auto body = RemoteDebugProtocol::Parse(wire);
    ASSERT_NE(body, nullptr);
    auto extension = body->AsCustom()->AsExtension();
    ASSERT_NE(extension, nullptr);
    EXPECT_EQ(extension->target_id_, 7);
    EXPECT_EQ(extension->use_target_id_key_, key == "target_id");
    EXPECT_EQ(Encode(body), wire);
  }

  payload["target_id"] = 7;
  payload["session_id"] = 12;
  auto body = RemoteDebugProtocol::Parse(Customized("xdb_jsb", payload));
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->AsCustom()->AsExtension()->target_id_, 7);
  payload["target_id"] = "invalid";
  EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("xdb_jsb", payload)),
            nullptr);
}

TEST(SessionProtocolTest, CDPUsesOnlySessionId) {
  auto payload =
      ParseJson(R"({"client_id":23,"target_id":7,"message":"data"})");
  EXPECT_EQ(RemoteDebugProtocol::Parse(Customized("CDP", payload)), nullptr);

  payload["session_id"] = 12;
  auto body = RemoteDebugProtocol::Parse(Customized("CDP", payload));
  ASSERT_NE(body, nullptr);
  auto cdp = body->AsCustom()->AsCDP();
  ASSERT_NE(cdp, nullptr);
  EXPECT_EQ(cdp->target_id_, 12);
  EXPECT_FALSE(cdp->use_target_id_key_);
  payload.removeMember("target_id");
  EXPECT_EQ(Encode(body), Customized("CDP", payload));
}

}  // namespace
}  // namespace protocol
}  // namespace debugrouter
