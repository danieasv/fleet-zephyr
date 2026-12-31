/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * CoAP requests on the session: confirmable requests with retransmission,
 * and Block2 downloads with several blocks in flight.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/coap.h>
#include <zephyr/random/random.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define TIMEOUT_MS         CONFIG_FLEET_COAP_TIMEOUT_MS
/* A kept session gets this many tries before it is replaced by a handshake. */
#define KEPT_SESSION_TRIES 2
#define BLOCK_TRIES        5
#define MAX_WINDOW         8
#define TOKEN_LEN          4

static uint16_t next_mid;
static uint8_t rx[FLEET_MAX_PAYLOAD + 128];

void fleet_coap_init(void)
{
	next_mid = sys_rand16_get();
}

/* A confirmable request: Uri-Path and Uri-Query from "a/b?x=1&y=2", then
 * Block2 and the payload (options in increasing number: 11, 15, 23). */
static int build_request(struct coap_packet *req, uint8_t *buf, size_t size, const char *path,
			 enum coap_method method, const uint8_t *payload, size_t payload_len,
			 const uint8_t *block2, size_t block2_len, const uint8_t *token,
			 uint16_t mid)
{
	const char *p = path;
	int err = coap_packet_init(req, buf, size, COAP_VERSION_1, COAP_TYPE_CON, TOKEN_LEN,
				   token, method, mid);

	while (!err && *p && *p != '?') {
		const char *seg = p;

		while (*p && *p != '/' && *p != '?') {
			p++;
		}
		if (p > seg) {
			err = coap_packet_append_option(req, COAP_OPTION_URI_PATH, seg, p - seg);
		}
		if (*p == '/') {
			p++;
		}
	}
	if (*p == '?') {
		p++;
	}
	while (!err && *p) {
		const char *q = p;

		while (*p && *p != '&') {
			p++;
		}
		if (p > q) {
			err = coap_packet_append_option(req, COAP_OPTION_URI_QUERY, q, p - q);
		}
		if (*p == '&') {
			p++;
		}
	}
	if (!err && block2) {
		err = coap_packet_append_option(req, COAP_OPTION_BLOCK2, block2, block2_len);
	}
	if (!err && payload && payload_len) {
		err = coap_packet_append_payload_marker(req);
		err = err ?: coap_packet_append_payload(req, payload, payload_len);
	}
	return err;
}

static int request_once(const char *path, enum coap_method method, const uint8_t *payload,
			size_t payload_len, uint8_t *resp, size_t *resp_len, uint8_t *code,
			int tries)
{
	static uint8_t tx[FLEET_MAX_PAYLOAD + 64];
	struct coap_packet req;
	uint8_t token[TOKEN_LEN];
	int err;

	sys_rand_get(token, sizeof(token));
	err = build_request(&req, tx, sizeof(tx), path, method, payload, payload_len, NULL, 0,
			    token, next_mid++);
	if (err) {
		return err;
	}

	for (int attempt = 0; attempt < tries; attempt++) {
		int64_t deadline;

		err = fleet_session_send(req.data, req.offset);
		if (err) {
			if (fleet_session_reused()) {
				LOG_WRN("Kept DTLS session: send failed (%d)", err);
			}
			return err;
		}
		deadline = k_uptime_get() + ((int64_t)TIMEOUT_MS << attempt);

		while (k_uptime_get() < deadline) {
			struct coap_packet rsp;
			uint8_t rtok[COAP_TOKEN_MAX_LEN];
			int n = fleet_session_recv(rx, sizeof(rx),
						   (int)MAX(deadline - k_uptime_get(), 0));

			if (n == -EAGAIN) {
				continue;
			}
			if (n < 0) {
				if (fleet_session_reused()) {
					/* A kept session's first read after a sleep can
					 * report a stale error while the reply is on its
					 * way: wait on until the deadline. */
					k_sleep(K_MSEC(100));
					continue;
				}
				return n;
			}
			if (coap_packet_parse(&rsp, rx, n, NULL, 0) ||
			    coap_header_get_token(&rsp, rtok) != TOKEN_LEN ||
			    memcmp(rtok, token, TOKEN_LEN)) {
				continue; /* not ours, or a late answer to an earlier try */
			}
			*code = coap_header_get_code(&rsp);
			if (resp && resp_len) {
				uint16_t plen = 0;
				const uint8_t *p = coap_packet_get_payload(&rsp, &plen);

				if (!p) {
					plen = 0;
				}
				if (plen > *resp_len) {
					return -EMSGSIZE;
				}
				memcpy(resp, p, plen);
				*resp_len = plen;
			}
			return 0;
		}
		LOG_DBG("No answer to %s, try %d", path, attempt + 1);
	}
	return -ETIMEDOUT;
}

/* On a kept session the first request tests that the server still knows it
 * (a server restart forgets sessions; the network may have dropped the
 * socket). If it does not answer, a new handshake replaces it and the request
 * is sent again. */
int fleet_coap_request(const char *path, enum coap_method method, const uint8_t *payload,
		       size_t payload_len, uint8_t *resp, size_t *resp_len, uint8_t *code)
{
	size_t cap = resp_len ? *resp_len : 0;
	int err;

	if (!fleet_session_is_open()) {
		return -ENOTCONN;
	}
	if (fleet_session_reused()) {
		err = request_once(path, method, payload, payload_len, resp, resp_len, code,
				   KEPT_SESSION_TRIES);
		if (err == 0 || err == -EMSGSIZE) {
			fleet_session_mark_working();
			return err;
		}
		LOG_WRN("Kept DTLS session not answered (%d): new handshake", err);
		err = fleet_session_open(false);
		if (err) {
			return err;
		}
		if (resp_len) {
			*resp_len = cap;
		}
	}
	return request_once(path, method, payload, payload_len, resp, resp_len, code,
			    CONFIG_FLEET_COAP_RETRIES);
}

/* ---- Block2 downloads ------------------------------------------------------- */

/* Block2 option value: block number, "more" = 0, size exponent. */
static size_t block2_encode(uint32_t num, int szx, uint8_t opt[3])
{
	uint32_t v = (num << 4) | szx;

	if (v <= 0xff) {
		opt[0] = v;
		return 1;
	}
	if (v <= 0xffff) {
		opt[0] = v >> 8;
		opt[1] = v;
		return 2;
	}
	opt[0] = v >> 16;
	opt[1] = v >> 8;
	opt[2] = v;
	return 3;
}

struct block_slot {
	enum { SLOT_FREE, SLOT_WAIT, SLOT_DONE } state;
	uint32_t num;
	uint16_t mid;
	uint8_t token[TOKEN_LEN];
	uint8_t tries;
	int64_t deadline;
	uint16_t len;
	uint8_t data[FLEET_MAX_PAYLOAD];
};

#if defined(CONFIG_FLEET_OTA)
#define SLOTS CONFIG_FLEET_OTA_BLOCKS_IN_FLIGHT
#else
#define SLOTS 1
#endif
static struct block_slot slots[SLOTS];

static int send_block_request(const char *path, int szx, struct block_slot *b)
{
	static uint8_t tx[160];
	struct coap_packet req;
	uint8_t opt[3];
	size_t opt_len = block2_encode(b->num, szx, opt);
	int err = build_request(&req, tx, sizeof(tx), path, COAP_METHOD_GET, NULL, 0, opt,
				opt_len, b->token, b->mid);

	err = err ?: fleet_session_send(req.data, req.offset);
	/* 4 s, 8 s, 16 s, then 16 s: like a single request's retransmissions. */
	b->deadline = k_uptime_get() + ((int64_t)TIMEOUT_MS << MIN(b->tries, 2));
	return err;
}

/* Matches one received datagram to a waiting block. */
static int take_block_response(const uint8_t *data, int n, size_t block_size)
{
	struct coap_packet rsp;
	uint8_t rtok[COAP_TOKEN_MAX_LEN];
	uint16_t plen;
	const uint8_t *p;

	if (coap_packet_parse(&rsp, (uint8_t *)data, n, NULL, 0) ||
	    coap_header_get_token(&rsp, rtok) != TOKEN_LEN) {
		return 0;
	}
	for (int i = 0; i < ARRAY_SIZE(slots); i++) {
		struct block_slot *b = &slots[i];

		if (b->state != SLOT_WAIT || memcmp(b->token, rtok, TOKEN_LEN)) {
			continue;
		}
		if (coap_header_get_code(&rsp) != COAP_RESPONSE_CODE_CONTENT) {
			LOG_WRN("Block %u refused: %d.%02d", b->num,
				coap_header_get_code(&rsp) >> 5, coap_header_get_code(&rsp) & 0x1f);
			return -EIO;
		}
		p = coap_packet_get_payload(&rsp, &plen);
		if (!p || plen > block_size) {
			return -EMSGSIZE;
		}
		memcpy(b->data, p, plen);
		b->len = plen;
		b->state = SLOT_DONE;
		return 0;
	}
	return 0; /* late duplicate of an answered request */
}

int fleet_coap_get_blocks(const char *path, size_t total, int szx, int window,
			  int (*sink)(const uint8_t *data, size_t len, void *user), void *user)
{
	size_t block_size = 16U << szx;
	uint32_t blocks = DIV_ROUND_UP(total, block_size);
	uint32_t next_send = 0, next_write = 0;
	int err = 0;

	if (!fleet_session_is_open()) {
		return -ENOTCONN;
	}
	if (block_size > FLEET_MAX_PAYLOAD || total == 0) {
		return -EINVAL;
	}
	window = CLAMP(window, 1, (int)ARRAY_SIZE(slots));
	memset(slots, 0, sizeof(slots));

	while (next_write < blocks) {
		int64_t now = k_uptime_get();
		int64_t first_deadline = INT64_MAX;

		for (int i = 0; i < window; i++) {
			struct block_slot *b = &slots[i];

			/* Fill free slots, never more than `window` blocks ahead of
			 * the next one to write (so the slots always have room). */
			if (b->state == SLOT_FREE && next_send < blocks &&
			    next_send < next_write + window) {
				b->num = next_send++;
				b->mid = next_mid++;
				b->tries = 0;
				sys_rand_get(b->token, sizeof(b->token));
				b->state = SLOT_WAIT;
				err = send_block_request(path, szx, b);
			} else if (b->state == SLOT_WAIT && now >= b->deadline) {
				if (++b->tries >= BLOCK_TRIES) {
					LOG_WRN("Block %u: no answer", b->num);
					return -ETIMEDOUT;
				}
				err = send_block_request(path, szx, b); /* same token and MID */
			}
			if (err) {
				return err;
			}
			if (b->state == SLOT_WAIT) {
				first_deadline = MIN(first_deadline, b->deadline);
			}
		}

		/* Hand finished blocks over in order. */
		for (bool found = true; found && next_write < blocks;) {
			found = false;
			for (int i = 0; i < window; i++) {
				struct block_slot *b = &slots[i];

				if (b->state != SLOT_DONE || b->num != next_write) {
					continue;
				}
				if (b->len != block_size && b->num != blocks - 1) {
					LOG_WRN("Block %u short (%u bytes)", b->num, b->len);
					return -EPROTO;
				}
				err = sink(b->data, b->len, user);
				if (err) {
					return err;
				}
				b->state = SLOT_FREE;
				next_write++;
				found = true;
			}
		}
		if (next_write >= blocks) {
			break;
		}
		if (first_deadline == INT64_MAX) {
			continue; /* slots were freed: send more first */
		}

		int n = fleet_session_recv(rx, sizeof(rx),
					   (int)CLAMP(first_deadline - k_uptime_get(), 0,
						      TIMEOUT_MS));

		if (n > 0) {
			fleet_session_mark_working();
			err = take_block_response(rx, n, block_size);
			if (err) {
				return err;
			}
		} else if (n != -EAGAIN && !fleet_session_reused()) {
			return n;
		}
	}
	return 0;
}
