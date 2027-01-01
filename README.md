# fleet-zephyr

A Zephyr module that connects devices to a **fleet-server**, over LTE on the
nRF91 or over Wi-Fi. Enable it with one Kconfig option, call three
functions, and the device has:

- **Enrolment**: one project key built into the firmware. Each device swaps it
  for a key of its own on its first connection.
- **Telemetry**: send CBOR maps, built with a few helper calls.
- **Device shadow**: the desired state set on the server reaches your callback,
  and the values you report back show on the server.
- **Firmware updates**: MCUboot images are downloaded over CoAP with block
  transfers, and an image that never reaches the server is rolled back. On
  the nRF91, modem firmware deltas too.
- **Logs**: Zephyr's logs go to the server in dictionary format, a few bytes
  per line. The level can be raised from the server.
- **Crash dumps**: coredumps are uploaded after the restart, and the server
  turns them into backtraces.
- **Boot status**: reset cause and boot count; on the nRF91 also the modem
  firmware, ICCID and the PSM timers the network granted.

It runs CoAP over DTLS 1.2 with pre-shared keys. There are two transports:

| Transport | Boards | DTLS and keys |
|---|---|---|
| nRF91 modem (LTE-M, NB-IoT) | nRF9151 DK, nRF9161 DK, nRF9160 DK, Thingy:91, Thingy:91 X, Circuit Dojo nRF9151 Feather and nRF9160 Feather | In the modem. No key is stored in application flash. |
| Zephyr IP stack (Wi-Fi, Ethernet) | nRF7002 DK | mbedTLS. Keys in TF-M protected storage. |

With a DTLS connection ID, a device that comes back behind a new NAT address
(after PSM, or a home router's UDP timeout) sends right away, with no new
handshake.

All eight boards build with nRF Connect SDK **v3.4.3**. The module has not
yet been tested on hardware.

## Quick start

```sh
west init -m https://github.com/danieasv/fleet-zephyr --mr main fleet-ws
cd fleet-ws && west update

cd fleet-zephyr/samples/hello_fleet
cp overlay-credentials.conf.example overlay-credentials.conf   # fill it in
west build --sysbuild -b nrf9151dk/nrf9151/ns -- -DEXTRA_CONF_FILE=overlay-credentials.conf
west flash
```

On the nRF7002 DK, build with `-b nrf7002dk/nrf5340/cpuapp/ns`, and give it a
Wi-Fi network in `overlay-credentials.conf`, or from its shell at run time:

```
uart:~$ wifi cred add -s <SSID> -k 1 -p <password>
uart:~$ wifi cred auto_connect
```

The network is stored and used again after a restart.

The sample sends a counter and the link's signal every 5 minutes, plus the
battery voltage and serving cell on the nRF91. It follows two desired-state
keys: `interval_s`, and `led`, which switches the board's first LED.

The network code is in [`src/net_lte.c`](samples/hello_fleet/src/net_lte.c)
and [`src/net_wifi.c`](samples/hello_fleet/src/net_wifi.c).
[`CMakeLists.txt`](samples/hello_fleet/CMakeLists.txt) picks one for the board,
along with `net-lte.conf` or `net-wifi.conf`. For another board, pass
`-DFLEET_NET=lte` or `-DFLEET_NET=wifi`.

## Use it in your application

Add the module to your `west.yml`:

```yaml
    - name: fleet-zephyr
      url: https://github.com/danieasv/fleet-zephyr
      revision: main
      path: modules/lib/fleet
```

Then add the options in [`samples/hello_fleet/prj.conf`](samples/hello_fleet/prj.conf)
(sockets, CoAP, zcbor and settings storage) to your own `prj.conf`, plus those
in `net-lte.conf` (modem library, LTE link control) or `net-wifi.conf` (Wi-Fi,
IP stack, mbedTLS DTLS). The transport follows: `CONFIG_FLEET_TRANSPORT_NRF91`
when the modem library is on, otherwise `CONFIG_FLEET_TRANSPORT_NATIVE`. Also
add your server and bootstrap key:

```
CONFIG_FLEET=y
CONFIG_FLEET_SERVER_HOST="fleet.example.com"
CONFIG_FLEET_PROJECT_SLUG="my-project"
CONFIG_FLEET_BOOTSTRAP_IDENTITY="bootstrap:..."
CONFIG_FLEET_BOOTSTRAP_SECRET="<64 hex characters>"
```

Keep the bootstrap key out of version control, for example in an overlay
file listed in `.gitignore`, as the sample does. Anyone who has it can enrol
devices in your project.

```c
#include <fleet/fleet.h>

static void on_desired(const struct fleet_desired *desired, struct fleet_map *reported)
{
        int64_t v;

        if (fleet_desired_int(desired, "interval_s", &v)) {
                interval_s = v;
        }
        fleet_map_int(reported, "interval_s", interval_s); /* what we run with */
}

static const struct fleet_callbacks callbacks = { .desired = on_desired };

int main(void)
{
        nrf_modem_lib_init();
        fleet_init(&callbacks);   /* before the modem goes online */
        lte_lc_connect();         /* on Wi-Fi: conn_mgr_all_if_connect() */

        for (;;) {
                struct fleet_map m;

                fleet_map_init(&m);
                fleet_map_float(&m, "temp_c", read_temperature());
                fleet_send("env", &m); /* connects, enrols the first time */
                fleet_disconnect();    /* sends logs, lets the radio sleep */
                k_sleep(K_SECONDS(interval_s));
        }
}
```

The API is documented in [`include/fleet/fleet.h`](include/fleet/fleet.h).

### What happens at the first connection after a start

`fleet_connect()` runs these steps once per start. Every request function
calls `fleet_connect()` itself.

1. If the device has no key of its own yet, it enrols. On the nRF91 the
   device key goes into the modem, which is taken offline briefly for the
   write. Elsewhere it goes into TF-M protected storage.
2. It sends the boot status. Once the server has answered, a newly installed
   image confirms itself.
3. It uploads a stored crash dump, if there is one.
4. It fetches the desired state and hands it to your `desired` callback, so
   the application can start from the server's settings.
5. It checks for a firmware update (`CONFIG_FLEET_OTA_CHECK_AT_START`).

### Firmware updates

1. Build with sysbuild and MCUboot, as the sample does.
2. Raise the version in your `VERSION` file. The library reports it and
   installs only higher versions.
3. Upload the build:

   ```sh
   FLEET_URL=https://fleet.example.com FLEET_PROJECT_ID=<uuid> FLEET_API_KEY=flk_... \
     scripts/fleet-upload.sh build/hello_fleet
   ```

   This uploads three files:
   - `zephyr.signed.bin`;
   - `log_dictionary.json`, without which the server cannot read the build's
     logs;
   - `zephyr.elf`, without which crash dumps have no backtrace.

   With `git` and `jq` installed it also sends the commits since your
   previous `v*` tag, which the server shows with the firmware.
4. Start a campaign in the web UI.

On nRF91 boards the library can also install **modem firmware deltas**
(`CONFIG_FLEET_OTA_MODEM`, on by default). Upload Nordic's delta file as it is
named (`mfw_nrf91x1_update_from_2.0.4_to_2.0.5.bin`) and start a campaign with
it. Only devices whose modem runs the delta's base version take part. The
delta goes to the modem's own scratch area, not to MCUboot, and the modem
applies it when the device restarts. Try a delta on a development kit before
a fleet: Nordic publishes test deltas to a `-FOTA-TEST` version and back.

On the nRF7002 DK, the 1 MB internal flash holds only the running image, so
updates are downloaded to the DK's external flash. The layout is in
[`boards/nrf7002dk_nrf5340_cpuapp_ns.overlay`](samples/hello_fleet/boards/nrf7002dk_nrf5340_cpuapp_ns.overlay)
and MCUboot's copy in [`sysbuild/`](samples/hello_fleet/sysbuild).

> **Signing key:** without `SB_CONFIG_BOOT_SIGNATURE_KEY_FILE`, images are
> signed with MCUboot's public development key, so anyone could sign an image
> your devices accept. Use your own key for real devices. MCUboot trusts only
> the key it was built with, so changing it later means flashing the
> bootloader again by cable.

### Crash dumps

Crash dumps need a flash partition labelled `coredump-partition`.
[`nrf91_coredump.dtsi`](samples/hello_fleet/nrf91_coredump.dtsi) takes 8 kB
from the settings storage on boards with the standard nRF91 layout. Include
it from your board overlay and set the `CONFIG_DEBUG_COREDUMP*` options as in
[`boards/`](samples/hello_fleet/boards). On other boards crash dumps stay off
until you add a partition. The Thingy:91 X keeps its settings in external
flash. The Thingy:91 keeps Nordic's factory layout, so it can still be
updated over USB, and that layout has no room for one. The nRF7002 DK has no
crash-dump partition yet.

## Options

| Option | Default | |
|---|---|---|
| `CONFIG_FLEET_SERVER_HOST`, `_PORT` | | The server; 5684 is the CoAP/DTLS port |
| `CONFIG_FLEET_DTLS_CID` | y | Keeps the session between requests |
| `CONFIG_FLEET_OTA` | y with MCUboot | Firmware updates |
| `CONFIG_FLEET_REMOTE_LOG` | y with `LOG` | Logs to the server; `_LEVEL` 2 (warnings) |
| `CONFIG_FLEET_COREDUMP` | y with a coredump partition | Crash dumps |
| `CONFIG_FLEET_STATUS` | y | Boot status record |
| `CONFIG_FLEET_DEVICE_UID_PREFIX` | `"nrf-"` | The device enrols as `<prefix><IMEI>` (nRF91) or `<prefix><hardware ID>` |
| `CONFIG_FLEET_MAP_SIZE_BYTES` | 512 | Space for one telemetry map |

Run `west build -t menuconfig` and open "Fleet client" for the rest.

## How it works

The wire protocol (CoAP paths, CBOR payloads, keys) is described in
[`doc/protocol.md`](doc/protocol.md).

The DTLS session and the key storage sit in
[`subsys/fleet/session_nrf91.c`](subsys/fleet/session_nrf91.c) (the modem's
DTLS) and [`subsys/fleet/session_native.c`](subsys/fleet/session_native.c)
(Zephyr's TLS sockets). Everything else is shared. Both offer only
`TLS_PSK_WITH_AES_128_CCM_8`.

With the native transport and the volatile TLS credentials backend (boards
without TF-M), the device key is saved with the settings subsystem in
ordinary flash. Lock the debug port (APPROTECT) on such devices.

## License

Apache-2.0
