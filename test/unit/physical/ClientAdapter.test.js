// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

const assert = require("assert");
const ClientAdapter = require("../../../debug_router_connector/dist/cjs/src/usb/ClientAdapter")
  .default;
const {
  packMessage,
} = require("../../../debug_router_connector/dist/cjs/src/usb/utils");

describe("ClientAdapter frame parsing", function () {
  let adapter, messages;

  beforeEach(() => {
    adapter = new ClientAdapter({}, null, 8901, "test", "id", "Android", "");
    messages = [];
    adapter.handleMessage = (message) => messages.push(JSON.parse(message));
  });

  afterEach(() => adapter.destroy());

  for (const [field, offset] of Object.entries({
    version: 0,
    type: 4,
    tag: 8,
  })) {
    it(`continues parsing when ${field} is unexpected`, () => {
      const first = packMessage({ id: 1 });
      first.writeUInt32BE(42, offset);
      const second = packMessage({ id: 2 });
      adapter.handleUnpackMessage(Buffer.concat([first, second]));
      assert.deepStrictEqual(messages, [{ id: 1 }, { id: 2 }]);
    });
  }

  it("waits for the rest of a split frame header", () => {
    const first = packMessage({ id: 1 });
    const next = packMessage({ id: 2 });
    next.writeUInt32BE(next.length, 12); // Native SDK writes the full frame length.
    adapter.handleUnpackMessage(Buffer.concat([first, next.subarray(0, 7)]));
    assert.deepStrictEqual(messages, [{ id: 1 }]);
    adapter.handleUnpackMessage(next.subarray(7));
    assert.deepStrictEqual(messages, [{ id: 1 }, { id: 2 }]);
  });
});
