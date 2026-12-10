// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef _WIN32

#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "debug_router/native/core/debug_router_core.h"
#include "debug_router/native/socket/socket_server_api.h"
#include "debug_router/native/test/loopback_tcp_client.h"
#include "debug_router/native/thread/debug_router_executor.h"
#include "gtest/gtest.h"

namespace debugrouter {
namespace socket_server {
namespace {

class IntegrationConnectionListener final
    : public SocketServerConnectionListener {
 public:
  void OnInit(int32_t code, const std::string& info) override {
    std::lock_guard<std::mutex> lock(mutex_);
    init_code_ = code;
    init_info_ = info;
    cv_.notify_all();
  }

  void OnStatusChanged(const std::shared_ptr<UsbClient>&,
                       ConnectionStatus status, int32_t code,
                       const std::string& info) override {
    std::lock_guard<std::mutex> lock(mutex_);
    status_history_.push_back(status);
    cv_.notify_all();
  }

  void OnMessage(const std::shared_ptr<UsbClient>&,
                 const std::string& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.push_back(message);
    cv_.notify_all();
  }

  bool WaitForInit(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
      return init_code_ == 0 && init_info_.rfind("port:", 0) == 0;
    });
  }

  bool WaitForStatusCount(ConnectionStatus status, size_t expected_count,
                          int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
      return CountStatusLocked(status) >= expected_count;
    });
  }

  bool WaitForMessages(size_t expected_count, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return messages_.size() >= expected_count; });
  }

  int Port() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (init_info_.rfind("port:", 0) != 0) {
      return -1;
    }
    return std::stoi(init_info_.substr(5));
  }

  size_t StatusCount(ConnectionStatus status) {
    std::lock_guard<std::mutex> lock(mutex_);
    return CountStatusLocked(status);
  }

  std::vector<std::string> Messages() {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }

 private:
  size_t CountStatusLocked(ConnectionStatus status) const {
    size_t count = 0;
    for (ConnectionStatus current : status_history_) {
      if (current == status) {
        ++count;
      }
    }
    return count;
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  int32_t init_code_ = -1;
  std::string init_info_;
  std::vector<ConnectionStatus> status_history_;
  std::vector<std::string> messages_;
};

class UsbReconnectIntegrationTest : public testing::Test {
 protected:
  static void SetUpTestSuite() { core::DebugRouterCore::GetInstance(); }

  void SetUp() override {
    listener_ = std::make_shared<IntegrationConnectionListener>();
    server_ = SocketServer::CreateSocketServer(listener_);
    server_->Init();
    server_->StartServer();
    ASSERT_TRUE(listener_->WaitForInit(5000));
    port_ = listener_->Port();
    ASSERT_GT(port_, 0);
  }

  void TearDown() override {
    server_->StopServer();
    auto barrier = std::make_shared<std::promise<void>>();
    auto done = barrier->get_future();
    thread::DebugRouterExecutor::GetInstance().Post(
        [barrier] { barrier->set_value(); });
    ASSERT_EQ(done.wait_for(std::chrono::seconds(3)),
              std::future_status::ready);
  }

  std::shared_ptr<IntegrationConnectionListener> listener_;
  std::shared_ptr<SocketServer> server_;
  int port_ = -1;
};

TEST_F(UsbReconnectIntegrationTest,
       ImmediateReconnectStillDeliversNewConnectionMessages) {
  test::LoopbackTcpClient a(port_);
  ASSERT_TRUE(a.IsValid());
  const std::string init = R"({"event":"Initialize","data":-1})";
  ASSERT_TRUE(a.Send(init));
  ASSERT_TRUE(listener_->WaitForMessages(1, 3000));
  a.Close();

  test::LoopbackTcpClient b(port_);
  ASSERT_TRUE(b.IsValid());
  const std::string list_targets =
      R"({"event":"Customized","data":{"type":"ListSession"}})";
  ASSERT_TRUE(b.SendFrames({init, list_targets}));
  ASSERT_TRUE(listener_->WaitForMessages(3, 3000));
  EXPECT_EQ(listener_->Messages(),
            (std::vector<std::string>{init, init, list_targets}));
  EXPECT_EQ(listener_->StatusCount(kConnected), 2u);

  b.Close();
  ASSERT_TRUE(listener_->WaitForStatusCount(kDisconnected, 2, 3000));
  EXPECT_EQ(listener_->StatusCount(kError), 0u);
}

TEST_F(UsbReconnectIntegrationTest, StressNoWaitReconnect) {
  const int num_reconnects = 20;
  const std::string init_msg = R"({"event":"Initialize","data":-1})";
  const std::string cmd_msg =
      R"({"event":"Customized","data":{"type":"ListSession"}})";

  for (int i = 0; i < num_reconnects; i++) {
    test::LoopbackTcpClient peer(port_);
    ASSERT_TRUE(peer.IsValid()) << "connect failed on iteration " << i;
    ASSERT_TRUE(peer.SendFrames({init_msg, cmd_msg, cmd_msg, cmd_msg}));
    ASSERT_TRUE(
        listener_->WaitForMessages(static_cast<size_t>(4 * (i + 1)), 3000));
    peer.Close();
  }
}

}  // namespace
}  // namespace socket_server
}  // namespace debugrouter

#endif  // _WIN32
