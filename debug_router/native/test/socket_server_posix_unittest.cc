// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef _WIN32

#include "debug_router/native/socket/posix/socket_server_posix.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <tuple>
#include <vector>

#include "debug_router/native/base/socket_guard.h"
#include "debug_router/native/core/debug_router_core.h"
#include "debug_router/native/socket/usb_client.h"
#include "debug_router/native/test/loopback_tcp_client.h"
#include "debug_router/native/thread/debug_router_executor.h"
#include "gtest/gtest.h"

namespace debugrouter {
namespace socket_server {

class SocketServerPosixTestPeer {
 public:
  static int32_t InitSocket(SocketServerPosix &server) {
    return server.InitSocket();
  }

  static int SocketFd(SocketServerPosix &server) {
    return server.socket_fd_.load(std::memory_order_acquire);
  }

  static void AdoptListeningSocket(SocketServerPosix &server, int socket_fd) {
    server.socket_fd_.store(socket_fd, std::memory_order_release);
  }

  static void AcceptOnce(SocketServerPosix &server) {
    server.Start(SocketFd(server));
  }

  static std::vector<std::shared_ptr<UsbClient>> PendingClients(
      SocketServerPosix &server) {
    std::lock_guard<std::mutex> lock(server.client_lock_);
    return {server.pending_clients_.begin(), server.pending_clients_.end()};
  }

  static void SubmitCleanupWork(SocketServerPosix &server,
                                std::function<void()> task) {
    server.clean_executor_.submit(std::move(task));
  }
};

namespace {

using namespace std::chrono_literals;

class NoopListener final : public SocketServerConnectionListener {
 public:
  void OnInit(int32_t, const std::string &) override {}
  void OnStatusChanged(const std::shared_ptr<UsbClient> &, ConnectionStatus,
                       int32_t, const std::string &) override {}
  void OnMessage(const std::shared_ptr<UsbClient> &,
                 const std::string &) override {}
};

int CreateListener(uint16_t &port, uint16_t requested_port = 0) {
  const int socket_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return -1;
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(requested_port);
  // Match the server address: Darwin allows a reused wildcard socket to
  // coexist with a loopback listener on the same port.
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(socket_fd, reinterpret_cast<sockaddr *>(&address),
           sizeof(address)) != 0 ||
      listen(socket_fd, 8) != 0) {
    close(socket_fd);
    return -1;
  }

  socklen_t address_length = sizeof(address);
  if (getsockname(socket_fd, reinterpret_cast<sockaddr *>(&address),
                  &address_length) != 0) {
    close(socket_fd);
    return -1;
  }
  port = ntohs(address.sin_port);
  return socket_fd;
}

class ScopedSocketEnvironment {
 public:
  explicit ScopedSocketEnvironment(const char *name) : name_(name) {
    const char *value = std::getenv(name);
    was_set_ = value != nullptr;
    value_ = value ? value : "";
    unsetenv(name_);
  }
  ~ScopedSocketEnvironment() {
    if (was_set_) {
      setenv(name_, value_.c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }

 private:
  const char *name_;
  bool was_set_;
  std::string value_;
};

class SocketServerEnvironmentTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { core::DebugRouterCore::GetInstance(); }

  int32_t InitSocket() {
    // Run callbacks before returning so they cannot outlive the server.
    std::promise<int32_t> result;
    thread::DebugRouterExecutor::GetInstance().Post([&]() {
      result.set_value(SocketServerPosixTestPeer::InitSocket(server_));
    });
    return result.get_future().get();
  }

  ScopedSocketEnvironment port_env_{"LYNX_DEBUG_ROUTER_PORT"};
  SocketServerPosix server_{std::make_shared<NoopListener>()};
};

TEST_F(SocketServerEnvironmentTest, KeepsDefaultPortRetry) {
  uint16_t occupied_port = 0;
  base::SocketGuard occupied(CreateListener(occupied_port, kStartPort));
  if (occupied.Get() < 0) {
    GTEST_SKIP() << "Default port is unavailable";
  }
  const int32_t port = InitSocket();
  EXPECT_GT(port, kStartPort);
  EXPECT_LT(port, kStartPort + kTryPortCount);
}

TEST_F(SocketServerEnvironmentTest, UsesExactConfiguredPort) {
  uint16_t port = 0;
  base::SocketGuard occupied(CreateListener(port));
  ASSERT_GE(occupied.Get(), 0);
  ASSERT_EQ(setenv("LYNX_DEBUG_ROUTER_PORT", std::to_string(port).c_str(), 1),
            0);
  EXPECT_EQ(InitSocket(), kInvalidPort);
  occupied.Reset();
  ASSERT_EQ(InitSocket(), port);
  test::LoopbackTcpClient client(port);
  EXPECT_TRUE(client.IsValid());
}

TEST_F(SocketServerEnvironmentTest, RejectsInvalidPorts) {
  for (const char *value : {"", "0", "-1", "65536", "9001x", " 9001",
                            "999999999999999999999999999999"}) {
    SCOPED_TRACE(value);
    ASSERT_EQ(setenv("LYNX_DEBUG_ROUTER_PORT", value, 1), 0);
    EXPECT_EQ(InitSocket(), kInvalidPort);
    EXPECT_EQ(SocketServerPosixTestPeer::SocketFd(server_), kInvalidSocket);
  }
}

void RunOnExecutor(std::function<void()> task) {
  auto work = std::make_shared<std::packaged_task<void()>>(std::move(task));
  auto done = work->get_future();
  thread::DebugRouterExecutor::GetInstance().Post([work] { (*work)(); });
  ASSERT_EQ(done.wait_for(3s), std::future_status::ready);
  done.get();
}

class RecordingListener final : public SocketServerConnectionListener {
 public:
  void OnInit(int32_t, const std::string &) override {}
  void OnStatusChanged(const std::shared_ptr<UsbClient> &client,
                       ConnectionStatus status, int32_t code,
                       const std::string &reason) override {
    std::lock_guard<std::mutex> lock(mutex);
    statuses.emplace_back(client, status, code, reason);
    condition.notify_all();
  }
  void OnMessage(const std::shared_ptr<UsbClient> &client,
                 const std::string &message) override {
    std::lock_guard<std::mutex> lock(mutex);
    messages.emplace_back(client, message);
    condition.notify_all();
  }

  bool Wait(size_t opens, size_t received = 0, size_t terminations = 0) {
    std::unique_lock<std::mutex> lock(mutex);
    return condition.wait_for(lock, 3s, [&] {
      size_t connected = 0;
      for (const auto &event : statuses) {
        connected += std::get<1>(event) == kConnected;
      }
      return connected >= opens &&
             statuses.size() - connected >= terminations &&
             messages.size() >= received;
    });
  }

  size_t Count(const std::shared_ptr<UsbClient> &client,
               ConnectionStatus status) {
    std::lock_guard<std::mutex> lock(mutex);
    return std::count_if(
        statuses.begin(), statuses.end(), [&](const auto &event) {
          return std::get<0>(event) == client && std::get<1>(event) == status;
        });
  }

  void ExpectTerminationReason(const std::string &reason) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &event : statuses) {
      if (std::get<1>(event) != kConnected) {
        EXPECT_EQ(std::get<1>(event), kDisconnected);
        EXPECT_EQ(std::get<2>(event), -1);
        EXPECT_EQ(std::get<3>(event), reason);
      }
    }
  }

  std::shared_ptr<UsbClient> Source(const std::string &message) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &entry : messages) {
      if (entry.second == message) {
        return entry.first;
      }
    }
    return nullptr;
  }

  std::vector<std::tuple<std::shared_ptr<UsbClient>, ConnectionStatus, int32_t,
                         std::string>>
      statuses;
  std::vector<std::pair<std::shared_ptr<UsbClient>, std::string>> messages;
  std::mutex mutex;
  std::condition_variable condition;
};

class SocketServerPosixTestSuite : public ::testing::Test {
 protected:
  void SetUp() override {
    core::DebugRouterCore::GetInstance();
    int fd = CreateListener(port_);
    ASSERT_GE(fd, 0);
    SocketServerPosixTestPeer::AdoptListeningSocket(*server_, fd);
  }

  void TearDown() override {
    server_->StopServer();
    Drain();
  }

  void Accept() { SocketServerPosixTestPeer::AcceptOnce(*server_); }

  void Drain() {
    RunOnExecutor([] {});
    auto work = std::make_shared<std::promise<void>>();
    auto done = work->get_future();
    SocketServerPosixTestPeer::SubmitCleanupWork(*server_,
                                                 [work] { work->set_value(); });
    ASSERT_EQ(done.wait_for(3s), std::future_status::ready);
    RunOnExecutor([] {});
  }

  std::shared_ptr<UsbClient> Open(test::LoopbackTcpClient &peer,
                                  const std::string &message, size_t total) {
    EXPECT_TRUE(peer.IsValid());
    Accept();
    EXPECT_TRUE(peer.Send(message));
    EXPECT_TRUE(listener_->Wait(total, total));
    return listener_->Source(message);
  }

  uint16_t port_ = 0;
  std::shared_ptr<RecordingListener> listener_ =
      std::make_shared<RecordingListener>();
  std::shared_ptr<SocketServerPosix> server_ =
      std::make_shared<SocketServerPosix>(listener_);
};

TEST_F(SocketServerPosixTestSuite,
       PeerCloseBeforeFirstFrameClearsPendingClient) {
  test::LoopbackTcpClient peer(port_);
  ASSERT_TRUE(peer.IsValid());
  Accept();
  const auto pending = SocketServerPosixTestPeer::PendingClients(*server_);
  ASSERT_EQ(pending.size(), 1u);

  peer.Close();
  ASSERT_TRUE(test::PollUntil([&] {
    return SocketServerPosixTestPeer::PendingClients(*server_).empty();
  }));
  Drain();
  EXPECT_EQ(listener_->Count(pending.front(), kConnected), 0u);
  EXPECT_EQ(listener_->Count(pending.front(), kDisconnected), 0u);
  EXPECT_EQ(listener_->Count(pending.front(), kError), 0u);
}

TEST_F(SocketServerPosixTestSuite, ConcurrentClientsRouteIndependently) {
  auto connect = [this] {
    return std::make_unique<test::LoopbackTcpClient>(port_);
  };
  auto connecting_a = std::async(std::launch::async, connect);
  auto connecting_b = std::async(std::launch::async, connect);
  auto a = connecting_a.get();
  auto b = connecting_b.get();
  ASSERT_TRUE(a->IsValid());
  ASSERT_TRUE(b->IsValid());
  Accept();
  Accept();
  ASSERT_EQ(SocketServerPosixTestPeer::PendingClients(*server_).size(), 2u);
  ASSERT_TRUE(a->Send("first"));
  ASSERT_TRUE(b->Send("second"));
  ASSERT_TRUE(listener_->Wait(2, 2));
  auto first = listener_->Source("first");
  auto second = listener_->Source("second");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_NE(first, second);
  server_->HandleOnOpenStatus(first, 0, "duplicate open");
  Drain();
  EXPECT_EQ(listener_->Count(first, kConnected), 1u);
  EXPECT_TRUE(server_->Send(first, "reply a"));
  EXPECT_TRUE(server_->Send(second, "reply b"));
  std::string message;
  ASSERT_TRUE(a->Read(message));
  EXPECT_EQ(message, "reply a");
  ASSERT_TRUE(b->Read(message));
  EXPECT_EQ(message, "reply b");

  a->Close();
  ASSERT_TRUE(listener_->Wait(2, 2, 1));
  Drain();
  EXPECT_EQ(listener_->Count(first, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(second, kDisconnected), 0u);
  EXPECT_FALSE(server_->Send(first, "stale"));
  EXPECT_TRUE(server_->Send(second, "still active"));
  ASSERT_TRUE(b->Read(message));
  EXPECT_EQ(message, "still active");
  EXPECT_TRUE(b->Send("b survives"));
  ASSERT_TRUE(listener_->Wait(2, 3, 1));
  EXPECT_EQ(listener_->Source("b survives"), second);
}

TEST_F(SocketServerPosixTestSuite,
       LateCloseAndErrorOnlyTerminateTheirSourceOnce) {
  test::LoopbackTcpClient a(port_), b(port_);
  auto first = Open(a, "first", 1);
  auto second = Open(b, "second", 2);
  test::LoopbackTcpClient pending_peer(port_);
  ASSERT_TRUE(pending_peer.IsValid());
  Accept();
  auto pending = SocketServerPosixTestPeer::PendingClients(*server_);
  ASSERT_EQ(pending.size(), 1u);
  server_->HandleOnTerminationStatus(first, kDisconnected, 0, "late close");
  server_->HandleOnTerminationStatus(first, kError, 32, "late error");
  Drain();
  EXPECT_EQ(listener_->Count(first, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(first, kError), 0u);
  EXPECT_EQ(listener_->Count(second, kDisconnected), 0u);
  EXPECT_TRUE(server_->Send(second, "survivor"));
  std::string message;
  ASSERT_TRUE(b.Read(message));
  EXPECT_EQ(message, "survivor");

  server_->HandleOnTerminationStatus(second, kError, 32, "broken pipe");
  server_->HandleOnTerminationStatus(second, kDisconnected, 0, "late close");
  server_->HandleOnTerminationStatus(pending.front(), kError, 32,
                                     "before open");
  Drain();
  EXPECT_EQ(listener_->Count(second, kError), 1u);
  EXPECT_EQ(listener_->Count(second, kDisconnected), 0u);
  EXPECT_EQ(listener_->Count(pending.front(), kError), 0u);
  EXPECT_EQ(listener_->Count(pending.front(), kDisconnected), 0u);
  EXPECT_TRUE(pending_peer.WaitForClose());
}

TEST_F(SocketServerPosixTestSuite,
       DisconnectAllNotifiesActiveAndKeepsListening) {
  test::LoopbackTcpClient a(port_), b(port_), pending(port_);
  auto first = Open(a, "first", 1);
  auto second = Open(b, "second", 2);
  Accept();
  const auto pending_clients =
      SocketServerPosixTestPeer::PendingClients(*server_);
  ASSERT_EQ(pending_clients.size(), 1u);
  const int fd = SocketServerPosixTestPeer::SocketFd(*server_);
  server_->DisconnectAllClients();
  server_->DisconnectAllClients();
  Drain();
  EXPECT_TRUE(a.WaitForClose());
  EXPECT_TRUE(b.WaitForClose());
  EXPECT_TRUE(pending.WaitForClose());
  EXPECT_EQ(listener_->Count(first, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(second, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kDisconnected), 0u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kError), 0u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kConnected), 0u);
  EXPECT_EQ(SocketServerPosixTestPeer::SocketFd(*server_), fd);

  server_->HandleOnOpenStatus(pending_clients[0], 0, "late open");
  server_->HandleOnMessageStatus(first, "stale message");
  Drain();
  EXPECT_EQ(listener_->Count(pending_clients[0], kConnected), 0u);
  EXPECT_EQ(listener_->Source("stale message"), nullptr);
  test::LoopbackTcpClient next(port_);
  EXPECT_NE(Open(next, "next", 3), nullptr);
  listener_->ExpectTerminationReason("disconnect");
}

TEST_F(SocketServerPosixTestSuite, StopServerNotifiesOnlyActiveOnceOnExecutor) {
  test::LoopbackTcpClient a(port_), b(port_), pending(port_);
  auto first = Open(a, "first", 1);
  auto second = Open(b, "second", 2);
  Accept();
  const auto pending_clients =
      SocketServerPosixTestPeer::PendingClients(*server_);
  ASSERT_EQ(pending_clients.size(), 1u);
  // Exercise synchronous worker joins from inside the callback executor.
  RunOnExecutor([&] { server_->StopServer(); });
  server_->StopServer();
  Drain();
  EXPECT_TRUE(a.WaitForClose());
  EXPECT_TRUE(b.WaitForClose());
  EXPECT_TRUE(pending.WaitForClose());
  EXPECT_EQ(listener_->Count(first, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(second, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kDisconnected), 0u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kError), 0u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kConnected), 0u);
  EXPECT_EQ(SocketServerPosixTestPeer::SocketFd(*server_), kInvalidSocket);
  listener_->ExpectTerminationReason("server stopped");
}

TEST_F(SocketServerPosixTestSuite,
       DisconnectOnlyTerminatesSelectedActiveClient) {
  test::LoopbackTcpClient a(port_), b(port_), pending(port_);
  auto first = Open(a, "first", 1);
  auto second = Open(b, "second", 2);
  Accept();
  const auto pending_clients =
      SocketServerPosixTestPeer::PendingClients(*server_);
  ASSERT_EQ(pending_clients.size(), 1u);
  server_->Disconnect(first);
  server_->Disconnect(first);
  server_->Disconnect(pending_clients[0]);
  Drain();
  EXPECT_TRUE(a.WaitForClose());
  EXPECT_TRUE(pending.WaitForClose());
  EXPECT_EQ(listener_->Count(first, kDisconnected), 1u);
  EXPECT_EQ(listener_->Count(second, kDisconnected), 0u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kDisconnected), 0u);
  EXPECT_EQ(listener_->Count(pending_clients[0], kError), 0u);
  EXPECT_TRUE(server_->Send(second, "survivor"));
  std::string message;
  ASSERT_TRUE(b.Read(message));
  EXPECT_EQ(message, "survivor");
  listener_->ExpectTerminationReason("disconnect");
}

TEST_F(SocketServerPosixTestSuite, StopAfterListenerDestructionIsSafe) {
  test::LoopbackTcpClient peer(port_);
  ASSERT_NE(Open(peer, "opened", 1), nullptr);
  std::weak_ptr<RecordingListener> weak_listener = listener_;
  listener_.reset();
  ASSERT_TRUE(weak_listener.expired());
  RunOnExecutor([&] { server_->StopServer(); });
  Drain();
  EXPECT_TRUE(peer.WaitForClose());
}

TEST(SocketServerLifecycleTest, DestructionFinishesScheduledStops) {
  core::DebugRouterCore::GetInstance();
  auto listener = std::make_shared<NoopListener>();
  auto server = std::make_shared<SocketServerPosix>(listener);
  uint16_t port = 0;
  const int fd = CreateListener(port);
  ASSERT_GE(fd, 0);
  SocketServerPosixTestPeer::AdoptListeningSocket(*server, fd);
  test::LoopbackTcpClient peer(port);
  ASSERT_TRUE(peer.IsValid());
  SocketServerPosixTestPeer::AcceptOnce(*server);
  // Retain the client: dropping a queued Stop must not strand its workers.
  const auto pending = SocketServerPosixTestPeer::PendingClients(*server);
  ASSERT_EQ(pending.size(), 1u);
  listener.reset();
  server->DisconnectAllClients();
  server.reset();
  EXPECT_TRUE(peer.WaitForClose());
  RunOnExecutor([] {});
}

}  // namespace
}  // namespace socket_server
}  // namespace debugrouter

#endif  // _WIN32
