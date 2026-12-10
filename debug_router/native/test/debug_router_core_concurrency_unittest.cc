// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "debug_router/native/core/debug_router_core.h"
#include "debug_router/native/core/debug_router_global_handler.h"
#include "debug_router/native/core/debug_router_state_listener.h"
#include "debug_router/native/core/debug_router_target_handler.h"
#include "debug_router/native/core/native_target.h"
#include "debug_router/native/processor/message_handler.h"
#include "debug_router/native/protocol/protocol.h"
#include "debug_router/native/socket/socket_server_type.h"
#include "debug_router/native/test/loopback_tcp_client.h"
#include "debug_router/native/thread/debug_router_executor.h"
#include "gtest/gtest.h"
#include "json/reader.h"
#include "json/writer.h"

namespace debugrouter {
namespace core {

class TestTransceiver final : public MessageTransceiver {
 public:
  explicit TestTransceiver(ConnectionType type = ConnectionType::kWebSocket,
                           std::string room_id = "")
      : type_(type), room_id_(std::move(room_id)) {}

  bool Connect(const std::string&) override { return false; }
  void Disconnect() override {
    disconnect_count_.fetch_add(1, std::memory_order_relaxed);
  }
  void Send(const std::string& data) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sent_messages_.push_back(data);
    }
    if (on_send) {
      on_send(data);
    }
  }
  std::string GetRoomId() const override { return room_id_; }
  ConnectionType GetType() override { return type_; }

  std::vector<std::string> SentMessages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sent_messages_;
  }

  void ClearSentMessages() {
    std::lock_guard<std::mutex> lock(mutex_);
    sent_messages_.clear();
  }

  int DisconnectCount() const {
    return disconnect_count_.load(std::memory_order_relaxed);
  }

  std::function<void(const std::string&)> on_send;

 private:
  ConnectionType type_;
  std::string room_id_;
  mutable std::mutex mutex_;
  std::vector<std::string> sent_messages_;
  std::atomic<int> disconnect_count_{0};
};

class RecordingGlobalHandler final : public DebugRouterGlobalHandler {
 public:
  void OpenCard(const std::string& url) override {}
  void OnMessage(const std::string& message, const std::string& type) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      messages_.emplace_back(type, message);
    }
    if (on_message) {
      on_message(message);
    }
  }

  std::vector<std::pair<std::string, std::string>> Messages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }

  std::function<void(const std::string&)> on_message;

 private:
  mutable std::mutex mutex_;
  std::vector<std::pair<std::string, std::string>> messages_;
};

class RecordingStateListener final : public DebugRouterStateListener {
 public:
  void OnOpen(ConnectionType type) override {
    std::lock_guard<std::mutex> lock(mutex_);
    opened_types_.push_back(type);
  }
  void OnClose(int32_t code, const std::string& reason) override {
    std::lock_guard<std::mutex> lock(mutex_);
    close_count_++;
  }
  void OnMessage(const std::string& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.push_back(message);
  }
  void OnError(const std::string& error) override {
    std::lock_guard<std::mutex> lock(mutex_);
    errors_.push_back(error);
  }

  std::vector<ConnectionType> OpenedTypes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_types_;
  }
  int CloseCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return close_count_;
  }
  std::vector<std::string> Messages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }
  std::vector<std::string> Errors() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return errors_;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<ConnectionType> opened_types_;
  int close_count_ = 0;
  std::vector<std::string> messages_;
  std::vector<std::string> errors_;
};

class RecordingNativeTarget final : public NativeTarget {
 public:
  RecordingNativeTarget(std::string type, std::string url)
      : NativeTarget(std::move(type), std::move(url)) {}

  void OnMessage(const std::string& message, const std::string& type) override {
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.emplace_back(type, message);
  }

  std::vector<std::pair<std::string, std::string>> Messages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::pair<std::string, std::string>> messages_;
};

class RecordingSessionHandler final : public DebugSessionHandler {
 public:
  using Message = std::tuple<int32_t, std::string, std::string>;

  bool OnCreateSession(int32_t target_id, int32_t session_id) override {
    creations.emplace_back(target_id, session_id);
    return on_create();
  }
  void OnDestroySession(int32_t session_id) override {
    destructions.push_back(session_id);
    if (on_destroy) {
      on_destroy(session_id);
    }
  }
  void OnMessage(int32_t session_id, const std::string& type,
                 const std::string& message) override {
    messages.emplace_back(session_id, type, message);
  }

  std::function<bool()> on_create = [] { return true; };
  std::function<void(int32_t)> on_destroy;
  std::vector<std::pair<int32_t, int32_t>> creations;
  std::vector<int32_t> destructions;
  std::vector<Message> messages;
};

Json::Value ParseJson(const std::string& text) {
  Json::Value value;
  EXPECT_TRUE(Json::Reader().parse(text, value));
  return value;
}

std::string MakeInitJson(uint32_t client_id,
                         const char* connector_version = nullptr) {
  Json::Value root(Json::objectValue);
  root["event"] = "Initialize";
  root["data"] = client_id;
  if (connector_version) {
    root["connector_version"] = connector_version;
  }
  return Json::FastWriter().write(root);
}

std::string MakeCdpJson(uint32_t client_id, int wire_id,
                        const std::string& message) {
  Json::Value payload(Json::objectValue);
  payload["client_id"] = client_id;
  payload["session_id"] = wire_id;
  payload["message"] = message;

  Json::Value data(Json::objectValue);
  data["type"] = "CDP";
  data["sender"] = 1;
  data["data"] = payload;

  Json::Value root(Json::objectValue);
  root["event"] = "Customized";
  root["data"] = data;
  return Json::FastWriter().write(root);
}

std::string MakeDestroySessionJson(uint32_t client_id, int32_t session_id) {
  Json::Value root;
  root["event"] = "Customized";
  auto& data = root["data"];
  data["type"] = "DestroySession";
  data["sender"] = 1;
  data["data"]["client_id"] = client_id;
  data["data"]["session_id"] = session_id;
  return Json::FastWriter().write(root);
}

void RunOnExecutor(std::function<void()> task) {
  auto done = std::make_shared<std::packaged_task<void()>>(std::move(task));
  auto future = done->get_future();
  thread::DebugRouterExecutor::GetInstance().Post([done]() { (*done)(); });
  ASSERT_EQ(future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  future.get();
}

void DrainExecutor() {
  RunOnExecutor([] {});
}

class TestGlobalHandler : public DebugRouterGlobalHandler {
 public:
  virtual ~TestGlobalHandler() = default;
  void OpenCard(const std::string& url) override {}
  void OnMessage(const std::string& message, const std::string& type) override {
  }
};

class TestTargetHandler : public DebugRouterTargetHandler {
 public:
  virtual ~TestTargetHandler() = default;
  void OnTargetCreate(int target_id, const std::string& url) override {}
  void OnTargetDestroy(int target_id) override {}
  void OnMessage(const std::string& message, const std::string& type,
                 int target_id) override {}
};

class RecordingTargetHandler final : public TestTargetHandler {
 public:
  void OnTargetCreate(int target_id, const std::string& url) override {
    std::lock_guard lock(mutex_);
    creations_.emplace_back(url, target_id);
  }

  void OnMessage(const std::string& message, const std::string& type,
                 int target_id) override {
    std::lock_guard lock(mutex_);
    messages_.emplace_back(target_id, type + ":" + message);
  }

  std::vector<std::pair<std::string, int>> Creations() {
    std::lock_guard lock(mutex_);
    return creations_;
  }

  std::vector<std::pair<int, std::string>> Messages() {
    std::lock_guard lock(mutex_);
    return messages_;
  }

 private:
  std::mutex mutex_;
  std::vector<std::pair<std::string, int>> creations_;
  std::vector<std::pair<int, std::string>> messages_;
};

class ReentrantReport final : public report::DebugRouterNativeReport {
 public:
  ReentrantReport(std::function<void()> on_report,
                  std::function<void()> on_destroy)
      : on_report_(std::move(on_report)), on_destroy_(std::move(on_destroy)) {}

  ~ReentrantReport() override { on_destroy_(); }

  void report(const std::string&, const std::string&, const std::string&,
              const std::string&) override {
    on_report_();
  }

 private:
  std::function<void()> on_report_;
  std::function<void()> on_destroy_;
};

class BlockingGlobalHandler final : public DebugRouterGlobalHandler {
 public:
  void OpenCard(const std::string& url) override {
    std::unique_lock lock(mutex_);
    callback_started_ = true;
    condition_.notify_all();
    condition_.wait(lock, [this]() { return callback_can_finish_; });
  }

  void OnMessage(const std::string& message, const std::string& type) override {
  }

  bool WaitForCallbackToStart() {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(5),
                               [this]() { return callback_started_; });
  }

  void AllowCallbackToFinish() {
    std::lock_guard lock(mutex_);
    callback_can_finish_ = true;
    condition_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable condition_;
  bool callback_started_ = false;
  bool callback_can_finish_ = false;
};

class DestructionCallbackGlobalHandler final : public TestGlobalHandler {
 public:
  explicit DestructionCallbackGlobalHandler(std::function<void()> callback)
      : callback_(std::move(callback)) {}

  ~DestructionCallbackGlobalHandler() override { callback_(); }

 private:
  std::function<void()> callback_;
};

class DebugRouterCoreConcurrencyTest : public ::testing::Test {
 protected:
  void SetUp() override {
    core_ = &DebugRouterCore::GetInstance();
    ResetState();
  }

  void TearDown() override { ResetState(); }

  void ResetState() {
    core_->SetReportDelegate(nullptr);
    decltype(core_->global_handler_map_) global_handlers;
    decltype(core_->target_handler_map_) target_handlers;
    decltype(core_->message_handlers_) message_handlers;
    decltype(core_->state_listeners_) listeners;
    decltype(core_->active_targets_) active_targets;
    decltype(core_->inactive_targets_) inactive_targets;
    {
      std::lock_guard lock(core_->registry_mutex_);
      global_handlers.swap(core_->global_handler_map_);
      target_handlers.swap(core_->target_handler_map_);
      message_handlers.swap(core_->message_handlers_);
      listeners.swap(core_->state_listeners_);
      active_targets.swap(core_->active_targets_);
      inactive_targets.swap(core_->inactive_targets_);
      core_->app_info_.clear();
      core_->max_target_id_ = 0;
      core_->handler_count_ = 1;
    }
    core_->enable_all_targets_.store(false, std::memory_order_relaxed);
    core_->debug_channel_enabled_.store(false, std::memory_order_relaxed);
    RunOnExecutor([this] {
      core_->transport_manager_.DisconnectAll();
      core_->connections_.clear();
      core_->sessions_.clear();
      core_->debug_session_handler_.reset();
      core_->active_connection_count_ = 0;
      core_->next_session_id_ = 1;
      core_->UpdateServerState();
    });
    DrainExecutor();
  }

  size_t GetGlobalHandlerCount() {
    std::lock_guard lock(core_->registry_mutex_);
    return core_->global_handler_map_.size();
  }

  size_t GetTargetHandlerCount() {
    std::lock_guard lock(core_->registry_mutex_);
    return core_->target_handler_map_.size();
  }

  size_t ActiveTargetCount() const {
    std::lock_guard lock(core_->registry_mutex_);
    return core_->active_targets_.size();
  }

  size_t InactiveTargetCount() const {
    std::lock_guard lock(core_->registry_mutex_);
    return core_->inactive_targets_.size();
  }

  bool HasActiveTarget(int32_t target_id) const {
    std::lock_guard lock(core_->registry_mutex_);
    return core_->active_targets_.count(target_id) > 0;
  }

  bool HasInactiveTarget(int32_t target_id) const {
    std::lock_guard lock(core_->registry_mutex_);
    return core_->inactive_targets_.count(target_id) > 0;
  }

  std::unordered_map<int, std::string> GetTargetList() const {
    return core_->message_handler_->GetTargetList();
  }

  void Open(const MessageTransceiverPtr& conn) {
    RunOnExecutor([&] { core_->OnOpen(conn); });
  }

  void Close(const MessageTransceiverPtr& conn) {
    RunOnExecutor([&] { core_->OnClosed(conn); });
  }

  void Receive(const std::string& message, const MessageTransceiverPtr& conn) {
    RunOnExecutor([&] { core_->OnMessage(message, conn); });
  }

  std::shared_ptr<TestTransceiver> OpenConnection(uint32_t client_id,
                                                  const char* version) {
    auto conn = std::make_shared<TestTransceiver>();
    Open(conn);
    Receive(MakeInitJson(client_id, version), conn);
    conn->ClearSentMessages();
    return conn;
  }

  std::shared_ptr<TestTransceiver> OpenSessionConnection(
      uint32_t client_id = 101) {
    return OpenConnection(client_id, "connector_1_0");
  }

  Json::Value CreateSession(const std::shared_ptr<TestTransceiver>& conn,
                            int32_t target_id, const std::string& request_id,
                            uint32_t client_id = 101) {
    Json::Value request;
    request["event"] = "Customized";
    auto& data = request["data"];
    data["type"] = "CreateSession";
    data["sender"] = 1;
    data["data"]["client_id"] = client_id;
    data["data"]["target_id"] = target_id;
    data["data"]["request_id"] = request_id;
    conn->ClearSentMessages();
    Receive(Json::FastWriter().write(request), conn);

    const auto messages = conn->SentMessages();
    if (messages.empty()) {
      ADD_FAILURE() << "no reply to " << request_id;
      return {};
    }
    // Pull() in a handler can send a TargetList before the creation reply.
    const auto reply = ParseJson(messages.back());
    EXPECT_EQ(reply["event"], "Customized");
    EXPECT_EQ(reply["data"]["type"], "SessionCreated");
    EXPECT_EQ(reply["data"]["sender"].asUInt(), client_id);
    const auto& payload = reply["data"]["data"];
    EXPECT_EQ(payload["client_id"].asUInt(), client_id);
    EXPECT_EQ(payload["target_id"], Json::Value(target_id));
    EXPECT_EQ(payload["request_id"], request_id);
    return payload;
  }

  void ExpectSessionRoute(int32_t session_id, const MessageTransceiverPtr& conn,
                          int32_t target_id) {
    RunOnExecutor([&] {
      auto it = core_->sessions_.find(session_id);
      ASSERT_NE(it, core_->sessions_.end());
      EXPECT_EQ(it->second.connection, conn);
      EXPECT_EQ(it->second.target_id, target_id);
    });
  }

  void ExpectSessionFailure(const Json::Value& reply, const char* error) {
    EXPECT_EQ(reply["session_id"], Json::Value(-1));
    EXPECT_EQ(reply["error"]["code"], Json::Value(-1));
    EXPECT_EQ(reply["error"]["message"], error);
    RunOnExecutor([&] {
      for (const auto& [sid, route] : core_->sessions_) {
        EXPECT_EQ(route.target_id, protocol::kGlobalTargetId);
      }
    });
  }

  int32_t OpenSession(const std::shared_ptr<TestTransceiver>& conn,
                      int32_t target, uint32_t client_id = 101) {
    const auto reply = CreateSession(conn, target, "create", client_id);
    EXPECT_FALSE(reply.isMember("error"));
    const auto id = reply["session_id"].asInt();
    EXPECT_GT(id, 0);
    conn->ClearSentMessages();
    return id;
  }

  void ExpectSessionMessage(const std::shared_ptr<TestTransceiver>& conn,
                            uint32_t client_id, int32_t session_id,
                            const char* type, const Json::Value& message) {
    const auto messages = conn->SentMessages();
    ASSERT_EQ(messages.size(), 1u);
    const auto envelope = ParseJson(messages.front());
    EXPECT_EQ(envelope["event"], "Customized");
    const auto& data = envelope["data"];
    EXPECT_EQ(data["type"], type);
    EXPECT_EQ(data["sender"].asUInt(), client_id);
    EXPECT_EQ(data["data"]["client_id"].asUInt(), client_id);
    EXPECT_EQ(data["data"]["session_id"], Json::Value(session_id));
    EXPECT_FALSE(data["data"].isMember("target_id"));
    if (message.isNull()) {
      EXPECT_FALSE(data["data"].isMember("message"));
    } else {
      EXPECT_EQ(data["data"]["message"], message);
    }
  }

#if ENABLE_MESSAGE_IMPL && !defined(_WIN32)
  std::unique_ptr<test::LoopbackTcpClient> ConnectUsb(
      uint32_t client_id = 101) {
    core_->EnableDebugChannel();
    DrainExecutor();
    std::unique_ptr<test::LoopbackTcpClient> peer;
    EXPECT_TRUE(test::PollUntil([&] {
      peer = std::make_unique<test::LoopbackTcpClient>(core_->GetUSBPort());
      return peer->IsValid();
    }));
    EXPECT_TRUE(peer->Send(MakeInitJson(client_id, "connector_1_0")));
    std::string message;
    EXPECT_TRUE(peer->Read(message));
    EXPECT_EQ(ParseJson(message)["event"], "Register");
    DrainExecutor();
    return peer;
  }
#endif

  DebugRouterCore* core_;
};

TEST_F(DebugRouterCoreConcurrencyTest,
       CreatesSessionsOnTheirSourceConnections) {
  core_->EnableAllTargets();
  const int32_t target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto first = OpenSessionConnection();
  auto second = OpenSessionConnection();

  const auto a = CreateSession(first, target, "first");
  EXPECT_TRUE(second->SentMessages().empty());
  const auto b = CreateSession(second, target, "second");
  EXPECT_EQ(first->SentMessages().size(), 1u);
  EXPECT_FALSE(a.isMember("error"));
  EXPECT_FALSE(b.isMember("error"));
  const int32_t id_a = a["session_id"].asInt();
  const int32_t id_b = b["session_id"].asInt();
  EXPECT_GT(id_a, 0);
  EXPECT_GT(id_b, id_a);
  ExpectSessionRoute(id_a, first, target);
  ExpectSessionRoute(id_b, second, target);
  ASSERT_EQ(handler->creations.size(), 4u);
  EXPECT_EQ(handler->creations[0].first, protocol::kGlobalTargetId);
  EXPECT_EQ(handler->creations[1].first, protocol::kGlobalTargetId);
  EXPECT_EQ(handler->creations[2], std::make_pair(target, id_a));
  EXPECT_EQ(handler->creations[3], std::make_pair(target, id_b));
  EXPECT_TRUE(handler->destructions.empty());
  EXPECT_EQ(core_->SessionCountForTest(), 4u);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ValidatesTargetAndHandlerBeforeCreatingRoute) {
  const int32_t target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto conn = OpenSessionConnection();
  ExpectSessionFailure(CreateSession(conn, -1, "global"),
                       "global target does not support explicit session");
  ExpectSessionFailure(CreateSession(conn, 9999, "missing"),
                       "target not found");
  ExpectSessionFailure(CreateSession(conn, target, "inactive"),
                       "target not active");

  core_->EnableSingleTarget(target);
  DrainExecutor();
  ExpectSessionFailure(CreateSession(conn, target, "no-handler"),
                       "session handler not registered");

  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  DrainExecutor();
  ASSERT_EQ(handler->creations.size(), 1u);
  EXPECT_EQ(handler->creations[0].first, protocol::kGlobalTargetId);
  handler->creations.clear();
  handler->destructions.clear();

  handler->on_create = [] { return false; };
  ExpectSessionFailure(CreateSession(conn, target, "rejected"),
                       "create session rejected");
  ASSERT_EQ(handler->creations.size(), 1u);
  EXPECT_TRUE(handler->destructions.empty());

  handler->on_create = [] { return true; };
  const auto accepted = CreateSession(conn, target, "active");
  EXPECT_FALSE(accepted.isMember("error"));
  const int32_t session_id = accepted["session_id"].asInt();
  EXPECT_GT(session_id, 0);
  ExpectSessionRoute(session_id, conn, target);
}

TEST_F(DebugRouterCoreConcurrencyTest, RollsBackCreationAfterTargetPull) {
  const int32_t target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  core_->EnableSingleTarget(target);
  DrainExecutor();
  auto conn = OpenSessionConnection();
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  DrainExecutor();
  ASSERT_EQ(handler->creations.size(), 1u);
  const int32_t global_sid = handler->creations.front().second;
  handler->creations.clear();
  handler->on_create = [&, this] {
    EXPECT_EQ(core_->SessionCountForTest(), 1u);
    core_->Pull(target);
    return true;
  };
  ExpectSessionFailure(CreateSession(conn, target, "rollback"),
                       "target closed");
  ASSERT_EQ(handler->creations.size(), 1u);
  const auto [target_id, session_id] = handler->creations.front();
  EXPECT_EQ(target_id, target);
  EXPECT_GT(session_id, 0);
  Receive(MakeDestroySessionJson(101, session_id), conn);
  Close(conn);
  const std::vector<int32_t> expected{global_sid, session_id};
  EXPECT_TRUE(std::is_permutation(expected.begin(), expected.end(),
                                  handler->destructions.begin(),
                                  handler->destructions.end()));
}

TEST_F(DebugRouterCoreConcurrencyTest, RoutesCdpBySessionAndConnection) {
  core_->EnableAllTargets();
  auto native_target =
      std::make_shared<RecordingNativeTarget>("LynxView", "page");
  const int32_t target = core_->Plug(native_target);
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto a = OpenSessionConnection(101);
  auto b = OpenSessionConnection(202);
  const auto id_a = OpenSession(a, target, 101);
  const auto id_b = OpenSession(b, target, 202);
  const std::string command_a = R"({"id":7,"method":"Runtime.enable"})";
  const std::string command_b = R"({"id":7,"method":"Debugger.enable"})";
  Receive(MakeCdpJson(101, id_a, command_a), a);
  Receive(MakeCdpJson(202, id_b, command_b), b);
  Receive(MakeCdpJson(101, id_b, command_a), a);
  EXPECT_EQ(handler->messages,
            (std::vector<RecordingSessionHandler::Message>{
                {id_a, "CDP", command_a}, {id_b, "CDP", command_b}}));
  EXPECT_TRUE(native_target->Messages().empty());

  const std::string reply_a = R"({"id":7,"result":{"from":"a"}})";
  const std::string reply_b = R"({"id":7,"result":{"from":"b"}})";
  RunOnExecutor([&] {
    core_->SendSessionDataAsync(id_a, "CDP", reply_a);
    EXPECT_TRUE(a->SentMessages().empty());
    core_->SendSessionDataAsync(id_b, "CDP", reply_b, true);
    EXPECT_TRUE(b->SentMessages().empty());
  });
  core_->SendSessionDataAsync(9999, "CDP", "unknown");
  core_->SendSessionDataAsync(0, "CDP", "invalid");
  core_->SendSessionDataAsync(-1, "CDP", "invalid");
  DrainExecutor();
  ExpectSessionMessage(a, 101, id_a, "CDP", Json::Value(reply_a));
  ExpectSessionMessage(b, 202, id_b, "CDP", ParseJson(reply_b));
  EXPECT_FALSE(ParseJson(a->SentMessages().front()).isMember("mark"));
  EXPECT_FALSE(ParseJson(b->SentMessages().front()).isMember("mark"));

  Receive(MakeDestroySessionJson(101, id_a), a);
  a->ClearSentMessages();
  b->ClearSentMessages();
  core_->SendSessionDataAsync(id_a, "CDP", "expired");
  DrainExecutor();
  EXPECT_TRUE(a->SentMessages().empty());
  EXPECT_TRUE(b->SentMessages().empty());
}

TEST_F(DebugRouterCoreConcurrencyTest, IsolatesLegacyCdpSessionsByConnection) {
  auto native = std::make_shared<RecordingNativeTarget>("LynxView", "page");
  const auto target = core_->Plug(native);
  auto observer = std::make_shared<RecordingTargetHandler>();
  core_->AddTargetHandler(observer);
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  // Two connections can use the same wire client and target IDs.
  auto a = OpenConnection(101, nullptr);
  auto b = OpenConnection(101, "connector_0_9");
  Receive(MakeCdpJson(101, target, "inactive"), a);
  ASSERT_EQ(handler->creations.size(), 2u);
  const auto global_a = handler->creations[0].second;
  const auto global_b = handler->creations[1].second;
  ExpectSessionRoute(global_a, a, protocol::kGlobalTargetId);
  ExpectSessionRoute(global_b, b, protocol::kGlobalTargetId);
  EXPECT_TRUE(handler->messages.empty());

  core_->EnableSingleTarget(target);
  DrainExecutor();
  a->ClearSentMessages();
  b->ClearSentMessages();
  Receive(MakeCdpJson(101, target, "first"), a);
  Receive(MakeCdpJson(101, target, "second"), b);
  Receive(MakeCdpJson(101, target, "again"), a);
  ASSERT_EQ(handler->creations.size(), 4u);
  const auto [target_a, id_a] = handler->creations[2];
  const auto [target_b, id_b] = handler->creations[3];
  EXPECT_EQ(target_a, target);
  EXPECT_EQ(target_b, target);
  EXPECT_GT(id_a, 0);
  EXPECT_GT(id_b, 0);
  EXPECT_NE(id_a, id_b);
  EXPECT_EQ(handler->messages, (std::vector<RecordingSessionHandler::Message>{
                                   {id_a, "CDP", "first"},
                                   {id_b, "CDP", "second"},
                                   {id_a, "CDP", "again"}}));
  EXPECT_TRUE(native->Messages().empty());
  EXPECT_TRUE(observer->Messages().empty());

  const std::string reply_a = R"({"id":1,"result":"a"})";
  const std::string reply_b = R"({"id":1,"result":"b"})";
  core_->SendSessionDataAsync(id_a, "CDP", reply_a, false);
  core_->SendSessionDataAsync(id_b, "CDP", reply_b, true);
  DrainExecutor();
  ExpectSessionMessage(a, 101, target, "CDP", reply_a);
  ExpectSessionMessage(b, 101, target, "CDP", ParseJson(reply_b));
  for (const auto& conn : {a, b}) {
    const auto frames = conn->SentMessages();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_FALSE(ParseJson(frames.front()).isMember("mark"));
    conn->ClearSentMessages();
  }

  Close(a);
  const std::vector<int32_t> closed{global_a, id_a};
  EXPECT_TRUE(std::is_permutation(closed.begin(), closed.end(),
                                  handler->destructions.begin(),
                                  handler->destructions.end()));
  EXPECT_EQ(core_->SessionCountForTest(), 2u);
  ExpectSessionRoute(global_b, b, protocol::kGlobalTargetId);
  core_->SendSessionDataAsync(id_a, "CDP", "expired");
  core_->SendSessionDataAsync(id_b, "CDP", "survives");
  DrainExecutor();
  EXPECT_TRUE(a->SentMessages().empty());
  ExpectSessionMessage(b, 101, target, "CDP", "survives");
}

TEST_F(DebugRouterCoreConcurrencyTest, EncodesExtensionTargetForEachProtocol) {
  core_->EnableAllTargets();
  const auto target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto modern = OpenSessionConnection(101);
  auto legacy = OpenConnection(202, nullptr);
  core_->SendData("payload", "xdb_jsb", target, 7, false);
  DrainExecutor();
  ExpectSessionMessage(legacy, 202, target, "xdb_jsb", "payload");
  ASSERT_EQ(legacy->SentMessages().size(), 1u);
  EXPECT_EQ(ParseJson(legacy->SentMessages().front())["mark"], Json::Value(7));
  const auto messages = modern->SentMessages();
  ASSERT_EQ(messages.size(), 1u);
  const auto envelope = ParseJson(messages.front());
  EXPECT_FALSE(envelope.isMember("mark"));
  const auto data = envelope["data"];
  EXPECT_EQ(data["type"], "xdb_jsb");
  EXPECT_EQ(data["sender"].asUInt(), 101u);
  EXPECT_EQ(data["data"]["client_id"].asUInt(), 101u);
  EXPECT_EQ(data["data"]["target_id"].asInt(), target);
  EXPECT_FALSE(data["data"].isMember("session_id"));
  EXPECT_EQ(data["data"]["message"], "payload");

  modern->ClearSentMessages();
  legacy->ClearSentMessages();
  RunOnExecutor([&] {
    core_->SendDataAsync("broadcast", "xdb_jsb", -1, 8, false);
    EXPECT_TRUE(modern->SentMessages().empty());
    EXPECT_TRUE(legacy->SentMessages().empty());
    core_->SendData("true", "R2DStopAtEntry", -1, 9, false);
  });
  DrainExecutor();
  for (const auto& conn : {modern, legacy}) {
    const auto frames = conn->SentMessages();
    ASSERT_EQ(frames.size(), 2u);
    const auto stop = ParseJson(frames[0]);
    EXPECT_EQ(stop["data"]["type"], "R2DStopAtEntry");
    EXPECT_EQ(stop["data"]["data"], Json::Value(true));
    EXPECT_EQ(stop["mark"], Json::Value(9));
    const auto extension = ParseJson(frames[1]);
    EXPECT_EQ(extension["data"]["type"], "xdb_jsb");
    EXPECT_EQ(extension["data"]["data"]["session_id"], Json::Value(-1));
    EXPECT_FALSE(extension["data"]["data"].isMember("target_id"));
    EXPECT_EQ(extension["data"]["data"]["message"], "broadcast");
    EXPECT_EQ(extension["mark"], Json::Value(8));
  }
}

TEST_F(DebugRouterCoreConcurrencyTest, RoutesNonCdpExtensionsByTargetId) {
  core_->EnableAllTargets();
  auto native = std::make_shared<RecordingNativeTarget>("LynxView", "page");
  const auto target = core_->Plug(native);
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto conn = OpenSessionConnection(101);
  const auto session_id = OpenSession(conn, target);

  auto message = ParseJson(MakeCdpJson(101, session_id, "settings"));
  message["data"]["type"] = "xdb_jsb";
  Receive(message.toStyledString(), conn);
  EXPECT_TRUE(handler->messages.empty());
  EXPECT_TRUE(native->Messages().empty());

  message["data"]["data"].removeMember("session_id");
  message["data"]["data"]["target_id"] = target;
  Receive(message.toStyledString(), conn);

  auto legacy = OpenConnection(202, nullptr);
  const auto creations = handler->creations.size();
  message["data"]["data"].removeMember("target_id");
  message["data"]["data"]["session_id"] = target;
  message["data"]["data"]["client_id"] = 202;
  message["data"]["data"]["message"] = "legacy";
  Receive(message.toStyledString(), legacy);
  EXPECT_EQ(handler->creations.size(), creations);
  EXPECT_TRUE(handler->messages.empty());
  EXPECT_EQ(native->Messages(),
            (std::vector<std::pair<std::string, std::string>>{
                {"xdb_jsb", "settings"}, {"xdb_jsb", "legacy"}}));
}

TEST_F(DebugRouterCoreConcurrencyTest, DestroysOnlyTheOwningSessionsRoute) {
  core_->EnableAllTargets();
  const auto target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto a = OpenSessionConnection(101);
  auto b = OpenSessionConnection(202);
  const auto id_a = OpenSession(a, target, 101);
  const auto id_b = OpenSession(b, target, 202);
  const auto destroy_a = MakeDestroySessionJson(101, id_a);

  Receive(MakeDestroySessionJson(202, id_a), b);
  EXPECT_EQ(core_->SessionCountForTest(), 4u);
  EXPECT_TRUE(handler->destructions.empty());
  EXPECT_TRUE(a->SentMessages().empty());
  EXPECT_TRUE(b->SentMessages().empty());

  a->on_send = [&](const auto&) {
    EXPECT_EQ(core_->SessionCountForTest(), 3u);
    EXPECT_TRUE(handler->destructions.empty());
  };
  handler->on_destroy = [&](int32_t id) {
    EXPECT_EQ(id, id_a);
    EXPECT_EQ(core_->SessionCountForTest(), 3u);
    ExpectSessionMessage(a, 101, id_a, "SessionDestroyed", {});
  };
  Receive(destroy_a, a);
  Receive(destroy_a, a);
  handler->on_destroy = nullptr;
  a->on_send = nullptr;
  ExpectSessionMessage(a, 101, id_a, "SessionDestroyed", {});
  EXPECT_EQ(handler->destructions, std::vector<int32_t>{id_a});
  EXPECT_TRUE(b->SentMessages().empty());

  const std::string command = R"({"id":1,"method":"Runtime.enable"})";
  Receive(MakeCdpJson(101, id_a, command), a);
  Receive(MakeCdpJson(202, id_b, command), b);
  EXPECT_EQ(
      handler->messages,
      (std::vector<RecordingSessionHandler::Message>{{id_b, "CDP", command}}));
  core_->SendSessionDataAsync(id_b, "CDP", "survives");
  DrainExecutor();
  ExpectSessionMessage(b, 202, id_b, "CDP", "survives");
}

TEST_F(DebugRouterCoreConcurrencyTest,
       RevokesSessionsBeforeReportingDisconnectedWithoutWireEvents) {
  for (const std::string operation : {"close", "failure"}) {
    SCOPED_TRACE(operation);
    ResetState();
    core_->EnableAllTargets();
    const auto target = core_->Plug(
        std::make_shared<RecordingNativeTarget>("LynxView", "page"));
    auto handler = std::make_shared<RecordingSessionHandler>();
    core_->SetDebugSessionHandler(handler);
    auto a = OpenSessionConnection(101);
    auto b = OpenSessionConnection(202);
    ASSERT_EQ(handler->creations.size(), 2u);
    const int32_t global_a = handler->creations[0].second;
    const int32_t global_b = handler->creations[1].second;
    const auto id_a1 = OpenSession(a, target, 101);
    const auto id_a2 = OpenSession(a, target, 101);
    const auto id_b = OpenSession(b, target, 202);
    const std::vector<int32_t> all_ids{global_a, global_b, id_a1, id_a2, id_b};
    auto global = std::make_shared<RecordingGlobalHandler>();
    global->on_message = [&](const auto& message) {
      const auto state = ParseJson(message);
      EXPECT_EQ(state["method"], "DebugRouter.State");
      EXPECT_EQ(state["params"]["ConnectState"].asInt(), 0);
      EXPECT_TRUE(std::is_permutation(all_ids.begin(), all_ids.end(),
                                      handler->destructions.begin(),
                                      handler->destructions.end()));
    };
    core_->AddGlobalHandler(global);

    const auto terminate = [&](const auto& conn) {
      if (operation == "close") {
        Close(conn);
      } else {
        RunOnExecutor([&] { core_->OnFailure(conn, "network failure", -1); });
      }
    };
    terminate(a);
    const std::vector<int32_t> a_ids{global_a, id_a1, id_a2};
    EXPECT_TRUE(std::is_permutation(a_ids.begin(), a_ids.end(),
                                    handler->destructions.begin(),
                                    handler->destructions.end()));
    EXPECT_TRUE(global->Messages().empty());
    EXPECT_TRUE(core_->IsConnected());
    EXPECT_EQ(core_->SessionCountForTest(), 2u);
    EXPECT_TRUE(a->SentMessages().empty());
    EXPECT_TRUE(b->SentMessages().empty());
    core_->SendSessionDataAsync(id_b, "CDP", "survives");
    DrainExecutor();
    ExpectSessionMessage(b, 202, id_b, "CDP", "survives");
    b->ClearSentMessages();
    terminate(b);
    DrainExecutor();

    EXPECT_EQ(global->Messages().size(), 1u);
    EXPECT_TRUE(std::is_permutation(all_ids.begin(), all_ids.end(),
                                    handler->destructions.begin(),
                                    handler->destructions.end()));
    EXPECT_EQ(core_->SessionCountForTest(), 0u);
    EXPECT_FALSE(core_->IsConnected());
    EXPECT_TRUE(a->SentMessages().empty());
    EXPECT_TRUE(b->SentMessages().empty());
  }
}

TEST_F(DebugRouterCoreConcurrencyTest,
       PullNotifiesAllFrontendsBeforeTargetListAndBackend) {
  const auto plug = [&](const char* url) {
    return core_->Plug(
        std::make_shared<RecordingNativeTarget>("LynxView", url));
  };
  const auto pulled = plug("pulled");
  const auto survivor = plug("survivor");
  const auto inactive = plug("inactive");
  core_->EnableSingleTarget(pulled);
  core_->EnableSingleTarget(survivor);
  DrainExecutor();

  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto a = OpenSessionConnection(101);
  auto b = OpenSessionConnection(202);
  const auto id_a1 = OpenSession(a, pulled, 101);
  const auto id_a2 = OpenSession(a, pulled, 101);
  const auto id_b = OpenSession(b, pulled, 202);
  const auto id_survivor = OpenSession(b, survivor, 202);

  auto legacy = OpenConnection(303, nullptr);
  Receive(MakeCdpJson(303, pulled, "attach"), legacy);
  ASSERT_EQ(handler->messages.size(), 1u);
  const auto id_legacy = std::get<0>(handler->messages.front());

  std::vector<std::string> order;
  std::unordered_map<int32_t, uint32_t> destroyed_by_client;
  const auto on_send = [&](uint32_t client_id, const std::string& raw) {
    const auto data = ParseJson(raw)["data"];
    EXPECT_EQ(data["sender"].asUInt(), client_id);
    const auto type = data["type"].asString();
    order.push_back(type);
    const auto& payload = data["data"];
    EXPECT_TRUE(handler->destructions.empty());
    if (type == "TargetList" || type == "SessionList") {
      const bool is_legacy = client_id == 303;
      EXPECT_EQ(type, is_legacy ? "SessionList" : "TargetList");
      EXPECT_EQ(data.isMember("signature"), is_legacy);
      ASSERT_EQ(payload.size(), 1u);
      EXPECT_EQ(payload[0].size(), 3u);
      EXPECT_EQ(payload[0][is_legacy ? "session_id" : "target_id"].asInt(),
                survivor);
    } else {
      EXPECT_EQ(type, "SessionDestroyed");
      EXPECT_EQ(payload["client_id"].asUInt(), client_id);
      EXPECT_TRUE(
          destroyed_by_client.emplace(payload["session_id"].asInt(), client_id)
              .second);
    }
  };
  a->on_send = [&](const auto& raw) { on_send(101, raw); };
  b->on_send = [&](const auto& raw) { on_send(202, raw); };
  legacy->on_send = [&](const auto& raw) { on_send(303, raw); };
  handler->on_destroy = [&](int32_t) {
    EXPECT_EQ(core_->SessionCountForTest(), 4u);
    EXPECT_GE(order.size(), 6u);
    order.emplace_back("backend");
  };
  core_->Pull(pulled);
  DrainExecutor();
  handler->on_destroy = nullptr;
  ASSERT_EQ(order.size(), 10u);
  EXPECT_EQ((std::vector<std::string>(order.begin(), order.begin() + 3)),
            (std::vector<std::string>{"SessionDestroyed", "SessionDestroyed",
                                      "SessionDestroyed"}));
  const std::vector<std::string> lists{"TargetList", "TargetList",
                                       "SessionList"};
  EXPECT_TRUE(std::is_permutation(lists.begin(), lists.end(), order.begin() + 3,
                                  order.begin() + 6));
  EXPECT_EQ(
      (std::vector<std::string>(order.begin() + 6, order.end())),
      (std::vector<std::string>{"backend", "backend", "backend", "backend"}));
  EXPECT_EQ(legacy->SentMessages().size(), 1u);
  EXPECT_EQ(a->SentMessages().size(), 3u);
  EXPECT_EQ(b->SentMessages().size(), 2u);
  EXPECT_EQ(destroyed_by_client, (std::unordered_map<int32_t, uint32_t>{
                                     {id_a1, 101}, {id_a2, 101}, {id_b, 202}}));
  const std::vector<int32_t> pulled_ids{id_a1, id_a2, id_b, id_legacy};
  EXPECT_TRUE(std::is_permutation(pulled_ids.begin(), pulled_ids.end(),
                                  handler->destructions.begin(),
                                  handler->destructions.end()));
  a->on_send = b->on_send = legacy->on_send = nullptr;
  a->ClearSentMessages();
  b->ClearSentMessages();
  legacy->ClearSentMessages();

  core_->Pull(inactive);
  DrainExecutor();
  EXPECT_TRUE(a->SentMessages().empty());
  EXPECT_TRUE(b->SentMessages().empty());
  EXPECT_TRUE(legacy->SentMessages().empty());
  ExpectSessionRoute(id_survivor, b, survivor);
  core_->SendSessionDataAsync(id_survivor, "CDP", "survives");
  DrainExecutor();
  ExpectSessionMessage(b, 202, id_survivor, "CDP", "survives");
}

TEST_F(DebugRouterCoreConcurrencyTest, SessionRevocationAllowsBackendReentry) {
  core_->EnableAllTargets();
  const auto target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto a = OpenSessionConnection(101);
  const auto id_a = OpenSession(a, target);
  handler->on_destroy = [this](int32_t id) {
    core_->SendSessionDataAsync(id, "CDP", "already revoked");
  };
  Receive(MakeDestroySessionJson(101, id_a), a);
  DrainExecutor();
  EXPECT_TRUE(core_->IsConnected());
  EXPECT_EQ(handler->destructions, std::vector<int32_t>{id_a});
  ExpectSessionMessage(a, 101, id_a, "SessionDestroyed", {});

#if ENABLE_MESSAGE_IMPL && !defined(_WIN32)
  auto first = ConnectUsb(202);
  auto second = ConnectUsb(303);
  ASSERT_EQ(handler->creations.size(), 4u);
  const int32_t global_a = handler->creations.front().second;
  std::vector<int32_t> expected{global_a, id_a, handler->creations[2].second,
                                handler->creations[3].second};
  for (const auto& [peer, client_id] :
       {std::make_pair(first.get(), 202), std::make_pair(second.get(), 303)}) {
    Json::Value request;
    request["event"] = "Customized";
    auto& data = request["data"];
    data["type"] = "CreateSession";
    data["sender"] = 1;
    data["data"]["client_id"] = client_id;
    data["data"]["target_id"] = target;
    ASSERT_TRUE(peer->Send(request.toStyledString()));
    std::string reply;
    ASSERT_TRUE(peer->Read(reply));
    const auto created = ParseJson(reply)["data"];
    ASSERT_EQ(created["type"], "SessionCreated");
    const auto sid = created["data"]["session_id"].asInt();
    ASSERT_GT(sid, 0);
    expected.push_back(sid);
  }

  auto global = std::make_shared<RecordingGlobalHandler>();
  core_->AddGlobalHandler(global);
  handler->on_destroy = [this, global_a](int32_t id) {
    if (id == global_a) {
      core_->Disconnect();
    }
  };
  Close(a);
  DrainExecutor();
  EXPECT_TRUE(first->WaitForClose());
  EXPECT_TRUE(second->WaitForClose());
  EXPECT_TRUE(std::is_permutation(expected.begin(), expected.end(),
                                  handler->destructions.begin(),
                                  handler->destructions.end()));
  EXPECT_EQ(core_->SessionCountForTest(), 0u);
  EXPECT_FALSE(core_->IsConnected());
  const auto states = global->Messages();
  ASSERT_EQ(states.size(), 1u);
  EXPECT_EQ(states[0].first, "DebugRouter");
  const auto state = ParseJson(states[0].second);
  EXPECT_EQ(state["method"], "DebugRouter.State");
  EXPECT_EQ(state["params"]["ConnectState"], Json::Value(0));
#endif
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ImplicitGlobalSessionRoutesModernAndLegacyMessages) {
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto modern = OpenSessionConnection(101);
  auto legacy = OpenConnection(202, nullptr);
  ASSERT_EQ(handler->creations.size(), 2u);
  const int32_t global_modern = handler->creations[0].second;
  const int32_t global_legacy = handler->creations[1].second;
  EXPECT_EQ(handler->creations[0].first, protocol::kGlobalTargetId);
  EXPECT_EQ(handler->creations[1].first, protocol::kGlobalTargetId);
  EXPECT_TRUE(modern->SentMessages().empty());
  EXPECT_TRUE(legacy->SentMessages().empty());

  // Global target -1 is never advertised in TargetList / SessionList.
  Receive(
      R"({"event":"Customized","data":{"type":"ListTarget","sender":1,"data":{"client_id":101}}})",
      modern);
  Receive(
      R"({"event":"Customized","data":{"type":"ListSession","sender":1,"data":{"client_id":202}}})",
      legacy);
  ASSERT_EQ(modern->SentMessages().size(), 1u);
  ASSERT_EQ(legacy->SentMessages().size(), 1u);
  EXPECT_TRUE(ParseJson(modern->SentMessages()[0])["data"]["data"].empty());
  EXPECT_TRUE(ParseJson(legacy->SentMessages()[0])["data"]["data"].empty());
  modern->ClearSentMessages();
  legacy->ClearSentMessages();

  auto global_handler = std::make_shared<RecordingGlobalHandler>();
  core_->AddGlobalHandler(global_handler);
  const auto send_in = [&](const auto& conn, uint32_t cid, const char* key,
                           const char* type, const char* body) {
    Json::Value msg;
    msg["event"] = "Customized";
    msg["data"]["type"] = type;
    msg["data"]["sender"] = 1;
    msg["data"]["data"]["client_id"] = cid;
    msg["data"]["data"][key] = -1;
    msg["data"]["data"]["message"] = body;
    Receive(msg.toStyledString(), conn);
  };
  send_in(modern, 101, "target_id", "CDP", "trace");
  send_in(modern, 101, "target_id", "GetStopAtEntry", "mts");
  send_in(legacy, 202, "session_id", "CDP", "io");
  send_in(legacy, 202, "session_id", "GetStopAtEntry", "bts");
  EXPECT_EQ(handler->messages, (std::vector<RecordingSessionHandler::Message>{
                                   {global_modern, "CDP", "trace"},
                                   {global_modern, "GetStopAtEntry", "mts"},
                                   {global_legacy, "CDP", "io"},
                                   {global_legacy, "GetStopAtEntry", "bts"},
                               }));
  EXPECT_EQ(global_handler->Messages(),
            (std::vector<std::pair<std::string, std::string>>{
                {"CDP", "trace"},
                {"GetStopAtEntry", "mts"},
                {"CDP", "io"},
                {"GetStopAtEntry", "bts"},
            }));

  core_->SendSessionDataAsync(global_modern, "CDP", "r1");
  core_->SendSessionDataAsync(global_modern, "GetStopAtEntry", "r2");
  core_->SendSessionDataAsync(global_legacy, "CDP", "r3");
  core_->SendSessionDataAsync(global_legacy, "GetStopAtEntry", "r4");
  DrainExecutor();
  const auto expect_out = [](const auto& conn, uint32_t cid, const char* key,
                             const char* other_key, const char* body0,
                             const char* body1) {
    ASSERT_EQ(conn->SentMessages().size(), 2u);
    for (size_t i = 0; i < 2u; ++i) {
      const auto root = ParseJson(conn->SentMessages()[i]);
      EXPECT_FALSE(root.isMember("mark"));
      EXPECT_EQ(root["data"]["type"], i == 0 ? "CDP" : "GetStopAtEntry");
      EXPECT_EQ(root["data"]["data"]["client_id"].asUInt(), cid);
      EXPECT_EQ(root["data"]["data"][key].asInt(), -1);
      EXPECT_FALSE(root["data"]["data"].isMember(other_key));
      EXPECT_EQ(root["data"]["data"]["message"], i == 0 ? body0 : body1);
    }
  };
  expect_out(modern, 101, "target_id", "session_id", "r1", "r2");
  expect_out(legacy, 202, "session_id", "target_id", "r3", "r4");
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ImplicitGlobalSessionIgnoresExplicitTeardownAndClosesWithConnection) {
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  auto modern = OpenSessionConnection(101);
  auto legacy = OpenConnection(202, nullptr);
  ASSERT_EQ(handler->creations.size(), 2u);
  const auto global_modern = handler->creations[0].second;
  const auto global_legacy = handler->creations[1].second;
  Receive(MakeDestroySessionJson(101, global_modern), modern);
  core_->Pull(-1);
  DrainExecutor();
  EXPECT_TRUE(modern->SentMessages().empty());
  EXPECT_TRUE(handler->destructions.empty());
  core_->SendSessionDataAsync(global_modern, "CDP", "still-alive");
  DrainExecutor();
  ASSERT_EQ(modern->SentMessages().size(), 1u);
  EXPECT_EQ(ParseJson(modern->SentMessages()[0])["data"]["data"]["message"],
            "still-alive");
  modern->ClearSentMessages();

  Close(modern);
  EXPECT_TRUE(modern->SentMessages().empty());
  EXPECT_EQ(handler->destructions, std::vector<int32_t>{global_modern});
  core_->SendSessionDataAsync(global_legacy, "CDP", "alive");
  DrainExecutor();
  ExpectSessionMessage(legacy, 202, -1, "CDP", "alive");
}

TEST_F(DebugRouterCoreConcurrencyTest,
       LateHandlerRegistrationBackfillsGlobalSessions) {
  auto initialized = OpenSessionConnection(101);
  auto pending = std::make_shared<TestTransceiver>();
  Open(pending);

  auto global_handler = std::make_shared<RecordingGlobalHandler>();
  core_->AddGlobalHandler(global_handler);
  Receive(
      R"({"event":"Customized","data":{"type":"CDP","sender":1,"data":{"client_id":101,"target_id":-1,"message":"only-global"}}})",
      initialized);
  EXPECT_EQ(global_handler->Messages(),
            (std::vector<std::pair<std::string, std::string>>{
                {"CDP", "only-global"}}));

  auto h1 = std::make_shared<RecordingSessionHandler>();
  auto h2 = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(h1);
  core_->SetDebugSessionHandler(nullptr);
  core_->SetDebugSessionHandler(h2);
  DrainExecutor();
  ASSERT_EQ(h1->creations.size(), 1u);
  EXPECT_EQ(h1->creations[0].first, protocol::kGlobalTargetId);
  EXPECT_TRUE(h2->creations.empty());

  Receive(MakeInitJson(101, "connector_1_0"), initialized);
  EXPECT_EQ(h1->creations.size(), 1u);

  Receive(MakeInitJson(202, "connector_1_0"), pending);
  ASSERT_EQ(h1->creations.size(), 2u);
  EXPECT_EQ(h1->creations[1].first, protocol::kGlobalTargetId);
  EXPECT_TRUE(h2->creations.empty());
  EXPECT_EQ(core_->SessionCountForTest(), 2u);

  // Rejection leaves no route.
  ResetState();
  auto rejected_conn = OpenSessionConnection(101);
  auto h3 = std::make_shared<RecordingSessionHandler>();
  h3->on_create = [] { return false; };
  core_->SetDebugSessionHandler(h3);
  DrainExecutor();
  EXPECT_EQ(core_->SessionCountForTest(), 0u);
  EXPECT_TRUE(h3->destructions.empty());
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentAddSameGlobalHandler) {
  TestGlobalHandler handler;
  std::vector<std::thread> threads;
  std::vector<int> returned_ids;
  std::mutex ids_mutex;
  const size_t kNumThreads = 10;

  for (size_t i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, this]() {
      int id = core_->AddGlobalHandler(&handler);
      std::lock_guard<std::mutex> lock(ids_mutex);
      returned_ids.push_back(id);
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(returned_ids.size(), kNumThreads);

  int first_id = returned_ids[0];
  for (int id : returned_ids) {
    EXPECT_EQ(id, first_id);
  }

  EXPECT_EQ(GetGlobalHandlerCount(), static_cast<size_t>(1));
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentAddDifferentGlobalHandlers) {
  std::vector<std::unique_ptr<TestGlobalHandler>> handlers;
  for (int i = 0; i < 10; ++i) {
    handlers.push_back(std::make_unique<TestGlobalHandler>());
  }

  std::vector<std::thread> threads;
  const size_t kNumThreads = 10;

  for (size_t i = 0; i < kNumThreads; ++i) {
    threads.emplace_back(
        [&, i, this]() { core_->AddGlobalHandler(handlers[i].get()); });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(GetGlobalHandlerCount(), kNumThreads);
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentRemoveGlobalHandler) {
  TestGlobalHandler handler;

  int handler_id = core_->AddGlobalHandler(&handler);

  std::vector<std::thread> threads;
  std::atomic<int> success_count(0);
  const size_t kNumThreads = 10;

  for (size_t i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, handler_id, this]() {
      if (core_->RemoveGlobalHandler(handler_id)) {
        success_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(success_count.load(std::memory_order_relaxed), 1);

  EXPECT_EQ(GetGlobalHandlerCount(), static_cast<size_t>(0));
}

TEST_F(DebugRouterCoreConcurrencyTest,
       SharedGlobalHandlerLivesUntilDispatchedCallbackCompletes) {
  auto handler = std::make_shared<BlockingGlobalHandler>();
  BlockingGlobalHandler* handler_ptr = handler.get();
  std::weak_ptr<BlockingGlobalHandler> weak_handler = handler;
  int handler_id = core_->AddGlobalHandler(handler);
  handler.reset();

  const std::string message = R"({
    "event":"Customized",
    "data":{
      "type":"OpenCard",
      "sender":8901,
      "data":{
        "type":"url",
        "url":"https://example.com"
      }
    }
  })";
  auto source = std::make_shared<TestTransceiver>();
  std::thread dispatch_thread([this, &message, source]() {
    RunOnExecutor([&] { core_->ProcessMessageForTest(source, message); });
  });

  bool callback_started = handler_ptr->WaitForCallbackToStart();
  if (!callback_started) {
    handler_ptr->AllowCallbackToFinish();
    dispatch_thread.join();
  }
  ASSERT_TRUE(callback_started);
  EXPECT_TRUE(core_->RemoveGlobalHandler(handler_id));
  EXPECT_FALSE(weak_handler.expired());
  handler_ptr->AllowCallbackToFinish();
  dispatch_thread.join();
  EXPECT_TRUE(weak_handler.expired());
}

TEST_F(DebugRouterCoreConcurrencyTest,
       RemovedGlobalHandlerIsDestroyedAfterReleasingContainerLock) {
  bool destroyed = false;
  size_t handler_count_during_destruction = 1;
  auto handler = std::make_shared<DestructionCallbackGlobalHandler>(
      [this, &destroyed, &handler_count_during_destruction]() {
        handler_count_during_destruction = GetGlobalHandlerCount();
        destroyed = true;
      });
  int handler_id = core_->AddGlobalHandler(handler);
  handler.reset();

  EXPECT_TRUE(core_->RemoveGlobalHandler(handler_id));
  EXPECT_TRUE(destroyed);
  EXPECT_EQ(handler_count_during_destruction, static_cast<size_t>(0));
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentAddAndRemoveGlobalHandlers) {
  std::vector<std::unique_ptr<TestGlobalHandler>> handlers;
  for (int i = 0; i < 5; ++i) {
    handlers.push_back(std::make_unique<TestGlobalHandler>());
  }

  std::vector<int> handler_ids;
  for (auto& h : handlers) {
    handler_ids.push_back(core_->AddGlobalHandler(h.get()));
  }

  std::vector<std::thread> threads;
  const int kNumThreads = 20;

  for (size_t i = 0; i < kNumThreads; ++i) {
    if (i % 2 == 0) {
      threads.emplace_back([&, i, this]() {
        int idx = i % handlers.size();
        core_->AddGlobalHandler(handlers[idx].get());
      });
    } else {
      threads.emplace_back([&, i, this]() {
        int idx = i % handler_ids.size();
        core_->RemoveGlobalHandler(handler_ids[idx]);
      });
    }
  }

  for (auto& t : threads) {
    t.join();
  }

  // Lightweight assertions to ensure final handler count is within reasonable
  // bounds
  size_t final_count = GetGlobalHandlerCount();
  // At least 0 (always true, but explicitly written as documentation)
  EXPECT_GE(final_count, static_cast<size_t>(0));
  // At most: initial 5 + 10 adds = 15 (different threads might add same
  // handler, but no duplicate counting) In reality, since same handler is not
  // added repeatedly, at most 5
  EXPECT_LE(final_count,
            static_cast<size_t>(handlers.size() + kNumThreads / 2));
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentAddSameTargetHandler) {
  TestTargetHandler handler;
  std::vector<std::thread> threads;
  std::vector<int> returned_ids;
  std::mutex ids_mutex;
  const size_t kNumThreads = 10;

  for (size_t i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, this]() {
      int id = core_->AddTargetHandler(&handler);
      std::lock_guard<std::mutex> lock(ids_mutex);
      returned_ids.push_back(id);
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(returned_ids.size(), kNumThreads);

  int first_id = returned_ids[0];
  for (int id : returned_ids) {
    EXPECT_EQ(id, first_id);
  }

  EXPECT_EQ(GetTargetHandlerCount(), static_cast<size_t>(1));
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentAddDifferentTargetHandlers) {
  std::vector<std::unique_ptr<TestTargetHandler>> handlers;
  for (int i = 0; i < 10; ++i) {
    handlers.push_back(std::make_unique<TestTargetHandler>());
  }

  std::vector<std::thread> threads;
  const size_t kNumThreads = 10;

  for (size_t i = 0; i < kNumThreads; ++i) {
    threads.emplace_back(
        [&, i, this]() { core_->AddTargetHandler(handlers[i].get()); });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(GetTargetHandlerCount(), kNumThreads);
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentRemoveTargetHandler) {
  TestTargetHandler handler;

  int handler_id = core_->AddTargetHandler(&handler);

  std::vector<std::thread> threads;
  std::atomic<int> success_count(0);
  const size_t kNumThreads = 10;

  for (size_t i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, handler_id, this]() {
      if (core_->RemoveTargetHandler(handler_id)) {
        success_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(success_count.load(std::memory_order_relaxed), 1);

  EXPECT_EQ(GetTargetHandlerCount(), static_cast<size_t>(0));
}

TEST_F(DebugRouterCoreConcurrencyTest, ConcurrentAddAndRemoveTargetHandlers) {
  std::vector<std::unique_ptr<TestTargetHandler>> handlers;
  for (int i = 0; i < 5; ++i) {
    handlers.push_back(std::make_unique<TestTargetHandler>());
  }

  std::vector<int> handler_ids;
  for (auto& h : handlers) {
    handler_ids.push_back(core_->AddTargetHandler(h.get()));
  }

  std::vector<std::thread> threads;
  const int kNumThreads = 20;

  for (size_t i = 0; i < kNumThreads; ++i) {
    if (i % 2 == 0) {
      threads.emplace_back([&, i, this]() {
        int idx = i % handlers.size();
        core_->AddTargetHandler(handlers[idx].get());
      });
    } else {
      threads.emplace_back([&, i, this]() {
        int idx = i % handler_ids.size();
        core_->RemoveTargetHandler(handler_ids[idx]);
      });
    }
  }

  for (auto& t : threads) {
    t.join();
  }

  // Lightweight assertions to ensure final handler count is within reasonable
  // bounds
  size_t final_count = GetTargetHandlerCount();
  // At least 0 (always true, but explicitly written as documentation)
  EXPECT_GE(final_count, static_cast<size_t>(0));
  // At most: initial 5 + 10 adds = 15 (different threads might add same
  // handler, but no duplicate counting) In reality, since same handler is not
  // added repeatedly, at most 5
  EXPECT_LE(final_count,
            static_cast<size_t>(handlers.size() + kNumThreads / 2));
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ConcurrentPlugReturnsUniqueIdsMatchingTargetCallbacks) {
  auto handler = std::make_shared<RecordingTargetHandler>();
  core_->AddTargetHandler(handler);
  constexpr int kTargetCount = 32;
  std::vector<int32_t> ids(kTargetCount);
  std::vector<std::thread> threads;
  std::promise<void> start;
  auto ready = start.get_future().share();
  for (int i = 0; i < kTargetCount; ++i) {
    threads.emplace_back([this, &ids, ready, i] {
      ready.wait();
      ids[i] = core_->Plug(std::make_shared<RecordingNativeTarget>(
          "LynxView", std::to_string(i)));
    });
  }
  start.set_value();
  for (auto& thread : threads) {
    thread.join();
  }
  DrainExecutor();

  std::unordered_set<int32_t> unique_ids(ids.begin(), ids.end());
  std::unordered_map<std::string, int32_t> ids_by_url;
  auto creations = handler->Creations();
  EXPECT_EQ(unique_ids.size(), ids.size());
  EXPECT_EQ(creations.size(), ids.size());
  for (const auto& [url, id] : creations) {
    EXPECT_TRUE(ids_by_url.emplace(url, id).second);
  }
  for (int i = 0; i < kTargetCount; ++i) {
    EXPECT_GT(ids[i], 0);
    EXPECT_EQ(ids_by_url[std::to_string(i)], ids[i]);
  }
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ConcurrentAppInfoWritesReadsAndInitializeUseConsistentSnapshots) {
  core_->SetAppInfo({{"pair_a", "0"}, {"pair_b", "0"}});
  core_->SetAppInfo("single", "0");
  auto connection = std::make_shared<TestTransceiver>();
  Open(connection);
  constexpr int kIterations = 64;
  std::promise<void> start;
  auto ready = start.get_future().share();
  std::thread bulk_writer([&] {
    ready.wait();
    for (int i = 1; i <= kIterations; ++i) {
      const auto value = std::to_string(i);
      core_->SetAppInfo({{"pair_a", value}, {"pair_b", value}});
    }
  });
  std::thread single_writer([&] {
    ready.wait();
    for (int i = 1; i <= kIterations; ++i) {
      core_->SetAppInfo("single", std::to_string(i));
      EXPECT_EQ(core_->GetAppInfoByKey("single"), std::to_string(i));
    }
  });
  start.set_value();
  for (int i = 0; i < kIterations; ++i) {
    Receive(MakeInitJson(101), connection);
  }
  bulk_writer.join();
  single_writer.join();

  const auto messages = connection->SentMessages();
  ASSERT_EQ(messages.size(), static_cast<size_t>(kIterations));
  for (const auto& message : messages) {
    const auto reply = ParseJson(message);
    EXPECT_EQ(reply["event"], "Register");
    const auto& info = reply["data"]["info"];
    EXPECT_TRUE(info["pair_a"].isString());
    EXPECT_EQ(info["pair_a"], info["pair_b"]);
    EXPECT_TRUE(info["single"].isString());
  }
  const auto final_value = std::to_string(kIterations);
  EXPECT_EQ(core_->GetAppInfoByKey("pair_a"), final_value);
  EXPECT_EQ(core_->GetAppInfoByKey("pair_b"), final_value);
  EXPECT_EQ(core_->GetAppInfoByKey("single"), final_value);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ConcurrentReportAndDelegateReplacementAllowRegistryReentry) {
  constexpr int kIterations = 128;
  std::atomic<int> report_count{0};
  std::atomic<int> destruction_count{0};
  const auto make_delegate = [&] {
    return std::make_unique<ReentrantReport>(
        [&] {
          EXPECT_EQ(core_->GetAppInfoByKey("report_test"), "ready");
          ++report_count;
        },
        [&] {
          EXPECT_EQ(core_->GetAppInfoByKey("report_test"), "ready");
          ++destruction_count;
        });
  };
  core_->SetAppInfo("report_test", "ready");
  core_->SetReportDelegate(make_delegate());
  std::promise<void> start;
  auto ready = start.get_future().share();
  std::thread replacement([&] {
    ready.wait();
    for (int i = 0; i < kIterations; ++i) {
      core_->SetReportDelegate(make_delegate());
    }
  });
  std::thread reporter([&] {
    ready.wait();
    for (int i = 0; i < kIterations; ++i) {
      core_->Report("test", "", "", "");
    }
  });
  start.set_value();
  replacement.join();
  reporter.join();
  core_->SetReportDelegate(nullptr);

  EXPECT_EQ(report_count, kIterations);
  EXPECT_EQ(destruction_count, kIterations + 1);
}

#if ENABLE_MESSAGE_IMPL
TEST_F(DebugRouterCoreConcurrencyTest,
       ConnectUpdatesLatestWebSocketUrlAndRoomAfterExecutorRuns) {
  const std::string url = "ws://127.0.0.1:1/config-test";
  const std::string room = "config-test";
  core_->Connect(url, room);
  DrainExecutor();
  EXPECT_EQ(core_->GetServerUrl(), url);
  EXPECT_EQ(core_->GetRoomId(), room);
  core_->Disconnect();
  DrainExecutor();
  EXPECT_EQ(core_->GetServerUrl(), url);
  EXPECT_EQ(core_->GetRoomId(), room);
}
#endif

#if ENABLE_MESSAGE_IMPL && !defined(_WIN32) && \
    defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
TEST_F(DebugRouterCoreConcurrencyTest,
       RestartingUsbServerClosesConnectionOnce) {
  auto listener = std::make_shared<RecordingStateListener>();
  core_->AddStateListener(listener);
  core_->EnableDebugChannel();
  DrainExecutor();

  auto connection = ConnectUsb();
  auto second = ConnectUsb(202);
  ASSERT_EQ(core_->GetConnectionState(), CONNECTED);
  ASSERT_TRUE(core_->SetUSBStartPort(socket_server::kStartPort));
  DrainExecutor();
  EXPECT_TRUE(connection->WaitForClose());
  EXPECT_TRUE(second->WaitForClose());
  EXPECT_EQ(listener->CloseCount(), 2);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);

  auto next = ConnectUsb(303);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  core_->Disconnect();
  DrainExecutor();
  EXPECT_TRUE(next->WaitForClose());
  EXPECT_EQ(listener->CloseCount(), 3);
}
#endif

TEST_F(DebugRouterCoreConcurrencyTest,
       MultiConnectionCoexistenceAndIsolatedClose) {
  auto global_handler = std::make_shared<RecordingGlobalHandler>();
  auto state_listener = std::make_shared<RecordingStateListener>();
  core_->AddGlobalHandler(global_handler);
  core_->AddStateListener(state_listener);

  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
  EXPECT_FALSE(core_->IsConnected());

  auto conn_a = std::make_shared<TestTransceiver>(ConnectionType::kWebSocket);
  auto conn_b = std::make_shared<TestTransceiver>(ConnectionType::kWebSocket);

  Open(conn_a);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  EXPECT_TRUE(core_->IsConnected());
  ASSERT_EQ(state_listener->OpenedTypes().size(), 1u);
  ASSERT_EQ(global_handler->Messages().size(), 1u);
  EXPECT_EQ(global_handler->Messages()[0].first, "DebugRouter");
  EXPECT_EQ(
      ParseJson(global_handler->Messages()[0].second)["params"]["ConnectState"]
          .asInt(),
      1);

  // Duplicate OnOpen for the same transceiver is a no-op.
  Open(conn_a);
  EXPECT_EQ(state_listener->OpenedTypes().size(), 1u);
  EXPECT_EQ(global_handler->Messages().size(), 1u);

  // Second connection opens without disconnecting A or emitting a duplicate
  // DebugRouter.State CONNECTED message.
  Open(conn_b);
  EXPECT_EQ(conn_a->DisconnectCount(), 0);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  EXPECT_EQ(state_listener->OpenedTypes().size(), 2u);
  EXPECT_EQ(global_handler->Messages().size(), 1u);

  // Closing A removes only A; B stays connected and keeps receiving messages.
  Close(conn_a);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  EXPECT_TRUE(core_->IsConnected());
  EXPECT_EQ(state_listener->CloseCount(), 1);
  EXPECT_EQ(global_handler->Messages().size(), 1u);

  // Duplicate OnClosed on A does not affect B or emit extra close callbacks.
  Close(conn_a);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  EXPECT_EQ(state_listener->CloseCount(), 1);

  Receive(MakeInitJson(202), conn_b);
  EXPECT_TRUE(conn_a->SentMessages().empty());
  ASSERT_EQ(conn_b->SentMessages().size(), 1u);
  EXPECT_EQ(ParseJson(conn_b->SentMessages()[0])["data"]["id"].asUInt(), 202u);
  EXPECT_EQ(state_listener->Messages().size(), 1u);

  // Stale USB OnFailure after close is ignored.
  auto usb_conn = std::make_shared<TestTransceiver>(ConnectionType::kUsb);
  Open(usb_conn);
  Close(usb_conn);
  EXPECT_EQ(state_listener->CloseCount(), 2);
  RunOnExecutor([&] { core_->OnFailure(usb_conn, "stale usb error", -1); });
  EXPECT_TRUE(state_listener->Errors().empty());

  // Closing the last connection transitions 1 -> 0 to DISCONNECTED.
  Close(conn_b);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
  EXPECT_FALSE(core_->IsConnected());
  EXPECT_EQ(state_listener->CloseCount(), 3);
  ASSERT_EQ(global_handler->Messages().size(), 2u);
  EXPECT_EQ(
      ParseJson(global_handler->Messages()[1].second)["params"]["ConnectState"]
          .asInt(),
      0);
}

#if ENABLE_MESSAGE_IMPL && !defined(_WIN32)
TEST_F(DebugRouterCoreConcurrencyTest,
       DisconnectNotifiesOnlyOnceForEachTransportConnection) {
  auto global_handler = std::make_shared<RecordingGlobalHandler>();
  core_->AddGlobalHandler(global_handler);
  auto listener = std::make_shared<RecordingStateListener>();
  core_->AddStateListener(listener);
  auto first = ConnectUsb(101);
  auto second = ConnectUsb(202);
  core_->Disconnect();
  core_->Disconnect();
  DrainExecutor();
  EXPECT_TRUE(first->WaitForClose());
  EXPECT_TRUE(second->WaitForClose());
  EXPECT_EQ(listener->OpenedTypes().size(), 2u);
  EXPECT_EQ(listener->CloseCount(), 2);
  EXPECT_FALSE(core_->IsConnected());

  const auto messages = global_handler->Messages();
  ASSERT_EQ(messages.size(), 2u);
  EXPECT_EQ(messages[0].first, "DebugRouter");
  EXPECT_EQ(messages[1].first, "DebugRouter");
  const auto connected = ParseJson(messages[0].second);
  const auto disconnected = ParseJson(messages[1].second);
  EXPECT_EQ(connected["method"].asString(), "DebugRouter.State");
  EXPECT_EQ(disconnected["method"].asString(), "DebugRouter.State");
  EXPECT_EQ(connected["params"]["ConnectState"], Json::Value(1));
  EXPECT_EQ(disconnected["params"]["ConnectState"], Json::Value(0));
}

TEST_F(DebugRouterCoreConcurrencyTest,
       UsbAndWebSocketCoexistenceWithDisableDebugChannel) {
  auto listener = std::make_shared<RecordingStateListener>();
  auto global = std::make_shared<RecordingGlobalHandler>();
  core_->AddStateListener(listener);
  core_->AddGlobalHandler(global);
  auto ws_conn = std::make_shared<TestTransceiver>(ConnectionType::kWebSocket);
  Open(ws_conn);
  auto usb = ConnectUsb();
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);

  core_->DisableDebugChannel();
  DrainExecutor();
  EXPECT_TRUE(usb->WaitForClose());
  EXPECT_EQ(listener->CloseCount(), 1);
  EXPECT_EQ(ws_conn->DisconnectCount(), 0);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  EXPECT_EQ(global->Messages().size(), 1u);
  Receive(MakeInitJson(202), ws_conn);
  EXPECT_EQ(ws_conn->SentMessages().size(), 1u);

  Close(ws_conn);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
  auto usb_only = ConnectUsb(303);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  core_->DisableDebugChannel();
  DrainExecutor();
  EXPECT_TRUE(usb_only->WaitForClose());
  EXPECT_EQ(listener->CloseCount(), 3);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
  EXPECT_EQ(global->Messages().size(), 4u);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       DisconnectRevokesSessionsBeforeReportingDisconnectedWithoutWireEvents) {
  core_->EnableAllTargets();
  const auto target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto handler = std::make_shared<RecordingSessionHandler>();
  auto global = std::make_shared<RecordingGlobalHandler>();
  core_->SetDebugSessionHandler(handler);
  core_->AddGlobalHandler(global);
  auto first = ConnectUsb(101);
  auto second = ConnectUsb(202);
  for (const auto& entry :
       {std::make_pair(first.get(), 101), std::make_pair(second.get(), 202)}) {
    Json::Value request;
    request["event"] = "Customized";
    auto& data = request["data"];
    data["type"] = "CreateSession";
    data["sender"] = 1;
    auto& payload = data["data"];
    payload["client_id"] = entry.second;
    payload["target_id"] = target;
    payload["request_id"] = "create";
    ASSERT_TRUE(entry.first->Send(Json::FastWriter().write(request)));
    std::string reply;
    ASSERT_TRUE(entry.first->Read(reply));
    const auto created = ParseJson(reply)["data"]["data"];
    ASSERT_FALSE(created.isMember("error"));
    EXPECT_GT(created["session_id"].asInt(), 0);
  }
  DrainExecutor();
  ASSERT_EQ(handler->creations.size(), 4u);
  std::vector<int32_t> ids;
  for (const auto& entry : handler->creations) {
    ids.push_back(entry.second);
  }
  global->on_message = [&](const std::string& message) {
    EXPECT_EQ(ParseJson(message)["params"]["ConnectState"].asInt(), 0);
    EXPECT_TRUE(std::is_permutation(ids.begin(), ids.end(),
                                    handler->destructions.begin(),
                                    handler->destructions.end()));
    EXPECT_EQ(core_->SessionCountForTest(), 0u);
  };
  core_->Disconnect();
  core_->Disconnect();
  DrainExecutor();
  global->on_message = nullptr;
  EXPECT_TRUE(first->WaitForClose());
  EXPECT_TRUE(second->WaitForClose());
  EXPECT_EQ(handler->destructions.size(), ids.size());
  const auto messages = global->Messages();
  ASSERT_EQ(messages.size(), 2u);
  for (size_t i = 0; i < messages.size(); ++i) {
    EXPECT_EQ(messages[i].first, "DebugRouter");
    const auto state = ParseJson(messages[i].second);
    EXPECT_EQ(state["method"], "DebugRouter.State");
    EXPECT_EQ(state["params"]["ConnectState"], Json::Value(i == 0 ? 1 : 0));
  }
  EXPECT_FALSE(core_->IsConnected());
}
#endif

TEST_F(DebugRouterCoreConcurrencyTest,
       FlushTargetListAndBroadcastSendUsePerConnectionClientId) {
  auto conn_a = std::make_shared<TestTransceiver>(ConnectionType::kWebSocket);
  auto conn_b = std::make_shared<TestTransceiver>(ConnectionType::kWebSocket);
  Open(conn_a);
  Open(conn_b);
  Receive(MakeInitJson(101), conn_a);
  Receive(MakeInitJson(202), conn_b);
  conn_a->ClearSentMessages();
  conn_b->ClearSentMessages();

  core_->EnableAllTargets();
  auto target = std::make_shared<RecordingNativeTarget>(
      "LynxView", "https://example.com/page");
  const int32_t target_id = core_->Plug(target);
  DrainExecutor();

  ASSERT_EQ(conn_a->SentMessages().size(), 1u);
  ASSERT_EQ(conn_b->SentMessages().size(), 1u);
  Json::Value flush_a = ParseJson(conn_a->SentMessages()[0]);
  Json::Value flush_b = ParseJson(conn_b->SentMessages()[0]);
  EXPECT_EQ(flush_a["data"]["type"].asString(), "SessionList");
  EXPECT_EQ(flush_a["data"]["sender"].asUInt(), 101u);
  EXPECT_EQ(flush_b["data"]["type"].asString(), "SessionList");
  EXPECT_EQ(flush_b["data"]["sender"].asUInt(), 202u);

  conn_a->ClearSentMessages();
  conn_b->ClearSentMessages();
  core_->SendData(R"({"ok":true})", "CDP", target_id, 7, false);
  core_->Send("raw-default");
  DrainExecutor();

  ASSERT_EQ(conn_a->SentMessages().size(), 2u);
  Json::Value sent_a = ParseJson(conn_a->SentMessages()[0]);
  EXPECT_EQ(sent_a["data"]["type"].asString(), "CDP");
  EXPECT_EQ(sent_a["data"]["sender"].asUInt(), 101u);
  EXPECT_EQ(sent_a["data"]["data"]["client_id"].asUInt(), 101u);
  EXPECT_EQ(conn_a->SentMessages()[1], "raw-default");
  ASSERT_EQ(conn_b->SentMessages().size(), 2u);
  Json::Value sent_b = ParseJson(conn_b->SentMessages()[0]);
  EXPECT_EQ(sent_b["data"]["type"].asString(), "CDP");
  EXPECT_EQ(sent_b["data"]["sender"].asUInt(), 202u);
  EXPECT_EQ(sent_b["data"]["data"]["client_id"].asUInt(), 202u);
  EXPECT_EQ(conn_b->SentMessages()[1], "raw-default");

  conn_a->ClearSentMessages();
  conn_b->ClearSentMessages();
  Close(conn_b);
  EXPECT_TRUE(core_->IsConnected());

  core_->SendData(R"({"remaining":true})", "CDP", target_id, 8, false);
  core_->Send("raw-remaining");
  DrainExecutor();
  EXPECT_TRUE(conn_b->SentMessages().empty());
  ASSERT_EQ(conn_a->SentMessages().size(), 2u);
  Json::Value remaining_a = ParseJson(conn_a->SentMessages()[0]);
  EXPECT_EQ(remaining_a["data"]["type"].asString(), "CDP");
  EXPECT_EQ(remaining_a["data"]["sender"].asUInt(), 101u);
  EXPECT_EQ(remaining_a["data"]["data"]["client_id"].asUInt(), 101u);
  EXPECT_EQ(conn_a->SentMessages()[1], "raw-remaining");

  conn_a->ClearSentMessages();
  core_->Pull(target_id);
  DrainExecutor();
  EXPECT_TRUE(conn_b->SentMessages().empty());
  ASSERT_EQ(conn_a->SentMessages().size(), 1u);
  Json::Value pull_a = ParseJson(conn_a->SentMessages()[0]);
  EXPECT_EQ(pull_a["data"]["type"].asString(), "SessionList");
  EXPECT_EQ(pull_a["data"]["sender"].asUInt(), 101u);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ConcurrentMultiConnectionLifecycleAndSending) {
  core_->EnableAllTargets();
  auto target = std::make_shared<RecordingNativeTarget>(
      "LynxView", "https://example.com/concurrent");
  const int32_t target_id = core_->Plug(target);
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetDebugSessionHandler(handler);
  DrainExecutor();

  constexpr int kConnectionCount = 8;
  std::vector<std::shared_ptr<TestTransceiver>> conns;
  for (int i = 0; i < kConnectionCount; ++i) {
    conns.push_back(
        std::make_shared<TestTransceiver>(ConnectionType::kWebSocket));
  }

  std::vector<std::thread> threads;
  for (int i = 0; i < kConnectionCount; ++i) {
    threads.emplace_back([this, &conns, i, target_id]() {
      const auto& conn = conns[i];
      const uint32_t client_id = static_cast<uint32_t>(1000 + i);
      Open(conn);
      Receive(MakeInitJson(client_id), conn);
      for (int step = 0; step < 10; ++step) {
        Receive(MakeCdpJson(client_id, target_id, R"({"ping":1})"), conn);
        core_->SendData(R"({"broadcast":1})", "CDP", target_id, step, false);
        (void)core_->GetConnectionState();
        (void)core_->IsConnected();
      }
      Close(conn);
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  DrainExecutor();
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
  EXPECT_FALSE(core_->IsConnected());
  EXPECT_TRUE(target->Messages().empty());
  EXPECT_EQ(handler->messages.size(),
            static_cast<size_t>(kConnectionCount * 10));
}

TEST_F(DebugRouterCoreConcurrencyTest,
       PlugInactiveTargetNotifiesStateSynchronouslyWithoutSendingSessionList) {
  auto conn = OpenSessionConnection();
  auto handler = std::make_shared<RecordingGlobalHandler>();
  core_->AddGlobalHandler(handler);

  // Hold queued work so an asynchronous notification cannot win the race.
  std::promise<void> resume;
  thread::DebugRouterExecutor::GetInstance().Post(
      [ready = resume.get_future().share()] { ready.wait(); });
  core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "inactive"));
  const auto messages = handler->Messages();
  resume.set_value();

  ASSERT_EQ(messages.size(), 1u);
  const auto state = ParseJson(messages[0].second);
  EXPECT_EQ(state["method"], "DebugRouter.State");
  EXPECT_EQ(state["params"]["ConnectState"], Json::Value(1));
  DrainExecutor();
  EXPECT_TRUE(conn->SentMessages().empty());
}

TEST_F(DebugRouterCoreConcurrencyTest,
       EnableAllTargetsPromotesInactiveAndDirectPlugsNewTargets) {
  auto first = std::make_shared<RecordingNativeTarget>("LynxView", "first");
  const int32_t first_id = core_->Plug(first);
  EXPECT_FALSE(HasActiveTarget(first_id));
  EXPECT_TRUE(HasInactiveTarget(first_id));
  EXPECT_TRUE(GetTargetList().empty());

  core_->EnableAllTargets();
  auto second = std::make_shared<RecordingNativeTarget>("LynxView", "second");
  const int32_t second_id = core_->Plug(second);
  DrainExecutor();

  EXPECT_EQ(InactiveTargetCount(), 0u);
  EXPECT_TRUE(HasActiveTarget(first_id));
  EXPECT_TRUE(HasActiveTarget(second_id));
  const auto target_list = GetTargetList();
  EXPECT_EQ(target_list.size(), 2u);
  EXPECT_EQ(target_list.count(first_id), 1u);
  EXPECT_EQ(target_list.count(second_id), 1u);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       SendDataAndOnMessageDropInactivePulledAndMissingTargets) {
  auto handler = std::make_shared<RecordingTargetHandler>();
  core_->AddTargetHandler(handler);
  auto inactive_target =
      std::make_shared<RecordingNativeTarget>("LynxView", "inactive");
  const int32_t inactive_id = core_->Plug(inactive_target);
  auto pulled_target =
      std::make_shared<RecordingNativeTarget>("LynxView", "pulled");
  const int32_t pulled_id = core_->Plug(pulled_target);
  core_->EnableSingleTarget(pulled_id);
  core_->Pull(pulled_id);

  auto legacy = OpenConnection(101, nullptr);
  auto modern = OpenSessionConnection(202);
  auto extension = ParseJson(
      R"({"event":"Customized","data":{"type":"xdb_jsb","sender":1,"data":{"client_id":202,"message":"extension"}}})");
  for (int32_t target_id : {inactive_id, pulled_id, 9999}) {
    core_->SendData("drop", "CDP", target_id, 2, false);
    core_->SendData("drop", "xdb_jsb", target_id, 2, false);
    Receive(MakeCdpJson(101, target_id, "drop"), legacy);
    extension["data"]["data"]["target_id"] = target_id;
    Receive(extension.toStyledString(), modern);
  }
  EXPECT_TRUE(legacy->SentMessages().empty());
  EXPECT_TRUE(modern->SentMessages().empty());
  EXPECT_TRUE(inactive_target->Messages().empty());
  EXPECT_TRUE(pulled_target->Messages().empty());
  EXPECT_TRUE(handler->Messages().empty());

  core_->EnableAllTargets();
  core_->SendData("active", "xdb_jsb", inactive_id, 3, false);
  Receive(MakeCdpJson(101, inactive_id, "cdp"), legacy);
  extension["data"]["data"]["target_id"] = inactive_id;
  Receive(extension.toStyledString(), modern);
  ExpectSessionMessage(legacy, 101, inactive_id, "xdb_jsb", "active");
  ASSERT_EQ(legacy->SentMessages().size(), 1u);
  EXPECT_EQ(ParseJson(legacy->SentMessages().front())["mark"], Json::Value(3));
  ASSERT_EQ(modern->SentMessages().size(), 1u);
  const auto frame = ParseJson(modern->SentMessages().front());
  EXPECT_FALSE(frame.isMember("mark"));
  EXPECT_EQ(frame["data"]["type"], "xdb_jsb");
  const auto& payload = frame["data"]["data"];
  EXPECT_EQ(payload["target_id"], Json::Value(inactive_id));
  EXPECT_FALSE(payload.isMember("session_id"));
  EXPECT_EQ(payload["message"], "active");
  EXPECT_EQ(core_->SessionCountForTest(), 0u);
  EXPECT_EQ(inactive_target->Messages(),
            (std::vector<std::pair<std::string, std::string>>{
                {"xdb_jsb", "extension"}}));
  EXPECT_EQ(handler->Messages(), (std::vector<std::pair<int, std::string>>{
                                     {inactive_id, "xdb_jsb:extension"}}));
}

TEST_F(DebugRouterCoreConcurrencyTest,
       EnableSingleTargetPromotesInactiveAndIgnoresUnknownOrPulled) {
  auto conn = OpenSessionConnection();
  auto target = std::make_shared<RecordingNativeTarget>("LynxView", "single");
  const int32_t target_id = core_->Plug(target);
  DrainExecutor();
  conn->ClearSentMessages();

  core_->EnableSingleTarget(9999);
  DrainExecutor();
  EXPECT_TRUE(conn->SentMessages().empty());
  EXPECT_EQ(ActiveTargetCount(), 0u);
  EXPECT_TRUE(HasInactiveTarget(target_id));

  core_->EnableSingleTarget(target_id);
  DrainExecutor();
  ASSERT_EQ(conn->SentMessages().size(), 1u);
  EXPECT_EQ(ParseJson(conn->SentMessages()[0])["data"]["type"].asString(),
            "TargetList");
  EXPECT_TRUE(HasActiveTarget(target_id));
  EXPECT_EQ(InactiveTargetCount(), 0u);

  core_->Pull(target_id);
  DrainExecutor();
  conn->ClearSentMessages();

  core_->EnableSingleTarget(target_id);
  DrainExecutor();
  EXPECT_TRUE(conn->SentMessages().empty());
  EXPECT_EQ(ActiveTargetCount(), 0u);
  EXPECT_EQ(InactiveTargetCount(), 0u);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ConcurrentPlugAndEnableAllTargetsLeavesAllTargetsActive) {
  constexpr int kTargetCount = 16;
  std::vector<int32_t> ids(kTargetCount);
  std::vector<std::thread> threads;
  std::promise<void> start;
  auto ready = start.get_future().share();

  for (int i = 0; i < kTargetCount; ++i) {
    threads.emplace_back([this, &ids, ready, i] {
      ready.wait();
      ids[i] = core_->Plug(std::make_shared<RecordingNativeTarget>(
          "LynxView", std::to_string(i)));
    });
  }
  threads.emplace_back([this, ready] {
    ready.wait();
    core_->EnableAllTargets();
  });

  start.set_value();
  for (auto& thread : threads) {
    thread.join();
  }
  DrainExecutor();

  EXPECT_EQ(InactiveTargetCount(), 0u);
  EXPECT_EQ(ActiveTargetCount(), static_cast<size_t>(kTargetCount));
  for (int32_t id : ids) {
    EXPECT_TRUE(HasActiveTarget(id));
  }
}

}  // namespace core
}  // namespace debugrouter
