// Copyright 2023 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "debug_router/native/net/websocket_client.h"

#include <utility>

#include "debug_router/native/net/websocket_task.h"

namespace debugrouter {
namespace net {

WebSocketClient::WebSocketClient(const std::shared_ptr<WebSocketTask> &task,
                                 std::string url, std::string room)
    : task_(task), url_(std::move(url)), room_(std::move(room)) {}

WebSocketClient::~WebSocketClient() = default;

bool WebSocketClient::Connect(const std::string &url) {
  if (url != url_ || !TryTransition(State::kNew, State::kConnecting)) {
    return false;
  }
  auto task = task_.lock();
  if (task && task->Connect(std::static_pointer_cast<WebSocketClient>(
                  shared_from_this()))) {
    return true;
  }
  // A rejected attempt has no worker-owned resources to clean up.
  if (!TryTransition(State::kConnecting, State::kClosed)) {
    TryTransition(State::kClosing, State::kClosed);
  }
  return false;
}

void WebSocketClient::Disconnect() {
  for (;;) {
    State from = GetState();
    State to;
    switch (from) {
      case State::kNew:
        to = State::kClosed;
        break;
      case State::kConnecting:
      case State::kHandshake:
      case State::kOpen:
        to = State::kClosing;
        break;
      case State::kClosing:
      case State::kClosed:
        return;
    }
    if (!TryTransition(from, to)) {
      continue;
    }
    if (from != State::kNew) {
      if (auto task = task_.lock()) {
        task->Close(
            std::static_pointer_cast<WebSocketClient>(shared_from_this()));
      }
    }
    return;
  }
}

void WebSocketClient::Send(const std::string &data) {
  if (auto task = task_.lock()) {
    task->Send(std::static_pointer_cast<WebSocketClient>(shared_from_this()),
               data);
  }
}

core::ConnectionType WebSocketClient::GetType() {
  return core::ConnectionType::kWebSocket;
}

void WebSocketClient::OnOpen() {
  if (listener_) {
    listener_->OnOpen(
        std::static_pointer_cast<WebSocketClient>(shared_from_this()));
  }
}

void WebSocketClient::OnClosed(State from) {
  if (listener_) {
    listener_->OnClosed(
        std::static_pointer_cast<WebSocketClient>(shared_from_this()), from);
  }
}

void WebSocketClient::OnFailure(State from, int32_t code,
                                const std::string &info) {
  if (listener_) {
    listener_->OnFailure(
        std::static_pointer_cast<WebSocketClient>(shared_from_this()), from,
        code, info);
  }
}

}  // namespace net
}  // namespace debugrouter
