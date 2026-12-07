// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

import {
  execFileSync,
  spawn as spawnChildProcess,
  SpawnOptions,
} from "child_process";
import findProcess from "find-process";
import fs from "fs";
import { defaultLogger } from "../../utils/logger";
import { FileLock } from "../utils/FileLock";
import { MULTIPLEXER_PROTOCOL_VERSION } from "../protocol/control";
import type { MultiplexerDebugInfo } from "../protocol/debuginfo";
import type { PhysicalConnectorOption } from "../../physical/PhysicalConnector";
import type { ConnectionTraceOptions } from "../../trace/ConnectionTraceRecorder";
import {
  MultiplexerDiscovery,
  MultiplexerDiscoveryValidation,
} from "./MultiplexerDiscovery";
import type { MultiplexerDaemonClient } from "./MultiplexerDaemonClient";

export const DEFAULT_MULTIPLEXER_STARTUP_TIMEOUT = 5000;
export const DEFAULT_MULTIPLEXER_READY_POLL_INTERVAL = 50;
export const DEFAULT_MULTIPLEXER_REPLACEMENT_TIMEOUT = 1000;
const DEFAULT_MULTIPLEXER_SPAWN_LOCK_STALE_BUFFER = 1000;
const MULTIPLEXER_HEALTH_PROBE_RETRY_COUNT = 3;

export type MultiplexerDaemonReplaceReason =
  | "daemon-protocol-older-than-connector"
  | "force-stop";

export type SpawnedDaemonProcess = {
  on(event: "error", listener: (error: Error) => void): void;
  unref(): void;
};

export type MultiplexerDaemonSpawn = (
  command: string,
  args: string[],
  options: SpawnOptions,
) => SpawnedDaemonProcess;

export type MultiplexerDaemonManagerOption = {
  // Required daemon lifecycle dependencies.
  discovery: MultiplexerDiscovery;
  daemonProcessName: string;
  controlEndpoint: string;
  spawnLockPath: string;
  daemonEntry: string;
  multiplexerDaemonIdleTimeout: number;

  // Optional manager tuning with constructor defaults.
  startupTimeout?: number;
  localProtocolVersion?: number;
  enableDebugMode?: boolean;
  readyPollInterval?: number;
  replacementTimeout?: number;

  // Optional daemon startup arguments. Undefined omits the corresponding
  // argument so the daemon or Host can apply its own default behavior.
  debugInfo?: MultiplexerDebugInfo;
  legacyDriverDir?: string;
  enableWebSocket?: boolean;
  connectionTrace?: ConnectionTraceOptions;
  websocketOption?: {
    port?: number;
    roomId?: string;
  };
  physicalConnectorOption?: PhysicalConnectorOption;

  // only used for testing
  spawn?: MultiplexerDaemonSpawn;
  kill?: (pid: number, signal: NodeJS.Signals) => void;
  isProcessAlive?: (pid: number) => boolean;
  sleep?: (duration: number) => Promise<void>;
  now?: () => number;
};

export class MultiplexerDaemonManager {
  readonly discovery: MultiplexerDiscovery;
  readonly daemonProcessName: string;
  readonly controlEndpoint: string;
  readonly spawnLock: FileLock;
  readonly daemonEntry: string;
  readonly startupTimeout: number;
  readonly localProtocolVersion: number;
  readonly debugInfo?: MultiplexerDebugInfo;
  readonly legacyDriverDir?: string;
  readonly multiplexerDaemonIdleTimeout: number;
  readonly enableDebugMode: boolean;
  readonly enableWebSocket?: boolean;
  readonly connectionTrace?: ConnectionTraceOptions;
  readonly websocketOption?: {
    port?: number;
    roomId?: string;
  };
  readonly physicalConnectorOption?: PhysicalConnectorOption;

  private readonly readyPollInterval: number;
  private readonly replacementTimeout: number;
  private readonly spawnLockStaleTimeout: number;
  private readonly spawnProcess: MultiplexerDaemonSpawn;
  private readonly killProcess: (pid: number, signal: NodeJS.Signals) => void;
  private readonly isProcessAlive: (pid: number) => boolean;
  private readonly sleepFor: (duration: number) => Promise<void>;
  private readonly now: () => number;
  private daemonClient?: MultiplexerDaemonClient;

  constructor(option: MultiplexerDaemonManagerOption) {
    this.discovery = option.discovery;
    this.daemonProcessName = option.daemonProcessName;
    this.controlEndpoint = option.controlEndpoint;
    this.spawnLock = new FileLock(option.spawnLockPath);
    this.daemonEntry = option.daemonEntry;
    this.startupTimeout =
      option.startupTimeout ?? DEFAULT_MULTIPLEXER_STARTUP_TIMEOUT;
    this.localProtocolVersion =
      option.localProtocolVersion ?? MULTIPLEXER_PROTOCOL_VERSION;
    this.debugInfo = option.debugInfo;
    this.legacyDriverDir = option.legacyDriverDir;
    this.multiplexerDaemonIdleTimeout = option.multiplexerDaemonIdleTimeout;
    this.enableDebugMode = option.enableDebugMode ?? false;
    this.enableWebSocket = option.enableWebSocket;
    this.connectionTrace = option.connectionTrace;
    this.websocketOption = option.websocketOption;
    this.physicalConnectorOption = option.physicalConnectorOption;
    this.readyPollInterval =
      option.readyPollInterval ?? DEFAULT_MULTIPLEXER_READY_POLL_INTERVAL;
    this.replacementTimeout =
      option.replacementTimeout ?? DEFAULT_MULTIPLEXER_REPLACEMENT_TIMEOUT;
    this.spawnLockStaleTimeout =
      this.startupTimeout +
      this.replacementTimeout +
      DEFAULT_MULTIPLEXER_SPAWN_LOCK_STALE_BUFFER;
    this.spawnProcess = option.spawn ?? spawnChildProcess;
    this.killProcess = option.kill ?? process.kill;
    this.isProcessAlive = option.isProcessAlive ?? isProcessAlive;
    this.sleepFor = option.sleep ?? defaultSleep;
    this.now = option.now ?? Date.now;
  }

  setDaemonClient(daemonClient: MultiplexerDaemonClient): void {
    this.daemonClient = daemonClient;
  }

  async stopDaemonForDebugging(withRespawn: boolean = false): Promise<void> {
    /**
     * For debugging and testing Connector internals only.
     * This is not part of the normal application debugging workflow
     * It is not recommended for external callers.
     *
     * Stops the daemon, optionally restarting it, when enableDebugMode is enabled.
     * With enableDebugMode enabled, ensureDaemon() stops and restarts the daemon instead
     * of reusing an existing instance, allowing Connector developers to load
     * updated daemon code while investigating internal issues.
     */
    while (!this.acquireSpawnLock()) {
      await this.sleepFor(this.readyPollInterval);
    }

    try {
      const validation = await this.probeDaemonHealthWithRetry();
      if (
        validation.status === "usable" ||
        validation.status === "replace-required"
      ) {
        await this.tryGracefullyStopDaemon("force-stop");
      } else {
        await this.forceStopDaemon();
      }
      if (withRespawn) {
        this.spawnDaemon();
        await this.waitUntilReady(this.startupTimeout);
      }
    } finally {
      this.releaseSpawnLock();
    }
  }

  async ensureDaemon(): Promise<boolean> {
    /**
     * Ensures a usable daemon is running by reusing, starting, or replacing it.
     * Returns true when the daemon is ready, or false when the caller should retry.
     * Throws on serious errors that should not be retried.
     */
    if (this.enableDebugMode) {
      await this.stopDaemonForDebugging(true);
      return true;
    }

    try {
      while (true) {
        const validation = await this.probeDaemonHealthWithRetry();
        if (await this.handleDiscoveryResult(validation)) return true;
      }
    } catch (error) {
      if (!isRetryableDaemonError(error)) {
        throw error;
      }
      defaultLogger.warn(
        `Failed to ensure multiplexer daemon; retry later: ${
          asError(error).message
        }`,
      );
      return false;
    }
  }

  private async handleDiscoveryResult(
    validation: MultiplexerDiscoveryValidation,
  ): Promise<boolean> {
    /**
     * Returns false only when tryStartDaemon() fails to acquire spawn.lock.
     * In this case, another Manager is handling daemon startup, so ensureDaemon() retries
     * the health probe to observe its progress.
     */
    if (validation.status === "usable") {
      return true;
    }
    if (validation.status === "replace-required") {
      return this.tryStartDaemon(async () => {
        await this.tryGracefullyStopDaemon(
          "daemon-protocol-older-than-connector",
        );
      });
    }
    if (isOlderDaemonInUse(validation)) {
      throw createOlderDaemonInUseError(validation);
    }
    return this.tryStartDaemon(async () => {
      await this.forceStopDaemon();
    });
  }

  private async tryStartDaemon(
    beforeSpawn: () => void | Promise<void>,
  ): Promise<boolean> {
    if (!this.acquireSpawnLock()) {
      return false;
    }

    try {
      await beforeSpawn();
      this.spawnDaemon();
      await this.waitUntilReady(this.startupTimeout);
      return true;
    } finally {
      this.releaseSpawnLock();
    }
  }

  private spawnDaemon(): void {
    const child = this.spawnProcess(
      process.execPath,
      [this.daemonEntry, ...this.createDaemonEntryArgs()],
      {
        // Set argv0 to daemonProcessName so find-process can identify the daemon later.
        argv0: this.daemonProcessName,
        detached: true,
        // Preserve daemon diagnostics; routine logs use the debug level.
        stdio: ["ignore", "inherit", "inherit"],
        windowsHide: true,
        // Desktop hosts use the Electron executable; run only the daemon as Node.
        env: process.versions.electron
          ? { ...process.env, ELECTRON_RUN_AS_NODE: "1" }
          : undefined,
      },
    );
    child.on("error", (error) => {
      defaultLogger.error(
        `Failed to spawn multiplexer daemon: ${error.message}`,
      );
    });
    child.unref();
  }

  private async waitUntilReady(timeout: number): Promise<void> {
    /**
     * Waits for the daemon to be ready.
     * Resolves when the daemon is ready; throws if readiness fails or times out.
     */
    const startedAt = this.now();
    let lastValidation: MultiplexerDiscoveryValidation | null = null;
    let lastHealthCheckFailure: string | null = null;

    while (this.now() - startedAt <= timeout) {
      const validation = await this.discovery.probeHealth();
      lastValidation = validation;
      if (validation.status === "usable") {
        return;
      }
      if (validation.status === "replace-required") {
        throw createDaemonReplacementRequiredError(validation);
      }
      if (isOlderDaemonInUse(validation)) {
        throw createOlderDaemonInUseError(validation);
      }
      lastHealthCheckFailure = validation.error?.message ?? null;
      await this.sleepFor(this.readyPollInterval);
    }

    throw new RetryableDaemonError(
      `Timed out waiting for multiplexer daemon: ${formatValidation(
        lastValidation,
      )}${
        lastHealthCheckFailure ? `, health-check:${lastHealthCheckFailure}` : ""
      }`,
    );
  }

  private async tryGracefullyStopDaemon(
    reason: MultiplexerDaemonReplaceReason,
  ): Promise<void> {
    const daemonPids = await this.findDaemonProcessIds();
    if (daemonPids.length > 1) {
      await this.forceStopDaemon();
      return;
    }

    const requested = await this.sendDaemonShutdownRpc(reason);
    const daemonPid = daemonPids[0];

    if (daemonPid === undefined) {
      defaultLogger.error(
        `Failed to find multiplexer daemon process during trying graceful shutdown: ${this.daemonProcessName}`,
      );
    } else {
      if (requested) {
        await this.waitUntilProcessExits(daemonPid, this.replacementTimeout);
      }
      if (this.isProcessAlive(daemonPid)) {
        await this.forceStopProcess(daemonPid);
      }
    }
    this.removeDaemonArtifacts();
  }

  private sendDaemonShutdownRpc(
    reason: MultiplexerDaemonReplaceReason,
  ): Promise<boolean> {
    if (!this.daemonClient) {
      return Promise.resolve(false);
    }
    return this.daemonClient.call("shutdownDaemon", { reason }, false).then(
      () => true,
      () => false,
    );
  }

  private async forceStopProcess(pid: number): Promise<void> {
    const sigtermError = this.tryKillProcess(pid, "SIGTERM");
    if ((sigtermError as any)?.code === "ESRCH") {
      return;
    }
    await this.waitUntilProcessExits(pid, this.replacementTimeout);

    let sigkillError: unknown = null;
    if (this.isProcessAlive(pid)) {
      sigkillError = this.tryKillProcess(pid, "SIGKILL");
      if ((sigkillError as any)?.code === "ESRCH") {
        return;
      }
      await this.waitUntilProcessExits(pid, this.replacementTimeout);
    }
    if (!this.isProcessAlive(pid)) {
      return;
    }
    if (sigkillError) {
      throw asError(sigkillError);
    }
    if (sigtermError) {
      throw asError(sigtermError);
    }
    throw new RetryableDaemonError(`Failed to stop multiplexer daemon ${pid}`);
  }

  private async forceStopDaemon(): Promise<void> {
    const daemonPids = await this.findDaemonProcessIds();
    await Promise.all(
      daemonPids
        .filter((daemonPid) => this.isProcessAlive(daemonPid))
        .map((daemonPid) => this.forceStopProcess(daemonPid)),
    );
    this.removeDaemonArtifacts();
  }

  private async findDaemonProcessIds(): Promise<number[]> {
    // use daemonProcessName to find the daemon process.
    let daemonProcessIds: number[];
    if (process.platform === "win32") {
      try {
        const processes = await findProcess(
          "name",
          this.daemonProcessName,
          false,
        );
        daemonProcessIds = processes.map((daemonProcess) => daemonProcess.pid);
      } catch (error) {
        defaultLogger.error(
          `Failed to find multiplexer daemon process ${
            this.daemonProcessName
          }: ${asError(error).message}`,
        );
        daemonProcessIds = [];
      }
    } else {
      try {
        daemonProcessIds = execFileSync(
          "pgrep",
          ["-f", `^${this.daemonProcessName}([[:space:]]|$)`],
          { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] },
        )
          .trim()
          .split(/\s+/)
          .filter(Boolean)
          .map(Number);
      } catch (_error) {
        daemonProcessIds = [];
      }
    }
    if (daemonProcessIds.length > 1) {
      defaultLogger.error(
        `Found multiple multiplexer daemon processes for ${
          this.daemonProcessName
        }: ${daemonProcessIds.join(", ")}`,
      );
    }
    return daemonProcessIds;
  }

  private tryKillProcess(pid: number, signal: NodeJS.Signals): unknown {
    try {
      this.killProcess(pid, signal);
      return null;
    } catch (error) {
      return error;
    }
  }

  private async waitUntilProcessExits(
    pid: number,
    timeout: number,
  ): Promise<boolean> {
    const startedAt = this.now();
    while (this.now() - startedAt <= timeout) {
      if (!this.isProcessAlive(pid)) {
        return true;
      }
      await this.sleepFor(this.readyPollInterval);
    }
    return !this.isProcessAlive(pid);
  }

  private async probeDaemonHealthWithRetry(): Promise<MultiplexerDiscoveryValidation> {
    let validation = await this.discovery.probeHealth();

    for (
      let attempt = 0;
      attempt < MULTIPLEXER_HEALTH_PROBE_RETRY_COUNT &&
      isRetryableHealthProbeResult(validation);
      attempt++
    ) {
      await this.sleepFor(this.readyPollInterval);
      validation = await this.discovery.probeHealth();
    }

    return validation;
  }

  private acquireSpawnLock(): boolean {
    this.spawnLock.cleanupStale(this.spawnLockStaleTimeout, this.now());
    return this.spawnLock.acquire();
  }

  private releaseSpawnLock(): void {
    this.spawnLock.release();
  }

  private removeDaemonArtifacts(): void {
    if (process.platform !== "win32") {
      try {
        fs.rmSync(this.controlEndpoint, { force: true });
      } catch (_error) {
        // A stale Unix socket is best-effort cleanup after its owner is gone.
      }
    }
  }

  private createDaemonEntryArgs(): string[] {
    /**
     * Builds the command-line arguments passed to the daemon entry.
     *
     * Required arguments (always passed):
     * | Argument                          | Description                      |
     * | --------------------------------- | -------------------------------- |
     * | --control-endpoint                | Daemon control IPC endpoint.     |
     * | --protocol-version                | Connector's protocol version.    |
     * | --multiplexer-daemon-idle-timeout | Daemon idle shutdown timeout.    |
     *
     * Optional arguments (passed when configured):
     * | Argument                    | Description                            |
     * | --------------------------- | -------------------------------------- |
     * | --debug-info                | Debug metadata, serialized as JSON.    |
     * | --legacy-driver-dir         | Legacy ownership data directory.       |
     * | --enable-websocket          | Whether to enable WebSocket support.   |
     * | --websocket-port            | WebSocket server port.                 |
     * | --websocket-room-id         | WebSocket room identifier.             |
     * | --connection-trace          | Connection tracing options as JSON.    |
     * | --physical-connector-option | Physical connector options as JSON.    |
     *
     * Optional boolean values are passed even when explicitly set to false.
     */
    const args = [
      "--control-endpoint",
      this.controlEndpoint,
      "--protocol-version",
      String(this.localProtocolVersion),
      "--multiplexer-daemon-idle-timeout",
      String(this.multiplexerDaemonIdleTimeout),
    ];

    if (this.debugInfo) {
      args.push("--debug-info", JSON.stringify(this.debugInfo));
    }
    if (this.legacyDriverDir !== undefined) {
      args.push("--legacy-driver-dir", this.legacyDriverDir);
    }
    if (this.enableWebSocket !== undefined) {
      args.push("--enable-websocket", String(this.enableWebSocket));
    }

    if (this.websocketOption?.port !== undefined) {
      args.push("--websocket-port", String(this.websocketOption.port));
    }

    if (this.websocketOption?.roomId !== undefined) {
      args.push("--websocket-room-id", this.websocketOption.roomId);
    }
    if (this.connectionTrace !== undefined) {
      args.push("--connection-trace", JSON.stringify(this.connectionTrace));
    }
    if (this.physicalConnectorOption !== undefined) {
      args.push(
        "--physical-connector-option",
        JSON.stringify(this.physicalConnectorOption),
      );
    }
    return args;
  }
}

function defaultSleep(duration: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, duration));
}

function isProcessAlive(pid: number): boolean {
  if (!Number.isInteger(pid) || pid <= 0) {
    return false;
  }
  try {
    process.kill(pid, 0);
    return true;
  } catch (error: any) {
    return error?.code === "EPERM";
  }
}

function formatValidation(
  validation: MultiplexerDiscoveryValidation | null,
): string {
  if (!validation) {
    return "no health result";
  }
  return `${validation.status}/${validation.reason}`;
}

function isRetryableHealthProbeResult(
  validation: MultiplexerDiscoveryValidation,
): boolean {
  return (
    validation.status === "unusable" &&
    (validation.reason === "unreachable" ||
      validation.reason === "timeout" ||
      validation.reason === "invalid-frame" ||
      validation.reason === "invalid-response")
  );
}

function isOlderDaemonInUse(
  validation: MultiplexerDiscoveryValidation,
): validation is Extract<
  MultiplexerDiscoveryValidation,
  {
    status: "unusable";
    reason: "daemon-upgrade-blocked-by-active-connections";
  }
> {
  return (
    validation.status === "unusable" &&
    validation.reason === "daemon-upgrade-blocked-by-active-connections"
  );
}

function createOlderDaemonInUseError(
  validation: Extract<
    MultiplexerDiscoveryValidation,
    {
      status: "unusable";
      reason: "daemon-upgrade-blocked-by-active-connections";
    }
  >,
): Error {
  return new Error(
    `Multiplexer daemon protocol ${validation.daemonProtocolVersion} is older ` +
      `than current connector protocol ${validation.connectorProtocolVersion}, ` +
      `but the daemon is still in use by a connector or WebSocket frontend. ` +
      `Quit all older Connector processes and close any connected WebSocket frontends, then restart this Connector to resolve the issue.`,
  );
}

function createDaemonReplacementRequiredError(
  validation: Extract<
    MultiplexerDiscoveryValidation,
    { status: "replace-required" }
  >,
): Error {
  return new Error(
    `Multiplexer daemon protocol ${validation.daemonProtocolVersion} is older ` +
      `than current connector protocol ${validation.connectorProtocolVersion}`,
  );
}

function asError(error: unknown): Error {
  return error instanceof Error ? error : new Error(String(error));
}

class RetryableDaemonError extends Error {}

const RETRYABLE_SYSTEM_ERROR_CODES = new Set([
  "EAGAIN",
  "EBUSY",
  "EINTR",
  "EMFILE",
  "ENFILE",
  "ENOBUFS",
  "ENOMEM",
]);

function isRetryableDaemonError(error: unknown): boolean {
  const code = (error as NodeJS.ErrnoException | undefined)?.code;
  return (
    error instanceof RetryableDaemonError ||
    RETRYABLE_SYSTEM_ERROR_CODES.has(code ?? "")
  );
}
