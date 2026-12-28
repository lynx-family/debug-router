// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

const assert = require("assert");
const { EventEmitter } = require("events");

const {
  DEFAULT_MULTIPLEXER_CONTROL_MAX_WRITE_BUFFER_SIZE,
  MultiplexerControlTransport,
} = require("../../../../debug_router_connector/dist/cjs/src/multiplexer/transport/MultiplexerControlTransport");

const FRAME_PREFIX = Buffer.from("$MUX", "ascii");
const FRAME_HEADER_SIZE = FRAME_PREFIX.length + 4;

class FakeSocket extends EventEmitter {
  constructor() {
    super();
    this.writable = true;
    this.writableLength = 0;
    this.destroyed = false;
    this.writes = [];
    this.writeResult = true;
  }

  write(data) {
    this.writes.push(Buffer.from(data));
    if (this.writeError) {
      throw this.writeError;
    }
    return this.writeResult;
  }

  end() {
    this.writable = false;
    this.destroyed = true;
    this.emit("close");
  }

  destroy() {
    if (this.destroyed) return;
    this.writable = false;
    this.destroyed = true;
    this.emit("close");
  }
}

function frame(value) {
  const payload = Buffer.from(JSON.stringify(value));
  const result = Buffer.alloc(FRAME_HEADER_SIZE + payload.length);
  FRAME_PREFIX.copy(result, 0);
  result.writeUInt32BE(payload.length, FRAME_PREFIX.length);
  payload.copy(result, FRAME_HEADER_SIZE);
  return result;
}

describe("MultiplexerControlTransport", function () {
  it("forces closure when graceful shutdown does not complete", async function () {
    this.timeout(12000);
    const socket = new FakeSocket();
    socket.end = () => {
      socket.writable = false;
    };
    const transport = new MultiplexerControlTransport(socket);
    let closed = false;
    const ending = transport.end().then(() => {
      closed = true;
    });

    assert.strictEqual(socket.destroyed, false);
    await new Promise((resolve) => setTimeout(resolve, 20));
    assert.strictEqual(closed, false);
    await ending;
    assert.strictEqual(socket.destroyed, true);
  });

  it("cancels forced closure after graceful shutdown completes", async function () {
    this.timeout(12000);
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    let destroyCalls = 0;
    transport.destroy = () => {
      destroyCalls++;
    };

    await transport.end();
    await new Promise((resolve) => setTimeout(resolve, 1100));
    assert.strictEqual(socket.destroyed, true);
    assert.strictEqual(destroyCalls, 0);
  });

  it("parses split headers, split payloads, and multiple frames", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const messages = [];
    transport.onMessage((message) => messages.push(message));

    const first = frame({ id: 1 });
    const second = frame({ id: 2 });
    socket.emit("data", first.subarray(0, 2));
    socket.emit("data", first.subarray(2, 7));
    assert.deepStrictEqual(messages, []);
    socket.emit("data", Buffer.concat([first.subarray(7), second]));

    assert.deepStrictEqual(messages, [{ id: 1 }, { id: 2 }]);
  });

  it("discards interference before a split frame header", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const messages = [];
    transport.onMessage((message) => messages.push(message));

    const validFrame = frame({ id: 1 });
    socket.emit("data", Buffer.from("interference$M", "ascii"));
    assert.deepStrictEqual(messages, []);
    socket.emit("data", validFrame.subarray(2));

    assert.deepStrictEqual(messages, [{ id: 1 }]);
    assert.strictEqual(transport.closed, false);
  });

  it("discards interference between valid frames", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const messages = [];
    transport.onMessage((message) => messages.push(message));

    socket.emit(
      "data",
      Buffer.concat([
        frame({ id: 1 }),
        Buffer.from("interference", "ascii"),
        frame({ id: 2 }),
      ])
    );

    assert.deepStrictEqual(messages, [{ id: 1 }, { id: 2 }]);
    assert.strictEqual(transport.closed, false);
  });

  it("hands off the message listener between frames in the same chunk", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const messages = [];
    transport.onMessage((message) => {
      messages.push(["handshake", message]);
      transport.onMessage((nextMessage) => {
        messages.push(["steady", nextMessage]);
      });
    });

    socket.emit("data", Buffer.concat([frame({ id: 1 }), frame({ id: 2 })]));

    assert.deepStrictEqual(messages, [
      ["handshake", { id: 1 }],
      ["steady", { id: 2 }],
    ]);
  });

  it("writes complete ordered frames", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);

    assert.strictEqual(transport.send({ id: 1 }), true);
    assert.strictEqual(transport.send({ id: 2 }), true);

    assert.deepStrictEqual(socket.writes, [frame({ id: 1 }), frame({ id: 2 })]);
  });

  it("closes on a zero or oversized incoming payload length", function () {
    const zeroLengthSocket = new FakeSocket();
    const zeroLengthTransport = new MultiplexerControlTransport(
      zeroLengthSocket
    );
    let zeroLengthError;
    zeroLengthTransport.onClose((error) => {
      zeroLengthError = error;
    });
    const zeroLengthFrame = Buffer.alloc(FRAME_HEADER_SIZE);
    FRAME_PREFIX.copy(zeroLengthFrame, 0);
    zeroLengthSocket.emit("data", zeroLengthFrame);

    assert.strictEqual(zeroLengthTransport.closed, true);
    assert.strictEqual(zeroLengthError.code, "invalid-frame");

    const oversizedSocket = new FakeSocket();
    const oversizedTransport = new MultiplexerControlTransport(
      oversizedSocket,
      { maxFrameSize: 4 }
    );
    let oversizedError;
    oversizedTransport.onClose((error) => {
      oversizedError = error;
    });
    const oversizedHeader = Buffer.alloc(FRAME_HEADER_SIZE);
    FRAME_PREFIX.copy(oversizedHeader, 0);
    oversizedHeader.writeUInt32BE(5, FRAME_PREFIX.length);
    oversizedSocket.emit("data", oversizedHeader);

    assert.strictEqual(oversizedTransport.closed, true);
    assert.strictEqual(oversizedError.code, "frame-too-large");
  });

  it("closes on invalid JSON without parsing later frames", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const messages = [];
    let closeError;
    transport.onMessage((message) => messages.push(message));
    transport.onClose((error) => {
      closeError = error;
    });
    const invalidPayload = Buffer.from("{");
    const invalidFrame = Buffer.alloc(FRAME_HEADER_SIZE + 1);
    FRAME_PREFIX.copy(invalidFrame, 0);
    invalidFrame.writeUInt32BE(1, FRAME_PREFIX.length);
    invalidPayload.copy(invalidFrame, FRAME_HEADER_SIZE);
    socket.emit("data", Buffer.concat([invalidFrame, frame({ id: 1 })]));

    assert.deepStrictEqual(messages, []);
    assert.strictEqual(transport.closed, true);
    assert.strictEqual(closeError.code, "invalid-frame");
  });

  it("rejects oversized outgoing frames", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket, {
      maxFrameSize: 4,
    });

    assert.strictEqual(transport.send(12345), false);
    assert.strictEqual(transport.closed, false);
    assert.deepStrictEqual(socket.writes, []);
    assert.strictEqual(transport.send({}), true);
  });

  it("rejects non-serializable messages without closing the socket", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const circular = {};
    circular.self = circular;
    for (const message of [undefined, 1n, circular]) {
      assert.strictEqual(transport.send(message), false);
      assert.strictEqual(transport.closed, false);
    }
    assert.deepStrictEqual(socket.writes, []);
    assert.strictEqual(transport.send({ id: 1 }), true);
  });

  it("accepts frames queued under backpressure", function () {
    const socket = new FakeSocket();
    socket.writeResult = false;
    const transport = new MultiplexerControlTransport(socket);
    assert.strictEqual(transport.send({ id: 1 }), true);
    assert.strictEqual(transport.closed, false);
    assert.deepStrictEqual(socket.writes, [frame({ id: 1 })]);
  });

  it("accepts the exact write limit and closes before exceeding it by one byte", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const message = { text: "debug mode" };
    const packet = frame(message);
    let closeError;
    transport.onClose((error) => {
      closeError = error;
    });

    socket.writeResult = false;
    socket.writableLength =
      DEFAULT_MULTIPLEXER_CONTROL_MAX_WRITE_BUFFER_SIZE - packet.length;
    assert.strictEqual(transport.send(message), true);
    assert.strictEqual(transport.closed, false);

    socket.writableLength++;
    assert.strictEqual(transport.send(message), false);
    assert.deepStrictEqual(socket.writes, [packet]);
    assert.strictEqual(transport.closed, true);
    assert.strictEqual(closeError.code, "write-buffer-too-large");
  });

  it("uses a configured write buffer limit", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket, {
      maxWriteBufferSize: 1024,
    });
    const message = { id: 1 };
    const packet = frame(message);
    let closeError;
    transport.onClose((error) => {
      closeError = error;
    });

    socket.writeResult = false;
    socket.writableLength = 1024 - packet.length;
    assert.strictEqual(transport.send(message), true);
    assert.strictEqual(transport.closed, false);

    socket.writableLength++;
    assert.strictEqual(transport.send(message), false);
    assert.deepStrictEqual(socket.writes, [packet]);
    assert.strictEqual(transport.closed, true);
    assert.strictEqual(closeError.code, "write-buffer-too-large");
  });

  it("closes non-writable sockets and preserves synchronous write errors", function () {
    const closedSocket = new FakeSocket();
    closedSocket.writable = false;
    const closedTransport = new MultiplexerControlTransport(closedSocket);
    assert.strictEqual(closedTransport.send({}), false);
    assert.strictEqual(closedTransport.closed, true);
    assert.strictEqual(closedTransport.send({}), false);

    const errorSocket = new FakeSocket();
    const writeError = new Error("write failed");
    errorSocket.writeError = writeError;
    const errorTransport = new MultiplexerControlTransport(errorSocket);
    let closeError;
    errorTransport.onClose((error) => {
      closeError = error;
    });
    assert.strictEqual(errorTransport.send({}), false);
    assert.strictEqual(errorTransport.closed, true);
    assert.strictEqual(closeError, writeError);
  });

  it("notifies close once across error, end, close, and destroy", function () {
    const socket = new FakeSocket();
    const transport = new MultiplexerControlTransport(socket);
    const closes = [];
    transport.onClose((error) => closes.push(error));

    const socketError = new Error("boom");
    socket.emit("error", socketError);
    socket.emit("end");
    socket.emit("close");
    transport.destroy(new Error("later"));

    assert.deepStrictEqual(closes, [socketError]);
  });
});
