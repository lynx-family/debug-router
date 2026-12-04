// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
#include "debug_router/native/socket/socket_server_type.h"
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
    std::lock_guard<std::mutex> lock(mutex_);
    sent_messages_.push_back(data);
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

class RecordingSessionHandler final : public DebugRouterSessionHandler {
 public:
  bool OnCreateSession(int32_t target_id, int32_t session_id) override {
    creations.emplace_back(target_id, session_id);
    return on_create();
  }
  void OnDestroySession(int32_t session_id) override {
    destructions.push_back(session_id);
  }
  void OnSessionMessage(int32_t, const std::string&,
                        const std::string&) override {}

  std::function<bool()> on_create = [] { return true; };
  std::vector<std::pair<int32_t, int32_t>> creations;
  std::vector<int32_t> destructions;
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

std::string MakeCdpJson(uint32_t client_id, int target_id,
                        const std::string& message) {
  Json::Value payload(Json::objectValue);
  payload["client_id"] = client_id;
  payload["session_id"] = target_id;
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

void RunOnExecutor(std::function<void()> task) {
  auto done = std::make_shared<std::packaged_task<void()>>(std::move(task));
  auto future = done->get_future();
  thread::DebugRouterExecutor::GetInstance().Post([done]() { (*done)(); });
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
    core_->SetSessionHandler(nullptr);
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
      core_->connections_.clear();
      core_->current_transceiver_.reset();
      core_->sessions_.clear();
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

  std::shared_ptr<TestTransceiver> OpenSessionConnection(
      uint32_t client_id = 101) {
    auto conn = std::make_shared<TestTransceiver>();
    Open(conn);
    Receive(MakeInitJson(client_id, "connector_1_0"), conn);
    conn->ClearSentMessages();
    return conn;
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
    // Pull() in a handler can send a SessionList before the creation reply.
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
      EXPECT_FALSE(it->second.is_legacy);
    });
  }

  void ExpectSessionFailure(const Json::Value& reply, const char* error) {
    EXPECT_EQ(reply["session_id"], Json::Value(-1));
    EXPECT_EQ(reply["error"]["code"], Json::Value(-1));
    EXPECT_EQ(reply["error"]["message"], error);
    EXPECT_EQ(core_->SessionCountForTest(), 0u);
  }

  DebugRouterCore* core_;
};

TEST_F(DebugRouterCoreConcurrencyTest,
       CreatesSessionsOnTheirSourceConnections) {
  core_->EnableAllTargets();
  const int32_t target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetSessionHandler(handler);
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
  ASSERT_EQ(handler->creations.size(), 2u);
  EXPECT_EQ(handler->creations[0], std::make_pair(target, id_a));
  EXPECT_EQ(handler->creations[1], std::make_pair(target, id_b));
  EXPECT_TRUE(handler->destructions.empty());
  EXPECT_EQ(core_->SessionCountForTest(), 2u);
}

TEST_F(DebugRouterCoreConcurrencyTest,
       ValidatesTargetAndHandlerBeforeCreatingRoute) {
  const int32_t target =
      core_->Plug(std::make_shared<RecordingNativeTarget>("LynxView", "page"));
  auto conn = OpenSessionConnection();
  auto handler = std::make_shared<RecordingSessionHandler>();
  core_->SetSessionHandler(handler);
  ExpectSessionFailure(CreateSession(conn, -1, "missing"), "target not found");
  ExpectSessionFailure(CreateSession(conn, target, "inactive"),
                       "target not active");
  EXPECT_TRUE(handler->creations.empty());

  core_->EnableSingleTarget(target);
  DrainExecutor();
  core_->SetSessionHandler(nullptr);
  ExpectSessionFailure(CreateSession(conn, target, "no-handler"),
                       "session handler not registered");
  core_->SetSessionHandler(handler);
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

TEST_F(DebugRouterCoreConcurrencyTest,
       RollsBackCreationAfterConnectionCloseOrTargetPull) {
  for (bool close_connection : {true, false}) {
    SCOPED_TRACE(close_connection ? "close connection" : "pull target");
    const int32_t target = core_->Plug(
        std::make_shared<RecordingNativeTarget>("LynxView", "page"));
    core_->EnableSingleTarget(target);
    DrainExecutor();
    auto conn = OpenSessionConnection();
    auto handler = std::make_shared<RecordingSessionHandler>();
    handler->on_create = [&, this] {
      EXPECT_EQ(core_->SessionCountForTest(), 0u);
      if (close_connection) {
        core_->OnClosed(conn);
      } else {
        core_->Pull(target);
      }
      return true;
    };
    core_->SetSessionHandler(handler);
    ExpectSessionFailure(CreateSession(conn, target, "rollback"),
                         "connection or target closed");
    ASSERT_EQ(handler->creations.size(), 1u);
    const auto [target_id, session_id] = handler->creations.front();
    EXPECT_EQ(target_id, target);
    EXPECT_GT(session_id, 0);
    EXPECT_EQ(handler->destructions, std::vector<int32_t>{session_id});
  }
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

#if ENABLE_MESSAGE_IMPL && defined(DEBUGROUTER_ENABLE_IOS_USB_START_PORT)
TEST_F(DebugRouterCoreConcurrencyTest,
       RestartingUsbServerClosesConnectionOnce) {
  auto listener = std::make_shared<RecordingStateListener>();
  core_->AddStateListener(listener);
  core_->EnableDebugChannel();
  DrainExecutor();

  auto connection = std::make_shared<TestTransceiver>(ConnectionType::kUsb);
  Open(connection);
  ASSERT_EQ(core_->GetConnectionState(), CONNECTED);

  ASSERT_TRUE(core_->SetUSBStartPort(socket_server::kStartPort));
  DrainExecutor();

  EXPECT_EQ(listener->CloseCount(), 1);
  EXPECT_EQ(connection->DisconnectCount(), 1);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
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

TEST_F(DebugRouterCoreConcurrencyTest,
       DisconnectNotifiesOnlyOnceWhenClearingConnections) {
  auto global_handler = std::make_shared<RecordingGlobalHandler>();
  core_->AddGlobalHandler(global_handler);
  auto connection = std::make_shared<TestTransceiver>();

  Open(connection);
  core_->Disconnect();
  core_->Disconnect();
  DrainExecutor();
  Close(connection);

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
  core_->EnableDebugChannel();

  auto ws_conn = std::make_shared<TestTransceiver>(ConnectionType::kWebSocket);
  auto usb_conn = std::make_shared<TestTransceiver>(ConnectionType::kUsb);
  Open(ws_conn);
  Open(usb_conn);

  EXPECT_EQ(ws_conn->DisconnectCount(), 0);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);

  // Disabling debug channel disconnects only USB while keeping WS CONNECTED.
  core_->DisableDebugChannel();
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);
  DrainExecutor();
  EXPECT_GE(usb_conn->DisconnectCount(), 1);
  EXPECT_EQ(ws_conn->DisconnectCount(), 0);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);

  Close(ws_conn);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);

  // USB-only session transitions asynchronously to DISCONNECTED after
  // UpdateServerState() runs on the executor.
  core_->EnableDebugChannel();
  auto usb_only = std::make_shared<TestTransceiver>(ConnectionType::kUsb);
  Open(usb_only);
  EXPECT_EQ(core_->GetConnectionState(), CONNECTED);

  core_->DisableDebugChannel();
  DrainExecutor();
  EXPECT_GE(usb_only->DisconnectCount(), 1);
  EXPECT_EQ(core_->GetConnectionState(), DISCONNECTED);
}

TEST_F(
    DebugRouterCoreConcurrencyTest,
    FlushTargetListUsesPerConnectionClientIdAndSendTargetsDefaultConnection) {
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

  EXPECT_TRUE(conn_a->SentMessages().empty());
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

  core_->SendData(R"({"dropped":true})", "CDP", target_id, 8, false);
  core_->Send("raw-dropped");
  DrainExecutor();
  EXPECT_TRUE(conn_a->SentMessages().empty());
  EXPECT_TRUE(conn_b->SentMessages().empty());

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
  EXPECT_GE(target->Messages().size(),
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
  auto conn = OpenSessionConnection();

  auto inactive_target =
      std::make_shared<RecordingNativeTarget>("LynxView", "inactive");
  const int32_t inactive_id = core_->Plug(inactive_target);
  DrainExecutor();
  conn->ClearSentMessages();

  core_->SendData(R"({"drop":1})", "CDP", inactive_id, 1, false);
  DrainExecutor();
  Receive(MakeCdpJson(101, inactive_id, R"({"drop":1})"), conn);
  EXPECT_TRUE(conn->SentMessages().empty());
  EXPECT_TRUE(inactive_target->Messages().empty());
  EXPECT_TRUE(handler->Messages().empty());

  core_->EnableAllTargets();
  auto pulled_target =
      std::make_shared<RecordingNativeTarget>("LynxView", "pulled");
  const int32_t pulled_id = core_->Plug(pulled_target);
  core_->Pull(pulled_id);
  DrainExecutor();
  conn->ClearSentMessages();

  for (int32_t target_id : {pulled_id, 9999}) {
    core_->SendData(R"({"drop":2})", "CDP", target_id, 2, false);
    DrainExecutor();
    Receive(MakeCdpJson(101, target_id, R"({"drop":2})"), conn);
  }
  EXPECT_TRUE(conn->SentMessages().empty());
  EXPECT_TRUE(pulled_target->Messages().empty());
  EXPECT_TRUE(handler->Messages().empty());

  core_->SendData(R"({"ok":1})", "CDP", inactive_id, 3, false);
  DrainExecutor();
  Receive(MakeCdpJson(101, inactive_id, R"({"ok":2})"), conn);
  EXPECT_EQ(conn->SentMessages().size(), 1u);
  ASSERT_EQ(inactive_target->Messages().size(), 1u);
  EXPECT_EQ(inactive_target->Messages()[0].second, R"({"ok":2})");
  EXPECT_EQ(handler->Messages().size(), 1u);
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
            "SessionList");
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
