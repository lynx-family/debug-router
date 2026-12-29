// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// @ts-ignore
import { Adb, Client as ADBClient, Forward } from "@devicefarmer/adbkit";
import type { Socket } from "net";
import { BaseDevice } from "../BaseDevice";
import { PhysicalConnector } from "../../physical";
import { defaultLogger } from "../../utils/logger";
import detectPort from "detect-port";
import type AdbConnection from "@devicefarmer/adbkit/dist/src/adb/connection";
import { getDriverReportService } from "../../report/interface/DriverReportService";
import { DeviceOS } from "../../utils/type";
import ForwardCommand from "@devicefarmer/adbkit/dist/src/adb/command/host-serial/forward";
import ListForwardsCommand from "@devicefarmer/adbkit/dist/src/adb/command/host-serial/listforwards";
import {
  removeAdbForward,
  withAdbConnection,
} from "../../utils/adb.connection";
import { AdbHealthGuard } from "./AdbHealthGuard";

export default class AndroidDevice extends BaseDevice {
  private adb: ADBClient;
  private static readonly localBasePort: number = 10000;
  private readonly healthGuard: AdbHealthGuard;
  private readonly forwardedPorts = new Map<number, number>();

  private forwarding?: Promise<void>;
  private forwardSocket?: Socket;
  private releasing?: Promise<void>;

  get ports() {
    return this.port;
  }

  constructor(
    driver: PhysicalConnector,
    serial: string,
    title: string,
    adb: ADBClient,
    private readonly host: string = "127.0.0.1",
  ) {
    super(driver, {
      serial: serial,
      os: DeviceOS.Android,
      title,
    });
    this.adb = adb;
    this.healthGuard = new AdbHealthGuard(adb, serial, (error) => {
      this.driver.emit("connector-error", error);
    });
  }

  getHost(): string {
    return this.host;
  }

  async forwards() {
    if (!this.connected) return;
    if (!this.forwarding) {
      this.forwarding = this.forward(this.remotePorts).finally(() => {
        this.forwarding = undefined;
      });
    }
    await this.forwarding;
  }

  async checkClientPort(port: number): Promise<"ready" | "skip" | "pause"> {
    if (!this.connected) return "pause";
    const remotePort = this.forwardedPorts.get(port);
    if (remotePort === undefined) return "skip";
    const result = await this.healthGuard.check(remotePort);
    return this.connected && this.forwardedPorts.get(port) === remotePort
      ? result
      : "pause";
  }

  disconnect(): Promise<void> {
    if (this.releasing) return this.releasing;
    this.healthGuard.close();
    super.disconnect();
    this.port = [];
    // Release confirmed ports immediately. Only an already sent creation can
    // still add a binding. Give its reply a grace period during shutdown.
    this.forwardSocket?.setTimeout(1000);
    this.releasing = Promise.all([
      this.releaseForwards(this.forwardedPorts),
      this.forwardSocket ? this.forwarding : undefined,
    ]).then(() => undefined);
    return this.releasing;
  }

  private async releaseForwards(ports: Map<number, number>): Promise<void> {
    try {
      await this.releaseBatch(ports);
    } catch (error) {
      const msg = error instanceof Error ? error.message : String(error);
      defaultLogger.debug("Failed to release Android forwards: " + msg);
      getDriverReportService()?.report("android_device_forward_error", null, {
        msg: "remove forward failed",
        error: msg,
      });
    }
  }

  private async forward(remotePorts: number[]) {
    // Discovery and watcher startup can both prepare the same physical device.
    // Retain only our own bindings that still point at the original target.
    if (this.forwardedPorts.size) await this.reconcileForwards();
    if (!this.connected) return;
    const existing = new Set(this.forwardedPorts.values());
    this.port = Array.from(this.forwardedPorts.keys());
    // randomBase <=19 && randomBase>=0
    const randomBase = Math.floor(Math.random() * 20);
    for (let i = 0; i < remotePorts.length; i++) {
      if (!this.connected) return;
      const remotePort = remotePorts[i];
      if (existing.has(remotePort)) continue;
      defaultLogger.debug("start forward:" + remotePort);
      let tryCount = 0;
      while (this.connected && tryCount < 5) {
        // find a available hostport
        let hostport =
          AndroidDevice.localBasePort +
          randomBase * 500 +
          i * 100 +
          tryCount * 10;
        do {
          hostport++;
          hostport = await detectPort({
            port: hostport,
            hostname: "127.0.0.1",
          });
          defaultLogger.debug("adb try hostport:" + hostport);
        } while (this.port.indexOf(hostport) != -1);
        if (!this.connected) return;
        try {
          const result = await withAdbConnection(
            () => this.adb.connection(),
            (connection) => {
              if (!this.connected) return false;
              this.forwardSocket = connection.getSocket() as Socket;
              return new ForwardCommand(connection).execute(
                this.serial,
                // Keep ADB's atomic check even after detecting a free port.
                `norebind:tcp:${hostport}`,
                `tcp:${remotePort}`,
              );
            },
          );
          if (result) {
            defaultLogger.debug(
              "adb forward success:" + remotePort + " hostport:" + hostport,
            );
            if (!this.connected) {
              // Keep a late acknowledgement separate from the batch being removed.
              await this.releaseForwards(new Map([[hostport, remotePort]]));
              return;
            }
            this.port.push(hostport);
            this.forwardedPorts.set(hostport, remotePort);
            break;
          } else {
            tryCount++;
          }
        } catch (e: any) {
          if (!this.connected) {
            defaultLogger.debug(
              `ADB forward result unknown for tcp:${hostport}: ${e}`,
            );
            return;
          }
          defaultLogger.debug(
            "forward failed:" +
              remotePort +
              " e:" +
              e?.message +
              " tryCount:" +
              tryCount +
              " hostport:" +
              hostport,
          );
          getDriverReportService()?.report("android_connect_error", null, {
            msg: "forward failed:" + e?.message,
            stage: "forward",
          });
          tryCount++;
        } finally {
          this.forwardSocket = undefined;
        }
      }

      if (tryCount >= 5) {
        defaultLogger.debug("forward failed:" + remotePort);
      }
    }
    defaultLogger.debug("adb forward result:" + JSON.stringify(this.port));
  }

  private withForwardConnection<T>(
    execute: (connection: AdbConnection) => PromiseLike<T>,
  ): Promise<T> {
    return withAdbConnection(
      () => this.adb.connection(),
      (connection) => {
        const socket = connection.getSocket() as Socket;
        socket.setTimeout(1000, () => socket.destroy());
        return execute(connection);
      },
    );
  }

  private async reconcileForwards(ports = this.forwardedPorts): Promise<void> {
    const forwards = await this.withForwardConnection<Forward[]>((connection) =>
      new ListForwardsCommand(connection).execute(this.serial),
    );
    const current = new Map<string, string>();
    for (const { serial, local, remote } of forwards) {
      if (!serial || !local || !remote) {
        throw new Error("Incomplete ADB forward list");
      }
      if (serial === this.serial) current.set(local, remote);
    }
    for (const [local, remote] of ports) {
      if (current.get(`tcp:${local}`) !== `tcp:${remote}`) {
        ports.delete(local);
      }
    }
  }

  private async releaseBatch(ports: Map<number, number>): Promise<void> {
    // Each device owns only its successful norebind mappings. If a removal
    // fails, recheck the current target before retrying it once.
    let failure: unknown;
    for (let attempt = 0; attempt < 2 && ports.size; attempt++) {
      try {
        await this.reconcileForwards(ports);
        await Promise.all(
          Array.from(ports.keys(), async (local) => {
            try {
              await this.removeForward(local);
              ports.delete(local);
            } catch (error) {
              failure = error;
            }
          }),
        );
      } catch (error) {
        failure = error;
      }
    }
    if (ports.size) {
      // A lost acknowledgement or a USB unplug may already have removed it.
      await this.reconcileForwards(ports);
      if (ports.size) throw failure;
    }
  }

  private removeForward(local: number): Promise<void> {
    return this.withForwardConnection((connection) =>
      removeAdbForward(connection, this.serial, `tcp:${local}`),
    );
  }

  async executeShell(command: string): Promise<string> {
    const device = this.adb.getDevice(this.serial);
    if (!device) {
      return "";
    }

    return await device
      .shell(command)
      .then(Adb.util.readAll)
      .then((output: Buffer) => output.toString().trim());
  }
}
