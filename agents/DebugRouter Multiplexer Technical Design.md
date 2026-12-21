# DebugRouter Multiplexer Technical Design

## 1. Background

The `debug_router` SDK still uses an exclusive single-frontend connection model: the native side keeps only one current transceiver or USB client, and a new connection replaces the previous one. When multiple DevTool frontend processes start at the same time, such as Lynx DevTool MCP and VSCode extensions, they all connect to the SDK-side DevTool through `debug_router_connector`. The later frontend then takes over the SDK connection and disconnects the existing frontend.

The current Multiplexer implementation moves this multi-frontend concurrency problem into `debug_router_connector`: the local machine keeps one detached daemon that owns the real device and SDK runtime connections, and all connector processes and WebSocket frontends share the same physical channel through that daemon.

## 2. Terms, Usage, and Goals

### 2.1 Reading Guide

This document helps readers quickly understand the code structure and call flow. Recommended reading order:

1. `4. Overall Architecture`: understand the boundary between connector processes, daemon, WebSocket frontends, and SDK runtime.
2. `5. Public DebugRouterConnector Facade` and `6. Daemon Discovery, Startup, and Replacement`: understand how normal callers automatically reuse the daemon.
3. `10. WebSocket Frontend Path` and `11. Message ID Rewriting, Routing, and Notification Query Memoization`: understand source isolation, targeted responses, and coalescing for concurrent frontends.
4. `12. Legacy Multi-open Owner Compatibility` and `13. Fault Recovery and Shutdown`: understand `LatestDriverProcess` compatibility, daemon crashes, and idle shutdown.

The most important implementation boundary is: the public `DebugRouterConnector` is now a Multiplexer facade; real physical and WebSocket connections live inside the daemon; the connector side holds device, USB runtime, WiFi runtime, and WebSocket frontend mirrors for the resources requested by that facade.

### 2.2 Terms

| Name                        | Meaning                                                                                                                                                                                                                                        |
| --------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| debug_router SDK            | The SDK-side DebugRouter component. It receives debugging messages from frontends and returns SDK runtime events and responses.                                                                                                                |
| debug_router_connector      | The PC-side DebugRouter connection library. It discovers devices, connects to SDK runtimes, and provides a WebSocket debugging entry for Lynx DevTool/browser DevTool pages.                                                                   |
| DebugRouter Multiplexer     | A local multiplexing mechanism inside the connector. A daemon owns the real device and SDK connections, isolates messages, rewrites IDs, and routes responses for multiple frontends.                                                          |
| Multiplexer daemon          | A local detached shared process composed of the process entry and `MultiplexerDaemonHost`. It is a deployment role rather than a standalone lifecycle class.                                                                                   |
| memoized notification query | An ID-less `Customized` query whose runtime reply is an SDK-initiated notification. The daemon can coalesce duplicate queries and briefly reuse the latest notification for the same runtime client.                                           |
| control client              | A daemon client created after a normal connector process registers over the local `node:net` control endpoint.                                                                                                                                 |
| WebSocket Driver frontend   | A WebSocket frontend page whose type is `Driver`.                                                                                                                                                                                              |
| runtime client              | A debugging target for an SDK runtime, including USB runtime clients and WiFi runtimes connected as WebSocket app clients. The daemon tracks both types and synchronizes WiFi runtime mirrors to facades that requested the WebSocket service. |

### 2.3 Caller Usage

For Lynx DevTool MCP, VSCode extensions, and similar callers, Multiplexer is an internal capability of `debug_router_connector`. Callers continue to create and use `DebugRouterConnector` in the original way:

```ts
const connector = new DebugRouterConnector(options);
```

The original device discovery, runtime client connection, message sending, and event subscription APIs remain compatible:

```ts
connector.on("device-connected", (device) => {
  // Reuse the existing handling logic.
});

connector.on("client-connected", (client) => {
  // Reuse the existing handling logic.
});

const devices = await connector.connectDevices();
const clients = await connector.connectUsbClients(deviceId);
```

A normal connector process no longer owns a real SDK connection. Instead, it automatically discovers or starts the local Multiplexer daemon and accesses real devices and runtimes through that daemon. Callers only need to upgrade to a `debug_router_connector` version that includes Multiplexer and continue using the existing `DebugRouterConnector` API.

The package root also continues to export the historical `Client`, `UsbClient`, and `WebSocketClient` classes because downstream code may import those types directly. Methods whose behavior moved to connector-side Multiplexer mirrors remain declared on these classes for source compatibility, but their legacy concrete implementations are no-op stubs. Functional objects returned by `DebugRouterConnector` are `MultiplexerUsbClient` and `MultiplexerWebSocketClient` instances, where message requests and event subscriptions are forwarded through the daemon.

### 2.4 Goals

1. The SDK side still sees only one real DevTool frontend connection. No SDK native multi-frontend support is required.
2. Multiple `DebugRouterConnector` instances, Lynx DevTool pages, and other upper-layer tools can coexist and reuse the same local daemon.
3. The public `DebugRouterConnector` API and historically exported client method shapes should remain source-compatible: functional device and runtime clients are exposed through local mirror objects and events, while the WebSocket server keeps the original path and compatibility fields.
4. CDP/App request-response message IDs are isolated so concurrent frontends using the same ID do not receive each other's responses.
5. Repeated ID-less state queries are coalesced without changing the SDK notification format or suppressing the original notification broadcast.
6. The implementation has recovery paths for daemon crashes, protocol upgrades, idle shutdown, and legacy multi-open owner preemption.

### 2.5 Non-goals

1. Do not modify the SDK native single-connection model.

### 2.6 Tradeoffs

Another possible solution is to add multi-frontend connection and message fanout support directly on the SDK side. The current implementation chooses a connector-side Multiplexer because the change boundary is more controlled, caller upgrade cost is lower, and rollout or rollback is easier. The tradeoff is that the local message path adds one connector-to-daemon hop and the daemon discovery, lifecycle, and troubleshooting path must be maintained.

| Solution                        | Advantages                                                                                          | Disadvantages                                                                                                                                            |
| ------------------------------- | --------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Connector-side Multiplexer      | No SDK native change; callers only upgrade the connector; rollout and rollback are more controlled. | Adds one local forwarding hop; daemon lifecycle and debugging add another layer.                                                                         |
| SDK-side multi-frontend support | Shorter path and a more direct connection model.                                                    | Larger native change surface; depends on business SDK releases; rollback is harder; the SDK side still needs fanout, lifecycle, and compatibility logic. |

## 3. Current Code Boundary

Public facade:

- `debug_router_connector/src/connector/DebugRouterConnector.ts`
- `debug_router_connector/src/connector/index.ts`
- `debug_router_connector/src/index.ts`

Compatibility client declarations and daemon-side connection objects:

- `debug_router_connector/src/connector/Client.ts`
- `debug_router_connector/src/usb/Client.ts`
- `debug_router_connector/src/websocket/WebSocketConnection.ts`

Connector-side daemon client and mirror objects:

- `debug_router_connector/src/multiplexer/client/MultiplexerDaemonClient.ts`
- `debug_router_connector/src/multiplexer/client/MultiplexerDaemonManager.ts`
- `debug_router_connector/src/multiplexer/client/MultiplexerDiscovery.ts`
- `debug_router_connector/src/multiplexer/client/MultiplexerDevice.ts`
- `debug_router_connector/src/multiplexer/client/MultiplexerUsbClient.ts`
- `debug_router_connector/src/multiplexer/client/MultiplexerWebSocketClient.ts`

Daemon side:

- `debug_router_connector/src/multiplexer/daemon/entry.ts`
- `debug_router_connector/src/multiplexer/daemon/bootstrap.ts`
- `debug_router_connector/src/multiplexer/daemon/MultiplexerDaemonHost.ts`
- `debug_router_connector/src/multiplexer/daemon/MemoizedQueryTable.ts`
- `debug_router_connector/src/multiplexer/daemon/MultiplexerControlServer.ts`
- `debug_router_connector/src/multiplexer/daemon/MultiplexerControlConnection.ts`
- `debug_router_connector/src/multiplexer/daemon/PendingRouteTable.ts`
- `debug_router_connector/src/multiplexer/daemon/LegacyOwnershipGuard.ts`

Protocol and utilities:

- `debug_router_connector/src/multiplexer/protocol/control.ts`
- `debug_router_connector/src/multiplexer/protocol/debuginfo.ts`
- `debug_router_connector/src/multiplexer/protocol/event.ts`
- `debug_router_connector/src/multiplexer/protocol/index.ts`
- `debug_router_connector/src/multiplexer/protocol/snapshot.ts`
- `debug_router_connector/src/multiplexer/protocol/validation.ts`
- `debug_router_connector/src/multiplexer/transport/MultiplexerControlTransport.ts`
- `debug_router_connector/src/multiplexer/utils/paths.ts`
- `debug_router_connector/src/multiplexer/utils/FileLock.ts`

WebSocket server and physical layer:

- `debug_router_connector/src/websocket/WebSocketServer.ts`
- `debug_router_connector/src/physical/PhysicalConnector.ts`

The `src/connector` barrel only exports the new `DebugRouterConnector` facade, and there is no public `LegacyDebugRouterConnector` implementation. The package root still exports `Client`, `UsbClient`, and `WebSocketClient` so existing type imports compile, but this does not restore the old connector ownership model.

## 4. Overall Architecture

### 4.1 Process View

```text
Caller process
  DebugRouterConnector
    MultiplexerDaemonManager ── starts / replaces ──────> daemon/entry.ts
    MultiplexerDaemonClient  ── fixed endpoint ─────────> MultiplexerControlServer

Multiplexer daemon process
  daemon/entry.ts → daemon/bootstrap.ts
    MultiplexerDaemonHost
      MultiplexerControlServer
      PhysicalConnector ── USB ── SDK runtime / device
      WebSocketController ── WiFi / Driver frontend
```

The daemon runs in its own process. `entry.ts` passes the command-line arguments to `bootstrap.ts`, which starts one `MultiplexerDaemonHost` and handles process termination. Host owns the control, physical, WebSocket, routing, and compatibility resources used by that process.

Connector processes no longer directly own real device watchers or SDK runtime/WebSocket connections. USB physical connections exist only in daemon-side `MultiplexerDaemonHost -> PhysicalConnector`, while daemon-side `WebSocketController` owns WiFi runtime and Driver frontend connections. Connector processes maintain local `MultiplexerDevice`, `MultiplexerUsbClient`, and `MultiplexerWebSocketClient` mirrors; WebSocket mirrors and events are exposed only to control clients that called `startWSServer()`.

### 4.2 Local State Directory

Default directory:

```text
~/.DebugRouterConnector/multiplexer/
  control.sock       # Unix-like only; Windows uses a named pipe
  spawn.lock/
    owner.json
```

At construction, the Connector reads `DEBUG_ROUTER_MULTIPLEXER_DATA_DIR` (full directory), then `DEBUG_ROUTER_MULTIPLEXER_ROOT_DIR` (root containing `multiplexer/`), then uses the default.

The control endpoint is derived directly from the data directory. Unix-like platforms use `<dataDir>/control.sock`; Windows uses `\\.\pipe\<dataDir>` without hashing or path normalization. Custom Windows data directories are a debug/embedding responsibility and must already be valid for the intended named-pipe environment.

`spawn.lock` serializes daemon replacement, cleanup, and startup and is held only during the manager's ensure window. Its `owner.json` contains a compact pid, creation time, and random owner token. A missing or invalid owner is treated as stale instead of being kept alive by the lock-directory mtime; release removes the lock only when the token still matches, so a replacement owner is not deleted accidentally.

The daemon does not hold a runtime lock. Instead, Manager gives every spawned daemon an `argv0` marker derived from `dataDir`, then locates stale daemon pids through platform process lookup when cleanup is required. Process identity is not part of normal health or control messages. There is no discovery file, heartbeat file, control port, daemon lock, or instance token.

## 5. Public `DebugRouterConnector` Facade

The `DebugRouterConnector` constructor creates:

1. `MultiplexerDiscovery`, which probes the fixed endpoint and classifies health/protocol compatibility.
2. `MultiplexerDaemonManager`, which handles ensure, spawn, replacement, health checks, and stale cleanup.
3. `MultiplexerDaemonClient`, which registers over the local control socket, sends RPCs, and receives events.
4. Local `DriverClient` and device, USB runtime, WiFi runtime, and WebSocket frontend mirror Maps. Connection trace is not created or owned by the facade.

If `manualConnect` is false, the constructor automatically calls `connectDevices()`. The Host reacquires the legacy `LatestDriverProcess` ownership inside `connectDevices()` and `startAllDeviceClientWatchers()`, so desired-state recovery restores ownership and physical watchers with one control RPC.

Current public facade behavior:

- `connectDevices()` sends a control RPC to let the daemon start physical device discovery, then upserts returned snapshots into local `MultiplexerDevice` objects.
- `connectUsbClients()` asks the daemon to start the runtime client watcher for a device, then upserts returned snapshots into local `MultiplexerUsbClient` objects.
- `getDevices()`, `getDeviceUsbClients()`, and `getAllUsbClients()` read from the local mirrors and wait for local events when necessary.
- `startWSServer()` asks the daemon to start the WebSocket server and mirrors returned `WebSocketServerInfo` into compatibility fields: `wssPort`, `wssHost`, `roomId`, and `wss.wssPath`.
- When a facade calls `startWSServer()`, Host adds the connected caller to the requester set before resolving the address or starting the listener. It sends the current snapshot once both are ready. Host targets WebSocket lifecycle snapshots to the requester set. Physical lifecycle snapshots are broadcast to every control and may also contain WebSocket fields, but facades that did not request the WebSocket service ignore those fields and do not expose WebSocket messages or lifecycle events.
- `getAllWebsocketAppClients()` and `getAllAppClients()` continue to expose WiFi runtimes through `MultiplexerWebSocketClient` proxies. Proxy send and close operations become daemon RPCs.
- `sendMessageToWeb()` and `sendMessageToApp()` keep the original public call shape, but both forward through the daemon's unified `sendMessageWithoutReply` RPC.
- `disableAllClients()` and `addDeviceManager()` no longer operate on physical objects in the Multiplexer-only facade; they only log warnings.
- In the normal path, `close()` only closes the current Connector's control socket, removes subscriptions, and clears its WebSocket-server mirror. It does not directly close the shared daemon; daemon shutdown is controlled by idle timeout or shutdown/replacement flow. `enableDebugMode` is a debug/test-only exception: every `ensureDaemon()` replaces the current daemon, and closing such a Connector force-stops the daemon and cleans its artifacts.

When the daemon control socket disconnects, the facade clears local mirrors, rejects pending RPCs, and immediately starts desired-state recovery: reconnect the daemon, restore device discovery, restore `startAllDeviceClientWatchers()`, and restore a previously requested WebSocket server.

### Physical manager shutdown

`DeviceManager.close()` is idempotent and terminal. It cancels pending watch retries, stops the platform discovery tracker or listener, and unregisters only devices still owned by that manager. Late discovery results cannot register devices after close. Android ends its ADB tracker; Harmony ends HDC polling; iOS destroys its listener and device-name tunnels. Desktop and network managers use the same owned-device cleanup. Closing a manager does not kill the shared ADB or HDC server.

`PhysicalConnector.closeDeviceManager(manager)` removes a manager from its registry before closing it. `closeAndroidDeviceManager()`, `closeHarmonyDeviceManager()`, `closeIOSDeviceManager()`, `closeDesktopDeviceManager()`, and `closeNetworkDeviceManager()` each close one matching manager. Android and Harmony require a complete host/port selector; network requires an IP selector. Host supplies the normalized endpoint, so these methods do not apply defaults. `closeMatchingDeviceManager()` stops after the first match. Re-enabling creates a new manager. `PhysicalConnector.close()` also closes registered managers.

### Dynamic physical discovery

Facades forward their actual platform switches and physical options both at daemon startup and in the v2 registration handshake. Host constructs an empty PhysicalConnector and adds missing managers on each registration. PhysicalConnector accepts only a trace recorder in its constructor and stores no platform switches or endpoint option objects. Host passes its trace recorder during construction; USB retry tuning is retained as a scalar through `updateUsbConnectOption()` and `usbConnectRetryTime`. Android and Harmony managers are keyed by host and port (omitted values use the same defaults as the underlying tools); iOS and desktop use one manager each. Network requests are keyed only by IP. Because network device serials are IPs, Host keeps one network manager per IP and retains its initial port configuration while that IP has users. PhysicalConnector no longer deduplicates network managers. Host's `enabledManagers` map uses `ManagerKey` objects containing the platform and normalized host/port, the platform and IP for network devices, or just the platform for iOS and desktop. Keys are compared by field values rather than object identity. Each `EnabledManager` entry stores only the Set of control IDs and a close callback. `addPhysicalDeviceManagers()` dispatches to `addAndroidManager()`, `addHarmonyManager()`, `addIOSManager()`, `addDesktopManager()`, and `addNetworkManager()`. Each function records the control and creates the physical manager only for a new key.

Host calls platform-specific add methods on PhysicalConnector and never constructs DeviceManager objects. Each manager addition receives the Host's current `manualConnect` state and starts discovery immediately when the Host is already automatic. Registration that switches the Host from manual to automatic starts discovery for all managers, relying on each manager's watch idempotency. Once an automatic facade has registered, newly found devices also receive automatic runtime watchers. On disconnect, Host removes the control ID from every manager's user set and closes entries with no remaining users. Repeated requests from one control do not increment a counter. The last user's removal closes even a manager whose startup is pending. Watch errors propagate to the caller (registration logs them), while the manager and its controls remain registered until the last control disconnects. Watch retries stay in the physical layer; Host does not store startup Promises, factories, or failure state. WebSocket frontends do not count as physical manager owners. The existing daemon-wide manual/automatic mode remains unchanged. Android and Harmony devices retain their own manager's host for runtime connections. Android and Harmony managers track the device instances they registered. Tracker errors and removal events unregister only those instances, so one endpoint's failure does not disconnect devices owned by another manager.

`usbConnectOpt.retryTime` remains shared: each explicitly registered value is merged by taking the minimum with the current setting, with a 3000 ms lower bound. Omitting it preserves the current setting. Already-running retry timers retain their interval until restarted. Registrations without facade options use Host's default platform capabilities and start automatic discovery.

## 6. Daemon Discovery, Startup, and Replacement

When `DebugRouterConnector` forwards some behavior to the daemon, it calls `MultiplexerDaemonClient.call()`. This method validates the method-specific RPC parameters and ensures an available daemon by default. Daemon replacement passes `ensureDaemon: false` to send the shutdown RPC without starting another daemon, while `sendRpc()` is the private send path after registration.

`MultiplexerDaemonClient.connect()` owns connection idempotency through its in-flight `connectPromise`. Its private `status` is the single internal connection state and moves through `disconnected`, `connecting`, and `connected`; `sendRpc()` relies on `connected` as the invariant that a control transport exists. External listeners receive the separately named `MultiplexerDaemonConnectionEvent`, which reports only connected/disconnected transitions and is not the internal state machine. Manager does not keep a second `ensureDaemon()` Promise; one production facade constructs one DaemonClient and one Manager, while different facades coordinate daemon startup through `spawn.lock`.

`MultiplexerDiscovery.probeHealth()` opens the fixed endpoint, sends a framed `{ kind: "health" }` first message, validates the framed `health-response`, and compares protocol versions. A normal health response contains `kind`, `ok`, `protocolVersion`, and `isInUse`; optional `debugInfo` remains diagnostic and is not used for cleanup or feature detection. `isInUse` follows the daemon idle-consumer definition: it is true when at least one registered Connector control client or Driver WebSocket frontend is connected. The temporary Health socket and WiFi runtime/app connections do not count.

Current default protocol constants:

```text
MULTIPLEXER_PROTOCOL_VERSION = 2
```

`MultiplexerDaemonManager` handles validation results as follows:

- `usable`: reuse immediately.
- `replace-required`: the daemon protocol is older and `isInUse` is false. Acquire `spawn.lock`, locate every marked daemon process, and use graceful `shutdownDaemon` only when at most one pid is found. If multiple matching processes exist, skip the ambiguous RPC path and force-stop all of them. If one process remains alive after the graceful request, fall back to SIGTERM/SIGKILL; then clean the stale Unix socket and start a new daemon.
- `daemon-upgrade-blocked-by-active-connections`: the daemon protocol is older but `isInUse` is true. Throw an error without acquiring `spawn.lock`, stopping the daemon, or replacing it.
- `unreachable`, `timeout`, `invalid-frame`, or `invalid-response`: acquire `spawn.lock`, locate every process carrying the current data directory's daemon marker, stop all live matches, clean the Unix socket, and spawn.

The initial health check is followed by up to three delayed retries for all four transient/unusable health outcomes. `usable`, `replace-required`, and `daemon-upgrade-blocked-by-active-connections` return immediately. In the normal ensure path, once `spawn.lock` is acquired, the manager does not probe again; the window after the initial probe is deliberately kept simple.

If the current Manager acquires `spawn.lock`, it owns the cleanup and spawn attempt. A subsequent `waitUntilReady()` failure therefore means the daemon it spawned did not become reusable, so the detailed error, including the last validation and last health error, is propagated to the caller.

If another Connector owns `spawn.lock`, the current Manager immediately returns to the outer `ensureDaemon()` loop without calling `waitUntilReady()`. The next `probeDaemonHealthWithRetry()` observes the other Manager's startup and already provides a short bounded retry window before another lock attempt. This keeps readiness polling in one place. An active older daemon remains a terminal result and is reported without replacement.

Important defaults:

```text
startupTimeout = 5000ms
readyPollInterval = 50ms
replacementTimeout = 1000ms
healthCheckTimeout = 500ms
spawnLockStaleTimeout = startupTimeout + replacementTimeout + 1000ms
```

Manager starts `multiplexer/daemon/entry.js` as a detached child process. A process marker derived from the Multiplexer data directory lets Manager identify the daemon during replacement or stale cleanup, but it is not part of the daemon's runtime protocol or Host configuration. The script receives only the configuration required to construct Host, such as the control endpoint, protocol version, physical connection options, WebSocket settings, trace settings, and idle policy.

Daemon standard input is ignored while stdout and stderr inherit the spawning Connector's streams, independently of `enableDebugMode`. Routine lifecycle, discovery, and routing diagnostics use `debug`, including physical `disableAllClients`, disabled ownership coordination, and daemon-side WebSocket availability. Disabling automatic discovery with `DriverAutoFindClientsEnv=false` and selecting a fallback address from multiple IPv4 interfaces retain `warn`. High-volume diagnostics such as pending-route timeouts, dropped runtime responses, stopped memoized-query retries, and individual TCP probe timeouts also use `debug`. Connection, control transport, device/client operation, report forwarding, filesystem, and ownership failures retain their original `warn` or `error` levels. Daemon startup and process failures, ADB unavailability, and client ID overflow retain `error`. Public Connector facade calls that are ignored or unsupported, ignored connection trace output configuration, and sends skipped because WebSocket is disabled or not started retain `warn` so callers can see that the requested operation did not take effect. The warning about `enableDebugMode` replacing the shared daemon also remains visible. Android device creation failures and connection trace failures or missing output configuration retain `warn`. Log-level changes do not alter thrown errors, RPC failures, error events, or timeout rejections.

The daemon inherits `DriverEnv` at startup: `dev` enables debug logs, while the default logger level is `info`. Updating a running Connector's logger or environment does not reconfigure an existing daemon. Raw USB send/receive logs retain their original `info` level and require only `PrintAllUSBMessage=enable`. Retained warnings/errors and explicitly enabled logs still write directly to the terminal; this policy does not make inherited output TUI-aware.

Unix-like systems discover marked processes with `pgrep -f`; Windows uses `find-process`. Process lookup is best-effort: no match is an empty result, and a Windows lookup failure is logged and converted to an empty result so an optional cleanup probe cannot terminate the Connector process. Artifact cleanup still runs even when no pid is found.

Debug-only stop and replacement share `stopDaemonForDebugging(withRespawn = false)`. Closing a debug Connector uses the default to stop and clean up, while `enableDebugMode` calls it with `true` from every reached `ensureDaemon()` to stop, spawn, and wait for a fresh daemon. There is no separate force-respawn pending flag or force-respawn replacement reason.

## 7. Daemon Process and Host

For custom bundles, resolve `@lynx-js/debug-router-connector/multiplexer/daemon` as a separate build entry and pass its output path as `multiplexerDaemonEntry`. Loading the script starts the daemon immediately, so keep it out of the caller’s main bundle. The script works even when the bundler wraps it in another module.

1. `MultiplexerDaemonManager` decides whether a daemon must be reused, started, replaced, or force-stopped.
2. `entry.ts` reads the process arguments, invokes the startup function, and reports startup failures.
3. `bootstrap.ts` parses the arguments, creates one Host, installs cleanup handlers, and starts the Host. Importing this module alone does not start the daemon.
4. `MultiplexerDaemonHost` owns the runtime resources. On an idle timeout or explicit shutdown, it calls the cleanup handler in `bootstrap.ts`, which stops the Host before exiting the process.

`MultiplexerControlServer` and `WebSocketController` both accept the concrete `MultiplexerDaemonHost` type now that the facade migration is complete. They delegate device/runtime access and message routing directly to the daemon Host.

`MultiplexerDaemonHost` is the core daemon object. It is responsible for:

- Owning the real `PhysicalConnector`.
- Starting the fixed local control server and handling health/register first-message handshakes.
- Starting the WebSocket server that continues to use `/mdevices/page/android`.
- Selecting its advertised IPv4 with `InternalIpDetector`: use the OS UDP route
  to `192.0.2.1`, a documentation address in RFC 5737 TEST-NET-1, solely for
  local route selection. The probe must not send datagrams to this reserved
  destination. If the probe fails or times out, fall back to the first
  non-loopback, non-link-local IPv4 interface.
  Startup rejects when no address is available; the existing shared-start
  promise allows callers to retry after the failure.
- Managing device watchers, runtime client watchers, and WebSocket clients.
- Serializing snapshots and broadcasting control events.
- Rewriting message IDs, managing pending routes, and routing responses.
- Coalescing configured ID-less queries and briefly memoizing their notification replies per runtime client.
- Maintaining legacy `LatestDriverProcess` owner state.
- Managing idle timeout and shutdown handlers.

Host lifecycle status is `uninitialized` before startup, `ready` after startup completes, and `closed` once shutdown is requested. Concurrent start calls share one in-flight promise, and `stop()` is serialized after that startup before cleanup. The active control server is published only after its listener starts successfully, while startup failures roll back connector and trace resources. Closing the Host is terminal: later start requests are logged and ignored. Shutdown first detaches lifecycle state and closes the control endpoint, then closes WebSocket, physical, routing, and trace resources exactly once. New sockets and provisional health/register handshakes are rejected as soon as Host is closed, including while shutdown waits for in-flight startup. The narrow `clearRuntimeState()` helper clears only watcher-start bookkeeping, memoized queries, and pending routes; server flags, consumer sets, and idle state are owned by the surrounding shutdown sequence. Closing rejects new WebSocket-server requests. WebSocket startup rejects on listener errors or timeout instead of leaving RPC and shutdown waiting indefinitely. After closing the control endpoint, shutdown waits for an in-flight WebSocket startup, then closes the resulting controller exactly once. WebSocket-controller shutdown is idempotent, closes both client sockets and the underlying server, and is awaited by Host cleanup so the listening port is released before shutdown completes. Per-device client-watcher startup is coalesced through the in-flight attempt stored by device ID. Clearing that attempt on stop or disconnect invalidates its start callback, so a pending startup cannot recreate a watcher after the device watcher has been stopped.

## 8. Control Protocol

### 8.1 Transport and First-message Handshake

The internal control plane uses Node.js `node:net`. Because a socket is a byte stream rather than a message transport, every JSON message is framed as the four ASCII bytes `$MUX`, a four-byte unsigned big-endian payload length, and that many UTF-8 JSON bytes. The transport uses Node.js `Buffer` to encode and decode the header. While reading, it advances through interference bytes until it finds `$MUX`, then parses the length and payload; a header split across socket chunks remains buffered for the next read. The default maximum payload is 16 MiB and the maximum accumulated receive buffer is 32 MiB. Zero-length payloads, oversized frames/buffers, invalid JSON, and EOF with an incomplete frame close the transport with a diagnostic error.

`MultiplexerControlTransport.send()` writes one complete frame with `socket.write()` and returns a boolean instead of throwing send errors. `true` means the frame was accepted for writing, including when buffered under backpressure; it does not confirm delivery. Non-serializable messages and oversized outgoing frames return `false` without closing the connection. Other send failures destroy the transport and preserve the error for close listeners. Callers stop success-dependent work when sending fails; client RPCs reject failed outgoing requests immediately, while fatal transport failures reject other pending requests through the close listener. Before writing, the transport checks the socket’s queued bytes (`writableLength`) plus the full frame size, including the 8-byte header. If the total would exceed the write-buffer limit (64 MiB by default, configurable through `maxWriteBufferSize`), it rejects the frame and closes only that control connection with `write-buffer-too-large`. Each socket uses its own Node.js write queue.

Register requires `reportServiceEnabled: boolean`; missing or non-boolean values are rejected. Each Connector repeats its flag on reconnect. The server sends `register-response` before Host replays snapshots or drains reports, so the client can install normal event handling first.

The first framed message on a newly accepted socket must be one of:

- `health`: daemon replies with `health-response` and closes the short-lived probe connection.
- `register`: daemon replies with `register-response`, allocates a `controlId`, and promotes the socket to a long-lived RPC/event connection.

Any other first message receives `handshake-error-response`. After registration, only valid `ControlRpcRequest` messages are accepted. Socket `end` records an incomplete-frame error when needed and destroys the socket; upper layers receive their single close notification from the later socket `close` event.

A newly accepted socket has 1000 ms to send its first framed message. If the deadline expires, the server sends a `handshake-error-response` with code `control-handshake-timeout` when the transport is still writable, then closes it. Until a socket completes registration, the server tracks it as a provisional transport so `stop()` can close both idle handshakes and registered connections.

### 8.2 RPC

Every request explicitly contains `kind`, `id`, `method`, and `params`. Even an RPC with no business parameters sends `params: {}`:

```ts
type ControlRpcRequest<M extends ControlRpcMethod> = {
  kind: "rpc";
  id: number;
  method: M;
  params: ControlRpcParams[M];
  debugInfo?: MultiplexerDebugInfo;
};
```

A successful response always contains `result`. RPCs without business result data use an explicit empty object rather than omitting the field:

```ts
type ControlRpcResponse<M extends ControlRpcMethod> =
  | {
      kind: "rpc-response";
      id: number;
      ok: true;
      result: ControlRpcResult[M];
      debugInfo?: MultiplexerDebugInfo;
    }
  | {
      kind: "rpc-response";
      id: number;
      ok: false;
      error: {
        code: string;
        message: string;
        details?: unknown;
      };
      debugInfo?: MultiplexerDebugInfo;
    };
```

The current method contracts are:

| RPC                            | Parameters                                          | Successful result     | Purpose                                                                      |
| ------------------------------ | --------------------------------------------------- | --------------------- | ---------------------------------------------------------------------------- |
| `connectDevices`               | `{ timeout?, serial?, isAutoListenClients? }`       | `DeviceSnapshot[]`    | Start physical discovery and return the current matching devices.            |
| `connectUsbClients`            | `{ deviceId, timeout?, waitTimeout?, clientName? }` | `ClientSnapshot[]`    | Start one device's runtime watcher and return the current matching runtimes. |
| `watchNetworkDeviceAtIp`       | `{ ip, port?: number[] }`                            | `{}`                  | Add a daemon-owned network device at runtime, deduplicated by IP.             |
| `startDeviceClientWatcher`     | `{ deviceId }`                                      | `{}`                  | Start one device's runtime watcher without returning a snapshot.             |
| `stopDeviceClientWatcher`      | `{ deviceId }`                                      | `{}`                  | Stop one device's runtime watcher without disconnecting the device.          |
| `disconnectDevice`             | `{ deviceId }`                                      | `{}`                  | Disconnect one physical device.                                              |
| `shutdownDaemon`               | `{ reason? }`                                       | `{}`                  | Request graceful daemon shutdown for replacement or explicit shutdown.       |
| `startWSServer`                | `{}`                                                | `WebSocketServerInfo` | Start or reuse the WebSocket server and return `{ port, host, roomId? }`.    |
| `startAllDeviceClientWatchers` | `{}`                                                | `{}`                  | Watch all current devices and automatically watch later devices.             |
| `stopAllDeviceClientWatchers`  | `{}`                                                | `{}`                  | Stop all watchers and disable automatic watching for later devices.          |
| `sendMessageWithReply`         | `{ clientId, message: RequireMessageType, timeout? }` | `ResponseMessageType` | Send a request-response message to one USB or WiFi runtime.                  |
| `sendMessageWithoutReply`      | `{ target: "app" \| "web", clientId, message }`     | `{}`                  | Send a fire-and-forget message to an App runtime or WebSocket Driver.        |
| `closeClient`                  | `{ clientId }`                                      | `{}`                  | Close one USB, WiFi runtime, or WebSocket Driver client.                    |

Single-device watching uses separate `startDeviceClientWatcher({ deviceId })` and `stopDeviceClientWatcher({ deviceId })` RPCs; `deviceId` must be non-empty and extra fields are rejected at runtime. All-device watching uses `startAllDeviceClientWatchers({})` and `stopAllDeviceClientWatchers({})`; the wire protocol has no `force` field. The public `DebugRouterConnector.startWatchAllClients(_force)` parameter remains only for source compatibility and is intentionally not forwarded. Stopping all watchers also disables `connectDevices()` auto-watch behavior for devices discovered later; either start RPC can enable watching again. `connectUsbClients` remains separate because it returns `ClientSnapshot[]`, while watcher RPCs return `result: {}`.

`startWSServer` never succeeds with an empty or missing result. It returns a concrete `WebSocketServerInfo`; if daemon WebSocket support is disabled, Host returns an RPC error with code `websocket-disabled`. `MultiplexerControlConnection.sendResponse()` is the single transport-level fallback that converts an internal `undefined` from no-result Host methods into the required wire value `result: {}`.

`sendCustomizedMessage` remains a public mirror-client API but is no longer a control RPC. `MultiplexerUsbClient` and `MultiplexerWebSocketClient` allocate the inner message id and assemble the legacy `Customized` envelope locally, send it through the `sendMessageWithReply` RPC, then read `response.data.data.message`. Host normalizes a defined non-string inner response into its JSON string representation before resolving the RPC. The USB mirror also validates that the outer response type is `CDP` or `App`; the WebSocket mirror rejects a missing or non-string normalized message. This keeps one request-response transport RPC while preserving the existing public return types: `sendRawMessage` returns `ResponseMessageType`, while `sendCustomizedMessage` returns the inner message string.

`sendMessageWithReply` can correlate a reply only when the Customized inner message contains a safe integer `id`. Protocol-valid messages without that ID, such as `Initialize`, still enter the normal runtime send path, but Host omits Promise callbacks from their target and immediately rejects the RPC with `multiplexer-message-not-routable` after the send path returns. Runtime lookup or delivery errors take precedence. Callers that do not expect a correlated reply should use `sendMessageWithoutReply`.

`sendMessageWithoutReply` always uses the fixed `{ target, clientId, message }` shape. `{ target: "app", clientId, message }` sends to one USB or WiFi Runtime App, `{ target: "web", clientId, message }` sends to one Web Driver, and `{ target: "web", clientId: -1, message }` broadcasts to all Web Drivers. `target: "app"` rejects the `-1` broadcast sentinel because App broadcast is not supported. This explicit target domain prevents equal numeric App and Driver ids from redirecting a message to the wrong client kind.

`MultiplexerDaemonClient` validates the complete request before connecting and sending, and `MultiplexerControlConnection` validates it again on receipt. The client first accepts the common response envelope, then validates a successful `result` against the pending RPC's method. Recognized optional fields and most DTOs allow unknown additional fields for additive protocol evolution; exact no-parameter RPCs and the two single-device watcher parameter objects intentionally reject extra fields.

The default RPC timeout is 5000 ms. RPCs with a non-negative operation `timeout` use `max(rpcTimeout, timeout + 1000ms)`. RPCs without an operation timeout use the configured RPC timeout, with no method-specific exception. The optional `sendMessageWithReply.timeout` field preserves compatibility with legacy callers that omit it. `sendMessageWithoutReply` acknowledges forwarding without waiting for the runtime response.

`watchNetworkDeviceAtIp` requires a non-empty `ip` and accepts an optional numeric `port` array; it does not restrict the numbers to integers or a port range. Omitting `port` uses BaseDevice defaults (8901–8919, with the count overridable by `DriverPortCount`). An explicit empty array registers only the device. Host shares the same IP usage entry between registration options and runtime watches. Each runtime caller owns that IP until its control disconnects; a repeated call is idempotent for ownership. The first ports for that IP win while it has users. The last user's disconnect removes the manager and its devices; a later request may choose new ports. A runtime watch creates and starts a new network manager. For an existing IP, it only records the caller as a user; discovery starts through `connectDevices()` in manual mode or when registration switches the Host to automatic mode. Device lifecycle events publish snapshots; the RPC does not send an additional snapshot. Control disconnection releases the manager through the normal `handleControlDisconnected()` flow, including while discovery is pending. Existing Host `manualConnect` behavior controls automatic runtime client watching. The facade only forwards the RPC and filters network devices using `enableNetworkDevice`. It does not retain watch parameters or replay dynamic watches after a daemon restart; callers must request them again. This RPC is retained in protocol version 2.

### 8.3 Event

`ControlEvent` currently defines:

```text
snapshot
legacy-ownership-changed
client-message
report
```

All four events use the same envelope, so transport handling can validate `kind`, `event`, optional diagnostics, and event-specific `data` independently:

```ts
type ControlEventEnvelope<Event extends string, Data> = {
  kind: "event";
  event: Event;
  data: Data;
  debugInfo?: MultiplexerDebugInfo;
};
```

After a control connection is established, Host first sends a `snapshot` to that control id, then targets the same control with the current initialized `legacy-ownership-changed` state. This replay lets a Connector joining an existing daemon leave `MultiOpenStatus.unInit` and invoke its `MultiOpenCallback` without waiting for the next ownership transition. If the guard is still initializing, Host does not expose the internal `unInit` value on the wire; the first claim transition broadcasts the resulting attached or unattached state. Every physical-device, USB-runtime, WebSocket-runtime, and WebSocket-Driver lifecycle change is represented by a new snapshot rather than a dedicated lifecycle event. The Connector diffs consecutive snapshots and emits the legacy public lifecycle events locally. Additions are reported in dependency order (device before runtime), while removals are reported in reverse dependency order (runtime and WebSocket clients before device).

`legacy-ownership-changed` is retained as an operational status event rather than a device/client lifecycle delta. Its data contains `status`, `ownerPid`, optional `previousOwnerPid`, and a reason. `client-message` carries transient traffic that cannot be reconstructed from state:

```ts
type LegacyOwnershipChangedEventData = {
  status: "attached" | "unattached";
  ownerPid: number;
  previousOwnerPid?: number;
  reason:
    | "daemon-started"
    | "legacy-preempted"
    | "reacquire-requested"
    | "stale-owner"
    | "invalid-owner";
};

type ClientMessageEventData = {
  source: "usb-runtime" | "websocket-runtime" | "websocket-driver";
  id: number;
  message: string;
};
```

Runtime routing is transport-independent: USB and WiFi share ID restoration, route lookup, targeted replies, unknown-response dropping, and notification fanout. WebSocket lifecycle changes trigger snapshots only for controls that requested `startWSServer()`. Physical lifecycle snapshots are broadcast and can include WebSocket arrays, and unsolicited WiFi runtime notifications can also traverse the shared control broadcast; non-requesting facades deliberately ignore WebSocket state and message sources. When an already-connected control requests the shared server, Host sends it a fresh targeted snapshot so existing WiFi runtimes and Drivers are mirrored immediately.

`DebugRouterConnector.applyHostEvent()` synchronizes snapshots into local mirrors and maps unified `client-message` sources back to compatibility event names such as `usb-client-message`, `ws-client-message`, and `ws-web-message`. The public Connector event surface therefore remains unchanged.

### 8.4 Snapshot

`snapshot` is the daemon's authoritative full state at one point in time, not an incremental change list:

```ts
type Snapshot = {
  protocolVersion: number;
  generatedAt: number;
  devices: DeviceSnapshot[];
  clients: ClientSnapshot[];
  websocketAppClients?: WebSocketClientSnapshot[];
  websocketWebClients?: WebSocketClientSnapshot[];
  debugInfo?: MultiplexerDebugInfo;
};

type DeviceSnapshot = DeviceDescription & {
  ports: number[];
  host: string;
};

type ClientSnapshot = ClientDescription;

type WebSocketClientSnapshot = {
  id: number;
  app: string;
  debugRouterVersion: string;
  deviceModel: string;
  network: "WiFi";
  osVersion: string;
  sdkVersion: string;
  type: string;
  raw_info: unknown;
};
```

`devices` and `clients` are always present. The two WebSocket arrays are optional because they are unavailable before the daemon-side WebSocket controller exists. Once present, each snapshot contains the complete current arrays; an empty array therefore means “the authoritative current set is empty,” not “there was no update.” `raw_info` is required on every `WebSocketClientSnapshot` and is preserved as opaque data.

The full-state model handles initial connection, late WebSocket requesters, reconnect, missed-event correction, and lifecycle ordering with one representation. Connector mirrors calculate additions and removals by comparing the new snapshot with their current Maps; no device/client connected or disconnected event is sent over the control protocol.

Host uses one `sendSnapshot(controlIds?)` path for both delivery modes. Omitting targets broadcasts authoritative physical state to all controls; passing control ids sends the same snapshot shape only to initial connections or WebSocket requesters. This keeps snapshot construction identical while preserving requester-scoped WebSocket visibility in the facade.

### 8.5 Diagnostic Context and Version Arbitration

`MultiplexerDebugInfo` may be attached to health/register handshakes, snapshots, RPC requests, RPC responses, and events:

```ts
type MultiplexerDebugInfo = {
  protocolVersion?: number;
  clientVersion?: string;
  daemonVersion?: string;
  processId?: number;
  timestamp?: number;
};
```

Every field is optional and diagnostic only. `processId` identifies the process that generated the context, and `timestamp` is its Unix timestamp in milliseconds. Ordinary `DebugRouterConnector` construction does not configure this context, so normal protocol messages omit `debugInfo`; internal embedding and tests can opt in, after which producers add current process and timestamp information. Consumers must not use `debugInfo` for feature detection or compatibility decisions.

Actual compatibility arbitration uses the required top-level `protocolVersion` in `health-response`. A normal health response carries no pid or instance token. Version strings used only for troubleshooting remain inside `MultiplexerDebugInfo` rather than appearing as standalone protocol fields.

### 8.6 Connection Trace Is Not a Control Protocol

Connection trace is daemon-owned and is not part of `snapshot` or the control protocol. `MultiplexerDaemonHost` is the only owner that constructs `ConnectionTraceRecorder` from `connectionTrace`, passes that same instance to the `PhysicalConnector` it creates, records whole-chain connection facts, and closes the recorder. It does not reuse a recorder from an injected `PhysicalConnector` or an incoming `traceRecorder` option. In addition to the legacy device, runtime, and WebSocket-client connection facts, Host records daemon lifecycle and stop triggers, control-socket connections, shared WebSocket-server lifecycle, and legacy-ownership acquisition or loss. Control-socket events include the `controlId` and the resulting active-connection count; server and ownership events carry their endpoint or owner metadata. The Connector facade retains TODO placeholders for `getConnectionTrace()` and `onConnectionTrace()`: the former returns an empty array, and the latter returns a no-op unsubscribe without subscribing. The daemon exposes no trace query/subscription RPC or trace control event. The recorder's existing buffer, listener, and query capabilities remain available internally for now but are not exposed across processes.

Trace configuration is daemon-startup-global. The first Connector that actually starts the daemon determines `connectionTrace`; later Connectors reuse that daemon and cannot replace its recorder configuration until the daemon restarts. The daemon constructs the recorder using the original `ConnectionTraceOptions` rules and `process.env.DriverConnectionTracePath`, so the default remains disabled when neither provides an output. A string `connectionTrace.output` is converted to an absolute path and serialized to the daemon. A `WritableStream` remains valid for an in-process `PhysicalConnector`, but cannot cross the Multiplexer process boundary, so the facade ignores that output and logs a warning while forwarding the other trace options. `MultiplexerDaemonManager` explicitly removes `traceRecorder` from daemon startup serialization; the daemon entry also rejects a manually supplied recorder instance.

## 9. Connector-side Mirror Objects

The package keeps two related but distinct client layers:

1. `UsbClient` and `WebSocketClient` remain the daemon-side physical/socket objects and historical package-root exports.
2. `MultiplexerUsbClient` and `MultiplexerWebSocketClient` are the functional connector-side API objects returned by the facade.

To preserve downstream imports without reviving duplicate request handling, `Client` still declares `sendCustomizedMessage()`. The legacy `UsbClient` keeps `on()`, `onAllEvents()`, `off()`, `once()`, `rawSend()`, `sendRawMessage()`, `sendCustomizedMessage()`, and `sendClientMessage()` as no-op compatibility stubs; its direct `sendMessage()` and connection lifecycle remain active for daemon delivery. The legacy `WebSocketClient` likewise keeps `sendCustomizedMessage()` as a no-op stub while its socket send, receive, handshake, and close behavior remains active. Promise-returning stubs resolve immediately with an empty compatibility value. Public request construction, response unpacking, and event subscription behavior lives in the Multiplexer mirrors, while cross-frontend request correlation remains centralized in Host and `PendingRouteTable`.

`MultiplexerDevice` is a device proxy object in the connector process. It stores daemon snapshots and operates on the real daemon-side device through RPC:

- `startWatchClient()` -> `startDeviceClientWatcher({ deviceId })`
- `stopWatchClient()` -> `stopDeviceClientWatcher({ deviceId })`
- `disconnect()` -> `disconnectDevice`
- `getHost()` returns the required snapshot host serialized from the physical device's `getHost()`.

`MultiplexerUsbClient` is a runtime client proxy object in the connector process. It keeps the original `Client` API shape:

- `clientId()`
- `deviceId()`
- `close()`
- `sendCustomizedMessage()`
- `sendRawMessage()`
- `sendMessage()`
- `sendClientMessage()`
- `on()` / `once()` / `off()` / `onAllEvents()`

`sendRawMessage`, `sendMessage`, and `close` map to the `sendMessageWithReply`, `sendMessageWithoutReply`, and `closeClient` daemon RPCs respectively. `sendCustomizedMessage` and `sendClientMessage` assemble their `Customized` request locally and reuse the `sendMessageWithReply` RPC. `handleMessage()` only handles `client-message` events whose source is `usb-runtime`: CDP/App notifications trigger local events by method, while request-response replies are handled by the daemon-side route table.

`MultiplexerWebSocketClient` extends `Client` directly and is a connector-process compatibility proxy for a real daemon-side WebSocket client. It stores a cloned `WebSocketClientSnapshot` in its readonly `info` field and does not construct a socket or WebSocket controller. `sendMessage()` selects the `sendMessageWithoutReply` RPC target from the snapshot type: Driver proxies target the specified Web Driver, while other proxies target the WiFi Runtime App. `sendCustomizedMessage()` assembles the request locally and reuses `sendMessageWithReply`; `close()` calls the `closeClient` RPC, whose shared client ID space lets Host resolve App runtime, Web Driver, or USB client ownership. `handleListClients()` remains on the daemon-side `WebSocketClient`, which builds and sends the runtime list to the requesting Driver.

Local mirror synchronization rules:

1. On `snapshot`, upsert device and USB-client Maps. For a facade that requested the WebSocket service, also upsert WebSocket app/frontend Maps.
2. Diff the snapshot against the local Maps and emit compatibility connection events for additions.
3. Remove absent runtimes and WebSocket clients before absent devices, emitting compatibility disconnection events in dependency order.
4. On `client-message`, map `source` to the corresponding compatibility message surface.
5. When the daemon control socket disconnects, clear device, USB client, and cached WebSocket client mirrors, then start desired-state recovery immediately.

## 10. WebSocket Frontend Path

`WebSocketController` depends directly on the daemon-side `MultiplexerDaemonHost`, which owns device/runtime access and message routing.

`startWSServer` RPC runs inside the daemon:

1. Start from the legacy default port `19783` and use `detect-port` to avoid conflicts. The public `websocketOption.port` field is retained but ignored, matching the legacy Connector behavior.
2. Use `websocketOption.host` as the advertised IPv4 address or hostname when supplied. Callers without an override share an in-flight `InternalIpDetector.detectInternalIPv4()` lookup, which selects the OS-routed IPv4 address with an interface fallback. If the lookup fails, Host returns the last successfully detected IPv4 address or propagates the error if no lookup has succeeded. The next automatic request probes the current network again. The shared listener keeps its port and room.
3. Create `WebSocketController` and listen on `/mdevices/page/android`. Each caller receives its own advertised host with the shared listener's port and room.

The Connector facade forwards each enabled `startWSServer()` call to Host. Its existing desired-start state allows snapshots arriving before the RPC response to be exposed locally; startup idempotency and requester tracking belong to Host. Failed startup RPCs clear local WebSocket client mirrors and reject the caller’s promise.

The facade sends the optional `websocketHost` field at registration and repeats it on reconnect. Host associates it with the control connection and uses it when handling the empty `startWSServer` request. Older v2 daemons ignore this registration field and perform their normal address detection. The facade uses the configured host with the returned port and room.

Concurrent requesters share one `webSocketServerStarting` Promise. A connected requester can receive WebSocket messages while its call is pending. Host sends its current snapshot on success and removes the caller's subscription if it cannot resolve an address or start the listener. If listener startup fails, Host closes the partially created controller and clears the in-flight Promise so a later request can retry.

After startup, the shared WebSocket server remains running even when every control that requested it disconnects. Requester removal stops requester-targeted WebSocket snapshots and prevents that facade from exposing shared WebSocket state or messages; the server is closed together with the daemon during idle shutdown, explicit shutdown, or replacement.

WebSocket client handshake:

1. The server allocates a client id and sends `Initialize`.
2. The client replies with `Register`, including type and info.
3. Connections whose type is `Driver` are stored in `webClients`, representing WebSocket Driver frontends.
4. Other types are stored in `websocketAppClients`, representing WiFi app clients.
5. Host maintains `activeWebSocketDriverIds` on connect/disconnect for idle detection, and sends the latest WebSocket snapshot only to control clients that requested `startWSServer`.

Message paths:

- Driver frontend sends `Customized` to a target runtime: `WebSocketClient` extracts the target `client_id`, calls `WebSocketController.sendMessageToApp(id, message, fromWebClientId)`, and enters `MultiplexerDaemonHost.handleWebSocketDriverMessage()`. Host selects either a WebSocket app client (WiFi) or `PhysicalConnector.usbClients` (USB) by client id.
- WebSocket app client sends a message to frontend: `WebSocketClient` calls `handleWebSocketAppMessage()`. Host passes it to the transport-independent `handleRuntimeMessage(appClientId, message, "websocket-runtime")`, so WiFi and USB share routing while retaining an explicit message source.
- `ClientList` is requested by Driver frontends and returns current WebSocket app clients and USB runtime clients. USB runtime clients use `network: "USB"`; WebSocket app clients use `network: "WiFi"`. The controller refreshes it after WebSocket clients connect or disconnect, while Host refreshes it after USB runtime changes or legacy ownership loss. Because the payload contains runtimes rather than physical devices, a device-only change publishes a control snapshot without sending another `ClientList`.

`sendMessageToWebClient(webClientId, message)` sends a matched request-response reply only to the original Driver frontend. `sendMessageToWeb(message)` is used for SDK-initiated event broadcast.

Current implementation boundaries:

- `WebSocketController.sendMessageToApp()` requires `fromWebClientId` and always delegates to Host routing. App-originated messages likewise go directly to Host through `handleWebSocketAppMessage()`.
- In the current daemon path, Driver frontend `Customized` messages carry `fromWebClientId`, so they enter Host unified routing.
- Host unified outbound routing supports both `PhysicalConnector.usbClients` and `WebSocketController.websocketAppClients`; both runtime types share message-ID rewriting, pending routes, and targeted response delivery.
- `sendMessageWithReply` remains a Runtime-only RPC operation. The public `sendCustomizedMessage` helper reuses it. `closeClient` checks WebSocket App clients, then WebSocket Driver clients, then USB clients. `sendMessageWithoutReply` selects the client identity domain first: `target: "app"` checks only WebSocket App and USB clients, while `target: "web"` routes only through the Web Driver controller, so overlapping numeric ids cannot redirect a message across domains.
- Runtime `Customized` messages are associated with the registered WebSocket app client id, so they still enter unified routing when the payload omits `sender`. `WebSocketClient` does not emit an eager duplicate message for this branch; Host emits the routed or broadcast result exactly once. Non-`Customized` runtime messages and Driver messages continue to use `client-message` with distinct sources; the facade's WebSocket requester state determines whether those messages are exposed publicly.
- WebSocket parsing and routing errors are contained and logged by the client handler instead of escaping or closing the socket. On close, the controller also checks the source client instance before removing a Map entry, so a WiFi runtime and Driver frontend with the same numeric id cannot disconnect each other.
- WebSocket app clients appear in `ClientList` and are synchronized to requesting Connector facades through snapshots. Driver-to-WiFi, Connector-to-WiFi, targeted responses, raw events, disconnect cleanup, and late-requester snapshot recovery are covered by integration and E2E tests.

## 11. Message ID Rewriting, Routing, and Notification Query Memoization

### 11.1 ID-Bearing Request/Response Routing

Different frontends can send the same CDP/App ID at the same time, for example:

```json
{ "id": 1, "method": "Runtime.enable" }
```

SDK responses only carry message IDs. They do not carry control IDs or WebSocket client IDs. Therefore Host must rewrite the original ID into a globally unique ID before forwarding the message to runtime, and record the response target.

Current `PendingRouteTable` route structure uses one requester field for both source kinds:

```ts
type PendingRoute = {
  kind: "control" | "websocket";
  globalMessageId: number;
  requesterId: number;
  originalId: number;
  clientId: number;
  timeoutMs?: number;
  createdAt: number;
  timer: ReturnType<typeof setTimeout>;
  resolve?: (value: unknown) => void;
  reject?: (error: Error) => void;
};
```

The route timeout defaults to 100000 ms for all ID-bearing runtime requests, including WebSocket frontend forwarding, `sendMessageWithoutReply`, and `sendMessageWithReply`, over both USB and WiFi. `sendMessageWithReply` accepts an optional per-request `timeout` in milliseconds, passed to `PendingRouteTable` as `timeoutMs`. The value must be a non-negative number. `0` expires on the next timer turn, not an unlimited wait. USB and WebSocket client mirrors returned by the Connector facade explicitly pass `timeout: 100000`, giving their RPC calls at least 101000 ms through `max(configuredRpcTimeout, timeout + 1000)`. Legacy callers that omit `timeout` retain the configured RPC wait independently of the daemon's route timeout. Control route timeout rejects the corresponding Promise when present; other route timeouts only remove the mapping. Disconnect cleanup still cancels routes immediately. ID-less notifications do not create pending routes; memoized query retry and cache validity intervals remain separate from reply timeouts.

Outbound handling:

1. Host parses the outer JSON.
2. Ignore `UsbConnect` and `UsbConnectAck`; these connection-handshake messages are not runtime request-response operations, so Host does not synthesize a reply for them.
3. If `data.data.client_id` is non-zero/truthy, rewrite it according to the selected transport: USB receives `-1`, while a WiFi runtime receives its actual daemon-assigned `clientId`.
4. Recognize the Customized payload from `data.data.message`, supporting both string and object message forms.
5. Create a pending route only when the payload contains a safe integer `id`.
6. `PendingRouteTable` allocates `globalMessageId` while adding the route; Host rewrites the original ID to the allocated global ID.
7. Select the real runtime by target client id and call `WebSocketClient.sendMessage()` for WiFi or `UsbClient.sendMessage()` for USB.

Inbound handling:

1. Host parses the outer runtime message once and extracts the Customized payload from that parsed value.
2. If the payload has a safe integer ID, first verify that the route's runtime `clientId` matches the source runtime, then `take()` the route from `PendingRouteTable` by global ID. A response from the wrong runtime does not consume another runtime's route.
3. On a route hit, restore the original request ID in the parsed value. `restoreInboundMessage()` returns this single representation instead of precomputing separate control, response, and Web strings.
4. If a control route has `resolve`, it came from `sendMessageWithReply()`. `normalizeRawResponse()` creates the returned `ResponseMessageType` without mutating the routed object: it restores the real runtime `client_id` and converts a defined non-string inner message to JSON text. Otherwise, Host serializes the restored value into a targeted `client-message` event with source `usb-runtime` or `websocket-runtime`.
5. For a WebSocket route, Host then rewrites the runtime identity in the same parsed value and sends it only to `requesterId` through `sendMessageToWebClient()`.
6. If a message has a response ID but no route matches, drop it to avoid leaking one frontend's response to other frontends.
7. If a message has no response ID, treat it as an SDK-initiated event. WebSocket Driver frontends and the notification cache use a serialized representation rewritten with the real runtime ID; Connector controls receive the runtime's original message string byte-for-byte, while `client-message` separately carries the matching source and runtime ID.

Route cleanup:

- When a control socket disconnects, call `clearByControlId(controlId)` and reject control routes.
- When a WebSocket frontend disconnects, call `clearByWebClientId(webClientId)`.
- When a USB or WiFi runtime disconnects, call `clearByClientId(clientId)` and reject matching control routes.
- When Host physical discovery resets or legacy owner is lost, clear all routes.

### 11.2 ID-less Query/Notification Memoization

#### 11.2.1 Problem and Message Scope

Some frontend requests do not contain `data.data.message`, so there is no `message.id` for `PendingRouteTable` to rewrite and target. After `ListSession` reaches the SDK, the SDK separately emits a `SessionList` notification:

```text
frontend -- ListSession --> SDK runtime
frontend <-- SessionList -- SDK runtime
```

`SessionList` is an independent notification rather than a response carrying the same id. Under the normal SDK-initiated broadcast rule, one notification is delivered to every WebSocket Driver frontend and control client. If 30 frontends send `ListSession` concurrently, the SDK produces 30 `SessionList` notifications and each is broadcast to 30 frontends, resulting in 900 subscription deliveries; message volume grows quadratically. In real-device stress testing, 20 connectors sending `ListSession` concurrently caused the phone to crash under memory pressure.

The solution is to memoize this query pattern: Host records the latest `SessionList` emitted by the SDK. When a frontend sends `ListSession` again, a fresh cache entry is returned directly to that requester without accessing the SDK. If no cache exists, only the first query arriving within the short window is forwarded; the remaining queries converge on the same pending state and wait for the SDK notification to follow its original broadcast path. While that notification is missing, one timer per runtime and request type resends the original query after each validity period. This prevents the broadcast storm without changing the SDK notification format or the initial notification's broadcast semantics, while recovering without requiring another frontend query.

Memoization does not synthesize a response while a fresh `ListSession` is forwarded or coalesced as pending. Because `ListSession` has no routable inner message ID, a control caller using `sendMessageWithReply` still enters this forwarding or coalescing path without Promise callbacks, then receives an immediate `multiplexer-message-not-routable` RPC error. `SessionList` continues to arrive through the existing `client-message` notification path, including targeted delivery for a fresh cache hit. `UsbConnect` and `UsbConnectAck` remain excluded from runtime request routing and memoization; using `sendMessageWithReply` for them now returns the same immediate not-routable error instead of waiting for a timeout.

The current audit of SDK native `Processor::process()` and the `Customized` protocol branches is:

| Request type                                     | SDK-side result                                                                                        | Memoized                                                      |
| ------------------------------------------------ | ------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------- |
| `ListSession`                                    | Immediately calls `FlushSessionList()` and separately emits a `SessionList` notification.              | Yes.                                                          |
| `CDP` / extension                                | The message body contains a request-response ID, or the message itself is an unsolicited notification. | No; continue through `PendingRouteTable` or normal broadcast. |
| `App`                                            | Protocol parsing explicitly requires an inner `message.id`, and the SDK response reuses that ID.       | No; continue through `PendingRouteTable`.                     |
| `OpenCard`                                       | One-way call to the SDK global handler with no paired notification.                                    | No.                                                           |
| `D2RStopAtEntry` / `D2RStopLepusAtEntry`         | One-way delivery to the SDK message handler; this branch emits no paired notification.                 | No.                                                           |
| `Registered` / `RoomJoined` / `ChangeRoomServer` | Connection-handshake and room protocols, not frontend-to-runtime notification-query paths.             | No.                                                           |

Therefore, the current declarative mapping contains only:

```text
ListSession -> SessionList
```

If another message gains the same semantics, only a request/notification mapping needs to be added to the `MemoizedQueryTable` definition; the Host state machine does not need another message-specific branch.

#### 11.2.2 Module Responsibility and State

`MemoizedQueryTable` independently handles:

1. Determining whether a request is memoizable from the outer `Customized` `data.type`.
2. Storing the latest notification string, its already-parsed value, and receive time by runtime client id and notification type.
3. Storing an SDK query send time and retry timer by runtime client id and request type while it is pending. The retry callback is captured by the timer chain rather than retained as table state.
4. Returning a `not-memoized`, `forward`, `pending`, or `cached` decision.
5. Refreshing the cache and releasing the matching pending state when an SDK notification arrives.
6. Retrying a pending query after each validity period until its matching notification arrives.
7. Cancelling retry timers and cleaning pending/cache state after runtime send failure, runtime disconnect, or Host reset.

Core state is isolated by runtime client:

```ts
notifications: Map<clientId, Map<notificationType, {
  message: string;
  parsedValue: unknown;
  receivedAt: number;
}>>;

pendingQueries: Map<clientId, Map<requestType, {
  sentAt: number;
  timer?: NodeJS.Timeout;
}>>;
```

A global cache keyed only by message type would be incorrect because runtime A's `SessionList` could be returned to a frontend querying runtime B. The cache stores the complete notification string after Host rewrites the real runtime client id, so a WebSocket cache hit can be sent directly through the original frontend channel. It also stores the parsed value produced by Host's single inbound parse, allowing a control RPC cache hit to pass through `normalizeRawResponse()` without parsing the same high-volume notification again. An empty `SessionList` is valid and is memoized in the same way as a non-empty list.

The default validity period is 1000 ms, shared by cached notifications and pending queries:

- `now - receivedAt <= validityPeriodMs`: the cache is fresh, return `cached`.
- `now - sentAt <= validityPeriodMs`: an SDK query is already pending, return `pending`.
- When a pending retry timer expires, resend the query directly to the same runtime and start the next validity period.
- If a delayed timer has not run and the pending age is greater than `validityPeriodMs`, a new request clears that stale pending state and returns `forward`.

A missing validity period uses the default. An entry whose age equals the validity period remains fresh and becomes stale only when `age > validityPeriodMs`.

Pending state must also recover without another frontend request. If the SDK never emits the expected notification, or the notification is lost in transit, the table keeps one retry timer for that runtime and request type and invokes its retry callback once per validity period. Each successful retry updates `sentAt` and installs the next timer; returning `false` clears the pending state. Retry timers are unreferenced so they do not keep an otherwise idle daemon process alive. The loop ends when the notification arrives, delivery fails, or lifecycle cleanup clears the table.

#### 11.2.3 Host Integration Flow

Before a frontend message is sent to a runtime:

1. Host parses JSON and normalizes `client_id`.
2. Host calls `MemoizedQueryTable.query(clientId, data)` to decide whether this request should be memoized.
3. `not-memoized`: this request is outside the memoization scope, so normal message-id rewriting and runtime delivery continue. Valid outer JSON that is unrelated, has no recognized `Customized` type, or uses an unconfigured type enters this branch; invalid outer JSON is rejected before reaching the table.
4. `forward`: the request is memoizable, but there is no fresh cache or valid pending state; record pending, forward only this request to the SDK runtime, and start its retry timer after delivery succeeds.
5. `pending`: there is no cache, but an earlier request of the same type was already sent to the SDK through `forward`; do not send a duplicate, and wait for the SDK notification to reach all current requesters through the original broadcast path.
6. `cached`: a memoized, unexpired entry exists; do not access the SDK, and send the cached notification only to the current control client or WebSocket frontend.
7. If synchronous delivery to the real USB/WiFi runtime throws, Host calls `handleSendFailure()` to release pending immediately so the next request can retry.
8. If the timer expires first, Host's callback resends a cloned, already-normalized query through the USB/WiFi runtime object selected by the original send. It does not re-enter `sendMessageToRuntime()` or repeat client lookup and memoization. A successful retry renews the timer; a send failure returns `false`, releases pending, and stops the loop. Runtime disconnect cleanup cancels the timer before that client state is discarded.

When an SDK runtime message enters Host:

1. A message with a valid response id still uses `PendingRouteTable` first; this module does not participate.
2. A message without a response id has its runtime client id rewritten.
3. Host calls `recordNotification(clientId, message, parsedValue)` with both forms produced by the single inbound parse. A matching `SessionList` refreshes the cache and releases the `ListSession` pending state.
4. The current SDK notification still follows the unified broadcast rule: every Driver frontend receives it, while controls receive `client-message` with the matching runtime source. This satisfies the initial requester and all requesters coalesced while pending.
5. A later cache hit is targeted only to its current requester and is not broadcast again.

The corresponding sequence is:

```mermaid
sequenceDiagram
    participant A as Frontend A
    participant B as Frontend B
    participant H as MultiplexerDaemonHost
    participant T as MemoizedQueryTable
    participant S as SDK runtime

    A->>H: ListSession
    H->>T: query(clientId, data)
    T-->>H: forward
    H->>S: ListSession

    B->>H: ListSession
    H->>T: query(clientId, data)
    T-->>H: pending
    Note over B,H: Do not send a duplicate SDK query; wait for the notification fanout

    loop Each validity period while SessionList is missing
        T-->>H: retry saved ListSession
        H->>S: ListSession
    end

    S-->>H: SessionList
    H->>T: recordNotification(clientId, message, parsedValue)
    T-->>H: Refresh cache and clear pending
    H-->>A: broadcast SessionList
    H-->>B: broadcast SessionList

    A->>H: ListSession again within the validity period
    H->>T: query(clientId, data)
    T-->>H: cached SessionList
    H-->>A: targeted SessionList
```

#### 11.2.4 Lifecycle Cleanup

Memoized state belongs to the real runtime connections currently held by Host and cannot be reused across runtime lifecycles:

- `client-disconnected`: call `clearClient(clientId)` to cancel that runtime's retry timers and clear its cache and pending state.
- Physical discovery reset, legacy owner loss, or Host stop: call `clear()` to cancel all retry timers and clear all memoized state.
- Control client or WebSocket frontend disconnect: keep runtime cache because it belongs to the runtime, not to one frontend.
- A single runtime send failure: release only that client/request type's pending state without clearing other runtime caches.

This reduces 30 concurrent `ListSession` requests to one initial SDK query and, only while its notification is missing, one retry per validity period. A resulting notification is still fanned out once to 30 frontends, or 30 subscription deliveries. Later individual queries within the validity period each receive one targeted cached result instead of creating a 30 x 30 broadcast storm.

## 12. Legacy Multi-open Owner Compatibility

Multiplexer no longer lets each connector process compete for the legacy `LatestDriverProcess`. The legacy owner file is maintained only by daemon-side `LegacyOwnershipGuard`, for compatibility with physical-layer logic that still depends on the old multi-open owner.

Current `LegacyOwnershipGuard.start()` behavior:

1. If `DriverCloseMultiOpen=true`, disable the guard: silently enter `attached` without touching the legacy owner file, starting the monitor, or emitting ownership events. Later reacquire requests are no-ops. Otherwise, Host exposes physical state only after the guard has explicitly entered `attached`.
2. Create the legacy driver directory once during startup.
3. Claim ownership while holding the same directory-based `lockfile` used by the legacy connector, then write the daemon pid into `LatestDriverProcess`.
4. If `stop()` ran while the asynchronous claim was waiting for the lock, do not create the monitor afterward. Otherwise, check the owner file every 500 ms.

Lock acquisition preserves the legacy `mkdir(lockfile)` protocol but avoids deleting another process's short critical section immediately. The guard retries `mkdir` up to five times with a 10 ms interval. If the directory still exists, it logs a stale-lock warning, removes it with `rmdir` only when it is empty, and then acquires it. Work runs only after acquisition, and `finally` attempts release only when this call's `mkdir` succeeded. `reacquire()` reuses this same claim path and does not repeat driver-directory preparation.

Monitor logic:

- Owner pid is the current daemon: remain attached.
- Owner file is missing or invalid: rewrite current daemon pid.
- Owner pid is not alive: rewrite current daemon pid.
- Owner pid is another live process: daemon becomes unattached and Host calls `handleLegacyOwnershipLost()`.

When Host loses legacy owner, it:

1. Sets `legacyOwnershipAttached = false`.
2. Rejects and clears all pending routes.
3. Invalidates Host physical-discovery state and stops every device client watcher. `PhysicalConnector.devices` is preserved internally so an already-known device can be watched again after ownership is reacquired, but Host snapshots and getters hide all physical devices while ownership is unattached.
4. Closes and removes all USB runtime clients, and clears the selected runtime.
5. Actively closes and removes all WebSocket app/WiFi runtime clients, while retaining live WebSocket Driver frontend connections.
6. Publishes a snapshot from those authoritative Maps and refreshes WebSocket `ClientList`: only live Driver clients remain; devices and USB/WiFi runtimes are absent.
7. Broadcasts `legacy-ownership-changed`, and the connector facade converts it into a `MultiOpenStatus.unattached` callback.

There is no synthetic empty snapshot and no ownership-loss-only mirror reset. Host preserves the internal physical device table for later reacquisition, but serializes no physical devices or USB runtimes while unattached; it clears the USB/WiFi runtime Maps and serializes the retained Driver Map. WebSocket `ClientList` observes the same ownership-filtered USB state and WiFi runtime Map, and the facade reconciles all mirrors from that snapshot. Therefore `ClientList`, Host snapshot, and facade mirrors converge on one visible state even when a WiFi runtime and Driver frontend use the same numeric client id.

Later `connectDevices()`, `startAllDeviceClientWatchers()`, and desired-state recovery reacquire ownership inside the Host before restoring physical discovery. This does not return to the old connector implementation; it only lets the daemon regain the owner file required by the legacy physical layer.

## 13. Fault Recovery and Shutdown

### 13.1 Daemon Crash or Control Socket Disconnect

After daemon crash, the connector's control socket closes. `MultiplexerDaemonClient.closeSocket()` rejects pending RPCs and emits a disconnected connection event. `DebugRouterConnector` receives the event, clears local mirrors, then starts desired-state recovery.

Recovery flow:

1. `daemonClient.connect()` ensures the daemon again.
2. If device discovery was previously requested, run `connectDevices(-1, null, isAutoListenClients)` again.
3. If `startAllDeviceClientWatchers()` was previously requested, start all runtime watchers again.
4. If the WebSocket server was previously started, run `startWSServer()` again.

Each disconnect triggers one recovery attempt, using the normal connection retry budget. Automatic startup logs its final failure as a warning. Background recovery surfaces its final failure as an unhandled promise rejection. A failure alone does not schedule another recovery attempt.

State recovery converges on daemon snapshot. Even if an earlier control message or snapshot was lost, the full snapshot after reconnect overwrites local mirrors and realigns state.

| State                                                   | Owner                                    | Recovery                                                                                                                                                                                                                                             |
| ------------------------------------------------------- | ---------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Real device connection                                  | Daemon-side `PhysicalConnector`          | Daemon scans again and broadcasts snapshot.                                                                                                                                                                                                          |
| Local device, USB runtime, and WebSocket client mirrors | Connector facade                         | Rebuilt from snapshot; the WebSocket portion is restored only for a facade that requests `startWSServer()` again.                                                                                                                                    |
| Connector pending RPC                                   | Connector-side `MultiplexerDaemonClient` | Rejected when control socket disconnects; caller retries through existing logic.                                                                                                                                                                     |
| pending route                                           | Daemon-side `PendingRouteTable`          | Created for request lifecycle; cleared on requester disconnect, runtime disconnect, Host reset, or timeout.                                                                                                                                          |
| memoized notification query                             | Daemon-side `MemoizedQueryTable`         | Starts empty after daemon recovery and is repopulated by matching runtime notifications; isolated by runtime client; retries pending queries once per validity period; cancels timers and clears state on runtime disconnect or Host/physical reset. |
| WiFi runtime / WebSocket frontend connection            | Daemon-side `WebSocketController`        | The app/frontend reconnects after WebSocket disconnect; Driver count is used for daemon idle detection, while requester-targeted snapshots and facade-side filtering restore the WebSocket mirrors.                                                  |

### 13.2 Daemon Idle Auto-shutdown

The public facade passes this default:

```text
multiplexerDaemonIdleTimeout = 600000ms
```

Host idle detection only counts two upper-layer consumers:

1. Registered local control socket connections, meaning connector API users.
2. WebSocket frontends whose type is `Driver`.

When both counts are 0, Host starts the idle timer. When the timer expires, Host requests process shutdown through the handler installed by `bootstrap.ts`. The handler stops Host and then exits the daemon process. If a new control connection or Driver frontend connects during the idle window, the timer is cancelled.

WiFi runtime/app connections are not consumers for idle ownership. Connecting, disconnecting, or continuing to use a phone over WiFi does not cancel or restart the idle timer; without a Connector control client or Driver frontend, the daemon exits after the configured timeout and closes the shared WebSocket server as part of `stop()`.

If `multiplexerDaemonIdleTimeout` is negative, Host does not enable idle auto-shutdown. The public facade always supplies either the caller's value or its 600000 ms default.

### 13.3 Daemon Replacement/Yield

When a connector finds an idle outdated daemon or an unhealthy daemon that must be replaced, Manager identifies every matching process through the data directory's daemon marker. With zero or one match it requests graceful shutdown through the control protocol when possible. Host forwards that request to the cleanup handler in `bootstrap.ts`, which stops Host-owned resources and exits the process. Multiple matches are ambiguous, so Manager bypasses graceful RPC and force-stops every live match. If a single graceful shutdown cannot complete, Manager also falls back to process-level termination. Stale endpoint artifacts are cleaned even when no pid is found. An outdated daemon with an active Connector or Driver frontend is not stopped automatically. This flow does not rely on a daemon-owned discovery or runtime lock file.

### 13.4 Unknown Response ID

When Host receives a runtime response with a valid response ID but no matching route, it drops the message and does not broadcast it. This avoids leaking one frontend's request-response reply to other frontends.

## 14. Configuration and Compatibility

Current Multiplexer-related `DebugRouterConnectorOption` fields:

| Option                         | Purpose                                                                                              |
| ------------------------------ | ---------------------------------------------------------------------------------------------------- |
| `multiplexerDaemonIdleTimeout` | Daemon idle shutdown timeout. Facade default is 600000 ms.                                           |
| `multiplexerStartupTimeout`    | Timeout for waiting for daemon readiness. Default is 5000 ms.                                        |
| `multiplexerRpcTimeout`        | Default control RPC timeout. Default is 5000 ms.                                                     |
| `multiplexerDaemonEntry`       | Daemon entry js path, used by tests or special packaging scenarios.                                  |
| `multiplexerLegacyDriverDir`   | Directory containing the legacy `LatestDriverProcess`.                                               |
| `enableWebSocket`              | Enables WebSocket exposure for this facade; daemon startup behavior is shared.                       |
| `connectionTrace`              | Daemon-global trace configuration; only serializable string output paths cross the process boundary. |
| `enableDebugMode`              | Debug/test-only replacement on every daemon ensure using this Connector's exact options.             |
| `websocketOption.port`         | Retained for the legacy option shape but ignored; selection starts at 19783.                         |
| `websocketOption.roomId`       | Room id returned by WebSocket `RoomJoined`.                                                          |

`MultiplexerDaemonHostOption.memoizedNotificationTtlMs` controls the daemon-side cache validity period and pending retry interval and defaults to 1000 ms. It is currently an internal Host option used for embedding and deterministic tests, not a public `DebugRouterConnectorOption` propagated through daemon startup.

Host consumes facade platform flags and transport options at registration, then acquires managers through PhysicalConnector's explicit APIs and releases unused managers when controls disconnect. On each control registration, Host logs `PhysicalConnectorOption:` with the registered facade options and reports `PhysicalConnectorInitOfNoManualConnect` with that same option string when the registering Connector has `manualConnect: false`. PhysicalConnector accepts only the Host-owned trace recorder in its constructor. WebSocket capability can also be enabled by a later facade and remains enabled for the daemon lifetime. Each Connector filters its own exposed devices and clients. `enableDebugMode` replaces the daemon and clears capabilities accumulated from earlier facades. The daemon entry validates `connectionTrace.enabled` as boolean, `connectionTrace.output` as a string path, and `connectionTrace.bufferSize` as a non-negative finite number; recorder instances are rejected. `reportService` is a Connector-local option and is not serialized across the process boundary or included in configuration logs. Each `DebugRouterConnector` initializes its supplied non-null service with that Connector's `manualConnect` and retains that exact instance. Services are not shared by the facade implementation. Constructing another Connector calls `init()` again, even if the caller passes the same service object; reconnecting an existing Connector does not. Null or omitted options disable only that Connector. Initialization failures propagate to the constructor caller. The public `DriverReportService` interface remains unchanged; `getDriverReportService()` accesses the daemon/physical-layer service installed through `setDriverReportService()`, independently of facade-local services.

Host owns a `DaemonReportServiceBridge`, installed through the daemon's existing report-service getter before constructing `PhysicalConnector`. Its `init()` is intentionally empty; existing daemon-side `report()` call sites remain unchanged. The bridge stores report data (`eventName`, `metrics`, `categories`) and a status. `disconnected` means no connected Connector has reporting enabled, including when only reporting-disabled Connectors are connected; reports are queued in either case. Otherwise, `forward` sends each report to the first registered, still-connected reporting-enabled control. A new connection does not displace that recipient. Host updates bridge status on registration/disconnection; each update drains or pauses the FIFO using the current status. Host shutdown closes and uninstalls its bridge. `close()` clears the queue and enters the terminal `closed` state, which ignores reports and later status updates.

The bridge retains at most 100 queued reports, discarding the oldest event when a new report reaches a full queue. In the forward state, new reports are sent directly to the selected Connector. It retains the supplied parameter references, normalizes absent `metrics` and `categories` to `null`, and leaves JSON serialization to the control transport without separate byte-size accounting. Queued events are dequeued once before delivery; failed sends are not retried across Connectors. The protocol provides best-effort telemetry, not acknowledged delivery. The receiving Connector invokes its own initialized service directly, preserving the reporting implementation's error behavior. Telemetry enrichment and upload belong entirely to the caller-supplied implementation.

Reporting capability registration and the targeted `report` event were introduced in protocol version 1. Version 2 adds facade options to registration; omitted facade options use Host defaults for legacy clients.

The public facade no longer treats `enableMultiplexer`, `enableProxy`, `proxyDaemonIdleTimeout`, or `DEBUG_ROUTER_PROXY*` as compatibility entries, and it does not mutate constructor options through a `setOptionByEnv()` path. Callers should configure the facade through `DebugRouterConnectorOption` and use the `multiplexer*` naming. The remaining environment reads are narrow legacy/runtime integrations: `DriverCloseMultiOpen` controls legacy ownership handling, and `DriverConnectionTracePath` provides the existing trace-output fallback inside the daemon.

Protocol compatibility rules:

1. `daemon.protocolVersion === connector.protocolVersion`: reuse directly.
2. `daemon.protocolVersion > connector.protocolVersion`: reuse the newer daemon; the Connector only calls RPCs and events it knows.
3. `daemon.protocolVersion < connector.protocolVersion` and `daemon.isInUse === false`: connector treats the daemon as outdated and runs replacement.
4. `daemon.protocolVersion < connector.protocolVersion` and `daemon.isInUse === true`: connector reports that active connections block the upgrade and leaves the daemon running.

## 15. Typical Flows

### 15.1 First Connector Startup

1. Facade creates discovery, manager, and daemon client.
2. `connectDevices()` triggers `daemonClient.connect()`.
3. Health probe cannot reach the fixed endpoint, so Manager acquires `spawn.lock`.
4. Manager spawns detached daemon entry.
5. `bootstrap.ts` constructs and starts Host. Host starts the control server at the fixed endpoint without holding a runtime lock.
6. Connector sends `register`, receives `register-response`, and then receives the initial `snapshot`.
7. Facade uses the `connectDevices` RPC to ask Host to start physical device discovery.

### 15.2 Later Connector Startup

1. Facade probes the fixed local endpoint with a framed `health` request.
2. Health and protocol arbitration succeed, so it registers with the existing control server.
3. The new control connection receives the current snapshot followed by a targeted replay of the daemon's initialized legacy ownership state. The facade applies that event to `MultiOpenStatus` and invokes `MultiOpenCallback` when the status changes from `unInit`.
4. Later physical-device and USB-runtime lifecycle changes are broadcast as snapshots to all control clients. USB/WiFi runtime routing shares one processing strategy and emits `client-message` with the matching source. Connector facades expose WebSocket lifecycle and message state only after requesting `startWSServer()`.

### 15.3 Driver Frontend Requests a Runtime

1. A facade calls `startWSServer()`, and the daemon starts or reuses the shared WebSocket server.
2. The Driver frontend registers with type `Driver` and enters `webClients`; facades that requested the WebSocket service synchronize the corresponding Driver mirror.
3. The Driver frontend sends `Customized` with the target runtime `client_id`.
4. Host selects the USB or WiFi runtime by client id, allocates a global CDP/App id, and records `webClientId + originalId + clientId`.
5. When the runtime response enters the unified inbound path, Host matches the route and restores the original id and real runtime client id.
6. Host sends the response only to the originating Driver frontend; it does not leak to other Drivers or control clients.

### 15.4 SDK-initiated Event

1. A USB or WiFi runtime sends a CDP/App notification without request ID.
2. Host recognizes it as an SDK-initiated event and rewrites runtime client ID.
3. If WebSocket is enabled, Host broadcasts it to all Driver frontends.
4. Host applies the same broadcast logic for both transports, using `client-message` with source `usb-runtime` or `websocket-runtime`.
5. Connector facades dispatch USB events into the corresponding `MultiplexerUsbClient` local event system and expose WiFi events through the WebSocket event surface after requester-state filtering.

### 15.5 Concurrent `ListSession` Queries

1. The first frontend sends `ListSession` for a runtime client. Host records a pending query and forwards it to the SDK runtime.
2. Other frontends send `ListSession` for the same runtime within 1000 ms. Host coalesces these queries and does not send duplicate runtime messages.
3. If no `SessionList` arrives within the validity period, Host resends the saved query directly to that runtime and repeats this step once per validity period.
4. The runtime sends `SessionList`. Host records the complete rewritten notification, cancels the retry timer, clears the pending marker, and broadcasts the notification through the original WebSocket and control event paths.
5. A frontend sends another `ListSession` while the recorded notification is fresh. Host sends the cached `SessionList` only to that frontend.
6. After the cached notification expires, the next `ListSession` starts a new pending and retry lifecycle.

## 16. Validation Coverage

The current test layers cover the main behavior introduced by this design:

| Layer                             | Current coverage                                                                                                                                                                                                                                                                                                                                                                  |
| --------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Unit                              | Control framing/limits/invalid input and first-message timeout, health classification/retry, duplicate-daemon and process-lookup cleanup, tokenized file-lock safety, legacy-lock retry, memoized-query retry/cleanup, Host routing and WebSocket-start recovery, requester-scoped mirrors, connection trace ownership, overlapping client ids, and ownership-loss state cleanup. |
| Integration                       | Fixed-endpoint daemon discovery, concurrent daemon startup, version replacement, reconnect/snapshot convergence, routing isolation, daemon idle lifecycle, daemon-owned connection trace, WiFi runtime behavior, and legacy ownership preemption/reacquire.                                                                                                                       |
| Package-entry E2E without devices | Shared daemon/facade behavior, WebSocket routing, WiFi runtime registration and proxy APIs, Driver preservation during ownership loss, and snapshot/`ClientList` convergence.                                                                                                                                                                                                     |
| Real-device USB E2E               | Android/iOS discovery, runtime watcher recovery, request-response routing, legacy ownership preemption, and stress/churn flows through `real_device.js` and `real_device_stress.js`.                                                                                                                                                                                              |
| Real-device WiFi E2E              | Android WiFi registration, public lifecycle/mirrors, Driver and Connector round trips, proxy calls, and disconnect cleanup through `real_device_wifi.js`.                                                                                                                                                                                                                         |

Protocol validator unit tests cover every RPC method's parameter and method-aware result branch, all three control event variants, snapshot DTOs, optional diagnostic fields, malformed envelopes, and the exact empty-object contracts. This keeps the MR1 protocol foundation independently reviewable before the later daemon and facade implementation slices.

Primary commands are:

```bash
cd debug_router_connector
npm run test:multiplexer
npx mocha "../test/integration/multiplexer/**/*.test.js"

cd ../test/e2e_test/connector_test
npm run test:multiplexer:without-device
npm run test:multiplexer:with-device:android
npm run test:multiplexer:with-device:ios
npm run test:multiplexer:with-device:wifi:android
npm run test:multiplexer:stress
```
