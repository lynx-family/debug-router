// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// The facade resolves its directory synchronously during construction.
module.exports = function createTestConnector(Connector, dataDir, options) {
  const previous = process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR;
  try {
    process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR = dataDir;
    return new Connector(options);
  } finally {
    if (previous === undefined) delete process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR;
    else process.env.DEBUG_ROUTER_MULTIPLEXER_DATA_DIR = previous;
  }
};
