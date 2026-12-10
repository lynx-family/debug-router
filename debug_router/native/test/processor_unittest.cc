// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/processor/processor.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "json/reader.h"

namespace debugrouter {
namespace processor {
namespace {

constexpr char kSessionInit[] =
    R"({"event":"Initialize","data":101,"connector_version":"connector_1_0"})";
constexpr char kCreateSession[] = R"({
  "event":"Customized","data":{"type":"CreateSession","sender":1,
  "data":{"client_id":101,"target_id":7,"request_id":"request-42"}}
})";

class MockTransceiver final : public core::MessageTransceiver {
 public:
  explicit MockTransceiver(std::string room_id)
      : room_id_(std::move(room_id)) {}

  bool Connect(const std::string &) override { return false; }
  void Disconnect() override {}
  void Send(const std::string &data) override { sent_messages.push_back(data); }
  std::string GetRoomId() const override { return room_id_; }
  core::ConnectionType GetType() override {
    return core::ConnectionType::kWebSocket;
  }

  std::vector<std::string> sent_messages;

 private:
  std::string room_id_;
};

class MockMessageHandler final : public MessageHandler {
 public:
  std::unordered_map<std::string, std::string> GetClientInfo() override {
    return {{"App", "DemoApp"}};
  }

  std::unordered_map<int, std::string> GetTargetList() override {
    return targets;
  }

  void OnConnectionInitialized(
      const core::MessageTransceiverPtr &source) override {
    initialized_source = source;
  }

  CreateSessionResult CreateSession(const core::MessageTransceiverPtr &source,
                                    int32_t target_id) override {
    create_source = source;
    create_target = target_id;
    return create_result;
  }

  void OnMessage(const core::MessageTransceiverPtr &source,
                 const std::string &type, int target_id,
                 const std::string &message) override {
    message_source = source;
    message_type = type;
    message_target = target_id;
    message_body = message;
  }

  void OnLegacyCDPMessage(const core::MessageTransceiverPtr &source,
                          int32_t target_id,
                          const std::string &message) override {
    legacy_cdp_source = source;
    legacy_cdp_target = target_id;
    legacy_cdp_body = message;
  }

  void OnSessionMessage(const core::MessageTransceiverPtr &source,
                        const std::string &type, int32_t session_id,
                        const std::string &message) override {
    session_source = source;
    session_type = type;
    session_id_ = session_id;
    session_body = message;
  }

  void DestroySession(const core::MessageTransceiverPtr &source,
                      int32_t session_id) override {
    destroy_source = source;
    destroyed_session_id = session_id;
  }

  void OpenCard(const std::string &url) override { opened_url = url; }
  void ChangeRoomServer(const std::string &, const std::string &) override {}
  void ReportError(const std::string &) override {}

  std::string HandleAppAction(const std::string &,
                              const std::string &) override {
    return R"({"handled":true})";
  }

  std::unordered_map<int, std::string> targets{
      {7, R"({"type":"LynxView","url":"https://example.com/app"})"}};
  std::string opened_url;
  core::MessageTransceiverPtr initialized_source;
  core::MessageTransceiverPtr message_source;
  std::string message_type;
  int32_t message_target = -1;
  std::string message_body;
  core::MessageTransceiverPtr legacy_cdp_source;
  int32_t legacy_cdp_target = -1;
  std::string legacy_cdp_body;
  core::MessageTransceiverPtr create_source;
  core::MessageTransceiverPtr session_source;
  core::MessageTransceiverPtr destroy_source;
  std::string session_type;
  std::string session_body;
  int32_t session_id_ = -1;
  int32_t destroyed_session_id = -1;
  int32_t create_target = -1;
  CreateSessionResult create_result{17, std::nullopt, std::nullopt};
};

Json::Value ParseJson(const std::string &text) {
  Json::Value value;
  EXPECT_TRUE(Json::Reader().parse(text, value));
  return value;
}

TEST(ProcessorTest, IsolatesClientIdAndProtocolVersionPerConnection) {
  MockMessageHandler handler;
  auto conn_a = std::make_shared<MockTransceiver>("room-a");
  auto conn_b = std::make_shared<MockTransceiver>("room-b");
  Processor processor_a(conn_a, &handler);
  Processor processor_b(conn_b, &handler);

  processor_a.Process(
      R"({
        "event": "Initialize",
        "data": 101,
        "connector_version": "connector_0_9"
      })");
  ASSERT_EQ(conn_a->sent_messages.size(), 1u);
  Json::Value reg_a = ParseJson(conn_a->sent_messages[0]);
  EXPECT_EQ(reg_a["event"].asString(), "Register");
  EXPECT_EQ(reg_a["data"]["id"].asUInt(), 101u);
  EXPECT_EQ(reg_a["data"]["sdk_version"].asString(), "debug-router-sdk_0_9");

  processor_b.Process(R"({"event":"Initialize","data":202})");
  ASSERT_EQ(conn_b->sent_messages.size(), 1u);
  Json::Value reg_b = ParseJson(conn_b->sent_messages[0]);
  EXPECT_EQ(reg_b["event"].asString(), "Register");
  EXPECT_EQ(reg_b["data"]["id"].asUInt(), 202u);
  EXPECT_FALSE(reg_b["data"].isMember("sdk_version"));

  const char *cdp_for_101 = R"({
    "event": "Customized",
    "data": {
      "type": "CDP",
      "sender": 1,
      "data": {"client_id": 101, "session_id": 7, "message": "{\"ping\":1}"}
    }
  })";
  processor_b.Process(cdp_for_101);
  EXPECT_EQ(handler.message_source, nullptr);
  EXPECT_EQ(handler.legacy_cdp_source, nullptr);

  processor_a.Process(cdp_for_101);
  EXPECT_EQ(handler.legacy_cdp_source, conn_a);
  EXPECT_EQ(handler.message_source, nullptr);
  EXPECT_EQ(handler.session_source, nullptr);

  Json::Value wrapped_a =
      ParseJson(processor_a.WrapLegacyCustomizedMessage("CDP", 7, "msg-a", 11));
  EXPECT_EQ(wrapped_a["event"].asString(), "Customized");
  EXPECT_EQ(wrapped_a["data"]["sender"].asUInt(), 101u);
  EXPECT_EQ(wrapped_a["data"]["data"]["client_id"].asUInt(), 101u);

  Json::Value wrapped_b =
      ParseJson(processor_b.WrapLegacyCustomizedMessage("CDP", 7, "msg-b", 12));
  EXPECT_EQ(wrapped_b["event"].asString(), "Customized");
  EXPECT_EQ(wrapped_b["data"]["sender"].asUInt(), 202u);
  EXPECT_EQ(wrapped_b["data"]["data"]["client_id"].asUInt(), 202u);
}

TEST(ProcessorTest, RoutesRoomTargetsAndRepliesToSourceConnection) {
  MockMessageHandler handler;
  auto conn_a = std::make_shared<MockTransceiver>("room-a");
  auto conn_b = std::make_shared<MockTransceiver>("");
  Processor processor_a(conn_a, &handler);
  Processor processor_b(conn_b, &handler);

  processor_a.Process(kSessionInit);
  processor_b.Process(R"({"event":"Initialize","data":202})");
  conn_a->sent_messages.clear();
  conn_b->sent_messages.clear();

  processor_a.Process(R"({"event":"Registered"})");
  EXPECT_TRUE(conn_b->sent_messages.empty());
  processor_b.Process(R"({"event":"Registered"})");
  ASSERT_EQ(conn_a->sent_messages.size(), 1u);
  ASSERT_EQ(conn_b->sent_messages.size(), 1u);
  Json::Value join_a = ParseJson(conn_a->sent_messages[0]);
  Json::Value join_b = ParseJson(conn_b->sent_messages[0]);
  EXPECT_EQ(join_a["event"].asString(), "JoinRoom");
  EXPECT_EQ(join_a["data"].asString(), "room-a");
  EXPECT_EQ(join_b["event"].asString(), "JoinRoom");
  EXPECT_EQ(join_b["data"].asString(), "");

  conn_a->sent_messages.clear();
  conn_b->sent_messages.clear();

  processor_a.Process(
      R"({"event":"RoomJoined","data":{"id":101,"room":"room-a"}})");
  ASSERT_EQ(conn_a->sent_messages.size(), 1u);
  EXPECT_TRUE(conn_b->sent_messages.empty());
  Json::Value list_a = ParseJson(conn_a->sent_messages[0]);
  EXPECT_EQ(list_a["event"].asString(), "Customized");
  EXPECT_EQ(list_a["data"]["type"].asString(), "TargetList");
  EXPECT_EQ(list_a["data"]["sender"].asUInt(), 101u);
  EXPECT_EQ(list_a["data"]["data"][0]["target_id"], Json::Value(7));
  EXPECT_FALSE(list_a["data"]["data"][0].isMember("session_id"));
  EXPECT_FALSE(list_a["data"].isMember("signature"));

  processor_b.FlushTargetList();
  ASSERT_EQ(conn_b->sent_messages.size(), 1u);
  const auto list_b = ParseJson(conn_b->sent_messages[0]);
  EXPECT_EQ(list_b["data"]["data"][0]["session_id"], Json::Value(7));
  EXPECT_FALSE(list_b["data"]["data"][0].isMember("target_id"));
  conn_b->sent_messages.clear();

  conn_a->sent_messages.clear();

  processor_a.Process(
      R"({
        "event": "ChangeRoomServer",
        "data": {
          "id": 101,
          "room": "room-next",
          "url": "ws://127.0.0.1:9000/ws"
        }
      })");

  ASSERT_EQ(conn_a->sent_messages.size(), 1u);
  EXPECT_TRUE(conn_b->sent_messages.empty());
  Json::Value ack = ParseJson(conn_a->sent_messages[0]);
  EXPECT_EQ(ack["event"].asString(), "ChangeRoomServerAck");
  EXPECT_EQ(ack["data"].asUInt(), 101u);

  conn_a->sent_messages.clear();
  processor_b.Process(
      R"({
        "event": "Customized",
        "data": {
          "type": "App",
          "sender": 77,
          "data": {
            "client_id": 202,
            "message": {"id": 55, "method": "Demo.Echo", "params": {}}
          }
        }
      })");

  EXPECT_TRUE(conn_a->sent_messages.empty());
  ASSERT_EQ(conn_b->sent_messages.size(), 1u);
  Json::Value app_reply = ParseJson(conn_b->sent_messages[0]);
  EXPECT_EQ(app_reply["event"].asString(), "Customized");
  EXPECT_EQ(app_reply["data"]["type"].asString(), "App");
  EXPECT_EQ(app_reply["data"]["data"]["client_id"].asUInt(), 202u);
}

TEST(ProcessorTest, RepliesToCreateSessionWithHandlerResult) {
  MockMessageHandler handler;
  auto conn = std::make_shared<MockTransceiver>("");
  Processor processor(conn, &handler);
  processor.Process(kSessionInit);
  conn->sent_messages.clear();

  processor.Process(kCreateSession);
  ASSERT_EQ(conn->sent_messages.size(), 1u);
  EXPECT_EQ(handler.create_source, conn);
  EXPECT_EQ(handler.create_target, 7);
  const auto reply = ParseJson(conn->sent_messages.front());
  EXPECT_EQ(reply["event"], "Customized");
  EXPECT_EQ(reply["data"]["type"], "SessionCreated");
  EXPECT_EQ(reply["data"]["sender"].asUInt(), 101u);
  const auto &success = reply["data"]["data"];
  EXPECT_EQ(success["client_id"].asUInt(), 101u);
  EXPECT_EQ(success["target_id"], Json::Value(7));
  EXPECT_EQ(success["session_id"], Json::Value(17));
  EXPECT_EQ(success["request_id"], "request-42");
  EXPECT_FALSE(success.isMember("error"));

  handler.create_result = {-1, -1, "create session rejected"};
  processor.Process(kCreateSession);
  ASSERT_EQ(conn->sent_messages.size(), 2u);
  const auto failure = ParseJson(conn->sent_messages.back())["data"];
  EXPECT_EQ(failure["type"], "SessionCreated");
  EXPECT_EQ(failure["data"]["session_id"], Json::Value(-1));
  EXPECT_EQ(failure["data"]["request_id"], "request-42");
  EXPECT_EQ(failure["data"]["error"]["code"], Json::Value(-1));
  EXPECT_EQ(failure["data"]["error"]["message"], "create session rejected");
}

TEST(ProcessorTest, RepliesToCreateSessionWithoutMessageHandler) {
  auto conn = std::make_shared<MockTransceiver>("");
  Processor processor(conn, nullptr);
  processor.Process(kSessionInit);
  processor.Process(kCreateSession);
  ASSERT_EQ(conn->sent_messages.size(), 1u);
  const auto reply = ParseJson(conn->sent_messages.front())["data"];
  EXPECT_EQ(reply["type"], "SessionCreated");
  EXPECT_EQ(reply["data"]["session_id"], Json::Value(-1));
  EXPECT_EQ(reply["data"]["error"]["code"], Json::Value(-1));
  EXPECT_EQ(reply["data"]["error"]["message"], "message handler unavailable");
}

TEST(ProcessorTest, IgnoresCreateSessionForLegacyOrDifferentClient) {
  for (
      const char *init :
      {R"({"event":"Initialize","data":101})",
       R"({"event":"Initialize","data":101,"connector_version":"connector_0_9"})",
       R"({"event":"Initialize","data":202,"connector_version":"connector_1_0"})"}) {
    SCOPED_TRACE(init);
    MockMessageHandler handler;
    auto conn = std::make_shared<MockTransceiver>("");
    Processor processor(conn, &handler);
    processor.Process(init);
    conn->sent_messages.clear();
    processor.Process(kCreateSession);
    EXPECT_EQ(handler.create_source, nullptr);
    EXPECT_EQ(handler.message_source, nullptr);
    EXPECT_TRUE(conn->sent_messages.empty());
  }
}

TEST(ProcessorTest, IgnoresOtherSessionControlMessages) {
  MockMessageHandler handler;
  auto conn = std::make_shared<MockTransceiver>("");
  Processor processor(conn, &handler);
  processor.Process(kSessionInit);
  conn->sent_messages.clear();
  auto message = ParseJson(kCreateSession);
  message["data"]["data"]["session_id"] = 17;
  for (const char *type : {"SessionCreated", "SessionDestroyed"}) {
    message["data"]["type"] = type;
    processor.Process(message.toStyledString());
  }
  EXPECT_EQ(handler.create_source, nullptr);
  EXPECT_EQ(handler.message_source, nullptr);
  EXPECT_EQ(handler.session_source, nullptr);
  EXPECT_EQ(handler.destroy_source, nullptr);
  EXPECT_TRUE(conn->sent_messages.empty());
}

TEST(ProcessorTest, RoutesCdpAndExtensionsByProtocolVersionAndClientId) {
  MockMessageHandler handler;
  auto conn = std::make_shared<MockTransceiver>("");
  Processor processor(conn, &handler);
  EXPECT_FALSE(processor.IsInitialized());
  EXPECT_EQ(handler.initialized_source, nullptr);
  processor.Process(kSessionInit);
  EXPECT_TRUE(processor.IsInitialized());
  EXPECT_EQ(handler.initialized_source, conn);

  // Modern explicit CDP -> OnSessionMessage; wrong client_id dropped.
  processor.Process(R"({"event":"Customized","data":{"type":"CDP",
    "sender":101,"data":{"client_id":101,"session_id":17,"message":"cmd"}}})");
  EXPECT_EQ(handler.session_source, conn);
  EXPECT_EQ(handler.session_type, "CDP");
  EXPECT_EQ(handler.session_id_, 17);
  EXPECT_EQ(handler.session_body, "cmd");
  EXPECT_EQ(handler.message_source, nullptr);

  handler.session_source.reset();
  processor.Process(R"({"event":"Customized","data":{"type":"CDP",
    "sender":101,"data":{"client_id":202,"session_id":17,"message":"wrong"}}})");
  processor.Process(R"({"event":"Customized","data":{"type":"xdb_jsb",
    "sender":101,"data":{"client_id":101,"session_id":19,"message":"bad-key"}}})");
  processor.Process(R"({"event":"Customized","data":{"type":"xdb_jsb",
    "sender":101,"data":{"client_id":202,"target_id":23,"message":"wrong"}}})");
  EXPECT_EQ(handler.session_source, nullptr);
  EXPECT_EQ(handler.message_source, nullptr);

  // Modern global CDP (target_id=-1) and non-CDP (target_id=23/-1) ->
  // OnMessage.
  struct TargetCase {
    const char *type;
    int target_id;
    const char *body;
  };
  for (const auto &c : {TargetCase{"CDP", -1, "global-cdp"},
                        TargetCase{"GetStopAtEntry", -1, "global-ext"},
                        TargetCase{"xdb_jsb", 23, "target-ext"}}) {
    handler.message_source.reset();
    Json::Value msg = ParseJson(
        R"({"event":"Customized","data":{"sender":101,"data":{"client_id":101}}})");
    msg["data"]["type"] = c.type;
    msg["data"]["data"]["target_id"] = c.target_id;
    msg["data"]["data"]["message"] = c.body;
    processor.Process(msg.toStyledString());
    EXPECT_EQ(handler.message_source, conn);
    EXPECT_EQ(handler.message_type, c.type);
    EXPECT_EQ(handler.message_target, c.target_id);
    EXPECT_EQ(handler.message_body, c.body);
    EXPECT_EQ(handler.session_source, nullptr);
  }

  auto legacy_conn = std::make_shared<MockTransceiver>("");
  Processor legacy(legacy_conn, &handler);
  legacy.Process(R"({"event":"Initialize","data":101})");
  EXPECT_EQ(handler.initialized_source, legacy_conn);
  auto cdp = ParseJson(R"({"event":"Customized","data":{"type":"CDP",
    "sender":101,"data":{"client_id":101,"session_id":29,"message":"legacy-cdp"}}})");
  handler.message_source.reset();
  legacy.Process(cdp.toStyledString());
  EXPECT_EQ(handler.legacy_cdp_source, legacy_conn);
  EXPECT_EQ(handler.legacy_cdp_target, 29);
  EXPECT_EQ(handler.legacy_cdp_body, "legacy-cdp");
  EXPECT_EQ(handler.message_source, nullptr);
  EXPECT_EQ(handler.session_source, nullptr);

  handler.legacy_cdp_source.reset();
  for (int invalid_target : {0, -2}) {
    cdp["data"]["data"]["session_id"] = invalid_target;
    legacy.Process(cdp.toStyledString());
    EXPECT_EQ(handler.legacy_cdp_source, nullptr);
    EXPECT_EQ(handler.message_source, nullptr);
    EXPECT_EQ(handler.session_source, nullptr);
  }
  for (const auto &c : {TargetCase{"CDP", -1, "legacy-global"},
                        TargetCase{"xdb_jsb", 31, "legacy-ext"}}) {
    handler.message_source.reset();
    Json::Value msg = ParseJson(
        R"({"event":"Customized","data":{"sender":101,"data":{"client_id":101}}})");
    msg["data"]["type"] = c.type;
    msg["data"]["data"]["session_id"] = c.target_id;
    msg["data"]["data"]["message"] = c.body;
    legacy.Process(msg.toStyledString());
    EXPECT_EQ(handler.legacy_cdp_source, nullptr);
    EXPECT_EQ(handler.message_source, legacy_conn);
    EXPECT_EQ(handler.message_type, c.type);
    EXPECT_EQ(handler.message_target, c.target_id);
    EXPECT_EQ(handler.message_body, c.body);
    EXPECT_EQ(handler.session_source, nullptr);
  }
}

TEST(ProcessorTest, DestroySessionValidatesClientAndSendsDestroyedEvent) {
  MockMessageHandler handler;
  auto conn = std::make_shared<MockTransceiver>("");
  Processor processor(conn, &handler);
  processor.Process(kSessionInit);
  processor.Process(R"({"event":"Customized","data":{"type":"DestroySession",
    "sender":1,"data":{"client_id":202,"session_id":17}}})");
  EXPECT_EQ(handler.destroy_source, nullptr);
  processor.Process(R"({"event":"Customized","data":{"type":"DestroySession",
    "sender":1,"data":{"client_id":101,"session_id":17}}})");
  EXPECT_EQ(handler.destroy_source, conn);
  EXPECT_EQ(handler.destroyed_session_id, 17);
  processor.SendSessionDestroyed(17);
  ASSERT_EQ(conn->sent_messages.size(), 2u);
  const auto destroyed = ParseJson(conn->sent_messages.back());
  EXPECT_EQ(destroyed["data"]["type"], "SessionDestroyed");
  EXPECT_EQ(destroyed["data"]["sender"], Json::Value(101));
  EXPECT_EQ(destroyed["data"]["data"]["client_id"], Json::Value(101));
  EXPECT_EQ(destroyed["data"]["data"]["session_id"], Json::Value(17));

  auto legacy_conn = std::make_shared<MockTransceiver>("");
  Processor legacy(legacy_conn, &handler);
  legacy.Process(R"({"event":"Initialize","data":101})");
  legacy_conn->sent_messages.clear();
  legacy.Process(R"({"event":"Customized","data":{"type":"DestroySession",
    "sender":1,"data":{"client_id":101,"session_id":17}}})");
  EXPECT_EQ(handler.destroy_source, conn);
  EXPECT_TRUE(legacy_conn->sent_messages.empty());
}

TEST(ProcessorTest, ListQueriesStayWithinTheirProtocolAndFilterInvalidTargets) {
  for (bool modern : {false, true}) {
    SCOPED_TRACE(modern);
    MockMessageHandler handler;
    handler.targets.emplace(8, "___UNKNOWN___");
    auto conn = std::make_shared<MockTransceiver>("");
    Processor processor(conn, &handler);
    processor.Process(modern ? kSessionInit
                             : R"({"event":"Initialize","data":101})");
    conn->sent_messages.clear();
    Json::Value query;
    query["event"] = "Customized";
    query["data"]["sender"] = 1;
    query["data"]["data"]["client_id"] = 101;
    query["data"]["type"] = modern ? "ListSession" : "ListTarget";
    processor.Process(query.toStyledString());
    EXPECT_TRUE(conn->sent_messages.empty());
    query["data"]["type"] = modern ? "ListTarget" : "ListSession";
    processor.Process(query.toStyledString());
    ASSERT_EQ(conn->sent_messages.size(), 1u);
    const auto list = ParseJson(conn->sent_messages.front())["data"];
    EXPECT_EQ(list["type"], modern ? "TargetList" : "SessionList");
    ASSERT_EQ(list["data"].size(), 1u);
    EXPECT_EQ(list["data"][0].size(), 3u);
    EXPECT_EQ(list["data"][0][modern ? "target_id" : "session_id"],
              Json::Value(7));
    EXPECT_FALSE(list["data"][0].isMember(modern ? "session_id" : "target_id"));
    EXPECT_EQ(list.isMember("signature"), !modern);
    EXPECT_EQ(handler.message_source, nullptr);
    EXPECT_EQ(handler.session_source, nullptr);
  }
}

TEST(ProcessorTest, LegacyStopAtEntryMessagesNeverEnterSessionPath) {
  for (bool modern : {false, true}) {
    for (const char *type : {"D2RStopAtEntry", "D2RStopLepusAtEntry"}) {
      MockMessageHandler handler;
      auto conn = std::make_shared<MockTransceiver>("");
      Processor processor(conn, &handler);
      processor.Process(modern ? kSessionInit
                               : R"({"event":"Initialize","data":101})");
      Json::Value message = ParseJson(R"({"event":"Customized","data":{
        "sender":1,"data":{"client_id":202,"stop_at_entry":true}}})");
      message["data"]["type"] = type;
      processor.Process(message.toStyledString());
      EXPECT_EQ(handler.message_source, nullptr);
      message["data"]["data"]["client_id"] = 101;
      processor.Process(message.toStyledString());
      EXPECT_EQ(handler.message_source, modern ? nullptr : conn);
      EXPECT_EQ(handler.session_source, nullptr);
      if (!modern) {
        EXPECT_EQ(handler.message_type, type);
        EXPECT_EQ(handler.message_target, -1);
        EXPECT_EQ(handler.message_body, "true");
      }
    }
  }
}

TEST(ProcessorTest, AppAndOpenCardRemainCommonToBothProtocols) {
  for (bool modern : {false, true}) {
    MockMessageHandler handler;
    auto conn = std::make_shared<MockTransceiver>("");
    Processor processor(conn, &handler);
    processor.Process(modern ? kSessionInit
                             : R"({"event":"Initialize","data":101})");
    conn->sent_messages.clear();
    processor.Process(R"({"event":"Customized","data":{"type":"OpenCard",
      "sender":1,"data":{"type":"url","url":"app://demo"}}})");
    EXPECT_EQ(handler.opened_url, "app://demo");
    processor.Process(R"({"event":"Customized","data":{"type":"App","sender":1,
      "data":{"client_id":101,"message":{"id":7,"method":"Echo","params":{}}}}})");
    ASSERT_EQ(conn->sent_messages.size(), 1u);
    const auto reply = ParseJson(conn->sent_messages.front())["data"];
    EXPECT_EQ(reply["type"], "App");
    EXPECT_EQ(ParseJson(reply["data"]["message"].asString())["id"],
              Json::Value(7));
    EXPECT_EQ(handler.message_source, nullptr);
    EXPECT_EQ(handler.session_source, nullptr);
  }
}

TEST(ProcessorTest, WrappersFixRouteKeyAndPreserveOnlyLegacyMarksAndStops) {
  MockMessageHandler handler;
  auto conn = std::make_shared<MockTransceiver>("");
  Processor processor(conn, &handler);
  processor.Process(kSessionInit);
  const auto session =
      ParseJson(processor.WrapSessionMessage("CDP", 17, "msg"));
  EXPECT_EQ(session["data"]["data"]["session_id"], Json::Value(17));
  EXPECT_FALSE(session["data"]["data"].isMember("target_id"));
  EXPECT_FALSE(session.isMember("mark"));
  const auto target = ParseJson(
      processor.WrapTargetMessage("xdb_jsb", 9, R"({"ok":true})", true));
  EXPECT_EQ(target["data"]["data"]["target_id"], Json::Value(9));
  EXPECT_FALSE(target["data"]["data"].isMember("session_id"));
  EXPECT_EQ(target["data"]["data"]["message"], ParseJson(R"({"ok":true})"));
  EXPECT_FALSE(target.isMember("mark"));
  const auto legacy =
      ParseJson(processor.WrapLegacyCustomizedMessage("xdb_jsb", 9, "msg", 0));
  EXPECT_EQ(legacy["data"]["data"]["session_id"], Json::Value(9));
  EXPECT_FALSE(legacy["data"]["data"].isMember("target_id"));
  EXPECT_EQ(legacy["mark"], Json::Value(0));
  for (const char *type : {"R2DStopAtEntry", "R2DStopLepusAtEntry"}) {
    const auto session_stop =
        ParseJson(processor.WrapSessionMessage(type, 17, "true"));
    EXPECT_EQ(session_stop["data"]["data"]["session_id"], Json::Value(17));
    EXPECT_EQ(session_stop["data"]["data"]["message"], "true");
    const auto target_stop =
        ParseJson(processor.WrapTargetMessage(type, 9, "true"));
    EXPECT_EQ(target_stop["data"]["data"]["target_id"], Json::Value(9));
    for (bool stop : {false, true}) {
      const auto wrapped = ParseJson(processor.WrapLegacyCustomizedMessage(
          type, -1, stop ? "true" : "false", 7));
      EXPECT_EQ(wrapped["data"]["type"], type);
      EXPECT_EQ(wrapped["data"]["data"], Json::Value(stop));
      EXPECT_EQ(wrapped["mark"], Json::Value(7));
    }
  }
}

}  // namespace
}  // namespace processor
}  // namespace debugrouter
