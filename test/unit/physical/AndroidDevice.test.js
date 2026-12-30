// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License, Version 2.0.

const assert = require("assert");
const net = require("net");
const rewire = require("../../../debug_router_connector/node_modules/rewire");
const {
  Adb,
} = require("../../../debug_router_connector/node_modules/@devicefarmer/adbkit");
const {
  getAdbInstance,
} = require("../../../debug_router_connector/dist/cjs/src/utils/adb.validator");

const {
  AndroidDeviceManager,
} = require("../../../debug_router_connector/dist/cjs/src/device/android/AndroidDeviceManager");

describe("Android ADB forward isolation", function () {
  let module, AndroidDevice, servers, sockets, restoreMath;

  beforeEach(() => {
    module = rewire(
      "../../../debug_router_connector/dist/cjs/src/device/android/AndroidDevice"
    );
    AndroidDevice = module.default;
    restoreMath = module.__set__(
      "Math",
      Object.assign(Object.create(Math), { random: () => 0 })
    );
    servers = [];
    sockets = new Set();
  });

  afterEach(async () => {
    restoreMath();
    sockets.forEach((socket) => socket.destroy());
    await Promise.all(
      servers.map((server) => new Promise((resolve) => server.close(resolve)))
    );
  });

  async function listen(handle) {
    const server = net.createServer((socket) => {
      sockets.add(socket);
      socket.on("error", () => {});
      socket.on("close", () => sockets.delete(socket));
      if (handle) handle(socket);
    });
    await new Promise((resolve, reject) => {
      server.once("error", reject);
      server.listen(0, "127.0.0.1", resolve);
    });
    servers.push(server);
    return server.address().port;
  }

  async function fakeAdb(forwards = new Map(), hooks = {}) {
    let collisions = 0;
    const created = [];
    const commands = [];
    let failNextRemove = hooks.failFirstRemove;
    const frame = (value) =>
      Buffer.byteLength(value).toString(16).padStart(4, "0") + value;
    const port = await listen((socket) => {
      let data = Buffer.alloc(0);
      socket.on("data", (chunk) => {
        data = Buffer.concat([data, chunk]);
        if (data.length < 4) return;
        const length = parseInt(data.subarray(0, 4).toString(), 16);
        if (data.length < length + 4) return;
        const command = data.subarray(4, length + 4).toString();
        commands.push(command);
        if (command.endsWith(":list-forward")) {
          const list = [...forwards]
            .map(
              ([local, { serial, remote }]) => `${serial} ${local} ${remote}\n`
            )
            .join("");
          socket.end("OKAY" + frame(list + (hooks.listSuffix || "")));
          return;
        }
        const remove = /^host-serial:(.+):killforward:(tcp:\d+)$/.exec(command);
        if (remove) {
          const [, serial, local] = remove;
          if (forwards.get(local)?.serial !== serial) {
            socket.end("OKAYFAIL" + frame("listener not found"));
          } else if (failNextRemove) {
            failNextRemove = false;
            socket.end("OKAYFAIL" + frame("temporary removal failure"));
          } else {
            forwards.delete(local);
            hooks.onRemoved?.(local);
            socket.end("OKAYOKAY");
          }
          return;
        }
        const match = /^host-serial:(.*):forward:(norebind:)?(tcp:\d+);(tcp:\d+)$/.exec(
          command
        );
        if (!match) {
          socket.end("FAIL" + frame("unexpected command: " + command));
          return;
        }
        const [, serial, norebind, local, remote] = match;
        if (forwards.has(local) && norebind) {
          collisions++;
          socket.end("OKAYFAIL" + frame("cannot rebind existing socket"));
        } else {
          forwards.set(local, { serial, remote });
          created.push(local);
          const reply = () => socket.end("OKAYOKAY");
          if (hooks.onForward) hooks.onForward(reply);
          else reply();
        }
      });
    });
    return {
      adb: Adb.createClient({ host: "127.0.0.1", port }),
      forwards,
      created,
      commands,
      get removals() {
        return commands.filter((command) => command.includes(":killforward:"));
      },
      get collisions() {
        return collisions;
      },
    };
  }

  function device(adb, serial) {
    const value = new AndroidDevice({}, serial, serial, adb);
    value.remotePorts = [8901];
    return value;
  }

  it("does not select an existing IPv4 loopback listener", async () => {
    const occupied = await listen();
    AndroidDevice.localBasePort = occupied - 1;
    const server = await fakeAdb();
    const value = device(server.adb, "cloud");
    await value.forwards();
    assert.strictEqual(value.ports.length, 1);
    assert.notStrictEqual(value.ports[0], occupied);
    assert.strictEqual(server.forwards.has(`tcp:${occupied}`), false);
  });

  it("retries a concurrent port collision without replacing the other device", async () => {
    // Both devices see the same free candidate before ADB creates either forward.
    module.__set__("detect_port_1", {
      default: async (config) => config.port || config,
    });
    const server = await fakeAdb();
    const first = device(server.adb, "redmi");
    const second = device(server.adb, "10.76.222.246:35989");
    await Promise.all([first.forwards(), second.forwards()]);
    assert.strictEqual(server.collisions, 1);
    assert.strictEqual(server.forwards.size, 2);
    assert.notStrictEqual(first.ports[0], second.ports[0]);
    for (const value of [first, second]) {
      assert.deepStrictEqual(server.forwards.get(`tcp:${value.ports[0]}`), {
        serial: value.serial,
        remote: "tcp:8901",
      });
    }
  });

  it("reuses active forwards and recreates only the missing mapping", async () => {
    const server = await fakeAdb();
    const value = device(server.adb, "redmi");
    value.remotePorts = [8901, 8902];
    await Promise.all([value.forwards(), value.forwards()]);
    assert.strictEqual(server.created.length, 2);
    const first = server.created.find(
      (local) => server.forwards.get(local).remote === "tcp:8901"
    );
    const second = server.created.find((local) => local !== first);
    server.forwards.delete(second);
    await value.forwards();
    assert.strictEqual(server.created.length, 3);
    assert.strictEqual(server.forwards.get(first).remote, "tcp:8901");
    assert.strictEqual(
      server.forwards.get(server.created[2]).remote,
      "tcp:8902"
    );
    assert.strictEqual(server.forwards.size, 2);
    assert.strictEqual(server.removals.length, 0);
    await value.disconnect();
    assert.strictEqual(server.forwards.size, 0);
  });

  it("does not republish ports if disconnected during a forward list check", async () => {
    const server = await fakeAdb();
    const value = device(server.adb, "redmi");
    await value.forwards();
    assert.strictEqual(value.ports.length, 1);

    await Promise.all([value.forwards(), value.disconnect()]);
    assert.deepStrictEqual(value.ports, []);
    assert.strictEqual(server.forwards.size, 0);
  });

  it("removes only owned forwards using the configured ADB server and serial", async () => {
    const serial = "10.76.222.246:35989";
    const server = await fakeAdb(
      new Map([
        ["tcp:19501", { serial: "redmi", remote: "tcp:8901" }],
        ["tcp:19502", { serial, remote: "tcp:8901" }],
        ["tcp:19503", { serial, remote: "tcp:9222" }],
      ])
    );
    const others = new Map(server.forwards);
    const value = device(server.adb, serial);
    await value.forwards();
    assert.strictEqual(server.forwards.size, others.size + 1);
    const local = `tcp:${value.ports[0]}`;
    await value.disconnect();
    await value.disconnect();
    assert.deepStrictEqual(server.forwards, others);
    assert.deepStrictEqual(server.removals, [
      `host-serial:${serial}:killforward:${local}`,
    ]);
  });

  it("leaves ports reassigned to another serial or remote alone", async () => {
    const server = await fakeAdb();
    const value = device(server.adb, "redmi");
    value.remotePorts = [8901, 8902];
    await value.forwards();
    const [first, second] = server.created;
    server.forwards.set(first, { serial: "redmi", remote: "tcp:9222" });
    server.forwards.set(second, {
      ...server.forwards.get(second),
      serial: "other",
    });
    await value.disconnect();
    assert.strictEqual(server.removals.length, 0);
    assert.strictEqual(server.forwards.size, 2);
  });

  it("keeps forwards when the ADB list contains a truncated entry", async () => {
    const server = await fakeAdb(new Map(), { listSuffix: "redmi tcp:19504" });
    const value = device(server.adb, "redmi");
    await value.forwards();
    await value.disconnect();
    assert.strictEqual(server.removals.length, 0);
    assert.strictEqual(server.forwards.size, 1);
  });

  it("rechecks ownership before retrying a failed killforward", async () => {
    const server = await fakeAdb(new Map(), { failFirstRemove: true });
    const value = device(server.adb, "redmi");
    await value.forwards();
    const list = `host-serial:${value.serial}:list-forward`;
    const remove = `host-serial:${value.serial}:killforward:tcp:${value.ports[0]}`;
    const before = server.commands.length;
    await value.disconnect();
    assert.deepStrictEqual(server.commands.slice(before), [
      list,
      remove,
      list,
      remove,
    ]);
    assert.strictEqual(server.forwards.size, 0);
  });

  it("releases a forward acknowledged after disconnect started", async () => {
    let signalCreated;
    const created = new Promise((resolve) => {
      signalCreated = resolve;
    });
    const server = await fakeAdb(new Map(), { onForward: signalCreated });
    const value = device(server.adb, "redmi");
    const starting = value.forwards();
    const acknowledge = await created;
    const stopping = value.disconnect();
    acknowledge();
    assert.strictEqual(typeof stopping.then, "function");
    await stopping;
    assert.strictEqual(server.removals.length, 1);
    assert.strictEqual(server.forwards.size, 0);
    await starting;
  });

  for (const lateSuccess of [false, true]) {
    it(`reclaims confirmed forwards before a ${
      lateSuccess ? "late" : "missing"
    } acknowledgement`, async function () {
      this.timeout(2200);
      let pending, removed;
      const secondRequest = new Promise((resolve) => {
        pending = resolve;
      });
      const firstRemoval = new Promise((resolve) => {
        removed = resolve;
      });
      const server = await fakeAdb(new Map(), {
        onForward: (reply) => {
          if (server.created.length === 1) reply();
          else pending(reply);
        },
        onRemoved: removed,
      });
      const value = device(server.adb, "phone");
      value.remotePorts = [8901, 8902, 8903];
      const starting = value.forwards();
      const acknowledge = await secondRequest;
      const stopping = value.disconnect();
      assert.strictEqual(await firstRemoval, server.created[0]);
      if (lateSuccess) acknowledge();
      await Promise.all([starting, stopping]);
      assert.strictEqual(server.created.length, 2);
      // Without an acknowledgement the second binding cannot be claimed.
      assert.deepStrictEqual(
        [...server.forwards.keys()],
        lateSuccess ? [] : [server.created[1]]
      );
      assert.strictEqual(server.removals.length, lateSuccess ? 2 : 1);
      assert.deepStrictEqual(value.ports, []);
    });
  }

  it("releases forwards before returning when another manager registers first", async () => {
    const devices = new Map();
    const manager = new AndroidDeviceManager({ devices }, {});
    const winner = device(null, "phone");
    const server = await fakeAdb(new Map(), {
      onForward: (reply) => {
        devices.set(winner.serial, winner);
        reply();
      },
    });
    server.adb.getDevice = () => ({ getProperties: async () => ({}) });
    await manager.registerDevice(server.adb, { id: winner.serial });
    assert.strictEqual(devices.get(winner.serial), winner);
    assert.ok(server.created.length > 0);
    assert.strictEqual(server.removals.length, server.created.length);
    assert.strictEqual(server.forwards.size, 0);
  });

  it("stops discovery at the first pending forward when the manager closes", async () => {
    const manager = new AndroidDeviceManager({ devices: new Map() }, {});
    let signalCreated;
    const created = new Promise((resolve) => {
      signalCreated = resolve;
    });
    const server = await fakeAdb(new Map(), {
      onForward: (reply) => {
        if (server.created.length === 1) signalCreated(reply);
        else reply();
      },
    });
    server.adb.getDevice = () => ({ getProperties: async () => ({}) });
    const registering = manager.registerDevice(server.adb, { id: "phone" });
    const acknowledge = await created;
    manager.close();
    acknowledge();
    await registering;
    assert.strictEqual(server.created.length, 1);
    assert.strictEqual(server.removals.length, 1);
    assert.strictEqual(server.forwards.size, 0);
  });

  it("reclaims all 19 forwards across repeated watcher starts and disconnects", async () => {
    const server = await fakeAdb();
    for (let round = 1; round <= 3; round++) {
      const value = new AndroidDevice({}, "phone", "phone", server.adb);
      await value.forwards();
      await value.forwards();
      assert.strictEqual(server.created.length, round * 19);
      assert.strictEqual(server.forwards.size, 19);
      await value.disconnect();
      assert.strictEqual(server.removals.length, round * 19);
      assert.strictEqual(server.forwards.size, 0);
    }
  });

  it("cleans up remote SDK forwards without invoking a local adb binary", async () => {
    const serial = "phone";
    const server = await fakeAdb(
      new Map([
        ["tcp:19501", { serial: "other", remote: "tcp:8901" }],
        ["tcp:19502", { serial, remote: "tcp:8901" }],
        ["tcp:19503", { serial, remote: "tcp:9222" }],
      ])
    );
    const client = await getAdbInstance({
      host: "adb.example.org",
      port: server.adb.port,
    });
    // Resolve only this client to the test server, keeping its remote host.
    client.options.family = 4;
    client.options.lookup = (host, options, done) => done(null, "127.0.0.1", 4);
    const value = new AndroidDevice({}, serial, "cloud", client);
    const commands = [];
    value.exeCmd = async (command) => commands.push(command);
    value.remotePorts = [8901];
    await value.forwards();
    assert.strictEqual(server.created.length, 1);
    await value.disconnect();
    assert.strictEqual(server.removals.length, 1);
    assert.deepStrictEqual(commands, []);
    assert.deepStrictEqual(
      [...server.forwards.keys()],
      ["tcp:19501", "tcp:19502", "tcp:19503"]
    );
  });
});
