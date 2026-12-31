/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Firmware updates: GET /f says whether the server has an update for this
 * device (a release campaign), then GET /f/<id> with Block2 fetches it into
 * the MCUboot secondary slot.
 *
 * 1024-byte blocks (about 1.1 kB datagrams with CoAP and DTLS, under the
 * 1280-byte IPv6 minimum MTU; 512 if those do not get through), several
 * requests in flight. The new image boots in test mode and confirms itself
 * once it has reached the server (fleet_connect()); otherwise MCUboot reverts
 * it at the next restart.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/dfu/mcuboot.h>
#include <dfu/dfu_target.h>
#include <dfu/dfu_target_mcuboot.h>
#include <zcbor_decode.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define BLOCK_SZX       6 /* 2^(6+4) = 1024 bytes, the largest CoAP block */
#define BLOCK_SZX_SMALL 5 /* 512 bytes */

BUILD_ASSERT(CONFIG_FLEET_MAX_PAYLOAD_BYTES >= 1024, "OTA needs 1024-byte payloads");

/* dfu_target_mcuboot_set_buf() needs a 4-byte aligned buffer. */
static uint8_t dfu_buf[1024] __aligned(4);

void fleet_ota_confirm(void)
{
	if (!boot_is_img_confirmed()) {
		int err = boot_write_img_confirmed();

		LOG_WRN("Firmware %s %s", fleet_firmware_version(),
			err ? "could not be confirmed" : "confirmed");
	}
}

/* Dotted version numbers part by part ("0.2.10" > "0.2.9"); text after the
 * numbers ("-dev") is ignored. Returns <0, 0 or >0. */
static int version_cmp(const char *a, const char *b)
{
	for (int i = 0; i < 4; i++) {
		unsigned long x = strtoul(a, (char **)&a, 10);
		unsigned long y = strtoul(b, (char **)&b, 10);

		if (x != y) {
			return x < y ? -1 : 1;
		}
		a += (*a == '.');
		b += (*b == '.');
	}
	return 0;
}

static bool key_is(const struct zcbor_string *k, const char *lit)
{
	return k->len == strlen(lit) && !memcmp(k->value, lit, k->len);
}

static int check(char *fw_id, size_t fw_id_len, size_t *size)
{
	uint8_t resp[200];
	size_t resp_len = sizeof(resp);
	uint8_t code = 0;
	bool available = false;
	char version[32] = "";
	zcbor_state_t s[4];
	int err;

	*size = 0;
	fw_id[0] = '\0';
	err = fleet_coap_request("f", COAP_METHOD_GET, NULL, 0, resp, &resp_len, &code);
	if (err || code != COAP_RESPONSE_CODE_CONTENT) {
		return err ?: -EIO;
	}
	zcbor_new_decode_state(s, ARRAY_SIZE(s), resp, resp_len, 1, NULL, 0);
	if (!zcbor_map_start_decode(s)) {
		return -EPROTO;
	}
	while (!zcbor_array_at_end(s)) {
		struct zcbor_string key, val;
		uint64_t u;

		if (!zcbor_tstr_decode(s, &key)) {
			break;
		}
		if (key_is(&key, "available")) {
			zcbor_bool_decode(s, &available);
		} else if (key_is(&key, "size") && zcbor_uint64_decode(s, &u)) {
			*size = (size_t)u;
		} else if (key_is(&key, "version") && zcbor_tstr_decode(s, &val) &&
			   val.len < sizeof(version)) {
			memcpy(version, val.value, val.len);
			version[val.len] = '\0';
		} else if (key_is(&key, "firmware_id") && zcbor_tstr_decode(s, &val) &&
			   val.len < fw_id_len) {
			memcpy(fw_id, val.value, val.len);
			fw_id[val.len] = '\0';
		} else {
			zcbor_any_skip(s, NULL);
		}
	}
	if (!available || !fw_id[0]) {
		*size = 0;
	}
	/* Never go back to an older or the same version: old firmware may have
	 * known flaws. A rollback is released as a new, higher version. */
	if (*size && version_cmp(version, fleet_firmware_version()) <= 0) {
		LOG_WRN("Update to %s refused: not newer than %s", version,
			fleet_firmware_version());
		*size = 0;
	}
	return 0;
}

struct progress {
	size_t received;
	size_t size;
};

static int write_block(const uint8_t *data, size_t len, void *user)
{
	struct progress *p = user;
	int err = dfu_target_write(data, len);

	if (err) {
		LOG_ERR("Flash write failed (%d)", err);
		return err;
	}
	p->received += len;
	if (p->received / 65536 != (p->received - len) / 65536) {
		LOG_INF("Update %u / %u bytes", (unsigned int)p->received, (unsigned int)p->size);
	}
	return 0;
}

int fleet_ota_check(void)
{
	char fw_id[64];
	char path[80];
	struct progress prog = {0};
	int64_t start;
	int err;

	fleet_lock();
	err = fleet_connect();
	err = err ?: check(fw_id, sizeof(fw_id), &prog.size);
	if (err || prog.size == 0) {
		goto out;
	}
	LOG_INF("Update %s available (%u bytes)", fw_id, (unsigned int)prog.size);
	snprintf(path, sizeof(path), "f/%s", fw_id);

	err = dfu_target_mcuboot_set_buf(dfu_buf, sizeof(dfu_buf));
	err = err ?: dfu_target_init(DFU_TARGET_IMAGE_TYPE_MCUBOOT, 0, prog.size, NULL);
	if (err) {
		LOG_ERR("DFU init failed (%d)", err);
		goto out;
	}

	start = k_uptime_get();
	err = fleet_coap_get_blocks(path, prog.size, BLOCK_SZX, CONFIG_FLEET_OTA_BLOCKS_IN_FLIGHT,
				    write_block, &prog);
	if (err == -ETIMEDOUT && prog.received == 0) {
		/* Nothing came back: a network that drops large datagrams. */
		LOG_WRN("No answer to 1024-byte blocks, trying 512");
		err = fleet_coap_get_blocks(path, prog.size, BLOCK_SZX_SMALL,
					    CONFIG_FLEET_OTA_BLOCKS_IN_FLIGHT, write_block, &prog);
	}
	if (err) {
		LOG_ERR("Download failed at %u bytes (%d)", (unsigned int)prog.received, err);
		dfu_target_done(false);
		dfu_target_reset();
		goto out;
	}

	err = dfu_target_done(true);
	err = err ?: dfu_target_schedule_update(0);
	if (err) {
		LOG_ERR("Could not schedule the update (%d)", err);
		goto out;
	}
	LOG_WRN("Update downloaded: %u bytes in %u s", (unsigned int)prog.received,
		(unsigned int)((k_uptime_get() - start) / 1000));
	fleet_reboot("Installing the update");
out:
	fleet_unlock();
	return err;
}
