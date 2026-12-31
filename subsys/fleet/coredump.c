/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Crash dumps: a fatal error (fault, failed assert, stack overflow) makes
 * Zephyr write a coredump to the coredump partition. Once the device reaches
 * the server again, the dump goes to POST /cd in chunks and is erased after
 * the last one is accepted. The server pairs it with the build's zephyr.elf
 * (by FLEET_BUILD_ID) and turns it into a backtrace.
 *
 * Chunk (CBOR): {b: build id, v: version, n: total bytes, o: offset, d: bytes}.
 * A dump the server could not complete is sent again from the start at the
 * next start-up.
 */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/debug/coredump.h>
#include <zcbor_encode.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define CHUNK    768 /* fits a 1024-byte payload with the CBOR around it */
#define MAX_DUMP (16 * 1024)

static int send_chunk(size_t total, size_t off, const uint8_t *data, size_t len)
{
	static uint8_t buf[CHUNK + 96];
	uint8_t code = 0;
	zcbor_state_t s[3];
	int err;

	zcbor_new_encode_state(s, ARRAY_SIZE(s), buf, sizeof(buf), 1);
	if (!(zcbor_map_start_encode(s, 5) &&
	      zcbor_tstr_put_lit(s, "b") && zcbor_tstr_put_term(s, FLEET_BUILD_ID, 16) &&
	      zcbor_tstr_put_lit(s, "v") && zcbor_tstr_put_term(s, fleet_firmware_version(), 32) &&
	      zcbor_tstr_put_lit(s, "n") && zcbor_uint32_put(s, total) &&
	      zcbor_tstr_put_lit(s, "o") && zcbor_uint32_put(s, off) &&
	      zcbor_tstr_put_lit(s, "d") && zcbor_bstr_encode_ptr(s, data, len) &&
	      zcbor_map_end_encode(s, 5))) {
		return -ENOMEM;
	}
	err = fleet_coap_request("cd", COAP_METHOD_POST, buf, s[0].payload - buf, NULL, NULL,
				 &code);
	return err ?: (code == COAP_RESPONSE_CODE_CHANGED ? 0 : -EBADMSG);
}

void fleet_coredump_upload(void)
{
	static uint8_t chunk[CHUNK];
	int size;
	int err = 0;

	if (coredump_query(COREDUMP_QUERY_HAS_STORED_DUMP, NULL) <= 0) {
		return;
	}
	size = coredump_query(COREDUMP_QUERY_GET_STORED_DUMP_SIZE, NULL);
	if (size <= 0 || size > MAX_DUMP) {
		LOG_WRN("Coredump of %d bytes dropped", size);
		(void)coredump_cmd(COREDUMP_CMD_ERASE_STORED_DUMP, NULL);
		return;
	}

	for (size_t off = 0; off < (size_t)size && !err; off += CHUNK) {
		struct coredump_cmd_copy_arg copy = {
			.offset = off,
			.buffer = chunk,
			.length = MIN(CHUNK, (size_t)size - off),
		};
		int n = coredump_cmd(COREDUMP_CMD_COPY_STORED_DUMP, &copy);

		if (n <= 0) {
			err = n < 0 ? n : -EIO;
			break;
		}
		err = send_chunk(size, off, chunk, n);
	}
	if (err) {
		LOG_WRN("Coredump upload failed (%d)", err);
		return; /* kept: sent again after the next start */
	}
	LOG_WRN("Coredump sent (%d bytes)", size);
	(void)coredump_cmd(COREDUMP_CMD_ERASE_STORED_DUMP, NULL);
}
