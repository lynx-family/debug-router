// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

const assert = require("assert");
const os = require("os");
const path = require("path");

const {
  createMultiplexerPaths,
  getDefaultMultiplexerRootDir,
  getMultiplexerControlEndpoint,
  getMultiplexerDaemonProcessName,
  getMultiplexerDataDir,
  getMultiplexerSpawnLockPath,
} = require("../../../../debug_router_connector/dist/cjs/src/multiplexer/utils/paths");

describe("multiplexer paths", function () {
  it("prefers explicit directory options, then environment data and root directories", function () {
    const savedRoot = process.env.DEBUG_ROUTER_MULTIPLEXER_ROOT_DIR;
    const savedData = process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR;
    try {
      delete process.env.DEBUG_ROUTER_MULTIPLEXER_ROOT_DIR;
      delete process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR;
      assert.strictEqual(
        getDefaultMultiplexerRootDir(),
        path.join(os.homedir(), ".DebugRouterConnector")
      );
      assert.strictEqual(
        getMultiplexerDataDir(),
        path.join(os.homedir(), ".DebugRouterConnector", "multiplexer")
      );

      const root = path.join(os.tmpdir(), "env-root");
      const data = path.join(os.tmpdir(), "env-data");
      process.env.DEBUG_ROUTER_MULTIPLEXER_ROOT_DIR = root;
      assert.strictEqual(
        createMultiplexerPaths().dataDir,
        path.join(root, "multiplexer")
      );
      process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR = data;
      assert.strictEqual(createMultiplexerPaths().dataDir, data);
      const rootDir = path.join(os.tmpdir(), "explicit-root");
      assert.strictEqual(
        createMultiplexerPaths({ rootDir }).dataDir,
        path.join(rootDir, "multiplexer")
      );
      const dataDir = path.join(os.tmpdir(), "explicit-data");
      assert.strictEqual(
        createMultiplexerPaths({ rootDir, dataDir }).dataDir,
        dataDir
      );
    } finally {
      if (savedRoot === undefined)
        delete process.env.DEBUG_ROUTER_MULTIPLEXER_ROOT_DIR;
      else process.env.DEBUG_ROUTER_MULTIPLEXER_ROOT_DIR = savedRoot;
      if (savedData === undefined)
        delete process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR;
      else process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR = savedData;
    }
  });

  it("creates a fixed Unix endpoint, spawn lock, and daemon process name", function () {
    const rootDir = path.join(os.tmpdir(), "debug-router-mux-root");
    const paths = createMultiplexerPaths({ rootDir });
    assert.strictEqual(paths.rootDir, rootDir);
    assert.strictEqual(paths.dataDir, path.join(rootDir, "multiplexer"));
    if (process.platform !== "win32") {
      assert.strictEqual(
        paths.controlEndpoint,
        path.join(rootDir, "multiplexer", "control.sock")
      );
    }
    assert.strictEqual(
      paths.spawnLockPath,
      path.join(rootDir, "multiplexer", "spawn.lock")
    );
    assert.strictEqual(
      paths.daemonProcessName,
      getMultiplexerDaemonProcessName(paths.dataDir)
    );
  });

  it("derives the Windows named pipe from the custom data directory", function () {
    const endpoint = getMultiplexerControlEndpoint(
      { dataDir: "C:\\Users\\tester\\mux" },
      "win32"
    );
    assert.strictEqual(endpoint, "\\\\.\\pipe\\C:\\Users\\tester\\mux");
    assert.strictEqual(
      getMultiplexerControlEndpoint(
        { dataDir: "D:\\another\\directory" },
        "win32"
      ),
      "\\\\.\\pipe\\D:\\another\\directory"
    );
  });

  it("uses control.sock directly even for a long Unix data directory", function () {
    const dataDir = path.join(os.tmpdir(), "x".repeat(180));
    assert.strictEqual(
      getMultiplexerControlEndpoint({ dataDir }, "darwin"),
      path.join(dataDir, "control.sock")
    );
  });

  it("allows explicit data directory override and isolates endpoints", function () {
    const firstDir = path.join(os.tmpdir(), "debug-router-mux-a");
    const secondDir = path.join(os.tmpdir(), "debug-router-mux-b");
    assert.strictEqual(getMultiplexerDataDir({ dataDir: firstDir }), firstDir);
    assert.strictEqual(
      getMultiplexerSpawnLockPath({ dataDir: firstDir }),
      path.join(firstDir, "spawn.lock")
    );
    assert.notStrictEqual(
      getMultiplexerControlEndpoint({ dataDir: firstDir }, "darwin"),
      getMultiplexerControlEndpoint({ dataDir: secondDir }, "darwin")
    );
    assert.notStrictEqual(
      getMultiplexerDaemonProcessName(firstDir),
      getMultiplexerDaemonProcessName(secondDir)
    );
  });

  it("[v1 compatibility gate] keeps discovery endpoints and daemon marker stable", function () {
    assert.strictEqual(
      getMultiplexerControlEndpoint(
        { dataDir: "/Users/test/.Debug Router/mux_1" },
        "darwin"
      ),
      "/Users/test/.Debug Router/mux_1/control.sock"
    );
    assert.strictEqual(
      getMultiplexerControlEndpoint(
        { dataDir: "C:\\Users\\tester\\mux" },
        "win32"
      ),
      "\\\\.\\pipe\\C:\\Users\\tester\\mux"
    );
    assert.strictEqual(
      getMultiplexerDaemonProcessName("/Users/test/.Debug Router/mux_1"),
      "Users-test-DebugRouter-mux1-muxDaemon"
    );
    assert.strictEqual(
      getMultiplexerDaemonProcessName(
        "C:\\Users\\tester\\.DebugRouterConnector\\multiplexer"
      ),
      "CUserstesterDebugRouterConnectormultiplexer-muxDaemon"
    );
  });
});
