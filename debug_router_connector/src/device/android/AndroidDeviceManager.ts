// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// @ts-ignore
import { Client as ADBClient, Device } from "@devicefarmer/adbkit";
import { PhysicalConnector } from "../../physical";
import { DeviceManager } from "../DeviceManager";
import AndroidDevice from "./AndroidDevice";
import { defaultLogger } from "../../utils/logger";
import { getDriverReportService } from "../../report/interface/DriverReportService";
import { WatchStatus } from "../WatchStatus";
import { getAdbInstance } from "../../utils/adb.validator";

type Discovery = { device?: AndroidDevice };

export class AndroidDeviceManager extends DeviceManager {
  get host(): string {
    // Match the default host in getAdbInstance (src/utils/adb.validator.ts).
    return this.adbOptions?.host ?? "127.0.0.1";
  }

  get port(): number {
    // Match the default port in getAdbInstance (src/utils/adb.validator.ts).
    return this.adbOptions?.port ?? 5037;
  }

  private currentWatchStatus: WatchStatus = WatchStatus.StopWatching;
  private retryCount: number = 0;
  private readonly discoveries = new Map<string, Discovery>();
  private tracker: any = null;
  private readonly adbOptions: any;
  private adbClient: ADBClient | null = null;
  constructor(driver: PhysicalConnector, options: any) {
    super(driver);
    this.adbOptions = options;
  }

  private createDevice(
    adbClient: ADBClient,
    device: Device,
    discovery: Discovery,
  ): Promise<AndroidDevice | undefined> {
    return new Promise(async (resolve, reject) => {
      try {
        const deviceClient = adbClient.getDevice(device.id);
        const props = await deviceClient.getProperties();
        if (this.closed || this.discoveries.get(device.id) !== discovery) {
          resolve(undefined);
          return;
        }
        const name = props["ro.product.model"];
        defaultLogger.debug("createDevice: device name is " + name);
        const androidLikeDevice = new AndroidDevice(
          this.driver,
          device.id,
          name,
          adbClient,
          this.adbOptions?.host ?? "127.0.0.1",
        );
        discovery.device = androidLikeDevice;
        try {
          await androidLikeDevice.forwards();
        } catch (error) {
          await androidLikeDevice.disconnect();
          throw error;
        }
        resolve(androidLikeDevice);
      } catch (e: any) {
        const msg = "create device error:" + e?.message;
        defaultLogger.warn(msg);
        getDriverReportService()?.report("android_connect_warn", null, {
          msg: msg,
          stage: "device",
        });
        const message = `${e.message ?? e}`;
        const isAuthorizationError = message.includes("device unauthorized");
        if (isAuthorizationError) {
          defaultLogger.debug("device unauthorized");
        }
        resolve(undefined); // not ready yet, we will find it in the next tick
      }
    });
  }

  private reWatchAndroidDevices() {
    this.retryCount++;
    this.scheduleWatchRetry(() => {
      void this.watchDevices(true);
    });
  }

  private cancelDiscovery(id: string) {
    const discovery = this.discoveries.get(id);
    this.discoveries.delete(id);
    // Stop issuing new forwards immediately. The tracked registerDevice task
    // awaits this same disconnect promise after the in-flight request settles.
    void discovery?.device?.disconnect();
  }

  private cancelDiscoveries() {
    for (const id of this.discoveries.keys()) this.cancelDiscovery(id);
  }

  private unregisterAllAndroidDevice() {
    this.cancelDiscoveries();
    this.unregisterManagedDevices();
  }

  protected stopWatching(): void {
    this.cancelDiscoveries();
    this.currentWatchStatus = WatchStatus.StopWatching;
    this.tracker?.end();
    this.tracker = null;
  }

  async watchDevices(killAdb: boolean = false) {
    if (this.closed) return;
    if (!this.adbClient) {
      this.adbClient = await getAdbInstance(this.adbOptions);
      if (!this.adbClient) {
        defaultLogger.debug("getAdbInstance error");
        getDriverReportService()?.report("android_connect_error", null, {
          msg: "getAdbInstance error",
          stage: "device",
          detail: "getAdbInstance",
        });
        return;
      }
    }
    if (this.closed) return;
    if (this.currentWatchStatus !== WatchStatus.StopWatching) {
      return;
    }
    this.currentWatchStatus = WatchStatus.PrepareToWatch;

    if (killAdb && this.retryCount > 3) {
      try {
        await this.adbClient.kill();
      } catch (e: any) {
        defaultLogger.debug(e?.message ?? "kill adb: unknown error");
        getDriverReportService()?.report("android_watch_device_error", null, {
          msg: "adbClient kill error",
        });
      }
      this.retryCount = 0;
    }

    if (this.closed) return;
    this.tracker?.end();
    this.tracker = null;
    try {
      this.adbClient
        .trackDevices()

        // @ts-ignore
        .then((tracker) => {
          if (this.closed) {
            tracker.on("error", () => {});
            tracker.end();
            return;
          }
          this.tracker = tracker;
          tracker.on("error", async (err: Error) => {
            if (this.closed) return;
            this.currentWatchStatus = WatchStatus.StopWatching;
            const msg = "tracker error:" + err?.message;
            getDriverReportService()?.report("android_connect_error", null, {
              msg: msg,
              stage: "device",
              detail: "track_on_error",
            });
            defaultLogger.debug(msg);
            this.unregisterAllAndroidDevice();
            this.reWatchAndroidDevices();
          });

          tracker.on("add", async (device: Device) => {
            if (this.closed) return;
            this.currentWatchStatus = WatchStatus.Watching;
            this.retryCount = 0;
            defaultLogger.debug("tracker add:" + JSON.stringify(device));
            getDriverReportService()?.report("add_android_device", null, {
              device_type: device.type,
              serial: device.id,
            });
            if (device.type === "device") {
              if (!this.driver.devices.has(device.id)) {
                this.driver.traceRecorder?.recordDevicePlug(device.id, {
                  os: "Android",
                  event: "add",
                  deviceType: device.type,
                });
              }
              this.driver.trackDeviceTask(
                this.registerDevice(this.adbClient as ADBClient, device),
              );
            }
          });

          tracker.on("change", async (device: Device) => {
            if (this.closed) return;
            this.currentWatchStatus = WatchStatus.Watching;
            this.retryCount = 0;
            defaultLogger.debug("tracker change:" + JSON.stringify(device));
            getDriverReportService()?.report("change_android_device", null, {
              device_type: device.type,
              serial: device.id,
            });
            if (device.type === "device") {
              if (!this.driver.devices.has(device.id)) {
                this.driver.traceRecorder?.recordDevicePlug(device.id, {
                  os: "Android",
                  event: "change",
                  deviceType: device.type,
                });
              }
              this.driver.trackDeviceTask(
                this.registerDevice(this.adbClient as ADBClient, device),
              );
            } else {
              this.cancelDiscovery(device.id);
              if (this.driver.devices.has(device.id)) {
                this.driver.traceRecorder?.recordDeviceUnplug(device.id, {
                  os: "Android",
                  event: "change",
                  deviceType: device.type,
                });
                this.unregisterManagedDevice(device.id);
              }
            }
          });

          tracker.on("remove", (device: Device) => {
            if (this.closed) return;
            this.currentWatchStatus = WatchStatus.Watching;
            this.retryCount = 0;
            defaultLogger.debug("tracker remove:" + JSON.stringify(device));
            getDriverReportService()?.report("rm_android_device", null, {
              device_type: device.type,
              serial: device.id,
            });
            this.cancelDiscovery(device.id);
            if (this.driver.devices.has(device.id)) {
              this.driver.traceRecorder?.recordDeviceUnplug(device.id, {
                os: "Android",
                event: "remove",
                deviceType: device.type,
              });
              this.unregisterManagedDevice(device.id);
            }
          });
        })
        .catch(async (err: any) => {
          if (this.closed) return;
          this.currentWatchStatus = WatchStatus.StopWatching;
          const msg = "trackDevices catch:" + err?.message;
          getDriverReportService()?.report("android_connect_error", null, {
            msg: msg,
            stage: "device",
            detail: "trackDevices_catch",
          });
          defaultLogger.debug(msg);
          this.unregisterAllAndroidDevice();
          this.reWatchAndroidDevices();
        });
    } catch (e: any) {
      // TODO ineffectively branch
      this.currentWatchStatus = WatchStatus.StopWatching;
      const msg = "watchAndroidDevices error:" + e?.message;
      defaultLogger.debug(msg);
      getDriverReportService()?.report("android_connect_error", null, {
        msg: msg,
        stage: "device",
        detail: "watchAndroidDevices_catch",
      });
      this.unregisterAllAndroidDevice();
      this.reWatchAndroidDevices();
    }
  }

  private async registerDevice(adbClient: ADBClient, deviceData: Device) {
    defaultLogger.debug(
      "start to create android device:" + JSON.stringify(deviceData),
    );
    // A remove and a new add can both arrive while the old device is
    // creating forwards. Never publish the obsolete discovery.
    const id = deviceData.id;
    if (this.discoveries.has(id) || this.driver.devices.has(id)) return;
    const discovery: Discovery = {};
    this.discoveries.set(id, discovery);
    const androidDevice = await this.createDevice(
      adbClient,
      deviceData,
      discovery,
    );
    const current = this.discoveries.get(id) === discovery;
    if (current) this.discoveries.delete(id);
    if (!androidDevice) {
      defaultLogger.debug("androidDevice create failed");
      getDriverReportService()?.report("android_register_device_error", null, {
        msg: "androidDevice does not exist",
      });
      return;
    }
    // A rejected discovery may already own ADB forwards.
    if (!current || !this.tryRegisterManagedDevice(androidDevice)) {
      await androidDevice.disconnect();
    }
  }
}
