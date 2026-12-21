// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

const assert = require("assert");
const { spawnSync } = require("child_process");
const { createRequire } = require("module");
const path = require("path");

const packageDir = path.resolve(__dirname, "../../../debug_router_connector");
const fromPackage = createRequire(path.join(packageDir, "package.json"));
const packageName = "@lynx-js/debug-router-connector";

function keys(moduleExports) {
  return Object.keys(moduleExports).sort();
}

function assertNoInternalExports(moduleExports) {
  [
    "MultiplexerDaemonClient",
    "MultiplexerDaemonManager",
    "MultiplexerDiscovery",
    "MultiplexerDaemonHost",
    "MultiplexerControlConnection",
    "MultiplexerControlServer",
    "PendingRouteTable",
    "PhysicalConnector",
    "startMultiplexerDaemonEntry",
  ].forEach((name) => {
    assert.strictEqual(
      Object.prototype.hasOwnProperty.call(moduleExports, name),
      false,
      `${name} should not be exported`
    );
  });
}

describe("multiplexer public export indexes", function () {
  it("resolves the standalone daemon script and legacy entry paths", function () {
    const script = fromPackage.resolve(`${packageName}/multiplexer/daemon`);
    const legacy = `${packageName}/dist/cjs/src/multiplexer/daemon/entry`;
    assert.strictEqual(script, fromPackage.resolve(`${legacy}.js`));
    assert.strictEqual(script, fromPackage.resolve(legacy));

    // HDT bundles the TypeScript entry resolved from the Driver's dependencies.
    const source = "src/multiplexer/daemon/entry.ts";
    assert.strictEqual(
      fromPackage.resolve(`${packageName}/${source}`),
      path.join(packageDir, source)
    );
    assert.strictEqual(
      fromPackage(`${packageName}/package.json`).name,
      packageName
    );
  });

  it("runs the daemon entry when loaded by a wrapper", function () {
    const script = fromPackage.resolve(`${packageName}/multiplexer/daemon`);
    const result = spawnSync(
      process.execPath,
      ["-e", "require(process.argv[1])", script],
      { encoding: "utf8", timeout: 5000 }
    );

    assert.ifError(result.error);
    assert.strictEqual(result.status, 1);
    assert.match(
      result.stdout + result.stderr,
      /Missing required multiplexer daemon option: controlEndpoint/
    );
  });

  it("connector index exposes only the DebugRouterConnector runtime facade", function () {
    const connector = require("../../../debug_router_connector/dist/cjs/src/connector");

    assert.deepStrictEqual(keys(connector), ["DebugRouterConnector"]);
    assert.strictEqual(typeof connector.DebugRouterConnector, "function");
    assertNoInternalExports(connector);
  });

  it("multiplexer client index exposes connector-side mirror classes only", function () {
    const client = require("../../../debug_router_connector/dist/cjs/src/multiplexer/client");

    assert.deepStrictEqual(keys(client), [
      "MultiplexerDevice",
      "MultiplexerUsbClient",
    ]);
    assert.strictEqual(typeof client.MultiplexerDevice, "function");
    assert.strictEqual(typeof client.MultiplexerUsbClient, "function");
    assertNoInternalExports(client);
  });

  it("multiplexer root index exposes only public mirror classes at runtime", function () {
    const multiplexer = require("../../../debug_router_connector/dist/cjs/src/multiplexer");

    assert.deepStrictEqual(keys(multiplexer), [
      "MultiplexerDevice",
      "MultiplexerUsbClient",
    ]);
    assert.strictEqual(typeof multiplexer.MultiplexerDevice, "function");
    assert.strictEqual(typeof multiplexer.MultiplexerUsbClient, "function");
    assertNoInternalExports(multiplexer);
  });

  it("package root keeps legacy public exports and adds multiplexer mirrors without daemon internals", function () {
    const root = fromPackage(packageName);

    [
      "BaseDevice",
      "Client",
      "DebugRouterConnector",
      "DeviceManager",
      "MultiOpenStatus",
      "MultiplexerDevice",
      "MultiplexerUsbClient",
      "SocketEvent",
      "UsbClient",
      "WatchStatus",
      "WebSocketClient",
      "defaultLogger",
      "getDriverReportService",
    ].forEach((name) => {
      assert.strictEqual(
        Object.prototype.hasOwnProperty.call(root, name),
        true,
        `${name} should be exported from package root`
      );
    });
    assertNoInternalExports(root);
  });

  it("protocol index keeps runtime constants and validators available for package internals", function () {
    const protocol = require("../../../debug_router_connector/dist/cjs/src/multiplexer/protocol");

    [
      "MULTIPLEXER_PROTOCOL_VERSION",
      "isClientSnapshot",
      "isControlEvent",
      "isControlRpcRequest",
      "isControlRpcResponse",
      "isDeviceSnapshot",
      "isMultiplexerDebugInfo",
      "isMultiplexerHealthRequest",
      "isMultiplexerHealthResponse",
      "isMultiplexerHandshakeErrorResponse",
      "isMultiplexerRegisterRequest",
      "isMultiplexerRegisterResponse",
      "isSnapshot",
      "isWebSocketClientSnapshot",
      "parseJsonObject",
      "parseJsonValue",
    ].forEach((name) => {
      assert.strictEqual(
        Object.prototype.hasOwnProperty.call(protocol, name),
        true,
        `${name} should be exported from protocol index`
      );
    });
    assertNoInternalExports(protocol);
  });
});
