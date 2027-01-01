/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared between the library's files; not part of the API.
 */
#ifndef FLEET_INTERNAL_H_
#define FLEET_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/net/coap.h>
#include <fleet/fleet.h>

#define FLEET_MAX_PAYLOAD CONFIG_FLEET_MAX_PAYLOAD_BYTES

/* "fleet-build-id:<16 hex>", generated for every build (cmake/build_id.cmake).
 * The same string is in log_dictionary.json and zephyr.elf, which is how the
 * server pairs logs and crash dumps with the build that sent them. */
extern const char fleet_build_id[];
#define FLEET_BUILD_ID (fleet_build_id + sizeof("fleet-build-id:") - 1)

/* ---- session.c: the DTLS session (nRF91 modem sockets and key storage) ---- */

/* Opens a session keyed by the device key (bootstrap = false) or the project
 * bootstrap key. Closes any open one first. */
int fleet_session_open(bool bootstrap);
bool fleet_session_is_open(void);
/* True until the first answer on a session kept from an earlier request. */
bool fleet_session_reused(void);
void fleet_session_mark_working(void);
/* Release the radio; keep the session if it has a connection ID. */
void fleet_session_release(void);
void fleet_session_close(void);
int fleet_session_send(const uint8_t *data, size_t len);
/* Receives one datagram; -EAGAIN after timeout_ms without one. */
int fleet_session_recv(uint8_t *buf, size_t size, int timeout_ms);
/* Writes a PSK to a modem security tag; takes the modem offline meanwhile
 * if it is online, and reconnects afterwards. */
int fleet_session_write_key(int sec_tag, const char *identity, const char *psk_hex);
const char *fleet_session_uid(void);
void fleet_session_init(void);

/* ---- coap.c ---------------------------------------------------------------- */

int fleet_coap_request(const char *path, enum coap_method method, const uint8_t *payload,
		       size_t payload_len, uint8_t *resp, size_t *resp_len, uint8_t *code);
/* GET `path` (total bytes) in Block2 blocks of 2^(szx+4) bytes, up to
 * `window` requests in flight; sink() gets the blocks in order. */
int fleet_coap_get_blocks(const char *path, size_t total, int szx, int window,
			  int (*sink)(const uint8_t *data, size_t len, void *user), void *user);
void fleet_coap_init(void);

/* ---- fleet.c --------------------------------------------------------------- */

const struct fleet_callbacks *fleet_cb(void);
void fleet_lock(void);
void fleet_unlock(void);
/* Flush logs, close the session and restart. */
FUNC_NORETURN void fleet_reboot(const char *why);

/* ---- enrol.c ----------------------------------------------------------------- */

struct fleet_identity {
	bool enrolled;
	char device_id[64];
	char psk_identity[128];
};

int fleet_enrol(void);
const struct fleet_identity *fleet_identity(void);
int fleet_enrol_init(void);

/* ---- shadow.c ---------------------------------------------------------------- */

void fleet_shadow_init(void);
/* GET /s and apply, on the open session (lock held). */
int fleet_shadow_sync_locked(void);
int64_t fleet_shadow_generation(void);
/* Reply to POST /t: {generation, desired, loc}. */
void fleet_shadow_handle_reply(const uint8_t *cbor, size_t len);
/* Finds the value of entry `key` in a CBOR map: *val points at it. */
int fleet_cbor_find(const uint8_t *cbor, size_t len, const char *key, const uint8_t **val,
		    size_t *val_len);

/* ---- map.c ---------------------------------------------------------------------- */

/* Writes {extra entries..., m's entries} as one map into out. */
int fleet_map_finish(const struct fleet_map *m, const struct fleet_map *front, uint8_t *out,
		     size_t size, size_t *len);

/* ---- optional parts ---------------------------------------------------------------- */

#if defined(CONFIG_FLEET_OTA)
void fleet_ota_confirm(void);
#else
static inline void fleet_ota_confirm(void) {}
#endif

#if defined(CONFIG_FLEET_OTA_MODEM)
/* The modem's result of applying a delta at this start
 * (NRF_MODEM_DFU_RESULT_*), or 0 when it applied none. */
int fleet_ota_modem_result(void);
#else
static inline int fleet_ota_modem_result(void) { return 0; }
#endif

#if defined(CONFIG_FLEET_REMOTE_LOG)
void fleet_log_init(void);
int fleet_log_flush(void);
void fleet_log_set_level(int level);
int fleet_log_level(void);
#else
static inline void fleet_log_init(void) {}
static inline int fleet_log_flush(void) { return 0; }
static inline void fleet_log_set_level(int level) { ARG_UNUSED(level); }
static inline int fleet_log_level(void) { return -1; }
#endif

#if defined(CONFIG_FLEET_COREDUMP)
void fleet_coredump_upload(void);
#else
static inline void fleet_coredump_upload(void) {}
#endif

#if defined(CONFIG_FLEET_STATUS)
void fleet_status_init(void);
int fleet_status_send(void);
#else
static inline void fleet_status_init(void) {}
static inline int fleet_status_send(void) { return 0; }
#endif

#endif /* FLEET_INTERNAL_H_ */
