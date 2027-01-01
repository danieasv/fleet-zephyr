# Device protocol

How a device talks to fleet-server. The library implements all of it; this
page is for reading the code, debugging with a packet capture, or writing a
client for another platform.

## Transport

- **CoAP** (RFC 7252) over **DTLS 1.2**, UDP port 5684.
- Pre-shared keys only, cipher suite `TLS_PSK_WITH_AES_128_CCM_8`.
- Optional DTLS connection ID (RFC 9146). The server issues one, and the device
  sends none. The server moves a session to a new address only after an
  authenticated record arrives from there.
- All requests are confirmable. Payloads are **CBOR** maps of at most 1024
  bytes.
- A device sends requests; the server never starts an exchange.

## Keys

| Key | Where it comes from | Used for |
|---|---|---|
| Bootstrap key | The project's Security page in fleet-server. It is the same for every device in a project and is built into the firmware. | `POST /bootstrap` only |
| Device key | The server's answer to `/bootstrap`. Unique per device. | Everything else |

The server accepts `/bootstrap` only for a `device_uid` it does not know yet,
or for one an operator has allowed to enrol again ("Allow re-enrolment",
valid for one hour). When a device enrols again, its old key stops working.

## Requests

### `POST /bootstrap` (bootstrap key)

```
{ device_uid: "nrf-350457791234567", project_slug: "my-project",
  bootstrap_secret: h'…32 bytes…', hardware_version: "nrf9151dk",
  firmware_version: "1.0.0" }
```
→ `2.01 Created`:
```
{ device_id: "<uuid>", psk_identity: "dev:<uuid>…", psk_secret: h'…32 bytes…' }
```

### `POST /t`: telemetry

```
{ _topic: "hello", _fw: "1.0.0", _gen: 7, counter: 42, bat_mv: 3920, … }
```
- `_topic` groups the records on the server.
- `_fw` is the running version.
- `_gen` is the last shadow generation the device applied.

→ `2.04 Changed`. The reply payload may be empty, or a map with:

- `generation` and `desired`: sent when `_gen` is behind the server's
  generation. This saves a separate `GET /s`.
- `loc: [lat·1e5, lon·1e5, accuracy_m]`: the server's position estimate from
  the reported cells (`cell`, `tac`, `mcc`, `mnc`, and optionally `ncells`).

The topic `status` is the boot status: build, board, reset cause and boot
count, and on the nRF91 the modem firmware (`mfw`), ICCID and PSM timers, and
after a modem update the modem's result (`mdfu`).

### `GET /s` and `PUT /s`: shadow

- `GET /s` → `2.05 Content`, with `{ generation: 7, desired: { … } }`.
- `PUT /s`, with `{ generation: 7, reported: { … } }` → `2.04 Changed`.

The library handles these desired keys itself:

| Key | Type | Effect |
|---|---|---|
| `reboot` | int | Restarts when the value is higher than the last one acted on |
| `ota` | any | Checks for an update now |
| `log_level` | int 0–4 | Sets the level of logs sent to the server. The level falls back after `CONFIG_FLEET_REMOTE_LOG_RAISE_S` |

### `GET /f` and `GET /f/<firmware_id>`: firmware update

- `GET /f` → `{ available: true, firmware_id: "…", version: "1.1.0", size: 312345 }`.
- `GET /f/<firmware_id>` with Block2 (RFC 7959), in 1024- or 512-byte blocks,
  several in flight.

The image is an MCUboot-signed `zephyr.signed.bin`. The device installs only a
version higher than its own.

Modem firmware deltas (nRF91, `CONFIG_FLEET_OTA_MODEM`):
- A device that can install them asks `GET /f?m=1`. Only such devices are
  offered one: `{ available: true, kind: "modem", firmware_id: "…",
  version: "mfw_nrf91x1_2.0.5", size: 250000 }`.
- The server offers a delta only to a device whose modem runs the delta's
  base version (the last `mfw` in its boot status).
- The device writes it to the modem's scratch area (`dfu_target` modem delta),
  restarts, and the modem applies it. The next boot status carries the modem
  version (`mfw`) and the modem's result (`mdfu`, `NRF_MODEM_DFU_RESULT_*`).

### `POST /l`: logs

```
{ v: "1.0.0", b: "<build id>", up: <uptime ms>, d: h'<dictionary log records>' }
```
The records are Zephyr dictionary-format log messages
(`log_output_dict.h`). The server decodes them with the `log_dictionary.json`
of the build named by `b`.

### `POST /cd`: crash dump

```
{ b: "<build id>", v: "1.0.0", n: <total bytes>, o: <offset>, d: h'<chunk>' }
```
Each chunk gets `2.04 Changed`. The server stores the dump once it has all `n`
bytes. It then decodes the dump with the build's `zephyr.elf` into a backtrace.

## Build id

Every build gets a random id: the string `fleet-build-id:<16 hex>`, generated
by `cmake/build_id.cmake`. The same string appears in three places:
- the image;
- `log_dictionary.json`;
- `zephyr.elf`.

That is how the server pairs logs and crash dumps with the files of the exact
build. Two builds of the same version have different string addresses.
