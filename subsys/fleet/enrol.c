/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Enrolment (first start):
 *   1. fleet_init() writes the project's bootstrap key to
 *      CONFIG_FLEET_SEC_TAG_BOOTSTRAP while the modem is offline.
 *   2. POST /bootstrap over a session keyed by the bootstrap key; the server
 *      answers with this device's own PSK identity and secret.
 *   3. The device key goes to CONFIG_FLEET_SEC_TAG_DEVICE (modem offline for
 *      the write, then back online). All later sessions use that tag.
 *
 * The server accepts a bootstrap only for a device it does not know yet, or
 * one an operator has allowed to enrol again ("Allow re-enrolment").
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zcbor_encode.h>
#include <zcbor_decode.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define PSK_LEN 32

static struct fleet_identity ident;

static int ident_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (!strcmp(name, "id") && len == sizeof(ident)) {
		return read_cb(cb_arg, &ident, sizeof(ident)) == sizeof(ident) ? 0 : -EIO;
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(fleet_enrol, "fleet/enrol", NULL, ident_set, NULL, NULL);

const struct fleet_identity *fleet_identity(void)
{
	return &ident;
}

bool fleet_enrolled(void)
{
	return ident.enrolled;
}

static int hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
	if (strlen(hex) != out_len * 2) {
		return -EINVAL;
	}
	for (size_t i = 0; i < out_len; i++) {
		unsigned int b;

		if (sscanf(&hex[i * 2], "%2x", &b) != 1) {
			return -EINVAL;
		}
		out[i] = (uint8_t)b;
	}
	return 0;
}

int fleet_enrol_init(void)
{
	settings_load_subtree("fleet/enrol");
	if (ident.enrolled) {
		LOG_INF("%s enrolled as %s", fleet_session_uid(), ident.psk_identity);
		return 0;
	}
	if (strlen(CONFIG_FLEET_BOOTSTRAP_IDENTITY) == 0 ||
	    strlen(CONFIG_FLEET_BOOTSTRAP_SECRET) != 2 * PSK_LEN ||
	    strlen(CONFIG_FLEET_PROJECT_SLUG) == 0) {
		LOG_ERR("Not enrolled, and CONFIG_FLEET_BOOTSTRAP_IDENTITY, _SECRET or "
			"CONFIG_FLEET_PROJECT_SLUG is not set");
		return -EINVAL;
	}
	LOG_INF("%s not enrolled yet", fleet_session_uid());
	return fleet_session_write_key(CONFIG_FLEET_SEC_TAG_BOOTSTRAP,
				       CONFIG_FLEET_BOOTSTRAP_IDENTITY,
				       CONFIG_FLEET_BOOTSTRAP_SECRET);
}

static bool key_is(const struct zcbor_string *k, const char *lit)
{
	return k->len == strlen(lit) && !memcmp(k->value, lit, k->len);
}

int fleet_enrol(void)
{
	uint8_t secret[PSK_LEN];
	uint8_t buf[256];
	uint8_t resp[256];
	size_t resp_len = sizeof(resp);
	uint8_t code = 0;
	char psk_hex[2 * PSK_LEN + 1];
	struct zcbor_string psk = {0};
	struct fleet_identity fresh = {0};
	const char *uid = fleet_session_uid();
	zcbor_state_t enc[3];
	zcbor_state_t dec[4];
	int err;

	err = hex_to_bytes(CONFIG_FLEET_BOOTSTRAP_SECRET, secret, sizeof(secret));
	if (err) {
		return err;
	}
	zcbor_new_encode_state(enc, ARRAY_SIZE(enc), buf, sizeof(buf), 1);
	if (!(zcbor_map_start_encode(enc, 5) &&
	      zcbor_tstr_put_lit(enc, "device_uid") && zcbor_tstr_put_term(enc, uid, 64) &&
	      zcbor_tstr_put_lit(enc, "project_slug") &&
	      zcbor_tstr_put_lit(enc, CONFIG_FLEET_PROJECT_SLUG) &&
	      zcbor_tstr_put_lit(enc, "bootstrap_secret") &&
	      zcbor_bstr_encode_ptr(enc, secret, sizeof(secret)) &&
	      zcbor_tstr_put_lit(enc, "hardware_version") &&
	      zcbor_tstr_put_lit(enc, CONFIG_BOARD) &&
	      zcbor_tstr_put_lit(enc, "firmware_version") &&
	      zcbor_tstr_put_term(enc, fleet_firmware_version(), 32) &&
	      zcbor_map_end_encode(enc, 5))) {
		return -ENOMEM;
	}
	memset(secret, 0, sizeof(secret));

	err = fleet_session_open(true);
	if (err) {
		return err;
	}
	err = fleet_coap_request("bootstrap", COAP_METHOD_POST, buf, enc[0].payload - buf, resp,
				 &resp_len, &code);
	fleet_session_close(); /* a bootstrap session is never kept */
	if (err) {
		return err;
	}
	if (code != COAP_RESPONSE_CODE_CREATED) {
		LOG_ERR("Enrolment refused: %d.%02d", code >> 5, code & 0x1f);
		return -EACCES;
	}

	zcbor_new_decode_state(dec, ARRAY_SIZE(dec), resp, resp_len, 1, NULL, 0);
	if (!zcbor_map_start_decode(dec)) {
		return -EPROTO;
	}
	while (!zcbor_array_at_end(dec)) {
		struct zcbor_string key, val;

		if (!zcbor_tstr_decode(dec, &key)) {
			break;
		}
		if (key_is(&key, "psk_identity") && zcbor_tstr_decode(dec, &val) &&
		    val.len < sizeof(fresh.psk_identity)) {
			memcpy(fresh.psk_identity, val.value, val.len);
		} else if (key_is(&key, "psk_secret") && zcbor_bstr_decode(dec, &val) &&
			   val.len == PSK_LEN) {
			psk = val;
		} else if (key_is(&key, "device_id") && zcbor_tstr_decode(dec, &val) &&
			   val.len < sizeof(fresh.device_id)) {
			memcpy(fresh.device_id, val.value, val.len);
		} else {
			zcbor_any_skip(dec, NULL);
		}
	}
	if (!fresh.psk_identity[0] || psk.len != PSK_LEN) {
		return -EPROTO;
	}
	for (size_t i = 0; i < PSK_LEN; i++) {
		snprintf(&psk_hex[2 * i], 3, "%02x", psk.value[i]);
	}

	err = fleet_session_write_key(CONFIG_FLEET_SEC_TAG_DEVICE, fresh.psk_identity, psk_hex);
	memset(psk_hex, 0, sizeof(psk_hex));
	memset(resp, 0, sizeof(resp));
	if (err) {
		LOG_ERR("Writing the device key failed (%d)", err);
		return err;
	}

	fresh.enrolled = true;
	ident = fresh;
	err = settings_save_one("fleet/enrol/id", &ident, sizeof(ident));
	if (err) {
		LOG_ERR("Saving the identity failed (%d)", err);
	}
	LOG_INF("Enrolled as %s", ident.psk_identity);
	return 0;
}
