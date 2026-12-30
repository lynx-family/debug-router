// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

import { isIPv4, Socket } from "net";
import { Client, ClientOptions } from "@devicefarmer/adbkit";
import AdbConnection from "@devicefarmer/adbkit/dist/src/adb/connection";
import Protocol from "@devicefarmer/adbkit/dist/src/adb/protocol";

export function isLocalAdbHost(host = "127.0.0.1"): boolean {
  return (
    /^localhost\.?$/i.test(host) ||
    host === "::1" ||
    (host.startsWith("127.") && isIPv4(host))
  );
}

class RemoteAdbConnection extends AdbConnection {
  // adbkit calls startServer on ECONNREFUSED even when the host is remote.
  startServer(): never {
    const { host, port } = this.options;
    const error: NodeJS.ErrnoException = new Error(
      `ADB connection refused at ${host}:${port}`,
    );
    error.code = "ECONNREFUSED";
    throw error;
  }
}

export function createAdbConnection(options: ClientOptions): AdbConnection {
  return isLocalAdbHost(options.host)
    ? new AdbConnection(options)
    : new RemoteAdbConnection(options);
}

export class RemoteAdbClient extends Client {
  connection(): ReturnType<Client["connection"]> {
    const connection = new RemoteAdbConnection(this.options);
    connection.on("error", (error) => this.emit("error", error));
    return connection.connect();
  }

  // adbkit has no equivalent of "adb forward --remove".
  removeForward(serial: string, local: string): Promise<void> {
    return withAdbConnection(
      () => this.connection(),
      (connection) => removeAdbForward(connection, serial, local),
    );
  }
}

export async function removeAdbForward(
  connection: AdbConnection,
  serial: string,
  local: string,
): Promise<void> {
  connection.write(
    Protocol.encodeData(`host-serial:${serial}:killforward:${local}`),
  );
  // The server acknowledges the transport and the removal separately.
  for (let i = 0; i < 2; i++) {
    const reply = await connection.parser.readAscii(4);
    if (reply === Protocol.FAIL) return connection.parser.readError();
    if (reply !== Protocol.OKAY) {
      return connection.parser.unexpected(reply, "OKAY or FAIL");
    }
  }
}

export async function disposeAdbConnection(
  connection: AdbConnection,
): Promise<void> {
  const socket = connection.getSocket() as Socket | undefined;
  if (!socket || socket.destroyed) {
    return;
  }

  await new Promise<void>((resolve) => {
    socket.once("close", resolve);
    socket.destroy();
  });
}

export async function withAdbConnection<T>(
  connect: () => PromiseLike<AdbConnection>,
  execute: (connection: AdbConnection) => T | PromiseLike<T>,
): Promise<T> {
  const connection = await connect();
  try {
    return await execute(connection);
  } finally {
    await disposeAdbConnection(connection);
  }
}
