// Copyright 2025 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/net/websocket_task.h"

#include <future>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "debug_router/native/core/debug_router_core.h"
#include "debug_router/native/net/transport_manager.h"
#include "debug_router/native/net/websocket_client.h"
#include "debug_router/native/thread/debug_router_executor.h"
#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace debugrouter {
namespace net {
namespace {

using namespace std::chrono_literals;

TEST(WebSocketTaskTestSuite, StartAndStopLifecycle) {
  auto unstarted = std::make_shared<WebSocketTask>();
  unstarted->Stop();
  EXPECT_FALSE(unstarted->Start());

  auto task = std::make_shared<WebSocketTask>();
  EXPECT_FALSE(task->Post([]() {}));
  EXPECT_FALSE(task->PostDelayed([]() {}, 1ms));
  ASSERT_TRUE(task->Start());
  EXPECT_FALSE(task->Start());

  const std::string url = "ws://127.0.0.1:1/test";
  auto client = std::make_shared<WebSocketClient>(task, url);
  EXPECT_EQ(client->GetState(), WebSocketClient::State::kNew);
  client->Disconnect();
  EXPECT_EQ(client->GetState(), WebSocketClient::State::kClosed);
  EXPECT_FALSE(client->Connect(url));
  EXPECT_EQ(client->GetState(), WebSocketClient::State::kClosed);
  client->Disconnect();
  client->Disconnect();
  EXPECT_EQ(client->GetState(), WebSocketClient::State::kClosed);

  task->Stop();
  EXPECT_FALSE(task->Post([]() {}));
  EXPECT_FALSE(task->PostDelayed([]() {}, 1ms));
  EXPECT_FALSE(task->Start());
}

class CountingDelegate final : public core::MessageTransceiverDelegate,
                               public WebSocketClientListener {
 public:
  void OnOpen(const std::shared_ptr<WebSocketClient> &client) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      open_clients_.insert(client.get());
    }
    OnOpen(std::static_pointer_cast<core::MessageTransceiver>(client));
  }

  void OnClosed(const std::shared_ptr<WebSocketClient> &client,
                WebSocketClient::State) override {
    NotifyClosedIfOpened(client);
  }

  void OnFailure(const std::shared_ptr<WebSocketClient> &client,
                 WebSocketClient::State, int32_t code,
                 const std::string &info) override {
    OnFailure(std::static_pointer_cast<core::MessageTransceiver>(client), info,
              code);
    NotifyClosedIfOpened(client);
  }

  void OnMessage(const std::shared_ptr<WebSocketClient> &client,
                 const std::string &message) override {
    OnMessage(message, client);
  }

  void OnOpen(
      const std::shared_ptr<core::MessageTransceiver> &transceiver) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++open_count_;
    opened_connections_.push_back(transceiver);
    events_.push_back("open");
    open_thread_ = std::this_thread::get_id();
    condition_.notify_all();
  }

  void OnClosed(
      const std::shared_ptr<core::MessageTransceiver> &transceiver) override {
    std::function<void()> close_action;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++closed_count_;
      closed_connections_.push_back(transceiver);
      events_.push_back("closed");
      close_thread_ = std::this_thread::get_id();
      close_action = close_action_;
      condition_.notify_all();
    }
    if (close_action) {
      close_action();
    }
  }

  void OnFailure(const std::shared_ptr<core::MessageTransceiver> &transceiver,
                 const std::string &error_message, int error_code) override {
    std::function<void()> failure_action;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++failure_count_;
      failure_connections_.push_back(transceiver);
      events_.push_back("failure");
      failure_thread_ = std::this_thread::get_id();
      failure_action = failure_action_;
      condition_.notify_all();
    }
    if (failure_action) {
      failure_action();
    }
  }

  void OnMessage(
      const std::string &message,
      const std::shared_ptr<core::MessageTransceiver> &transceiver) override {
    std::function<void()> message_action;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      messages_.push_back(message);
      events_.push_back("message");
      message_thread_ = std::this_thread::get_id();
      message_action = message_action_;
      condition_.notify_all();
    }
    if (message_action) {
      message_action();
    }
  }

  bool WaitForOpen(int count = 1) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, 3s,
                               [&]() { return open_count_ >= count; });
  }

  bool WaitForClose(int count = 1) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, 3s,
                               [&]() { return closed_count_ >= count; });
  }

  bool WaitForFailure(int count = 1) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, 3s,
                               [&]() { return failure_count_ >= count; });
  }

  bool WaitForMessageCount(size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, 3s,
                               [&]() { return messages_.size() >= count; });
  }

  int OpenCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_count_;
  }

  int ClosedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_count_;
  }

  int FailureCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_count_;
  }

  std::vector<std::string> Messages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }

  std::vector<std::shared_ptr<core::MessageTransceiver>> OpenedConnections()
      const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_connections_;
  }

  std::vector<std::shared_ptr<core::MessageTransceiver>> ClosedConnections()
      const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_connections_;
  }

  std::vector<std::shared_ptr<core::MessageTransceiver>> FailureConnections()
      const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_connections_;
  }

  std::vector<std::string> Events() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_;
  }

  std::thread::id OpenThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_thread_;
  }

  std::thread::id CloseThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return close_thread_;
  }

  std::thread::id FailureThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_thread_;
  }

  std::thread::id MessageThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return message_thread_;
  }

  void SetFailureAction(std::function<void()> action) {
    std::lock_guard<std::mutex> lock(mutex_);
    failure_action_ = std::move(action);
  }

  void SetCloseAction(std::function<void()> action) {
    std::lock_guard<std::mutex> lock(mutex_);
    close_action_ = std::move(action);
  }

  void SetMessageAction(std::function<void()> action) {
    std::lock_guard<std::mutex> lock(mutex_);
    message_action_ = std::move(action);
  }

 private:
  void NotifyClosedIfOpened(const std::shared_ptr<WebSocketClient> &client) {
    bool was_open = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      was_open = open_clients_.erase(client.get()) > 0;
    }
    if (was_open) {
      OnClosed(std::static_pointer_cast<core::MessageTransceiver>(client));
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable condition_;
  int open_count_ = 0;
  int closed_count_ = 0;
  int failure_count_ = 0;
  std::vector<std::string> messages_;
  std::unordered_set<const WebSocketClient *> open_clients_;
  std::vector<std::shared_ptr<core::MessageTransceiver>> opened_connections_;
  std::vector<std::shared_ptr<core::MessageTransceiver>> closed_connections_;
  std::vector<std::shared_ptr<core::MessageTransceiver>> failure_connections_;
  std::vector<std::string> events_;
  std::function<void()> failure_action_;
  std::function<void()> close_action_;
  std::function<void()> message_action_;
  std::thread::id open_thread_;
  std::thread::id close_thread_;
  std::thread::id failure_thread_;
  std::thread::id message_thread_;
};

#if !defined(_WIN32)

class WebSocketManagerTest : public testing::Test {
 protected:
  static void SetUpTestSuite() { core::DebugRouterCore::GetInstance(); }
};

std::thread::id GetExecutorThreadId() {
  std::promise<std::thread::id> promise;
  thread::DebugRouterExecutor::GetInstance().Post(
      [&promise]() { promise.set_value(std::this_thread::get_id()); }, false);
  return promise.get_future().get();
}

void DrainExecutor() { GetExecutorThreadId(); }

class ScopedSocket {
 public:
  explicit ScopedSocket(int socket = -1) : socket_(socket) {}
  ~ScopedSocket() { Reset(); }
  ScopedSocket(const ScopedSocket &) = delete;
  ScopedSocket &operator=(const ScopedSocket &) = delete;
  ScopedSocket(ScopedSocket &&other) noexcept
      : socket_(std::exchange(other.socket_, -1)) {}
  ScopedSocket &operator=(ScopedSocket &&other) noexcept {
    if (this != &other) {
      Reset();
      socket_ = std::exchange(other.socket_, -1);
    }
    return *this;
  }

  int Get() const { return socket_; }
  explicit operator bool() const { return socket_ >= 0; }
  void Reset() {
    if (socket_ >= 0) {
      shutdown(socket_, SHUT_RDWR);
      close(socket_);
      socket_ = -1;
    }
  }

 private:
  int socket_;
};

class LoopbackServer {
 public:
  LoopbackServer() {
    int socket = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket < 0) {
      return;
    }
    listener_ = ScopedSocket(socket);
    int reuse = 1;
    setsockopt(listener_.Get(), SOL_SOCKET, SO_REUSEADDR, &reuse,
               sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener_.Get(), reinterpret_cast<sockaddr *>(&address),
             sizeof(address)) != 0 ||
        listen(listener_.Get(), 8) != 0) {
      listener_.Reset();
      return;
    }
    socklen_t size = sizeof(address);
    if (getsockname(listener_.Get(), reinterpret_cast<sockaddr *>(&address),
                    &size) != 0) {
      listener_.Reset();
      return;
    }
    port_ = ntohs(address.sin_port);
    const int flags = fcntl(listener_.Get(), F_GETFL, 0);
    if (flags >= 0) {
      fcntl(listener_.Get(), F_SETFL, flags | O_NONBLOCK);
    }
  }

  bool IsValid() const { return listener_ && port_ != 0; }
  std::string Url(const std::string &path = "/") const {
    return "ws://127.0.0.1:" + std::to_string(port_) + path;
  }

  ScopedSocket Accept(std::chrono::milliseconds timeout = 3s) const {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      pollfd descriptor{listener_.Get(), POLLIN, 0};
      int ready = poll(&descriptor, 1, 20);
      if (ready > 0) {
        int socket = accept(listener_.Get(), nullptr, nullptr);
        if (socket >= 0) {
          const int flags = fcntl(socket, F_GETFL, 0);
          if (flags >= 0) {
            fcntl(socket, F_SETFL, flags | O_NONBLOCK);
          }
          return ScopedSocket(socket);
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          return ScopedSocket();
        }
      }
    }
    return ScopedSocket();
  }

 private:
  ScopedSocket listener_;
  uint16_t port_ = 0;
};

bool SendAll(int socket, const std::string &data,
             std::chrono::milliseconds timeout = 3s) {
  size_t offset = 0;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (offset < data.size() && std::chrono::steady_clock::now() < deadline) {
    pollfd descriptor{socket, POLLOUT, 0};
    if (poll(&descriptor, 1, 20) <= 0) {
      continue;
    }
#ifdef MSG_NOSIGNAL
    ssize_t sent =
        send(socket, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
#else
    ssize_t sent = send(socket, data.data() + offset, data.size() - offset, 0);
#endif
    if (sent < 0 &&
        (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (sent <= 0) {
      return false;
    }
    offset += static_cast<size_t>(sent);
  }
  return offset == data.size();
}

bool ReadExact(int socket, char *buffer, size_t size,
               std::chrono::milliseconds timeout = 5s) {
  size_t offset = 0;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (offset < size && std::chrono::steady_clock::now() < deadline) {
    pollfd descriptor{socket, POLLIN, 0};
    if (poll(&descriptor, 1, 20) <= 0) {
      continue;
    }
    ssize_t received = recv(socket, buffer + offset, size - offset, 0);
    if (received < 0 &&
        (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (received <= 0) {
      return false;
    }
    offset += static_cast<size_t>(received);
  }
  return offset == size;
}

bool ReadHttpRequest(int socket) {
  std::string request;
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (request.find("\r\n\r\n") == std::string::npos &&
         std::chrono::steady_clock::now() < deadline) {
    pollfd descriptor{socket, POLLIN, 0};
    if (poll(&descriptor, 1, 20) <= 0) {
      continue;
    }
    char buffer[512];
    ssize_t received = recv(socket, buffer, sizeof(buffer), 0);
    if (received < 0 &&
        (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (received <= 0) {
      return false;
    }
    request.append(buffer, static_cast<size_t>(received));
  }
  return request.find("\r\n\r\n") != std::string::npos;
}

bool CompleteUpgrade(int socket) {
  return ReadHttpRequest(socket) &&
         SendAll(socket, "HTTP/1.1 101 Switching Protocols\r\n\r\n");
}

bool ReadClientTextFrame(int socket, std::string *message) {
  uint8_t prefix[2];
  if (!ReadExact(socket, reinterpret_cast<char *>(prefix), sizeof(prefix))) {
    return false;
  }
  uint64_t length = prefix[1] & 0x7f;
  if (length == 126) {
    uint8_t extended[2];
    if (!ReadExact(socket, reinterpret_cast<char *>(extended), 2)) {
      return false;
    }
    length = (static_cast<uint64_t>(extended[0]) << 8) | extended[1];
  } else if (length == 127) {
    uint8_t extended[8];
    if (!ReadExact(socket, reinterpret_cast<char *>(extended), 8)) {
      return false;
    }
    length = 0;
    for (uint8_t byte : extended) {
      length = (length << 8) | byte;
    }
  }
  if ((prefix[1] & 0x80) == 0 || length > 32 * 1024 * 1024) {
    return false;
  }
  uint8_t mask[4];
  if (!ReadExact(socket, reinterpret_cast<char *>(mask), sizeof(mask))) {
    return false;
  }
  message->resize(static_cast<size_t>(length));
  if (!ReadExact(socket, message->data(), message->size(), 20s)) {
    return false;
  }
  for (size_t index = 0; index < message->size(); ++index) {
    (*message)[index] ^= static_cast<char>(mask[index % 4]);
  }
  return true;
}

std::string ServerTextFrame(const std::string &message) {
  std::string frame;
  frame.push_back(static_cast<char>(0x81));
  if (message.size() <= 125) {
    frame.push_back(static_cast<char>(message.size()));
  } else if (message.size() <= 65535) {
    frame.push_back(126);
    frame.push_back(static_cast<char>(message.size() >> 8));
    frame.push_back(static_cast<char>(message.size()));
  } else {
    frame.push_back(127);
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame.push_back(static_cast<char>(message.size() >> shift));
    }
  }
  frame.append(message);
  return frame;
}

#endif  // !defined(_WIN32)

TEST(WebSocketTaskTestSuite, ParseValidWebSocketUrls) {
  EXPECT_TRUE(WebSocketTask::IsValidWebSocketUrlForTest("ws://127.0.0.1"));
  EXPECT_TRUE(
      WebSocketTask::IsValidWebSocketUrlForTest("ws://localhost:8901/debug"));
  EXPECT_TRUE(WebSocketTask::IsValidWebSocketUrlForTest(
      "wss://example.com:443/debug/router?room=1"));
  EXPECT_TRUE(
      WebSocketTask::IsValidWebSocketUrlForTest("ws://example.com:80?token=x"));
}

TEST(WebSocketTaskTestSuite, ParseWebSocketRequestTarget) {
  EXPECT_EQ("/", WebSocketTask::GetRequestTargetForTest("ws://example.com:80"));
  EXPECT_EQ("/debug", WebSocketTask::GetRequestTargetForTest(
                          "ws://example.com:80/debug"));
  EXPECT_EQ("/?token=x", WebSocketTask::GetRequestTargetForTest(
                             "ws://example.com:80?token=x"));
  EXPECT_EQ("/debug?token=x", WebSocketTask::GetRequestTargetForTest(
                                  "ws://example.com:80/debug?token=x"));
  EXPECT_EQ("/debug?token=x",
            WebSocketTask::GetRequestTargetForTest(
                "ws://example.com:80/debug?token=x#fragment"));
  EXPECT_EQ("/", WebSocketTask::GetRequestTargetForTest(
                     "ws://example.com:80#fragment"));
}

TEST(WebSocketTaskTestSuite, RejectOverlongWebSocketUrlParts) {
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest(
      "ws://" + std::string(254, 'a')));
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest(
      "ws://localhost/" + std::string(1025, 'a')));
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest(
      "ws://localhost/" + std::string(2048, 'a')));
}

TEST(WebSocketTaskTestSuite, RejectInvalidWebSocketPorts) {
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest("ws://localhost:"));
  EXPECT_FALSE(
      WebSocketTask::IsValidWebSocketUrlForTest("ws://localhost:65536"));
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest("ws://localhost:0"));
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest("ws://localhost:abc"));
}

TEST(WebSocketTaskTestSuite, RejectDecodedControlCharacters) {
  EXPECT_FALSE(WebSocketTask::IsValidWebSocketUrlForTest(
      "ws://localhost/%0d%0aInjected:%20x"));
}

#if !defined(_WIN32)

TEST(WebSocketTaskTestSuite, MultipleClientsShareWorkerAndCloseIndependently) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate first_delegate;
  CountingDelegate second_delegate;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());
  auto first = std::make_shared<WebSocketClient>(task, server.Url("/first"),
                                                 "first-room");
  auto second = std::make_shared<WebSocketClient>(task, server.Url("/second"),
                                                  "second-room");
  first->SetListener(&first_delegate);
  second->SetListener(&second_delegate);

  EXPECT_EQ(first->GetServerUrl(), server.Url("/first"));
  EXPECT_EQ(first->GetRoomId(), "first-room");
  EXPECT_EQ(second->GetRoomId(), "second-room");
  EXPECT_FALSE(first->Connect(second->GetServerUrl()));
  ASSERT_TRUE(first->Connect(server.Url("/first")));
  ASSERT_TRUE(second->Connect(server.Url("/second")));
  auto first_socket = server.Accept();
  auto second_socket = server.Accept();
  ASSERT_TRUE(first_socket);
  ASSERT_TRUE(second_socket);
  ASSERT_TRUE(CompleteUpgrade(first_socket.Get()));
  ASSERT_TRUE(CompleteUpgrade(second_socket.Get()));
  ASSERT_TRUE(first_delegate.WaitForOpen());
  ASSERT_TRUE(second_delegate.WaitForOpen());
  EXPECT_EQ(first_delegate.OpenThread(), second_delegate.OpenThread());

  first->Disconnect();
  ASSERT_TRUE(first_delegate.WaitForClose());
  EXPECT_EQ(second_delegate.ClosedCount(), 0);
  ASSERT_TRUE(SendAll(second_socket.Get(), ServerTextFrame("still alive")));
  ASSERT_TRUE(second_delegate.WaitForMessageCount(1));
  EXPECT_EQ(second_delegate.Messages(),
            std::vector<std::string>{"still alive"});

  second->Disconnect();
  ASSERT_TRUE(second_delegate.WaitForClose());
  task->Stop();
}

TEST(WebSocketTaskTestSuite, HalfHandshakeDoesNotBlockAnotherConnection) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate slow_delegate;
  CountingDelegate fast_delegate;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());
  auto slow = std::make_shared<WebSocketClient>(task, server.Url("/slow"));
  auto fast = std::make_shared<WebSocketClient>(task, server.Url("/fast"));
  slow->SetListener(&slow_delegate);
  fast->SetListener(&fast_delegate);

  ASSERT_TRUE(slow->Connect(server.Url("/slow")));
  auto slow_socket = server.Accept();
  ASSERT_TRUE(slow_socket);
  ASSERT_TRUE(ReadHttpRequest(slow_socket.Get()));

  ASSERT_TRUE(fast->Connect(server.Url("/fast")));
  auto fast_socket = server.Accept();
  ASSERT_TRUE(fast_socket);
  ASSERT_TRUE(CompleteUpgrade(fast_socket.Get()));
  ASSERT_TRUE(fast_delegate.WaitForOpen());
  EXPECT_EQ(slow_delegate.OpenCount(), 0);

  ASSERT_TRUE(
      SendAll(slow_socket.Get(), "HTTP/1.1 101 Switching Protocols\r\n\r\n"));
  ASSERT_TRUE(slow_delegate.WaitForOpen());
  slow->Disconnect();
  fast->Disconnect();
  ASSERT_TRUE(slow_delegate.WaitForClose());
  ASSERT_TRUE(fast_delegate.WaitForClose());
  task->Stop();
}

TEST(WebSocketTaskTestSuite, PartialFrameDoesNotNotifyUntilPayloadArrives) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());
  auto client = std::make_shared<WebSocketClient>(task, server.Url());
  client->SetListener(&delegate);
  ASSERT_TRUE(client->Connect(server.Url()));
  auto socket = server.Accept();
  ASSERT_TRUE(socket);
  ASSERT_TRUE(ReadHttpRequest(socket.Get()));
  ASSERT_TRUE(SendAll(socket.Get(), "HTTP/1.1 101 Switching Protocols\r\n\r\n" +
                                        ServerTextFrame("")));
  ASSERT_TRUE(delegate.WaitForOpen());
  ASSERT_TRUE(delegate.WaitForMessageCount(1));
  EXPECT_EQ(delegate.Messages()[0], "");

  const std::string message126(126, 'a');
  const std::string frame126 = ServerTextFrame(message126);
  ASSERT_TRUE(SendAll(socket.Get(), frame126.substr(0, 3)));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(delegate.Messages().size(), 1u);
  ASSERT_TRUE(SendAll(socket.Get(), frame126.substr(3, 1)));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(delegate.Messages().size(), 1u);
  ASSERT_TRUE(SendAll(socket.Get(), frame126.substr(4, 17)));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(delegate.Messages().size(), 1u);
  ASSERT_TRUE(SendAll(socket.Get(), frame126.substr(21)));
  ASSERT_TRUE(delegate.WaitForMessageCount(2));
  EXPECT_EQ(delegate.Messages()[1], message126);

  const std::string message127(65536, 'b');
  const std::string frame127 = ServerTextFrame(message127);
  ASSERT_TRUE(SendAll(socket.Get(), frame127.substr(0, 5)));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(delegate.Messages().size(), 2u);
  ASSERT_TRUE(SendAll(socket.Get(), frame127.substr(5)));
  ASSERT_TRUE(delegate.WaitForMessageCount(3));
  EXPECT_EQ(delegate.Messages()[2], message127);

  ASSERT_TRUE(SendAll(
      socket.Get(), ServerTextFrame("before last") + ServerTextFrame("last")));
  ASSERT_EQ(shutdown(socket.Get(), SHUT_WR), 0);
  ASSERT_TRUE(delegate.WaitForMessageCount(5));
  ASSERT_TRUE(delegate.WaitForFailure());
  ASSERT_TRUE(delegate.WaitForClose());
  EXPECT_EQ(delegate.Messages()[3], "before last");
  EXPECT_EQ(delegate.Messages()[4], "last");
  EXPECT_EQ(delegate.Events(), (std::vector<std::string>{
                                   "open", "message", "message", "message",
                                   "message", "message", "failure", "closed"}));

  client->Disconnect();
  task->Stop();
}

TEST(WebSocketTaskTestSuite, LargeSendSurvivesSocketBackpressure) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());
  auto client = std::make_shared<WebSocketClient>(task, server.Url());
  client->SetListener(&delegate);
  ASSERT_TRUE(client->Connect(server.Url()));
  auto socket = server.Accept();
  ASSERT_TRUE(socket);
  ASSERT_TRUE(CompleteUpgrade(socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen());

  const std::string payload =
      "{\"method\":\"Page.screencastFrame\",\"data\":\"" +
      std::string(8 * 1024 * 1024, 'q') + "\"}";
  client->Send(payload);
  std::this_thread::sleep_for(100ms);
  std::string received;
  ASSERT_TRUE(ReadClientTextFrame(socket.Get(), &received));
  EXPECT_EQ(received, payload);

  client->Disconnect();
  ASSERT_TRUE(delegate.WaitForClose());
  task->Stop();
}

TEST(WebSocketTaskTestSuite, FailureAndRepeatedDisconnectNotifyOnlyOnce) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());
  auto client = std::make_shared<WebSocketClient>(task, server.Url());
  client->SetListener(&delegate);
  ASSERT_TRUE(client->Connect(server.Url()));
  auto socket = server.Accept();
  ASSERT_TRUE(socket);
  ASSERT_TRUE(CompleteUpgrade(socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen());

  socket.Reset();
  ASSERT_TRUE(delegate.WaitForFailure());
  ASSERT_TRUE(delegate.WaitForClose());
  EXPECT_EQ(client->GetState(), WebSocketClient::State::kClosed);
  client->Disconnect();
  client->Disconnect();
  EXPECT_EQ(client->GetState(), WebSocketClient::State::kClosed);
  task->Stop();
  EXPECT_EQ(delegate.FailureCount(), 1);
  EXPECT_EQ(delegate.ClosedCount(), 1);
}

TEST(WebSocketTaskTestSuite, WorkerCanRequestStopThenOwnerJoins) {
  std::mutex mutex;
  std::condition_variable condition;
  bool stop_returned = false;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());
  ASSERT_TRUE(task->Post([&]() {
    task->Stop();
    std::lock_guard<std::mutex> lock(mutex);
    stop_returned = true;
    condition.notify_one();
  }));
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(condition.wait_for(lock, 3s, [&]() { return stop_returned; }));
  }
  task->Stop();
}

#if __cpp_exceptions >= 199711L
TEST(WebSocketTaskTestSuite, IsolatesExceptionsInCommandsAndClients) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate throwing_delegate;
  CountingDelegate healthy_delegate;
  auto task = std::make_shared<WebSocketTask>();
  ASSERT_TRUE(task->Start());

  auto throwing_client =
      std::make_shared<WebSocketClient>(task, server.Url("/throwing"));
  auto healthy_client =
      std::make_shared<WebSocketClient>(task, server.Url("/healthy"));
  throwing_client->SetListener(&throwing_delegate);
  healthy_client->SetListener(&healthy_delegate);

  ASSERT_TRUE(throwing_client->Connect(server.Url("/throwing")));
  ASSERT_TRUE(healthy_client->Connect(server.Url("/healthy")));
  auto throwing_socket = server.Accept();
  auto healthy_socket = server.Accept();
  ASSERT_TRUE(throwing_socket);
  ASSERT_TRUE(healthy_socket);
  ASSERT_TRUE(CompleteUpgrade(throwing_socket.Get()));
  ASSERT_TRUE(CompleteUpgrade(healthy_socket.Get()));
  ASSERT_TRUE(throwing_delegate.WaitForOpen());
  ASSERT_TRUE(healthy_delegate.WaitForOpen());
  EXPECT_EQ(throwing_client->GetState(), WebSocketClient::State::kOpen);
  EXPECT_EQ(healthy_client->GetState(), WebSocketClient::State::kOpen);

  ASSERT_TRUE(task->Post([]() { throw std::runtime_error("command error"); }));
  std::promise<void> after_throw;
  auto after_throw_future = after_throw.get_future();
  ASSERT_TRUE(task->Post([&]() { after_throw.set_value(); }));
  ASSERT_EQ(after_throw_future.wait_for(3s), std::future_status::ready);

  throwing_delegate.SetMessageAction(
      []() { throw std::runtime_error("message error"); });
  ASSERT_TRUE(SendAll(throwing_socket.Get(), ServerTextFrame("boom")));
  ASSERT_TRUE(throwing_delegate.WaitForFailure());
  ASSERT_TRUE(throwing_delegate.WaitForClose());
  EXPECT_EQ(throwing_client->GetState(), WebSocketClient::State::kClosed);

  EXPECT_EQ(healthy_client->GetState(), WebSocketClient::State::kOpen);
  EXPECT_EQ(healthy_delegate.FailureCount(), 0);
  EXPECT_EQ(healthy_delegate.ClosedCount(), 0);
  ASSERT_TRUE(SendAll(healthy_socket.Get(), ServerTextFrame("still healthy")));
  ASSERT_TRUE(healthy_delegate.WaitForMessageCount(1));
  EXPECT_EQ(healthy_delegate.Messages(),
            std::vector<std::string>{"still healthy"});

  healthy_client->Send("ping");
  std::string received;
  ASSERT_TRUE(ReadClientTextFrame(healthy_socket.Get(), &received));
  EXPECT_EQ(received, "ping");

  healthy_client->Disconnect();
  ASSERT_TRUE(healthy_delegate.WaitForClose());
  task->Stop();
}
#endif

TEST_F(WebSocketManagerTest, ManagerDisconnectsOnlySelectedConcurrentDial) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::atomic<int> connecting_count{0};
  TransportManager manager;
  manager.Init(&delegate, {}, [&](bool connecting) {
    if (connecting) {
      connecting_count.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const std::string url = server.Url("/page/android");
  const std::string room = "shared-room";
  const uint64_t first_id = manager.ConnectWebSocket(url, room);
  ASSERT_NE(first_id, 0u);
  auto first_socket = server.Accept();
  ASSERT_TRUE(first_socket);
  ASSERT_TRUE(ReadHttpRequest(first_socket.Get()));

  const uint64_t second_id = manager.ConnectWebSocket(url, room);
  ASSERT_NE(second_id, 0u);
  EXPECT_NE(first_id, second_id);
  ASSERT_NE(manager.GetLatestWebSocketClient(), nullptr);
  EXPECT_EQ(manager.GetLatestWebSocketClient()->GetServerUrl(), url);
  EXPECT_EQ(manager.GetLatestWebSocketClient()->GetRoomId(), room);
  auto second_socket = server.Accept();
  ASSERT_TRUE(second_socket);
  ASSERT_TRUE(ReadHttpRequest(second_socket.Get()));
  ASSERT_TRUE(
      SendAll(first_socket.Get(), "HTTP/1.1 101 Switching Protocols\r\n\r\n"));
  ASSERT_TRUE(delegate.WaitForOpen());
  ASSERT_TRUE(
      SendAll(second_socket.Get(), "HTTP/1.1 101 Switching Protocols\r\n\r\n"));
  ASSERT_TRUE(delegate.WaitForOpen(2));
  ASSERT_EQ(delegate.OpenedConnections().size(), 2u);

  const auto opened = delegate.OpenedConnections();
  manager.CancelWebSocketDial(first_id);
  manager.CancelWebSocketDial(first_id);
  ASSERT_TRUE(delegate.WaitForClose());
  ASSERT_EQ(delegate.ClosedConnections().size(), 1u);
  EXPECT_EQ(delegate.ClosedConnections()[0], opened[0]);
  ASSERT_TRUE(SendAll(second_socket.Get(), ServerTextFrame("second survives")));
  ASSERT_TRUE(delegate.WaitForMessageCount(1));
  EXPECT_EQ(delegate.Messages(), std::vector<std::string>{"second survives"});

  manager.CancelLatestWebSocketDial(true);
  ASSERT_TRUE(delegate.WaitForClose(2));
  ASSERT_EQ(delegate.ClosedConnections().size(), 2u);
  EXPECT_EQ(delegate.ClosedConnections()[1], opened[1]);
  EXPECT_EQ(manager.GetLatestWebSocketClient(), nullptr);
  EXPECT_EQ(connecting_count.load(std::memory_order_relaxed), 2);
}

TEST_F(WebSocketManagerTest, DisconnectAllClosesClientsAndCancelsPendingWork) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  TransportManager manager;
  manager.Init(&delegate);
  std::vector<ScopedSocket> opened_sockets;
  for (int index = 0; index < 2; ++index) {
    ASSERT_NE(manager.ConnectWebSocket(server.Url(), "opened"), 0u);
    auto socket = server.Accept();
    ASSERT_TRUE(socket);
    ASSERT_TRUE(CompleteUpgrade(socket.Get()));
    ASSERT_TRUE(delegate.WaitForOpen(index + 1));
    opened_sockets.push_back(std::move(socket));
  }
  ASSERT_NE(manager.ConnectWebSocket(server.Url(), "pending"), 0u);
  auto pending = server.Accept();
  ASSERT_TRUE(pending);
  ASSERT_TRUE(ReadHttpRequest(pending.Get()));
  auto pending_client = manager.GetLatestWebSocketClient();

  ASSERT_NE(manager.ConnectWebSocket(server.Url(), "retry"), 0u);
  auto failed = server.Accept();
  ASSERT_TRUE(failed);
  ASSERT_TRUE(ReadHttpRequest(failed.Get()));
  ASSERT_TRUE(SendAll(failed.Get(), "HTTP/1.1 400 Bad Request\r\n\r\n"));
  ASSERT_TRUE(delegate.WaitForFailure());

  manager.DisconnectAll();
  manager.DisconnectAll();
  ASSERT_TRUE(delegate.WaitForClose(2));
  EXPECT_TRUE(pending_client->GetState() == WebSocketClient::State::kClosing ||
              pending_client->GetState() == WebSocketClient::State::kClosed);
  EXPECT_FALSE(server.Accept(2100ms));
  EXPECT_EQ(delegate.OpenCount(), 2);
  EXPECT_EQ(delegate.ClosedCount(), 2);

  ASSERT_NE(manager.ConnectWebSocket(server.Url(), "after-disconnect"), 0u);
  auto next = server.Accept();
  ASSERT_TRUE(next);
  ASSERT_TRUE(CompleteUpgrade(next.Get()));
  ASSERT_TRUE(delegate.WaitForOpen(3));
  manager.DisconnectAll();
  ASSERT_TRUE(delegate.WaitForClose(3));
}

TEST(WebSocketTaskTestSuite, CoreDisconnectCancelsEveryPendingConnection) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  auto &router = core::DebugRouterCore::GetInstance();
  struct DisconnectOnExit {
    core::DebugRouterCore &router;
    ~DisconnectOnExit() { router.Disconnect(); }
  } cleanup{router};
  router.Disconnect();
  std::vector<ScopedSocket> sockets;
  for (int index = 0; index < 2; ++index) {
    router.Connect(server.Url(), "pending");
    auto socket = server.Accept();
    ASSERT_TRUE(socket);
    ASSERT_TRUE(ReadHttpRequest(socket.Get()));
    sockets.push_back(std::move(socket));
  }
  router.Disconnect();
  for (const auto &socket : sockets) {
    pollfd descriptor{socket.Get(), POLLIN, 0};
    ASSERT_EQ(poll(&descriptor, 1, 2000), 1);
    char byte;
    EXPECT_EQ(recv(socket.Get(), &byte, 1, 0), 0);
  }
  EXPECT_FALSE(server.Accept(2100ms));
}

TEST_F(WebSocketManagerTest, ManagerCancelsUnfinishedHandshakeWithoutRetry) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::atomic<int> connecting_count{0};
  TransportManager manager;
  manager.Init(&delegate, {}, [&](bool connecting) {
    if (connecting) {
      connecting_count.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const uint64_t dial_id =
      manager.ConnectWebSocket(server.Url(), "cancel-handshake");
  ASSERT_NE(dial_id, 0u);
  auto socket = server.Accept();
  ASSERT_TRUE(socket);
  ASSERT_TRUE(ReadHttpRequest(socket.Get()));

  manager.CancelWebSocketDial(dial_id);
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(delegate.OpenCount(), 0);
  EXPECT_EQ(delegate.FailureCount(), 0);
  EXPECT_EQ(delegate.ClosedCount(), 0);
  EXPECT_FALSE(server.Accept(2100ms));
  EXPECT_EQ(connecting_count.load(std::memory_order_relaxed), 1);
}

TEST_F(WebSocketManagerTest, ManagerReportCanCancelConnectBeforeDial) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::atomic<int> connecting_count{0};
  TransportManager manager;
  manager.Init(
      &delegate,
      [&](const std::string &event, const std::string &) {
        if (event == "Connect") {
          auto client = manager.GetLatestWebSocketClient();
          ASSERT_NE(client, nullptr);
          EXPECT_EQ(client->GetServerUrl(), server.Url("/page/android"));
          EXPECT_EQ(client->GetRoomId(), "report-cancel");
          manager.CancelLatestWebSocketDial();
        }
      },
      [&](bool connecting) {
        if (connecting) {
          connecting_count.fetch_add(1, std::memory_order_relaxed);
        }
      });

  EXPECT_EQ(
      manager.ConnectWebSocket(server.Url("/page/android"), "report-cancel"),
      0u);
  EXPECT_FALSE(server.Accept(100ms));
  EXPECT_EQ(connecting_count.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(delegate.OpenCount(), 0);
  EXPECT_EQ(delegate.FailureCount(), 0);
}

TEST_F(WebSocketManagerTest, ManagerRetriesThreeTimesWithFreshClients) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::atomic<int> connecting_count{0};
  TransportManager manager;
  manager.Init(&delegate, {}, [&](bool connecting) {
    if (connecting) {
      connecting_count.fetch_add(1, std::memory_order_relaxed);
    }
  });
  ASSERT_NE(manager.ConnectWebSocket(server.Url(), "retry-limit"), 0u);

  for (int attempt = 0; attempt < 4; ++attempt) {
    auto socket = server.Accept(6s);
    ASSERT_TRUE(socket);
    ASSERT_TRUE(CompleteUpgrade(socket.Get()));
    ASSERT_TRUE(delegate.WaitForOpen(attempt + 1));
    socket.Reset();
    ASSERT_TRUE(delegate.WaitForFailure(attempt + 1));
    ASSERT_TRUE(delegate.WaitForClose(attempt + 1));
  }

  const auto opened = delegate.OpenedConnections();
  const auto failures = delegate.FailureConnections();
  const auto closed = delegate.ClosedConnections();
  ASSERT_EQ(opened.size(), 4u);
  ASSERT_EQ(failures.size(), 4u);
  ASSERT_EQ(closed.size(), 4u);
  for (size_t index = 0; index < 4; ++index) {
    EXPECT_EQ(opened[index], failures[index]);
    EXPECT_EQ(opened[index], closed[index]);
    auto client = std::static_pointer_cast<WebSocketClient>(opened[index]);
    EXPECT_EQ(client->GetServerUrl(), server.Url());
    EXPECT_EQ(client->GetRoomId(), "retry-limit");
    for (size_t previous = 0; previous < index; ++previous) {
      EXPECT_NE(opened[index], opened[previous]);
    }
  }
  EXPECT_EQ(connecting_count.load(std::memory_order_relaxed), 4);
  EXPECT_FALSE(server.Accept(2100ms));
  EXPECT_EQ(delegate.FailureCount(), 4);
  EXPECT_EQ(delegate.ClosedCount(), 4);
}

TEST_F(WebSocketManagerTest, ManagerDestructionCancelsPendingRetry) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::atomic<int> connecting_count{0};
  {
    TransportManager manager;
    manager.Init(&delegate, {}, [&](bool connecting) {
      if (connecting) {
        connecting_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
    ASSERT_NE(manager.ConnectWebSocket(server.Url(), "destroy-retry"), 0u);
    auto socket = server.Accept();
    ASSERT_TRUE(socket);
    ASSERT_TRUE(ReadHttpRequest(socket.Get()));
    ASSERT_TRUE(SendAll(socket.Get(), "HTTP/1.1 400 Bad Request\r\n\r\n"));
    ASSERT_TRUE(delegate.WaitForFailure());
  }
  EXPECT_EQ(connecting_count.load(std::memory_order_relaxed), 1);
  std::this_thread::sleep_for(2100ms);
  EXPECT_EQ(connecting_count.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(delegate.FailureCount(), 1);
}

TEST_F(WebSocketManagerTest, ManagerShutdownFromFailureKeepsCloseCallbacks) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  TransportManager manager;
  manager.Init(&delegate);
  ASSERT_NE(manager.ConnectWebSocket(server.Url("/first"), "first"), 0u);
  auto first_socket = server.Accept();
  ASSERT_TRUE(first_socket);
  ASSERT_TRUE(CompleteUpgrade(first_socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen());

  ASSERT_NE(manager.ConnectWebSocket(server.Url("/second"), "second"), 0u);
  auto second_socket = server.Accept();
  ASSERT_TRUE(second_socket);
  ASSERT_TRUE(CompleteUpgrade(second_socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen(2));
  delegate.SetFailureAction([&manager]() { manager.ShutdownWebSockets(); });

  first_socket.Reset();
  ASSERT_TRUE(delegate.WaitForFailure());
  ASSERT_TRUE(delegate.WaitForClose(2));
  EXPECT_EQ(delegate.OpenCount(), 2);
  EXPECT_EQ(delegate.FailureCount(), 1);
  EXPECT_EQ(delegate.ClosedCount(), 2);
}

TEST_F(WebSocketManagerTest,
       ManagerDeliversCallbacksOnExecutorWhileReportRunsOnWorker) {
  const std::thread::id executor_thread = GetExecutorThreadId();
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::mutex report_mutex;
  std::thread::id report_open_thread;
  TransportManager manager;
  manager.Init(&delegate, [&](const std::string &event, const std::string &) {
    if (event == "OnOpen") {
      std::lock_guard<std::mutex> lock(report_mutex);
      report_open_thread = std::this_thread::get_id();
    }
  });
  ASSERT_NE(manager.ConnectWebSocket(server.Url(), "executor-room"), 0u);
  auto socket = server.Accept();
  ASSERT_TRUE(socket);
  ASSERT_TRUE(CompleteUpgrade(socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen());
  ASSERT_TRUE(SendAll(socket.Get(), ServerTextFrame("hello")));
  ASSERT_TRUE(delegate.WaitForMessageCount(1));
  socket.Reset();
  ASSERT_TRUE(delegate.WaitForFailure());
  ASSERT_TRUE(delegate.WaitForClose());

  EXPECT_EQ(delegate.OpenThread(), executor_thread);
  EXPECT_EQ(delegate.MessageThread(), executor_thread);
  EXPECT_EQ(delegate.FailureThread(), executor_thread);
  EXPECT_EQ(delegate.CloseThread(), executor_thread);
  std::lock_guard<std::mutex> lock(report_mutex);
  EXPECT_NE(report_open_thread, std::thread::id{});
  EXPECT_NE(report_open_thread, executor_thread);
}

TEST_F(WebSocketManagerTest,
       ShouldNotifyTerminationPreservedAcrossAsyncExecutorDelivery) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  TransportManager manager;
  manager.Init(&delegate);

  std::promise<bool> failure_notify_promise;
  auto failure_notify_future = failure_notify_promise.get_future();
  ASSERT_NE(manager.ConnectWebSocket(server.Url("/early"), ""), 0u);
  auto failed_client = manager.GetLatestWebSocketClient();
  ASSERT_NE(failed_client, nullptr);
  delegate.SetFailureAction([&]() {
    std::this_thread::sleep_for(50ms);
    failure_notify_promise.set_value(
        manager.ShouldNotifyWebSocketTermination(failed_client));
  });
  auto s1 = server.Accept();
  ASSERT_TRUE(s1);
  ASSERT_TRUE(ReadHttpRequest(s1.Get()));
  ASSERT_TRUE(SendAll(s1.Get(), "HTTP/1.1 400 Bad Request\r\n\r\n"));
  ASSERT_TRUE(delegate.WaitForFailure());
  ASSERT_EQ(failure_notify_future.wait_for(3s), std::future_status::ready);
  EXPECT_FALSE(failure_notify_future.get());
  const int failures_before_disconnect = delegate.FailureCount();

  delegate.SetFailureAction({});
  std::promise<bool> close_notify_promise;
  auto close_notify_future = close_notify_promise.get_future();
  ASSERT_NE(manager.ConnectWebSocket(server.Url("/direct"), "room"), 0u);
  auto open_client = manager.GetLatestWebSocketClient();
  ASSERT_NE(open_client, nullptr);
  auto s2 = server.Accept();
  ASSERT_TRUE(s2);
  ASSERT_TRUE(CompleteUpgrade(s2.Get()));
  ASSERT_TRUE(delegate.WaitForOpen());
  EXPECT_EQ(open_client->GetState(), WebSocketClient::State::kOpen);
  delegate.SetCloseAction([&]() {
    std::this_thread::sleep_for(50ms);
    close_notify_promise.set_value(
        manager.ShouldNotifyWebSocketTermination(open_client));
  });
  open_client->Disconnect();
  ASSERT_TRUE(delegate.WaitForClose());
  ASSERT_EQ(close_notify_future.wait_for(3s), std::future_status::ready);
  EXPECT_TRUE(close_notify_future.get());
  EXPECT_EQ(open_client->GetState(), WebSocketClient::State::kClosed);
  EXPECT_EQ(delegate.FailureCount(), failures_before_disconnect);
  EXPECT_EQ(delegate.ClosedCount(), 1);
  EXPECT_FALSE(server.Accept(2100ms));
}

TEST_F(WebSocketManagerTest,
       OlderRetryingDialDoesNotEmitConnectingStateOverNewerDial) {
  LoopbackServer server;
  ASSERT_TRUE(server.IsValid());
  CountingDelegate delegate;
  std::mutex state_mutex;
  std::vector<bool> connecting_states;
  TransportManager manager;
  manager.Init(&delegate, {}, [&](bool connecting) {
    std::lock_guard<std::mutex> lock(state_mutex);
    connecting_states.push_back(connecting);
  });

  ASSERT_NE(manager.ConnectWebSocket(server.Url("/old"), "old-room"), 0u);
  auto old_socket = server.Accept();
  ASSERT_TRUE(old_socket);
  ASSERT_TRUE(ReadHttpRequest(old_socket.Get()));
  ASSERT_TRUE(SendAll(old_socket.Get(), "HTTP/1.1 400 Bad Request\r\n\r\n"));
  ASSERT_TRUE(delegate.WaitForFailure());

  ASSERT_NE(manager.ConnectWebSocket(server.Url("/new"), "new-room"), 0u);
  auto new_socket = server.Accept();
  ASSERT_TRUE(new_socket);
  ASSERT_TRUE(CompleteUpgrade(new_socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen());

  auto old_retry_socket = server.Accept(4s);
  ASSERT_TRUE(old_retry_socket);
  ASSERT_TRUE(CompleteUpgrade(old_retry_socket.Get()));
  ASSERT_TRUE(delegate.WaitForOpen(2));
  DrainExecutor();

  {
    std::lock_guard<std::mutex> lock(state_mutex);
    EXPECT_EQ(connecting_states, (std::vector<bool>{true, true}));
  }
  manager.DisconnectAll();
  ASSERT_TRUE(delegate.WaitForClose(2));
}

#endif  // !defined(_WIN32)

}  // namespace
}  // namespace net
}  // namespace debugrouter
