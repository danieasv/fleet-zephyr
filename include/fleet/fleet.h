/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Fleet client: connects a Zephyr device to a fleet-server.
 *
 * The device talks CoAP over DTLS 1.2 with a pre-shared key. On first start it
 * enrols with the project's bootstrap key and receives a key of its own; from
 * then on it sends telemetry, follows its shadow (desired state), installs
 * firmware updates, and can send its logs and crash dumps.
 *
 * Typical use:
 *
 * @code
 * static void on_desired(const struct fleet_desired *desired, struct fleet_map *reported)
 * {
 *         int64_t v;
 *
 *         if (fleet_desired_int(desired, "interval_s", &v)) {
 *                 interval_s = v;
 *         }
 *         fleet_map_int(reported, "interval_s", interval_s);
 * }
 *
 * static const struct fleet_callbacks callbacks = { .desired = on_desired };
 *
 * nrf_modem_lib_init();   // nRF91; on Wi-Fi, nothing
 * fleet_init(&callbacks);  // nRF91: before the modem goes online
 * lte_lc_connect();        // or bring Wi-Fi up (conn_mgr_all_if_connect())
 *
 * struct fleet_map m;
 *
 * fleet_map_init(&m);
 * fleet_map_int(&m, "counter", counter++);
 * fleet_send("hello", &m); // opens the session (enrols the first time)
 * fleet_disconnect();      // sends buffered logs, releases the radio
 * @endcode
 *
 * All functions may be called from any thread; requests are serialised.
 */

#ifndef FLEET_FLEET_H_
#define FLEET_FLEET_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief A CBOR map under construction (telemetry, reported state).
 *
 * Add entries with the fleet_map_* functions. An entry that does not fit is
 * dropped, and the map remembers the error: fleet_send() then fails with
 * -ENOMEM rather than sending half a report.
 */
struct fleet_map {
	uint8_t buf[CONFIG_FLEET_MAP_SIZE_BYTES];
	size_t len;
	uint16_t count;
	int err;
};

/**
 * @brief The desired state from the server: a CBOR map, read with the
 * fleet_desired_* functions.
 */
struct fleet_desired {
	const uint8_t *cbor;
	size_t len;
	/** Shadow generation: rises with every change made on the server. */
	int64_t generation;
	/** True when this generation is new to the device (not a resend). */
	bool changed;
};

struct fleet_callbacks {
	/**
	 * @brief The server's desired state, at the first connection after a
	 * start and whenever it changes.
	 *
	 * Read the keys you use from @p desired, then write the values you now
	 * run with into @p reported: the server shows them as the device's
	 * reported state. Runs in the thread that made the request.
	 * The keys reboot, ota and log_level are handled by the library.
	 */
	void (*desired)(const struct fleet_desired *desired, struct fleet_map *reported);

	/**
	 * @brief Optional: the device is about to restart (a firmware update was
	 * downloaded, or the server asked for a reboot). Save what must survive.
	 */
	void (*before_reboot)(void);

	/**
	 * @brief Optional: the server's estimate of the device's position from
	 * the cells it reported (see fleet_map_lte()), in degrees and metres.
	 */
	void (*cell_location)(double lat, double lon, int accuracy_m);
};

/**
 * @brief Start the library.
 *
 * nRF91: call once after nrf_modem_lib_init() and before the modem goes
 * online (lte_lc_connect()): a device that has not enrolled yet writes the
 * bootstrap key to the modem, which only accepts keys while offline. If the
 * modem is already online, it is taken offline for the write and reconnected.
 *
 * Other transports: call once at start, before or after the network is up.
 *
 * @param cb Callbacks, or NULL. Kept by reference.
 * @retval 0 Ready.
 * @retval -EINVAL Not enrolled and no bootstrap key configured.
 */
int fleet_init(const struct fleet_callbacks *cb);

/**
 * @brief Open the session to the server.
 *
 * Enrols the device the first time. After each start, the first connection
 * also sends the boot status, fetches the desired state, uploads a stored
 * crash dump, checks for a firmware update and confirms a newly installed
 * image (as enabled in Kconfig). Returns at once when a session is open.
 * The other request functions call this themselves.
 *
 * @retval 0 Connected.
 * @retval -errno DNS, handshake or enrolment failed.
 */
int fleet_connect(void);

/**
 * @brief Done for now: send buffered logs and release the radio link.
 *
 * With a DTLS connection ID the session is kept for the next request (no new
 * handshake); without one it is closed.
 */
void fleet_disconnect(void);

/** @brief The device has its own key from the server. */
bool fleet_enrolled(void);

/** @brief This device's unique id as sent at enrolment ("<prefix><IMEI>"). */
const char *fleet_device_uid(void);

/** @brief The firmware version reported to the server. */
const char *fleet_firmware_version(void);

/* ---- Telemetry ------------------------------------------------------------ */

/** @brief Empty @p m. */
void fleet_map_init(struct fleet_map *m);
int fleet_map_int(struct fleet_map *m, const char *key, int64_t value);
int fleet_map_float(struct fleet_map *m, const char *key, float value);
int fleet_map_double(struct fleet_map *m, const char *key, double value);
int fleet_map_bool(struct fleet_map *m, const char *key, bool value);
int fleet_map_str(struct fleet_map *m, const char *key, const char *value);
int fleet_map_bytes(struct fleet_map *m, const char *key, const void *data, size_t len);
/** @brief Add a value that is already CBOR (an array, a nested map). */
int fleet_map_cbor(struct fleet_map *m, const char *key, const void *cbor, size_t len);

/**
 * @brief Add the LTE serving cell (nRF91 transport): signal strength (rsrp), cell, tac, mcc, mnc,
 * pci, earfcn and rat. With these the server can place the device when it
 * has no GNSS fix, and answers through fleet_callbacks.cell_location.
 */
int fleet_map_lte(struct fleet_map *m);

/**
 * @brief Add the Wi-Fi link: signal strength (rssi, dBm), channel (ch) and
 * band. Needs CONFIG_WIFI; adds nothing while not associated.
 */
int fleet_map_wifi(struct fleet_map *m);

/**
 * @brief Send telemetry (POST /t).
 *
 * The library adds the topic, the firmware version and the shadow generation.
 * If the server has a newer desired state, it comes back with the reply and
 * is applied (fleet_callbacks.desired) before this returns.
 *
 * @param topic Short name the server groups the records by, e.g. "env".
 * @retval 0 Accepted by the server.
 * @retval -ENOMEM @p m overflowed.
 */
int fleet_send(const char *topic, const struct fleet_map *m);

/* ---- Desired state ---------------------------------------------------------- */

bool fleet_desired_int(const struct fleet_desired *d, const char *key, int64_t *out);
/** @brief A number (integer or float) as a double. */
bool fleet_desired_double(const struct fleet_desired *d, const char *key, double *out);
bool fleet_desired_bool(const struct fleet_desired *d, const char *key, bool *out);
/** @brief A text value, NUL-terminated; false if missing or longer than @p size - 1. */
bool fleet_desired_str(const struct fleet_desired *d, const char *key, char *out, size_t size);

/**
 * @brief Fetch the desired state now (GET /s) and apply it.
 *
 * Done by fleet_connect() after every start; call it to pick up changes
 * without sending telemetry.
 */
int fleet_shadow_sync(void);

/* ---- Firmware update ------------------------------------------------------- */

/**
 * @brief Ask the server for an update and install it.
 *
 * Downloads a newer image (never an older or equal version) into the MCUboot
 * secondary slot and restarts into it. The new image runs in test mode until
 * it has reached the server, then confirms itself; MCUboot reverts an image
 * that never does.
 *
 * @retval 0 No update.
 * @retval -ENOTSUP Built without CONFIG_FLEET_OTA.
 * @retval -errno The check or download failed. Does not return on success.
 */
int fleet_ota_check(void);

/* ---- Raw requests --------------------------------------------------------- */

/** CoAP methods for fleet_request(). */
enum fleet_method {
	FLEET_GET = 1,
	FLEET_POST = 2,
	FLEET_PUT = 3,
	FLEET_DELETE = 4,
};

/**
 * @brief A confirmable CoAP request on the session, retried on loss.
 *
 * @param path "a/b?x=1" style path.
 * @param resp Buffer for the reply payload, or NULL.
 * @param resp_len In: size of @p resp. Out: payload length.
 * @param code Out: CoAP response code (class << 5 | detail), e.g. 0x44 = 2.04.
 */
int fleet_request(const char *path, enum fleet_method method, const uint8_t *payload,
		  size_t payload_len, uint8_t *resp, size_t *resp_len, uint8_t *code);

#ifdef __cplusplus
}
#endif

#endif /* FLEET_FLEET_H_ */
