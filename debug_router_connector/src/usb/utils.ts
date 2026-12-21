// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

export function packMessage(data: any): Buffer {
  const payload = Buffer.from(JSON.stringify(data), "utf8");
  const header = Buffer.alloc(20);
  header.writeUInt32BE(1, 0);
  header.writeUInt32BE(101, 4);
  header.writeUInt32BE(0, 8);
  header.writeUInt32BE(payload.length + 4, 12);
  header.writeUInt32BE(payload.length, 16);
  return Buffer.concat([header, payload]);
}

export function buildClientId(clientInfo: {
  app: string;
  os: string;
  device: string;
  device_id: string;
  port: string;
}): string {
  const escapedName = escape(clientInfo.app);
  const result = `${escapedName}#${clientInfo.os}#${clientInfo.device}#${clientInfo.device_id}#${clientInfo.port}`;
  return result;
}
