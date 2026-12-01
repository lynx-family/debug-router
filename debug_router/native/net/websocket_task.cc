// Copyright 2025 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/net/websocket_task.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <exception>

#include "debug_router/native/core/target_filter_util.h"
#include "debug_router/native/core/util.h"
#include "debug_router/native/net/websocket_client.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#endif

namespace debugrouter {
namespace net {

const int kParseUrlErrorCode = -102;
const int kUnexpectedOpcode = -104;
const int kUnexpectedMaskPayloadLen = -105;
const int kDeflatedMessageUnimplemented = -106;

namespace {

using State = WebSocketClient::State;

const size_t kMaxDecodedWebSocketUrlLength = 2048;
const size_t kMaxWebSocketHostLength = 253;
const size_t kMaxWebSocketPathLength = 1024;

struct ParsedWebSocketUrl {
  std::string host;
  std::string request_target;
  int port = 80;
};

bool HasControlChar(const std::string &value) {
  for (char ch : value) {
    unsigned char byte = static_cast<unsigned char>(ch);
    if (byte <= 0x20 || byte == 0x7f) {
      return true;
    }
  }
  return false;
}

bool ParsePort(const std::string &port_str, int *port) {
  if (port_str.empty() || port == nullptr) {
    return false;
  }

  int parsed_port = 0;
  for (char ch : port_str) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    parsed_port = parsed_port * 10 + (ch - '0');
    if (parsed_port > 65535) {
      return false;
    }
  }
  if (parsed_port <= 0) {
    return false;
  }
  *port = parsed_port;
  return true;
}

bool ParseWebSocketUrl(const std::string &decoded_url,
                       ParsedWebSocketUrl *parsed_url) {
  if (parsed_url == nullptr || decoded_url.empty() ||
      decoded_url.size() > kMaxDecodedWebSocketUrlLength ||
      HasControlChar(decoded_url)) {
    return false;
  }

  size_t authority_start = std::string::npos;
  if (decoded_url.compare(0, 6, "wss://") == 0) {
    authority_start = 6;
  } else if (decoded_url.compare(0, 5, "ws://") == 0) {
    authority_start = 5;
  } else {
    return false;
  }

  const size_t authority_end =
      decoded_url.find_first_of("/?#", authority_start);
  const std::string authority =
      authority_end == std::string::npos
          ? decoded_url.substr(authority_start)
          : decoded_url.substr(authority_start,
                               authority_end - authority_start);

  std::string request_target = "/";
  if (authority_end != std::string::npos && decoded_url[authority_end] != '#') {
    const size_t fragment_start = decoded_url.find('#', authority_end);
    request_target =
        fragment_start == std::string::npos
            ? decoded_url.substr(authority_end)
            : decoded_url.substr(authority_end, fragment_start - authority_end);
    if (!request_target.empty() && request_target[0] == '?') {
      request_target.insert(0, "/");
    }
  }

  if (authority.empty() || request_target.empty() ||
      request_target.size() > kMaxWebSocketPathLength ||
      HasControlChar(request_target)) {
    return false;
  }

  const size_t first_colon = authority.find(':');
  const size_t last_colon = authority.rfind(':');
  std::string host;
  int port = 80;
  if (first_colon == std::string::npos) {
    host = authority;
  } else {
    if (first_colon != last_colon) {
      return false;
    }
    host = authority.substr(0, first_colon);
    if (!ParsePort(authority.substr(first_colon + 1), &port)) {
      return false;
    }
  }

  if (host.empty() || host.size() > kMaxWebSocketHostLength ||
      HasControlChar(host)) {
    return false;
  }

  parsed_url->host = host;
  parsed_url->request_target = request_target;
  parsed_url->port = port;
  return true;
}

constexpr size_t kIoBudget = 64 * 1024;

#ifdef _WIN32
using PollDescriptor = WSAPOLLFD;
constexpr short kReadEvents = POLLRDNORM;
constexpr short kWriteEvents = POLLWRNORM;
#else
using PollDescriptor = pollfd;
constexpr short kReadEvents = POLLIN;
constexpr short kWriteEvents = POLLOUT;
#endif

int SocketError() {
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

bool WouldBlock(int error) {
#ifdef _WIN32
  return error == WSAEWOULDBLOCK;
#else
  return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

bool Interrupted(int error) {
#ifdef _WIN32
  return error == WSAEINTR;
#else
  return error == EINTR;
#endif
}

bool SetNonBlocking(SocketType socket) {
#ifdef _WIN32
  u_long enabled = 1;
  return ioctlsocket(socket, FIONBIO, &enabled) == 0;
#else
  int flags = fcntl(socket, F_GETFL, 0);
  return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

template <typename Fn>
bool RunGuarded(const char *stage, Fn &&fn) {
#if __cpp_exceptions >= 199711L
  try {
    fn();
    return true;
  } catch (const std::exception &e) {
    LOGE("WebSocketTask " << stage << " failed with exception: " << e.what());
    return false;
  } catch (...) {
    LOGE("WebSocketTask " << stage << " failed with unknown exception");
    return false;
  }
#else
  (void)stage;
  fn();
  return true;
#endif
}

}  // namespace

WebSocketTask::WebSocketTask() = default;

WebSocketTask::~WebSocketTask() {
  Stop();
  if (wake_read_ != socket_server::kInvalidSocket) {
    CLOSESOCKET(wake_read_);
  }
  if (wake_write_ != socket_server::kInvalidSocket) {
    CLOSESOCKET(wake_write_);
  }
#ifdef _WIN32
  if (winsock_initialized_) {
    WSACleanup();
  }
#endif
}

bool WebSocketTask::Start() {
  std::lock_guard<std::mutex> lock(commands_mutex_);
  if (stopping_.load() || worker_id_ != std::thread::id{}) {
    return false;
  }
  if (!InitWakeSockets()) {
    LOGE("WebSocketTask: failed to initialize wake sockets: " << SocketError());
    // Restarting the task is not supported, so mark it stopping to prevent
    // future starts.
    stopping_.store(true);
    return false;
  }
  worker_ = std::thread([this]() { Run(); });
  worker_id_ = worker_.get_id();
  return true;
}

bool WebSocketTask::InitWakeSockets() {
#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return false;
  }
  winsock_initialized_ = true;
  wake_read_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  wake_write_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (wake_read_ == socket_server::kInvalidSocket ||
      wake_write_ == socket_server::kInvalidSocket) {
    return false;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int address_size = sizeof(address);
  if (bind(wake_read_, reinterpret_cast<sockaddr *>(&address), address_size) !=
          0 ||
      getsockname(wake_read_, reinterpret_cast<sockaddr *>(&address),
                  &address_size) != 0 ||
      connect(wake_write_, reinterpret_cast<sockaddr *>(&address),
              address_size) != 0) {
    return false;
  }
#else
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
    return false;
  }
  wake_read_ = sockets[0];
  wake_write_ = sockets[1];
#endif
  base::SetNoSigPipe(wake_write_);
  return SetNonBlocking(wake_read_) && SetNonBlocking(wake_write_);
}

void WebSocketTask::Wake() {
  const char byte = 0;
  // A full nonblocking wake socket already has a notification pending.
  while (base::SendNoSigPipe(wake_write_, &byte, 1) < 0 &&
         Interrupted(SocketError())) {
  }
}

bool WebSocketTask::Post(std::function<void()> command) {
  return PostDelayed(std::move(command), std::chrono::milliseconds(0));
}

bool WebSocketTask::PostDelayed(std::function<void()> command,
                                std::chrono::milliseconds delay) {
  std::lock_guard<std::mutex> lock(commands_mutex_);
  if (stopping_.load() || worker_id_ == std::thread::id{}) {
    return false;
  }
  commands_.emplace(Clock::now() + delay, std::move(command));
  Wake();
  return true;
}

void WebSocketTask::Stop() {
  bool on_worker;
  {
    std::lock_guard<std::mutex> lock(commands_mutex_);
    stopping_.store(true);
    commands_.clear();
    if (wake_write_ != socket_server::kInvalidSocket) {
      Wake();
    }
    on_worker = std::this_thread::get_id() == worker_id_;
  }
  if (on_worker) {
    return;
  }
  std::lock_guard<std::mutex> lock(stop_mutex_);
  if (worker_.joinable()) {
    worker_.join();
  }
}

bool WebSocketTask::Connect(const Client &client) {
  std::lock_guard<std::mutex> lock(commands_mutex_);
  if (stopping_.load() || worker_id_ == std::thread::id{}) {
    return false;
  }
  clients_.push_back(client);
  commands_.emplace(Clock::now(),
                    [this, client]() { ConnectInternal(client); });
  Wake();
  return true;
}

void WebSocketTask::Close(const Client &client) {
  Post([this, client]() { Finish(client); });
}

// http://tools.ietf.org/html/rfc6455#section-5.2  Base Framing Protocol
//
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-------+-+-------------+-------------------------------+
// |F|R|R|R| opcode|M| Payload len |    Extended payload length    |
// |I|S|S|S|  (4)  |A|     (7)     |             (16/64)           |
// |N|V|V|V|       |S|             |   (if payload len==126/127)   |
// | |1|2|3|       |K|             |                               |
// +-+-+-+-+-------+-+-------------+ - - - - - - - - - - - - - - - +
// |     Extended payload length continued, if payload len == 127  |
// + - - - - - - - - - - - - - - - +-------------------------------+
// |                               |Masking-key, if MASK set to 1  |
// +-------------------------------+-------------------------------+
// | Masking-key (continued)       |          Payload Data         |
// +-------------------------------- - - - - - - - - - - - - - - - +
// :                     Payload Data continued ...                :
// + - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - +
// |                     Payload Data continued ...                |
// +---------------------------------------------------------------+

void WebSocketTask::Send(const Client &client, const std::string &data) {
  Post([client, data]() {
    if (client->GetState() != State::kOpen) {
      LOGI("WebSocketTask::Send: dropping send for closed connection.");
      return;
    }
    const uint64_t payloadLen = data.size();
    uint8_t prefix[14] = {};
    size_t prefix_len = 2;

    prefix[0] = 1 /*OP_TEXT*/ | 0x80 /*FIN*/;

    if (payloadLen > 65535) {
      prefix[1] = 127;
      for (int shift = 56; shift >= 0; shift -= 8) {
        prefix[prefix_len++] = payloadLen >> shift;
      }
    } else if (payloadLen > 125) {
      prefix[1] = 126;
      prefix[2] = payloadLen >> 8;
      prefix[3] = payloadLen;
      prefix_len += 2;
    } else {
      prefix[1] = payloadLen;
    }

    // All frames sent from client to server have this bit set to 1.
    prefix[1] |= 0x80 /*MASK*/;
    prefix_len += 4;

    client->send_buffer_.append(reinterpret_cast<const char *>(prefix),
                                prefix_len);
    client->send_buffer_.append(data);
    if (data.find("Page.screencastFrame") != std::string::npos) {
      LOGI("WebSocketTask: [TX]: Page.screencastFrame Sent.");
    } else if (data.find("Lynx.screenshotCapture") != std::string::npos) {
      LOGI("WebSocketTask: [TX]: Lynx.screenshotCapture Sent.");
    } else {
      auto log_level = util::GetVerboseMessageLogLevel(data);
      if (log_level == util::VerboseMessageLogLevel::kInfo) {
        LOGI("WebSocketTask: [TX]: " << data);
      }
    }
  });
}

// Drives the shared I/O loop: runs due commands, polls active client sockets
// and the wake socket, and cleans up remaining clients on stop.
void WebSocketTask::Run() {
  while (!stopping_.load()) {
    // Step 1: Bound command work so socket I/O also makes progress.
    for (size_t count = 0; count < 64 && !stopping_.load(); ++count) {
      std::function<void()> command;
      {
        std::lock_guard<std::mutex> lock(commands_mutex_);
        auto next = commands_.begin();
        if (next == commands_.end() || next->first > Clock::now()) {
          break;
        }
        command = std::move(next->second);
        commands_.erase(next);
      }
      RunGuarded("command", [&]() { command(); });
    }
    if (stopping_.load()) {
      break;
    }
    // Step 2: Prepare poll descriptors for active clients and the wake socket.
    std::vector<Client> clients;
    {
      std::lock_guard<std::mutex> lock(commands_mutex_);
      clients = clients_;
    }
    clients.erase(std::remove_if(clients.begin(), clients.end(),
                                 [](const Client &client) {
                                   return !client->socket_ ||
                                          client->GetState() == State::kClosed;
                                 }),
                  clients.end());
    std::vector<PollDescriptor> descriptors;
    descriptors.push_back({wake_read_, kReadEvents, 0});
    for (const auto &client : clients) {
      short events = kReadEvents;
      if (client->GetState() == State::kConnecting ||
          client->send_offset_ < client->send_buffer_.size()) {
        events |= kWriteEvents;
      }
      descriptors.push_back({client->socket_->Get(), events, 0});
    }

    // Step 3: Poll the wake and client sockets using the next command delay.
    int timeout = -1;
    {
      std::lock_guard<std::mutex> lock(commands_mutex_);
      if (!commands_.empty()) {
        auto remaining = commands_.begin()->first - Clock::now();
        if (remaining <= Clock::duration::zero()) {
          timeout = 0;
        } else {
          auto delay =
              std::chrono::duration_cast<std::chrono::milliseconds>(remaining)
                  .count();
          timeout = static_cast<int>(std::min<int64_t>(INT_MAX, delay + 1));
        }
      }
    }
#ifdef _WIN32
    int ready = WSAPoll(descriptors.data(),
                        static_cast<ULONG>(descriptors.size()), timeout);
#else
    int ready = poll(descriptors.data(), descriptors.size(), timeout);
#endif
    if (ready < 0) {
      if (!Interrupted(SocketError())) {
        LOGE("WebSocketTask poll failed: " << SocketError());
        Stop();
      }
      continue;
    }
    if (descriptors[0].revents & kReadEvents) {
      char bytes[256];
      for (int count = 0; count < 64; ++count) {
        if (recv(wake_read_, bytes, sizeof(bytes), 0) <= 0) {
          break;
        }
      }
    }
    for (size_t index = 0; index < clients.size() && !stopping_.load();
         ++index) {
      if (!RunGuarded("HandleEvents", [&]() {
            HandleEvents(clients[index], descriptors[index + 1].revents);
          })) {
        RunGuarded("Finish", [&]() {
          Finish(clients[index], "WebSocketTask: unhandled exception.");
        });
      }
    }
  }
  std::vector<Client> clients;
  {
    std::lock_guard<std::mutex> lock(commands_mutex_);
    clients = clients_;
  }
  for (auto client = clients.rbegin(); client != clients.rend(); ++client) {
    RunGuarded("Finish", [&]() { Finish(*client); });
  }
}

// Parses the target URL, resolves addresses via getaddrinfo, queues the HTTP
// upgrade request, and initiates the first nonblocking connect attempt.
void WebSocketTask::ConnectInternal(const Client &client) {
  if (client->IsClosingOrClosed() || stopping_.load()) {
    Finish(client);
    return;
  }
  if (client->GetState() != State::kConnecting) {
    return;
  }
  const auto &url = client->GetServerUrl();
  LOGI("WebSocketClient::Connect, url=" << url);
  ParsedWebSocketUrl parsed;
  if (!ParseWebSocketUrl(util::decodeURIComponent(url), &parsed)) {
    Finish(client, "Websocket Task: Parse url error.", kParseUrlErrorCode);
    return;
  }
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *addresses = nullptr;
  // DNS remains synchronous on the shared thread; connect and I/O never block.
  /*
  Reason why getaddrinfo fails:
  - DNS resolution issues:
    getaddrinfo fails if the hostname cannot be resolved to an IP address via
  DNS. For example, an incorrect hostname was entered, or the DNS server is not
  configured correctly.
  - Network connection issues:
    In some cases, an unstable or unavailable network connection may prevent the
  DNS server from being accessed, causing resolution to fail.
  - Configuration errors:
    The hostname or port number entered is in the wrong format, or an
  unsupported address family is used (for example, IPv6 is specified but the
  system does not support it).
  - Network isolation:
    The network environment is isolated, which limits DNS query requests and can
  also cause getaddrinfo to fail to work properly.
  */
  int result =
      getaddrinfo(parsed.host.c_str(), std::to_string(parsed.port).c_str(),
                  &hints, &addresses);
  if (result != 0) {
#ifdef _WIN32
    LOGE("WebSocketTask getaddrinfo failed: " << gai_strerrorA(result)
                                              << ", error_code: " << result);
#else
    if (result == EAI_SYSTEM) {
      // EAI_SYSTEM reports the underlying system error through errno.
      result = SocketError();
      LOGE("WebSocketTask getaddrinfo failed: " << strerror(result)
                                                << ", error_code: " << result);
    } else {
      LOGE("WebSocketTask getaddrinfo failed: " << gai_strerror(result)
                                                << ", error_code: " << result);
    }
#endif
    Finish(client, "Websocket Task: getaddrinfo Error.", result);
    return;
  }
  for (auto address = addresses; address; address = address->ai_next) {
    client->addresses_.push_back(
        *reinterpret_cast<sockaddr_in *>(address->ai_addr));
  }
  freeaddrinfo(addresses);
  if (client->IsClosingOrClosed() || stopping_.load()) {
    Finish(client);
    return;
  }
  client->send_buffer_ = "GET " + parsed.request_target + " HTTP/1.1\r\n" +
                         "Host: " + parsed.host + ":" +
                         std::to_string(parsed.port) + "\r\n" +
                         "Upgrade: websocket\r\n"
                         "Connection: Upgrade\r\n"
                         "Sec-WebSocket-Key: x3JJHMbDL1EzLkh9GBhXDw==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
  ConnectNextAddress(client, 0);
}

// Tries resolved addresses in order using nonblocking sockets until one
// connects immediately, enters EINPROGRESS, or all candidates fail.
void WebSocketTask::ConnectNextAddress(const Client &client, int error_code) {
  client->socket_.reset();
  while (client->next_address_ < client->addresses_.size()) {
    if (client->IsClosingOrClosed() || stopping_.load()) {
      Finish(client);
      return;
    }
    const auto &address = client->addresses_[client->next_address_++];
    SocketType socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd == socket_server::kInvalidSocket) {
      error_code = SocketError();
      continue;
    }
    auto socket_guard = std::make_unique<base::SocketGuard>(socket_fd);
    if (!SetNonBlocking(socket_fd)) {
      error_code = SocketError();
      continue;
    }
    int result =
        connect(socket_fd, reinterpret_cast<const sockaddr *>(&address),
                sizeof(address));
    error_code = result == 0 ? 0 : SocketError();
#ifdef _WIN32
    bool pending = WouldBlock(error_code) || error_code == WSAEINPROGRESS;
#else
    bool pending = error_code == EINPROGRESS || Interrupted(error_code);
#endif
    // A nonblocking connect may still be in progress. Check its result through
    // SO_ERROR after poll reports readiness.
    if (result == 0 || pending) {
      client->socket_ = std::move(socket_guard);
      if (result == 0) {
        LOGI("WebSocketTask connect socket success, sockfd: "
             << client->socket_->Get());
        client->addresses_.clear();
        if (!client->TryTransition(State::kConnecting, State::kHandshake)) {
          Finish(client);
        }
      }
      return;
    }
    LOGE("WebSocketTask connect error: " << error_code);
  }
  /*
  Reason why connect fails:
  - Target host unreachable:
    The target host may not be powered on or may be unreachable on the network,
  for example, it may not be in the same subnet, or the network device (such as
  a router) may be misconfigured.
  - Target port not listening:
    There is no corresponding service listening on the specified port on the
  target host, and the connection attempt will be rejected.
  - Connection queue full:
    The connection queue of the target host is full and cannot accept new
  connection requests.
  - Firewall or network device restrictions:
    The firewall or other network devices may block the connection request,
  causing the connect to fail.
  - Operating system restrictions:
    The operating system may have certain restrictions on the number of
  connections or resource usage. When these restrictions are reached, new
  connection requests will fail.

  Error code:
  You can check errmsg by
  https://pubs.opengroup.org/onlinepubs/7908799/xns/syssocket.h.html
  */
  Finish(client, "Websocket Task: socket connect failed.", error_code);
}

// Dispatches poll readiness for a client: checks SO_ERROR while connecting,
// flushes pending writes, and reads handshake or frame data.
void WebSocketTask::HandleEvents(const Client &client, short events) {
  State state = client->GetState();
  if (state == State::kClosed) {
    return;
  }
  if (state == State::kClosing) {
    Finish(client);
    return;
  }
  if (!events) {
    return;
  }
  if (state == State::kConnecting) {
    // Poll write readiness alone does not mean the connection succeeded.
    int error = 0;
#ifdef _WIN32
    int size = sizeof(error);
#else
    socklen_t size = sizeof(error);
#endif
    if (getsockopt(client->socket_->Get(), SOL_SOCKET, SO_ERROR,
                   reinterpret_cast<char *>(&error), &size) != 0) {
      error = SocketError();
    }
    if (error != 0) {
      ConnectNextAddress(client, error);
      return;
    }
    LOGI("WebSocketTask connect socket success, sockfd: "
         << client->socket_->Get());
    client->addresses_.clear();
    if (!client->TryTransition(State::kConnecting, State::kHandshake)) {
      Finish(client);
      return;
    }
  }
  if (events & kWriteEvents) {
    Write(client);
  }
  state = client->GetState();
  if ((state == State::kHandshake || state == State::kOpen) &&
      (events & (kReadEvents | POLLHUP | POLLERR | POLLNVAL))) {
    Read(client);
  }
}

// Flushes buffered outbound bytes up to kIoBudget without blocking and
// compacts the send buffer as data is written.
void WebSocketTask::Write(const Client &client) {
  size_t remaining = kIoBudget;
  while (remaining && client->send_offset_ < client->send_buffer_.size()) {
    if (stopping_.load() || client->IsClosingOrClosed()) {
      Finish(client);
      return;
    }
    size_t length =
        std::min(remaining, client->send_buffer_.size() - client->send_offset_);
    auto written = base::SendNoSigPipe(
        client->socket_->Get(),
        client->send_buffer_.data() + client->send_offset_, length);
    if (written < 0) {
      int error = SocketError();
      if (WouldBlock(error)) {
        break;
      }
      if (Interrupted(error)) {
        continue;
      }
      Finish(client, "Websocket Task: socket send failed.", error);
      return;
    }
    if (written == 0) {
      // Preserve the existing behavior: a zero-byte write does not close the
      // connection. Yield without consuming data and retry on write readiness.
      break;
    }
    client->send_offset_ += written;
    remaining -= written;
  }
  if (client->send_offset_ == client->send_buffer_.size()) {
    client->send_buffer_.clear();
    client->send_offset_ = 0;
  } else if (client->send_offset_ >= kIoBudget &&
             client->send_offset_ * 2 >= client->send_buffer_.size()) {
    client->send_buffer_.erase(0, client->send_offset_);
    client->send_offset_ = 0;
  }
}

// Reads inbound socket bytes up to kIoBudget without blocking and feeds
// them into handshake and WebSocket frame parsing.
void WebSocketTask::Read(const Client &client) {
  char buffer[16 * 1024];
  size_t remaining = kIoBudget;
  while (remaining) {
    if (stopping_.load() || client->IsClosingOrClosed()) {
      Finish(client);
      return;
    }
    int received = static_cast<int>(
        recv(client->socket_->Get(), buffer,
             static_cast<int>(std::min(sizeof(buffer), remaining)), 0));
    if (received < 0) {
      int error = SocketError();
      if (WouldBlock(error)) {
        return;
      }
      if (Interrupted(error)) {
        continue;
      }
      Finish(client, "Failed to read websocket message, recv failed.", error);
      return;
    }
    if (received == 0) {
      Finish(client, "Failed to read websocket message, connection closed.");
      return;
    }
    remaining -= received;
    client->receive_buffer_.append(buffer, received);
    if (!ParseHandshake(client) || !ParseFrames(client)) {
      return;
    }
  }
}

// Consumes complete HTTP upgrade response lines until the blank line
// confirms a 101 Switching Protocols response and transitions to kOpen.
bool WebSocketTask::ParseHandshake(const Client &client) {
  // Incomplete response lines stay buffered until the next read; oversized
  // lines are rejected. The handshake has no explicit timeout.
  while (client->GetState() == State::kHandshake) {
    auto &buffer = client->receive_buffer_;
    size_t end = buffer.find('\n');
    if ((end == std::string::npos && buffer.size() >= 511) ||
        (end != std::string::npos && end >= 511)) {
      Finish(client, "Websocket Task: do_connect read header failed.");
      return false;
    }
    if (end == std::string::npos) {
      return true;
    }
    std::string line = buffer.substr(0, end + 1);
    buffer.erase(0, end + 1);
    /*
    Reason why connect fails:
    - Connection interruption:
      When reading data, the connection may have been closed by the other party,
    or the network may be interrupted, making it impossible to continue reading
    data.
    - Timeout:
      If not enough data is received within the specified time, readline may
    time out and return an error.
    - Data format error:
      If the data format sent by the other party does not meet the expectations
    of readline, it may cause reading failure.
    - Buffer overflow:
      If the amount of data read exceeds the size of the buffer, it may cause
    data loss or reading errors.
    */
    if (!client->received_status_) {
      int status = 0;
      if (line.size() < 10 ||
          sscanf(line.c_str(), "HTTP/1.1 %d Switching Protocols\r\n",
                 &status) != 1 ||
          status != 101) {
        Finish(client, "Websocket Task: do_connect Switching Protocol failed.");
        return false;
      }
      client->received_status_ = true;
    } else if (line[0] == '\r' || line[0] == '\n') {
      if (stopping_.load() ||
          !client->TryTransition(State::kHandshake, State::kOpen)) {
        Finish(client);
        return false;
      }
      client->OnOpen();
    } else {
      line.erase(line.find_last_not_of("\r\n") + 1);
      LOGI(line);
    }
  }
  return true;
}

// Parses complete unmasked, unfragmented server WebSocket frames from the
// receive buffer and dispatches each payload to the client listener.
bool WebSocketTask::ParseFrames(const Client &client) {
  auto &buffer = client->receive_buffer_;
  while (client->GetState() == State::kOpen && buffer.size() >= 2) {
    if (stopping_.load() || client->IsClosingOrClosed()) {
      Finish(client);
      return false;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(buffer.data());
    // FIN is bit 7 of the first byte; fragmented messages are unsupported.
    if ((bytes[0] & 0x80) == 0) {
      Finish(client,
             "Received non-final WebSocket message fragment, not supported.",
             kUnexpectedOpcode);
      return false;
    }
    // MASK is bit 7 of the second byte; server frames must be unmasked.
    if ((bytes[1] & 0x80) != 0) {
      Finish(
          client,
          "Received unexpected masked WebSocket message payload from server.",
          kUnexpectedMaskPayloadLen);
      return false;
    }
    // RSV1 is bit 6 of the first byte; compressed messages are unsupported.
    if ((bytes[0] & 0x40) != 0) {
      Finish(client, "Deflated message unimplemented.",
             kDeflatedMessageUnimplemented);
      return false;
    }
    uint64_t length = bytes[1] & 0x7f;
    size_t prefix_length = length == 126 ? 4 : length == 127 ? 10 : 2;
    if (buffer.size() < prefix_length) {
      return true;
    }
    if (prefix_length > 2) {
      length = 0;
      for (size_t index = 2; index < prefix_length; ++index) {
        length = (length << 8) | bytes[index];
      }
    }
    if (length > buffer.max_size() - prefix_length) {
      Finish(client, "WebSocket message length exceeds available buffer size.",
             kUnexpectedMaskPayloadLen);
      return false;
    }
    if (buffer.size() - prefix_length < length) {
      return true;
    }
    std::string message =
        buffer.substr(prefix_length, static_cast<size_t>(length));
    buffer.erase(0, prefix_length + static_cast<size_t>(length));
    if (util::GetVerboseMessageLogLevel(message) ==
        util::VerboseMessageLogLevel::kInfo) {
      LOGI("[RX]:" << message);
    }
    if (!core::internal::ShouldDropIncomingByTargetFilter(message,
                                                          "WebSocket") &&
        client->listener_) {
      client->listener_->OnMessage(client, message);
    }
  }
  return true;
}

// Releases worker-owned socket and buffer state, transitions the client to
// kClosed once, and notifies OnFailure or OnClosed based on the outcome.
void WebSocketTask::Finish(Client client, const std::string &error,
                           int error_code) {
  State from = client->GetState();
  if (from == State::kClosed) {
    return;
  }
  client->socket_.reset();
  client->addresses_.clear();
  client->receive_buffer_.clear();
  client->send_buffer_.clear();
  {
    std::lock_guard<std::mutex> lock(commands_mutex_);
    clients_.erase(std::remove(clients_.begin(), clients_.end(), client),
                   clients_.end());
  }
  do {
    from = client->GetState();
    if (from == State::kClosed) {
      return;
    }
  } while (!client->TryTransition(from, State::kClosed));
  if (!error.empty() && !stopping_.load() && from != State::kClosing) {
    LOGE("WebSocketTask failed: " << error << ", error_code: " << error_code);
    client->OnFailure(from, error_code, error);
  } else {
    client->OnClosed(from);
  }
}

#ifdef TESTING
bool WebSocketTask::IsValidWebSocketUrlForTest(const std::string &url) {
  ParsedWebSocketUrl parsed;
  return ParseWebSocketUrl(util::decodeURIComponent(url), &parsed);
}

std::string WebSocketTask::GetRequestTargetForTest(const std::string &url) {
  ParsedWebSocketUrl parsed;
  return ParseWebSocketUrl(util::decodeURIComponent(url), &parsed)
             ? parsed.request_target
             : std::string();
}
#endif

}  // namespace net
}  // namespace debugrouter
