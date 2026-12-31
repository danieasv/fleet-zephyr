/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Device shadow. The server keeps a desired state (a map the operator edits)
 * with a generation that rises on every change. The device:
 *   - fetches it after every start (GET /s) and hands it to the application,
 *   - gets newer generations piggybacked on telemetry replies,
 *   - reports what it applied (PUT /s {generation, reported}).
 *
 * Keys handled here:
 *   reboot     int: restart when higher than the last value acted on; with
 *              none stored (after a full flash) the first value is only noted
 *   ota        any: check for a firmware update now
 *   log_level  int 0-4: level of the logs sent to the server
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zcbor_decode.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define DESIRED_MAX 512

static int64_t generation;
static int64_t last_reboot;
static bool reboot_known;

static int shadow_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (!strcmp(name, "gen") && len == sizeof(generation)) {
		read_cb(cb_arg, &generation, sizeof(generation));
	} else if (!strcmp(name, "reboot") && len == sizeof(last_reboot)) {
		reboot_known = read_cb(cb_arg, &last_reboot, sizeof(last_reboot)) ==
			       sizeof(last_reboot);
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(fleet_shadow, "fleet/shadow", NULL, shadow_set, NULL, NULL);

void fleet_shadow_init(void)
{
	settings_load_subtree("fleet/shadow");
}

int64_t fleet_shadow_generation(void)
{
	return generation;
}

static int report_applied(const struct fleet_desired *desired)
{
	const struct fleet_callbacks *cb = fleet_cb();
	static struct fleet_map reported;
	static struct fleet_map outer;
	static uint8_t inner[CONFIG_FLEET_MAP_SIZE_BYTES];
	static uint8_t buf[CONFIG_FLEET_MAP_SIZE_BYTES];
	size_t len = 0;
	uint8_t code = 0;
	int err;

	fleet_map_init(&reported);
	fleet_map_str(&reported, "fw", fleet_firmware_version());
	if (IS_ENABLED(CONFIG_FLEET_REMOTE_LOG)) {
		fleet_map_int(&reported, "log_level", fleet_log_level());
	}
	if (cb && cb->desired) {
		cb->desired(desired, &reported);
	}

	/* {generation: n, reported: {...}} */
	fleet_map_init(&outer);
	fleet_map_int(&outer, "generation", desired->generation);
	err = fleet_map_finish(&reported, NULL, inner, sizeof(inner), &len);
	if (!err) {
		fleet_map_cbor(&outer, "reported", inner, len);
		err = fleet_map_finish(&outer, NULL, buf, sizeof(buf), &len);
	}
	if (err) {
		LOG_ERR("Reported state larger than CONFIG_FLEET_MAP_SIZE_BYTES");
		return err;
	}
	return fleet_coap_request("s", COAP_METHOD_PUT, buf, len, NULL, NULL, &code);
}

/* Applies one desired state: library keys first (actions only for a new
 * generation), then the application, then the report. */
static void apply(const struct fleet_desired *d)
{
	int64_t reboot = -1;
	int64_t level;
	const uint8_t *v;
	size_t vlen;

	if (fleet_desired_int(d, "log_level", &level)) {
		fleet_log_set_level((int)level);
	}
	if (d->changed) {
		generation = d->generation;
		settings_save_one("fleet/shadow/gen", &generation, sizeof(generation));
		LOG_INF("Shadow generation %lld", generation);
	}
	(void)report_applied(d);

	if (!d->changed) {
		return;
	}
	if (fleet_cbor_find(d->cbor, d->len, "ota", &v, &vlen) == 0) {
		(void)fleet_ota_check(); /* restarts if it installs one */
	}
	if (fleet_desired_int(d, "reboot", &reboot)) {
		if (!reboot_known) {
			last_reboot = reboot;
			reboot_known = true;
			settings_save_one("fleet/shadow/reboot", &last_reboot, sizeof(last_reboot));
		} else if (reboot > last_reboot) {
			last_reboot = reboot;
			settings_save_one("fleet/shadow/reboot", &last_reboot, sizeof(last_reboot));
			fleet_reboot("Reboot requested by the server");
		}
	}
}

/* {generation: n, desired: {...}, loc: [...]}: desired points into cbor. */
static void parse(const uint8_t *cbor, size_t len, struct fleet_desired *d, bool *has_desired)
{
	const uint8_t *v;
	size_t vlen;
	zcbor_state_t s[2];

	*has_desired = false;
	if (fleet_cbor_find(cbor, len, "generation", &v, &vlen) == 0) {
		zcbor_new_decode_state(s, ARRAY_SIZE(s), v, vlen, 1, NULL, 0);
		zcbor_int64_decode(s, &d->generation);
	}
	if (fleet_cbor_find(cbor, len, "desired", &v, &vlen) == 0 && vlen && (v[0] >> 5) == 5) {
		d->cbor = v;
		d->len = vlen;
		*has_desired = true;
	}
}

void fleet_shadow_handle_reply(const uint8_t *cbor, size_t len)
{
	const struct fleet_callbacks *cb = fleet_cb();
	struct fleet_desired d = {0};
	bool has_desired;
	const uint8_t *v;
	size_t vlen;

	if (len == 0) {
		return;
	}
	/* "loc": [lat * 1e5, lon * 1e5, accuracy m], the server's cell location. */
	if (cb && cb->cell_location && fleet_cbor_find(cbor, len, "loc", &v, &vlen) == 0) {
		zcbor_state_t s[3];
		int32_t lat, lon, acc;

		zcbor_new_decode_state(s, ARRAY_SIZE(s), v, vlen, 1, NULL, 0);
		if (zcbor_list_start_decode(s) && zcbor_int32_decode(s, &lat) &&
		    zcbor_int32_decode(s, &lon) && zcbor_int32_decode(s, &acc)) {
			cb->cell_location(lat / 1e5, lon / 1e5, acc);
		}
	}
	parse(cbor, len, &d, &has_desired);
	if (has_desired && d.generation != generation) {
		d.changed = true;
		apply(&d);
	}
}

int fleet_shadow_sync_locked(void)
{
	static uint8_t resp[DESIRED_MAX + 64];
	size_t resp_len = sizeof(resp);
	struct fleet_desired d = {0};
	uint8_t code = 0;
	bool has_desired;
	int err;

	err = fleet_coap_request("s", COAP_METHOD_GET, NULL, 0, resp, &resp_len, &code);
	if (err) {
		return err;
	}
	if (code != COAP_RESPONSE_CODE_CONTENT) {
		return -EIO;
	}
	parse(resp, resp_len, &d, &has_desired);
	/* Always hand it over (the application starts from its defaults after a
	 * restart); act on reboot and ota only for a new generation. */
	d.changed = has_desired && d.generation != generation;
	if (!has_desired) {
		d.generation = generation;
	}
	apply(&d);
	return 0;
}

int fleet_shadow_sync(void)
{
	int err;

	fleet_lock();
	err = fleet_connect();
	err = err ?: fleet_shadow_sync_locked();
	fleet_unlock();
	return err;
}
