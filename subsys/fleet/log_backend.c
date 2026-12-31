/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Logs to the server, in Zephyr's dictionary format.
 *
 * A log backend writes every message that passes the level filter as
 * dictionary output (log_output_dict.h): a 14-byte header, then the cbprintf
 * package, in which a format string is its flash address rather than its
 * text. Messages wait in RAM and go to the server in the next session
 * (POST /l, from fleet_disconnect()), so logging never opens a connection of
 * its own. The server turns them back into text with the build's
 * log_dictionary.json; each batch names the build (FLEET_BUILD_ID), since
 * string addresses differ between builds.
 *
 * When the buffer is full the oldest messages make room and are counted; the
 * count goes to the server as a dictionary "dropped" record.
 *
 * Level: CONFIG_FLEET_REMOTE_LOG_LEVEL. The shadow key log_level raises it
 * for CONFIG_FLEET_REMOTE_LOG_RAISE_S, after which it falls back by itself.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_output_dict.h>
#include <zephyr/sys/byteorder.h>
#include <zcbor_encode.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define BUF_SIZE    CONFIG_FLEET_REMOTE_LOG_BUFFER_BYTES
#define MSG_MAX     192 /* longest single message kept */
#define CHUNK_MAX   (FLEET_MAX_PAYLOAD - 96)
#define HDR_LEN     14 /* struct log_dict_output_normal_msg_hdr_t, 32-bit */
#define DROPPED_LEN 3  /* struct log_dict_output_dropped_msg_t */

static uint8_t buf[BUF_SIZE];
static size_t used;
static uint32_t dropped;
static struct k_spinlock lock;

static uint8_t msg[MSG_MAX];
static size_t msg_len;
static bool msg_overflow;

static atomic_t level = ATOMIC_INIT(CONFIG_FLEET_REMOTE_LOG_LEVEL);
static int64_t raised_until_ms;

/* Size of the complete dictionary message at p (at least 3 bytes there). */
static size_t msg_size(const uint8_t *p)
{
	if (p[0] != 0) {
		return DROPPED_LEN;
	}
	return HDR_LEN + sys_get_le16(&p[2]) + sys_get_le16(&p[4]);
}

static int out_func(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);
	if (msg_len + length > sizeof(msg)) {
		msg_overflow = true;
		return length;
	}
	memcpy(&msg[msg_len], data, length);
	msg_len += length;
	return length;
}

static uint8_t out_buf[1];
LOG_OUTPUT_DEFINE(dict_output, out_func, out_buf, sizeof(out_buf));

/* Adds msg at the end, dropping the oldest messages for room. Lock held. */
static void commit(void)
{
	while (used + msg_len > sizeof(buf) && used > 0) {
		size_t first = msg_size(buf);

		memmove(buf, &buf[first], used - first);
		used -= first;
		dropped++;
	}
	if (msg_len <= sizeof(buf)) {
		memcpy(&buf[used], msg, msg_len);
		used += msg_len;
	}
}

static void process(const struct log_backend *const backend, union log_msg_generic *m)
{
	uint8_t lvl = log_msg_get_level(&m->log);
	k_spinlock_key_t key;

	ARG_UNUSED(backend);
	if (lvl == LOG_LEVEL_NONE || lvl > atomic_get(&level)) {
		return; /* printk-style output, or below the level */
	}
	key = k_spin_lock(&lock);
	msg_len = 0;
	msg_overflow = false;
	log_dict_output_msg_process(&dict_output, &m->log, 0);
	if (msg_overflow) {
		dropped++;
	} else {
		commit();
	}
	k_spin_unlock(&lock, key);
}

static void backend_dropped(const struct log_backend *const backend, uint32_t cnt)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	ARG_UNUSED(backend);
	dropped += cnt;
	k_spin_unlock(&lock, key);
}

static void panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api api = {
	.process = process,
	.dropped = backend_dropped,
	.panic = panic,
};
LOG_BACKEND_DEFINE(fleet_log_backend, api, true);

/* Milliseconds since start: the server places each line in time from the
 * uptime sent with the batch. */
static log_timestamp_t uptime_ms(void)
{
	return k_uptime_get_32();
}

void fleet_log_init(void)
{
	log_set_timestamp_func(uptime_ms, 1000);
}

void fleet_log_set_level(int lvl)
{
	if (lvl < LOG_LEVEL_NONE || lvl > LOG_LEVEL_DBG || lvl == atomic_get(&level)) {
		return; /* only a new level counts (and restarts the raised period) */
	}
	if (lvl > CONFIG_FLEET_REMOTE_LOG_LEVEL) {
		raised_until_ms = k_uptime_get() + CONFIG_FLEET_REMOTE_LOG_RAISE_S * 1000LL;
	}
	atomic_set(&level, lvl);
	LOG_WRN("Server log level %d", lvl);
}

int fleet_log_level(void)
{
	if (atomic_get(&level) > CONFIG_FLEET_REMOTE_LOG_LEVEL &&
	    k_uptime_get() > raised_until_ms) {
		atomic_set(&level, CONFIG_FLEET_REMOTE_LOG_LEVEL);
		LOG_WRN("Server log level back to %d", CONFIG_FLEET_REMOTE_LOG_LEVEL);
	}
	return atomic_get(&level);
}

/* Sends what is buffered, in requests of at most CHUNK_MAX bytes of log data,
 * each ending at a message boundary. Needs an open session. Returns the
 * number of batches sent. */
int fleet_log_flush(void)
{
	static uint8_t chunk[CHUNK_MAX];
	static uint8_t payload[FLEET_MAX_PAYLOAD];
	int sent = 0;

	(void)fleet_log_level(); /* lets a raised level expire */

	for (int i = 0; i < 4; i++) {
		k_spinlock_key_t key = k_spin_lock(&lock);
		uint32_t drop = dropped;
		size_t n = 0;
		size_t from = 0;

		if (drop) {
			/* MSG_DROPPED_MSG record: type 1, u16 count. */
			chunk[0] = 1;
			sys_put_le16(MIN(drop, 9999), &chunk[1]);
			n = DROPPED_LEN;
		}
		while (from < used) {
			size_t sz = msg_size(&buf[from]);

			if (n + sz > sizeof(chunk)) {
				break;
			}
			memcpy(&chunk[n], &buf[from], sz);
			n += sz;
			from += sz;
		}
		k_spin_unlock(&lock, key);

		if (n == 0) {
			break;
		}

		zcbor_state_t s[4]; /* canonical maps need backup states */
		uint8_t code = 0;
		int err;

		zcbor_new_encode_state(s, ARRAY_SIZE(s), payload, sizeof(payload), 1);
		if (!(zcbor_map_start_encode(s, 4) &&
		      zcbor_tstr_put_lit(s, "v") &&
		      zcbor_tstr_put_term(s, fleet_firmware_version(), 32) &&
		      zcbor_tstr_put_lit(s, "b") && zcbor_tstr_put_term(s, FLEET_BUILD_ID, 16) &&
		      zcbor_tstr_put_lit(s, "up") && zcbor_uint32_put(s, k_uptime_get_32()) &&
		      zcbor_tstr_put_lit(s, "d") && zcbor_bstr_encode_ptr(s, chunk, n) &&
		      zcbor_map_end_encode(s, 4))) {
			return -ENOMEM;
		}
		err = fleet_coap_request("l", COAP_METHOD_POST, payload, s[0].payload - payload,
					 NULL, NULL, &code);
		if (err || code != COAP_RESPONSE_CODE_CHANGED) {
			return err ?: -EIO;
		}

		/* Sent: remove it. Newer messages may have arrived meanwhile, and
		 * the oldest may have been pushed out. */
		key = k_spin_lock(&lock);
		dropped -= MIN(drop, dropped);
		size_t gone = MIN(from, used);

		memmove(buf, &buf[gone], used - gone);
		used -= gone;
		k_spin_unlock(&lock, key);
		sent++;
	}
	return sent;
}
