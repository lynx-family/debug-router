// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <thread>
#include <vector>

#include "debug_router/native/core/debug_router_core.h"
#include "debug_router/native/core/debug_router_global_handler.h"
#include "debug_router/native/core/debug_router_target_handler.h"
#include "gtest/gtest.h"

namespace debugrouter {
namespace core {

class TestTransceiver final : public MessageTransceiver {
 public:
  bool Connect(const std::string&) override { return false; }
  void Disconnect() override {}
  void Send(const std::string&) override {}
  ConnectionType GetType() override { return ConnectionType::kWebSocket; }
};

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
    ClearGlobalHandlers();
    ClearTargetHandlers();
  }

  void TearDown() override {
    ClearGlobalHandlers();
    ClearTargetHandlers();
  }

  void ClearGlobalHandlers() {
    std::unique_lock lock(core_->global_handler_mutex_);
    core_->global_handler_map_.clear();
  }

  size_t GetGlobalHandlerCount() {
    std::shared_lock lock(core_->global_handler_mutex_);
    return core_->global_handler_map_.size();
  }

  void ClearTargetHandlers() {
    std::unique_lock lock(core_->target_handler_mutex_);
    core_->target_handler_map_.clear();
  }

  size_t GetTargetHandlerCount() {
    std::shared_lock lock(core_->target_handler_mutex_);
    return core_->target_handler_map_.size();
  }

  DebugRouterCore* core_;
};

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
    core_->ProcessMessageForTest(source, message);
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

}  // namespace core
}  // namespace debugrouter
