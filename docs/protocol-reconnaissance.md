# Milestone 0: protocol reconnaissance

Reconnaissance was performed on 2026-08-11 against these official snapshots:

- Meshtastic firmware commit
  [`97f836186758a3ffef03a30f779c7aa51699febc`](https://github.com/meshtastic/firmware/commit/97f836186758a3ffef03a30f779c7aa51699febc)
- Meshtastic Apple commit
  [`38b33c614db3cc181a99db40bcdd86381266bf78`](https://github.com/meshtastic/Meshtastic-Apple/commit/38b33c614db3cc181a99db40bcdd86381266bf78)
- Meshtastic Android commit
  [`a22bf5e1758532176e7c945c7cfd527b5db0027b`](https://github.com/meshtastic/Meshtastic-Android/commit/a22bf5e1758532176e7c945c7cfd527b5db0027b)
- Meshtastic Python commit
  [`ae710478fb62924ee56f61f9c339f0aac018af82`](https://github.com/meshtastic/python/commit/ae710478fb62924ee56f61f9c339f0aac018af82)

## UUIDs and characteristic contract

The canonical definitions are
[`BluetoothCommon.h`](https://github.com/meshtastic/firmware/blob/97f836186758a3ffef03a30f779c7aa51699febc/src/BluetoothCommon.h#L9-L15).

| Item | UUID | Current required properties |
|---|---|---|
| Meshtastic service | `6BA1B218-15A8-461F-9FA8-5DCAE273EAFD` | primary service, advertised |
| `ToRadio` | `F75C76D2-129E-4DAD-A1DD-7866124401E7` | Write (with response) |
| `FromRadio` | `2C55E69E-4993-11ED-B878-0242AC120002` | Read |
| `FromNum` | `ED9DA18C-A800-4F66-A670-AA7547E34453` | Read + Notify, CCCD |
| optional `LogRadio` | `5A3D6E49-06E6-4423-9944-E9DE8CDF9547` | Read + Notify/Indicate, platform dependent |

The nRF52 implementation creates `FromNum` as read/notify, `FromRadio` as read,
and `ToRadio` as write in
[`NRF52Bluetooth.cpp`](https://github.com/meshtastic/firmware/blob/97f836186758a3ffef03a30f779c7aa51699febc/src/platform/nrf52/NRF52Bluetooth.cpp#L190-L233).
The protobuf transport ceiling is 512 bytes; current generated maxima are 510
bytes for `FromRadio` and 504 for `ToRadio` (`PhoneAPI.h` and generated
`mesh.pb.h`). The relay therefore uses a 512-byte non-truncating bound.

## Official iOS discovery and recognition

The current Apple app calls CoreBluetooth scan with only the Meshtastic service
UUID in
[`BLETransport.swift`](https://github.com/meshtastic/Meshtastic-Apple/blob/38b33c614db3cc181a99db40bcdd86381266bf78/Meshtastic/Accessory/Transports/Bluetooth%20Low%20Energy/BLETransport.swift#L135-L150).
After service discovery it requires only `ToRadio`, `FromRadio`, and `FromNum`,
then waits for the encrypted `FromNum` CCC subscription to confirm pairing in
[`BLEConnection.swift`](https://github.com/meshtastic/Meshtastic-Apple/blob/38b33c614db3cc181a99db40bcdd86381266bf78/Meshtastic/Accessory/Transports/Bluetooth%20Low%20Energy/BLEConnection.swift#L319-L389).

Consequences:

- The advertised 128-bit service UUID is required.
- Device name, manufacturer data, Device Information Service, model, hardware
  model, firmware version, and Battery Service are not discovery gates.
- `LogRadio` is optional.
- Apple currently attempts notification enable on `FromRadio`, but explicitly
  treats notify-not-supported there as benign. Stock firmware still exposes it
  as read-only.
- iOS permits an honest, recognizable name; no stock-node metadata spoofing is
  needed.

Android also scans live advertisements by the service UUID, but its remembered
bonded-device picker filters names with `^.*_([0-9a-fA-F]{4})$`. The relay is
therefore named `NotANode_52D0`: recognizable without impersonating an upstream
node while retaining Android remembered-device compatibility. Python can
connect by address.

## Security and bonding

Stock firmware has three configured modes:

- `NO_PIN`: open service/Just Works;
- `FIXED_PIN`: configured six-digit passkey;
- `RANDOM_PIN`: a generated value from 100000 through 999999, normally shown on
  the node.

PIN modes apply encrypted-with-MITM permissions; the current nRF52 code is
visible in
[`NRF52Bluetooth.cpp`](https://github.com/meshtastic/firmware/blob/97f836186758a3ffef03a30f779c7aa51699febc/src/platform/nrf52/NRF52Bluetooth.cpp#L275-L316).
Bonding is managed by the platform BLE stack and reused on reconnect.

The relay therefore uses two independent Zephyr security contexts. Upstream
requests encrypted L2 transport while retaining a keyboard-only PIN callback.
The peer's AuthReq then selects Passkey Entry for `FIXED_PIN`/`RANDOM_PIN` and
Just Works for `NO_PIN`; Secure Connections peers naturally finish at L3/L4.
This sequence is necessary with current Zephyr, which deliberately classifies
LE Legacy Passkey keys as L2 and rejects legacy pairing if the initiator
explicitly requests L3. Stock nRF52 Meshtastic still uses that legacy pairing
path. Downstream uses its own fixed compile-time passkey, persists up to eight
bonds, and requires authenticated access to all three proxy characteristics.

## PhoneAPI startup

`ToRadio.want_config_id` is simply forwarded. Current Apple uses a two-stage
flow:

1. write `want_config_id = 69420` (configuration only);
2. repeatedly read `FromRadio` until matching `config_complete_id`;
3. send the normal heartbeat/setup traffic;
4. write `want_config_id = 69421` (NodeDB only);
5. drain the NodeDB stream to completion.

The current Apple implementation is in
[`AccessoryManager.swift`](https://github.com/meshtastic/Meshtastic-Apple/blob/38b33c614db3cc181a99db40bcdd86381266bf78/Meshtastic/Accessory/Accessory%20Manager/AccessoryManager.swift#L365-L431).
Firmware handles any `want_config_id` by resetting its sending state and emits
the same nonce in `config_complete_id`; see
[`PhoneAPI.cpp`](https://github.com/meshtastic/firmware/blob/97f836186758a3ffef03a30f779c7aa51699febc/src/mesh/PhoneAPI.cpp#L267-L355).

Current clients proactively start a read drain immediately after writing the
request. This matters because firmware emits `FromNum` only in the live
`STATE_SEND_PACKETS` state, not during configuration. The relay likewise starts
an upstream drain after every successful `ToRadio` write, so an opaque config
handshake does not deadlock.

## `FromNum` and `FromRadio` semantics

`FromNum` is a four-byte little-endian generation/wake value originating in the
phone queue; it is not a queue depth. Firmware notifies it only when the
PhoneAPI is ready for live packets. A notification tells a client to drain.

Each `FromRadio` read consumes/returns one serialized `FromRadio` protobuf. The
client repeats reads until a zero-length value. Apple implements that exact
loop in
[`BLEConnection.swift`](https://github.com/meshtastic/Meshtastic-Apple/blob/38b33c614db3cc181a99db40bcdd86381266bf78/Meshtastic/Accessory/Transports/Bluetooth%20Low%20Energy/BLEConnection.swift#L157-L205).
The current NimBLE firmware notes that zero-length reads are normal in live
mode, while config-mode reads may wait for data.

The relay consumes an upstream frame into its bounded queue, preserves an
upstream `FromNum` value when one accompanied the data, and then issues the
downstream wake. It never treats the number as a count. Current Apple clients
proactively drain after `want_config_id`, but hardware testing found that an
older released client can instead wait for `FromNum` and deadlock with queued
configuration frames. For compatibility, an empty-to-nonempty transition
without an upstream notification emits a locally incremented wake value. This
does not alter or interpret the queued `FromRadio` protobuf.

## ATT MTU and fragmentation

The two negotiated ATT MTUs are independent. PhoneAPI values can exceed either
link's single-PDU limit, so the relay uses Zephyr GATT long operations:

- upstream `bt_gatt_write` performs prepare/execute as required by the upstream
  MTU;
- upstream long-read callbacks reassemble chunks into exactly one 512-byte
  static frame;
- downstream Zephyr ATT reassembles prepare writes before the application write
  callback;
- downstream `bt_gatt_attr_read` serves offsets for long reads.

No protobuf-level fragmentation is added. The local ATT MTU is 247 and DLE is
251. Three downstream prepare buffers cover 512-byte writes at common iOS MTUs;
the deliberate MTU-23 limitation is documented in the README.

## Viability and consecutive sessions

An opaque proxy is viable because the official clients key on the GATT service,
all startup requests are ordinary `ToRadio` protobufs, and responses are
self-contained `FromRadio` protobufs. With one downstream owner there is no
need for nonce rewriting, NodeDB caching, or session multiplexing.

Starting another `want_config_id` on the same upstream link explicitly restarts
the firmware's configuration state, so sequential normal clients do not require
an upstream reconnect for functional initialization. One caveat exists:
optional Meshtastic lockdown/admin authorization is deliberately scoped to a
physical BLE link. Keeping the upstream physical link alive can therefore carry
that authorization across a downstream-client handoff. Resetting that security
boundary requires reconnecting upstream; v0.1 reports this limitation instead
of decoding lockdown protobufs.
