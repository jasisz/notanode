# Architecture

## Components

| Module | Responsibility |
|---|---|
| `main.c` | Bluetooth/settings startup, global pairing/MTU callbacks, UART shell |
| `upstream.c` | central scan, target match, security, discovery, subscription, GATT client I/O, RSSI, reconnect |
| `downstream.c` | peripheral advertising, secured Meshtastic GATT server, single-client policy, bond clearing |
| `proxy.c` | ordered static queues, serialized GATT transactions, backpressure, exact byte forwarding |
| `relay_state.c` | explicit named state and transition logs |
| `storage.c` | target identity/name, upstream PIN, verbose flag in Settings/NVS |
| `diagnostics.c` | LEDs, buttons, traffic pulses, counters |

The BLE controller is configured for exactly two connections. Module APIs use a
single current connection today but do not expose the Zephyr connection globals
to the proxy, leaving room for a future per-session proxy object without
changing GATT transport semantics.

## State and availability

```text
BOOT -> UPSTREAM_SCANNING -> UPSTREAM_CONNECTING -> UPSTREAM_SECURING
     -> UPSTREAM_DISCOVERING -> UPSTREAM_SUBSCRIBING -> UPSTREAM_READY
     -> DOWNSTREAM_ADVERTISING -> BRIDGING

upstream loss -> terminate downstream -> UPSTREAM_RECONNECTING -> scan
downstream loss -> retain upstream -> DOWNSTREAM_ADVERTISING
```

Advertising includes the complete Meshtastic service UUID and begins only after
all three upstream characteristics and the `FromNum` CCCD have been discovered
and subscription has completed.

## Forwarding

Downstream writes are accepted only as complete values up to 512 bytes. They
enter a four-frame FIFO. One upstream GATT write is in flight at a time; success
pops the frame, failure is retried three times, and persistent failure causes a
targeted upstream reconnect.

An upstream `FromNum` sets the drain request and records its exact 32-bit value.
A successful `ToRadio` write also starts a drain because config responses do not
produce `FromNum`. Upstream `FromRadio` reads continue until empty or until the
four-frame downstream FIFO is full. Full means backpressure: the relay stops
consuming the stock node rather than silently dropping its next entry.

After the first notification-driven frame is safely queued, downstream receives
the preserved `FromNum`. Each offset-zero `FromRadio` transaction pops exactly
one frame; blob-read offsets continue serving that same frame. An empty FIFO is
represented by a zero-length read.

Both FIFOs and all active GATT buffers are static. Session teardown purges both
queues so the next downstream owner starts a clean transport session. Counters
and logs expose rejection, overflow, malformed length, retry, and GATT failure.

Each hot-path upstream GATT read/write owns a 10-second transaction watchdog.
The BLE callback and watchdog atomically compete to complete the operation, so
a boundary race cannot complete it twice. A timeout invalidates the session and
uses the normal upstream disconnect/reconnect path; late callbacks are ignored.

## Recovery and security

Upstream and downstream bonds share Zephyr's identity store but are managed
independently by role/address. Upstream loss cancels availability, disconnects
the phone, clears in-flight proxy state, and reschedules scanning. Downstream
loss clears only session queues and keeps upstream connected.

All downstream proxy attributes require authenticated access. Upstream requests
L2 and lets the stock node's AuthReq select PIN/MITM, preserving compatibility
with Zephyr's treatment of nRF52 LE Legacy Passkey. No pairing material is
logged. BTN2 and BTN3 provide separate recovery paths.

Zephyr stack watermarking is enabled in this development build. `notanode
stacks` exposes per-thread used space and remaining headroom over UART so stack
sizes can be tightened from measurements rather than guesses.
