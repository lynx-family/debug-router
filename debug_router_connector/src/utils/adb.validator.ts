// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

import child_process, { ExecException } from "child_process";
import { dirname, join } from "path";
import { defaultLogger } from "./logger";
import adb from "@devicefarmer/adbkit";
import { isLocalAdbHost, RemoteAdbClient } from "./adb.connection";
import fs from "fs";

let adbPath: string | null = null;

export async function getAdbInstance(adbOption: any) {
  const host = adbOption?.host ?? "127.0.0.1";
  const port = adbOption?.port ?? 5037;

  if (!isLocalAdbHost(host)) {
    return new RemoteAdbClient({ host, port });
  }

  const validator = new AdbValidator();
  const isValid = await validator.validate();
  if (isValid) {
    defaultLogger.debug("You already have an adb tool");
  } else if (process.platform === "darwin") {
    validator.fix();
  } else {
    defaultLogger.debug(
      "Linux and Win are not supported yet, we'll support them later.",
    );
  }

  const adbClient =
    adbPath === null
      ? adb.createClient({
          host,
          port,
        })
      : adb.createClient({
          host,
          port,
          bin:
            process.platform !== "win32"
              ? join(adbPath!, "adb")
              : join(adbPath!, "adb.exe"),
        });
  return adbClient;
}

export function getAdbToolPath() {
  if (process.platform === "darwin") {
    return join(process.env["HOME"]!, ".DebugRouterConnector/adb-tool");
  }
  return null;
}

async function exeCmd(cmd: string, ...args: string[]) {
  return new Promise<string>((resolve, reject) => {
    child_process.execFile(
      cmd,
      args,
      (error: ExecException | null, stdout: string, stderr: string) => {
        if (error == null) {
          resolve(stdout);
        } else {
          reject(new Error(`Command "${cmd}" failed with error: ${stderr}`));
        }
      },
    );
  });
}

export class AdbValidator {
  public async validate(): Promise<boolean> {
    try {
      const stdout = await exeCmd("adb", "--version");
      defaultLogger.debug("adb tool info :" + stdout);
      return true;
    } catch (error) {
      const message = (error as Error).message;
      defaultLogger.debug(message);
    }

    const homeDir = process.env["HOME"];
    const adb_tool_path = `${homeDir}/.DebugRouterConnector/adb-tool/adb`;
    if (fs.existsSync(dirname(adb_tool_path))) {
      defaultLogger.debug(adb_tool_path);
      try {
        const stdout = await exeCmd(adb_tool_path, "--version");
        defaultLogger.debug("adb tool info :" + stdout);
        adbPath = `${homeDir}/.DebugRouterConnector/adb-tool/`;
        return true;
      } catch (error) {
        const message = (error as Error).message;
        defaultLogger.debug(message);
      }
    }
    return false;
  }

  public async fix(): Promise<boolean> {
    try {
      await this.tryInstallAdbTool();
      return true;
    } catch (err: any) {
      defaultLogger.debug(err);
    }
    return false;
  }

  private async tryInstallAdbTool(): Promise<void> {
    const adbAddress =
      "https://dl.google.com/android/repository/platform-tools-latest-darwin.zip";

    const homeDir = process.env["HOME"];
    const path = `${homeDir}/.DebugRouterConnector/platform-tools.zip`;
    const tmpDir = join(dirname(path), "platform-tools");
    adbPath = join(dirname(path), "adb-tool");

    // only adb tool does not exist or adb tool broken will run this installation code
    await fs.promises.mkdir(adbPath, { recursive: true });
    try {
      await exeCmd(
        "/usr/bin/curl",
        "-q",
        "-fsSL",
        "--proto",
        "=https",
        "-o",
        path,
        adbAddress,
      );

      // Extract only adb with the system unzip command.
      await exeCmd(
        "/usr/bin/unzip",
        "-qjo",
        path,
        "platform-tools/adb",
        "-d",
        tmpDir,
      );
      const bin = join(adbPath, "adb");
      await fs.promises.rename(join(tmpDir, "adb"), bin);
      await fs.promises.chmod(bin, 0o777);
    } finally {
      await fs.promises.rm(path, { force: true });
    }
    defaultLogger.debug("ADB tool installed successfully!");
  }
}
