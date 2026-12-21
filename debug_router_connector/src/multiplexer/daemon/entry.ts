// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

import { defaultLogger } from "../../utils/logger";
import { startMultiplexerDaemonEntry } from "./bootstrap";

startMultiplexerDaemonEntry(process.argv.slice(2)).catch((error) => {
  defaultLogger.error(`Multiplexer daemon failed to start: ${error?.message}`);
  process.exit(1);
});
