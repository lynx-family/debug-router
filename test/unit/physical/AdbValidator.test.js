// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License, Version 2.0.

const assert = require("assert");
const net = require("net");
const root = "../../../debug_router_connector";
const {
  AdbValidator,
  getAdbInstance,
} = require(`${root}/dist/cjs/src/utils/adb.validator`);
const {
  AdbHealthGuard,
} = require(`${root}/dist/cjs/src/device/android/AdbHealthGuard`);
const AdbConnection = require(`${root}/node_modules/@devicefarmer/adbkit/dist/src/adb/connection`)
  .default;

describe("ADB server startup", function () {
  const { validate, fix } = AdbValidator.prototype;
  const { startServer } = AdbConnection.prototype;
  const { connect } = net;
  let actions;

  beforeEach(() => {
    actions = [];
    AdbValidator.prototype.validate = async () => {
      actions.push("validate");
      return true;
    };
    AdbValidator.prototype.fix = async () => actions.push("install");
    AdbConnection.prototype.startServer = function () {
      actions.push("start");
      throw new Error("local start attempted");
    };
    // Exercise adbkit's real ECONNREFUSED handling without opening a socket.
    net.connect = () => {
      const socket = new net.Socket();
      const error = new Error("refused");
      error.code = "ECONNREFUSED";
      process.nextTick(() => socket.destroy(error));
      return socket;
    };
  });

  afterEach(() => {
    Object.assign(AdbValidator.prototype, { validate, fix });
    AdbConnection.prototype.startServer = startServer;
    net.connect = connect;
  });

  it("skips local ADB setup for remote IPs and hostnames", async () => {
    for (const host of [
      "192.0.2.1",
      "2001:db8::1",
      "127.example.org",
      "localhost.example.org",
    ]) {
      const client = await getAdbInstance({ host });
      assert.strictEqual(client.host, host);
      assert.strictEqual(client.port, 5037);
    }
    assert.deepStrictEqual(actions, []);
  });

  it("never starts local ADB on refused remote connections or retries", async () => {
    const client = await getAdbInstance({
      host: "adb.example.org",
      port: 5038,
    });
    assert.strictEqual(client.port, 5038);
    for (let i = 0; i < 2; i++) {
      await assert.rejects(client.trackDevices(), (error) => {
        assert.ok(error instanceof Error);
        assert.strictEqual(error.code, "ECONNREFUSED");
        assert.strictEqual(
          error.message,
          "ADB connection refused at adb.example.org:5038"
        );
        return true;
      });
    }
    assert.deepStrictEqual(actions, []);
  });

  it("does not start local ADB from a failed remote health probe", async () => {
    const client = await getAdbInstance({ host: "192.0.2.1" });
    const guard = new AdbHealthGuard(client, "phone");
    try {
      assert.strictEqual(await guard.check(8901), "pause");
      assert.deepStrictEqual(actions, []);
    } finally {
      guard.close();
    }
  });

  it("keeps validation and startup for default and loopback servers", async () => {
    for (const options of [
      undefined,
      { port: 5038 },
      { host: "LOCALHOST" },
      { host: "localhost." },
      { host: "127.0.0.2" },
      { host: "::1" },
    ]) {
      actions = [];
      const client = await getAdbInstance(options);
      assert.strictEqual(client.host, options?.host ?? "127.0.0.1");
      assert.strictEqual(client.port, options?.port ?? 5037);
      await assert.rejects(client.trackDevices(), /local start attempted/);
      assert.deepStrictEqual(actions, ["validate", "start"]);
    }
  });
});

describe("macOS ADB installation", function () {
  const fs = require("fs").promises;
  const { tmpdir } = require("os");
  const { join } = require("path");
  const rewire = require(`${root}/node_modules/rewire`);
  const originalHome = process.env.HOME;
  let home, dir, validator;

  beforeEach(async () => {
    home = await fs.mkdtemp(join(tmpdir(), "adb install "));
    dir = join(home, ".DebugRouterConnector");
    validator = rewire(`${root}/dist/cjs/src/utils/adb.validator`);
    process.env.HOME = home;
  });

  afterEach(async () => {
    if (originalHome === undefined) delete process.env.HOME;
    else process.env.HOME = originalHome;
    await fs.rm(home, { recursive: true, force: true });
  });

  it("installs only the adb executable and cleans up the archive", async () => {
    const tmpDir = join(dir, "platform-tools");
    await fs.mkdir(tmpDir, { recursive: true });
    await fs.writeFile(join(tmpDir, "fastboot"), "keep");
    validator.__set__("exeCmd", async (cmd, ...args) => {
      if (cmd === "/usr/bin/curl") {
        return fs.writeFile(args[args.indexOf("-o") + 1], "zip");
      }
      assert.strictEqual(cmd, "/usr/bin/unzip");
      assert.strictEqual(await fs.readFile(args[1], "utf8"), "zip");
      assert.ok(args.includes("platform-tools/adb"));
      assert.strictEqual(args[args.indexOf("-d") + 1], tmpDir);
      await fs.writeFile(join(tmpDir, "adb"), "new");
    });
    assert.strictEqual(await new validator.AdbValidator().fix(), true);
    assert.deepStrictEqual((await fs.readdir(dir)).sort(), [
      "adb-tool",
      "platform-tools",
    ]);
    assert.deepStrictEqual(await fs.readdir(tmpDir), ["fastboot"]);
    assert.strictEqual(
      await fs.readFile(join(dir, "adb-tool", "adb"), "utf8"),
      "new"
    );
  });

  for (const tool of ["curl", "unzip"]) {
    it(`preserves an existing adb and cleans up if ${tool} fails`, async () => {
      const bin = join(dir, "adb-tool", "adb");
      await fs.mkdir(join(dir, "adb-tool"), { recursive: true });
      await fs.writeFile(bin, "old");
      let lastCommand;
      validator.__set__("exeCmd", async (cmd) => {
        lastCommand = cmd;
        if (cmd === "/usr/bin/curl") {
          await fs.writeFile(join(dir, "platform-tools.zip"), "partial");
        }
        if (cmd === `/usr/bin/${tool}`) throw new Error("failed");
      });
      assert.strictEqual(await new validator.AdbValidator().fix(), false);
      assert.strictEqual(lastCommand, `/usr/bin/${tool}`);
      assert.deepStrictEqual(await fs.readdir(dir), ["adb-tool"]);
      assert.strictEqual(await fs.readFile(bin, "utf8"), "old");
    });
  }
});
