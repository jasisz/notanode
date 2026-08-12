# Hardware and compatibility test checklist

Record firmware commit, Meshtastic node model/version, app version, phone/OS,
both MTUs, and `notanode stats` before and after every run. A compile pass is not a
substitute for these tests.

## Milestone 1: upstream only

- [ ] Configure target by identity; observe candidate, RSSI, connect, security,
  service/characteristic/CC discovery, subscription, and solid LED1.
- [ ] Repeat with fixed PIN, random PIN, and `NO_PIN` where available.
- [ ] Confirm bond restoration after relay and node reboots.
- [ ] Observe periodic RSSI and negotiated MTU.
- [ ] Use verbose logs for a controlled `ToRadio` test and verify non-empty and
  empty `FromRadio` reads without exposing secrets.

## Milestone 2: downstream compatibility

- [ ] With upstream ready, official iOS discovers **NotANode_52D0**.
- [ ] First connection prompts for the configured relay PIN.
- [ ] iOS discovers all three required characteristics and confirms `FromNum`.
- [ ] Disconnect/reconnect uses the stored bond.
- [ ] Verify official Android and Python/desktop clients where available.

## Milestones 3 and 4: transparent initialization and LoRa

- [ ] iOS completes config-only nonce 69420 and displays real upstream config.
- [ ] iOS completes NodeDB-only nonce 69421 and displays the real NodeDB.
- [ ] No relay identity leaks into application-layer node state.
- [ ] Send text: iPhone -> relay -> stock node -> LoRa -> remote node.
- [ ] Receive text: remote node -> LoRa -> stock node -> relay -> iPhone.
- [ ] Repeat while logging sizes, queue depths, and counters.

## Milestone 5: range extension

- [ ] Establish a location where direct phone-to-node BLE is unreliable.
- [ ] Place DK where each individual link is reliable.
- [ ] Repeat initialization, send, and receive tests.
- [ ] Capture upstream RSSI over at least 30 minutes and note disconnect count.
- [ ] Demonstrate a practical location/range improvement, not merely a bench
  connection.

## Milestone 6: remembered devices

- [ ] Bond device A and device B.
- [ ] A connects, initializes, sends/receives, then disconnects.
- [ ] B connects, performs fresh initialization, sends/receives, disconnects.
- [ ] A reconnects without reflashing and works again.
- [ ] Attempt B while A is active; A remains undisturbed and no second session
  reaches the service. Confirm controller rejection or the rejection log.
- [ ] Confirm upstream stayed connected during ordinary A/B handoffs.

## Failure injection

### Upstream

- [ ] Power off/out-of-range: downstream is terminated, LED1 blinks, scan resumes.
- [ ] Return node: automatic security, discovery, subscription, advertising.
- [ ] Wrong PIN: explicit pairing/security failure, no secret printed.
- [ ] Delete either side of upstream bond and recover without board reboot.
- [ ] Reboot node and relay independently.
- [ ] BTN1 reconnect and BTN2 clear-target/bond behavior.

### Downstream

- [ ] Phone out of range, app killed, ordinary reconnect.
- [ ] Delete phone-side bond, then re-pair.
- [ ] BTN3 clears stored downstream bonds and disconnects the active client.
- [ ] Verify a failed/second client never disrupts the active owner.

### Transport

- [ ] Record unequal link MTUs, including downstream 247/upstream 69 if possible.
- [ ] Exercise a payload larger than one upstream ATT packet and verify byte-for-byte
  equality after GATT reassembly.
- [ ] Exercise downstream long write/read at 185 or 247 MTU.
- [ ] Send rapid `ToRadio` writes; verify FIFO ordering and explicit
  `INSUFFICIENT_RESOURCES` when full.
- [ ] Queue several incoming entries; verify one protobuf per read and an empty
  terminal read.

## Battery profile

- [ ] Configure and bond with the default image, flash the battery image without
  erasing NVS, and verify that target, PIN, and bonds were retained.
- [ ] Verify upstream connection, official-client initialization, and normal
  bidirectional traffic with the 100–150 ms requested intervals.
- [ ] Verify LED1/LED2 status pulses and 10 ms traffic pulses; no LED remains on.
- [ ] Power off upstream and observe eight-second scan bursts followed by
  5/10/20/40/60-second backoff; return the node during both scan and sleep.
- [ ] Confirm downstream discovery remains acceptable at 400–500 ms advertising.
- [ ] Measure current at the DK current-measurement header with USB disconnected
  in: upstream absent, upstream-ready advertising, and two-link bridging states.
- [ ] Hold downstream reads until backpressure appears; verify no silent drop.
- [ ] Inject GATT error/timeout/subscription loss and observe retry/reconnect.
- [ ] A forced upstream GATT stall increments `gatt_timeouts` exactly once;
  late completion does not forward or dequeue a frame twice.
- [ ] Attempt zero, malformed `FromNum`, and greater-than-512 values; verify
  explicit error logging/ATT rejection.

## Acceptance record

- [ ] `upstream_connects/disconnects` match observed links.
- [ ] `downstream_connects/disconnects` match observed links.
- [ ] Forward counters match sent/received test frames.
- [ ] `queue_overflows` and `forward_errors` are zero in nominal tests.
- [ ] After representative traffic, `notanode stacks` reports nonzero headroom
  for every thread; record the lowest value and thread name.
- [ ] Final flash/RAM report is captured for the exact tested build.
- [ ] All Definition-of-Done physical tests have evidence attached.
