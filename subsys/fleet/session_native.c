/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The DTLS session on Zephyr's own IP stack (Wi-Fi, Ethernet): the handshake
 * runs in mbedTLS through Zephyr's TLS sockets, and the keys are Zephyr TLS
 * credentials.
 *
 * Where the keys are kept depends on the TLS credentials backend:
 *  - protected storage (TF-M, CONFIG_TLS_CREDENTIALS_BACKEND_PROTECTED_STORAGE):
 *    in the secure side's storage, which the application cannot read back
 *    from flash. Use this on boards with TF-M (nRF5340 and nRF54L ns builds).
 *  - volatile (the default): in RAM, so the device key is also saved with the
 *    settings subsystem (fleet/key) and restored at start. Settings live in
 *    ordinary flash: lock the debug port (APPROTECT) on production devices.
 *
 * The cipher suite and the connection ID handling are those of
 * session_nrf91.c; both implement the session functions in fleet_internal.h.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/settings/settings.h>
#include <zephyr/drivers/hwinfo.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define TLS_PSK_WITH_AES_128_CCM_8 0xC0A8
#define DNS_CACHE_MS               (CONFIG_FLEET_DNS_CACHE_S * 1000LL)
#define PSK_MAX                    32
#define KEYS_IN_SETTINGS           IS_ENABLED(CONFIG_TLS_CREDENTIALS_BACKEND_VOLATILE)

static int sock = -1;
static bool kept;   /* the session has a connection ID: kept between requests */
static bool reused; /* the open session is a kept one, not yet answered */
static char uid[48];

static struct sockaddr_storage server_addr;
static socklen_t server_addr_len;
static int64_t server_addr_time;
static bool server_addr_valid;

/* The volatile backend keeps pointers to these, so they must stay put. */
struct key {
	char identity[128];
	uint8_t psk[PSK_MAX];
	uint8_t psk_len;
};
static struct key boot_key;
static struct key dev_key;

static struct key *key_for(int sec_tag)
{
	return sec_tag == CONFIG_FLEET_SEC_TAG_DEVICE ? &dev_key : &boot_key;
}

/* ---- keys ---------------------------------------------------------------------- */

static int add_credentials(int sec_tag, const struct key *k)
{
	int err;

	(void)tls_credential_delete(sec_tag, TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(sec_tag, TLS_CREDENTIAL_PSK);
	err = tls_credential_add(sec_tag, TLS_CREDENTIAL_PSK_ID, k->identity,
				 strlen(k->identity));
	if (!err) {
		err = tls_credential_add(sec_tag, TLS_CREDENTIAL_PSK, k->psk, k->psk_len);
	}
	return err;
}

static int key_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (!strcmp(name, "dev") && len == sizeof(dev_key)) {
		if (read_cb(cb_arg, &dev_key, sizeof(dev_key)) != sizeof(dev_key)) {
			memset(&dev_key, 0, sizeof(dev_key));
			return -EIO;
		}
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(fleet_key, "fleet/key", NULL, key_set, NULL, NULL);

int fleet_session_write_key(int sec_tag, const char *identity, const char *psk_hex)
{
	struct key *k = key_for(sec_tag);
	size_t n = strlen(psk_hex) / 2;
	int err;

	if (strlen(identity) >= sizeof(k->identity) || strlen(psk_hex) % 2 || n == 0 ||
	    n > PSK_MAX) {
		return -EINVAL;
	}
	fleet_session_close();
	memset(k, 0, sizeof(*k));
	strcpy(k->identity, identity);
	for (size_t i = 0; i < n; i++) {
		unsigned int b;

		if (sscanf(&psk_hex[2 * i], "%2x", &b) != 1) {
			memset(k, 0, sizeof(*k));
			return -EINVAL;
		}
		k->psk[i] = (uint8_t)b;
	}
	k->psk_len = n;

	err = add_credentials(sec_tag, k);
	if (!err && KEYS_IN_SETTINGS && k == &dev_key) {
		err = settings_save_one("fleet/key/dev", &dev_key, sizeof(dev_key));
	}
	return err;
}

void fleet_session_init(void)
{
	uint8_t id[16];
	ssize_t n = hwinfo_get_device_id(id, sizeof(id));
	size_t off = strlen(CONFIG_FLEET_DEVICE_UID_PREFIX);

	strcpy(uid, CONFIG_FLEET_DEVICE_UID_PREFIX);
	if (n <= 0) {
		strcpy(&uid[off], "unknown");
	}
	for (ssize_t i = 0; i < n && off + 3 <= sizeof(uid); i++) {
		off += snprintf(&uid[off], sizeof(uid) - off, "%02x", id[i]);
	}

	if (KEYS_IN_SETTINGS) {
		settings_load_subtree("fleet/key");
		if (dev_key.psk_len && add_credentials(CONFIG_FLEET_SEC_TAG_DEVICE, &dev_key)) {
			LOG_ERR("Restoring the device key failed");
		}
	}
}

const char *fleet_session_uid(void)
{
	return uid;
}

/* ---- session ------------------------------------------------------------------- */

static int resolve_server(void)
{
	struct zsock_addrinfo hints = {
		.ai_family = IS_ENABLED(CONFIG_FLEET_SERVER_IPV4_ONLY) ? AF_INET : AF_UNSPEC,
		.ai_socktype = SOCK_DGRAM,
	};
	struct zsock_addrinfo *res;
	char port[8];
	int err;

	if (server_addr_valid && k_uptime_get() - server_addr_time < DNS_CACHE_MS) {
		return 0;
	}
	snprintf(port, sizeof(port), "%d", CONFIG_FLEET_SERVER_PORT);
	err = zsock_getaddrinfo(CONFIG_FLEET_SERVER_HOST, port, &hints, &res);
	if (err) {
		LOG_ERR("DNS lookup of %s failed (%d)", CONFIG_FLEET_SERVER_HOST, err);
		return -EHOSTUNREACH;
	}
	memcpy(&server_addr, res->ai_addr, res->ai_addrlen);
	server_addr_len = res->ai_addrlen;
	zsock_freeaddrinfo(res);
	server_addr_time = k_uptime_get();
	server_addr_valid = true;
	return 0;
}

int fleet_session_open(bool bootstrap)
{
	int tag = bootstrap ? CONFIG_FLEET_SEC_TAG_BOOTSTRAP : CONFIG_FLEET_SEC_TAG_DEVICE;
	sec_tag_t tags[] = {tag};
	int suites[] = {TLS_PSK_WITH_AES_128_CCM_8};
	int verify = ZSOCK_TLS_PEER_VERIFY_NONE; /* the PSK authenticates both ends */
	uint32_t hs_timeout_ms = 31000;
	bool use_cid = IS_ENABLED(CONFIG_FLEET_DTLS_CID) && !bootstrap;
	int err;

	fleet_session_close();
	err = resolve_server();
	if (err) {
		return err;
	}

	sock = zsock_socket(server_addr.ss_family, SOCK_DGRAM, IPPROTO_DTLS_1_2);
	if (sock < 0) {
		sock = -1;
		return -errno;
	}
	if (zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, tags, sizeof(tags)) ||
	    zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_CIPHERSUITE_LIST, suites,
			     sizeof(suites)) ||
	    zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY, &verify,
			     sizeof(verify)) ||
	    zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MAX,
			     &hs_timeout_ms, sizeof(hs_timeout_ms))) {
		err = -errno;
		LOG_ERR("Socket options failed (%d)", err);
		fleet_session_close();
		return err;
	}
	if (use_cid) {
		/* Accept the server's connection ID; ask for none of our own. */
		int cid = ZSOCK_TLS_DTLS_CID_SUPPORTED;

		if (zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_CID, &cid, sizeof(cid))) {
			LOG_WRN("DTLS connection ID not available (%d)", -errno);
		}
	}

	/* connect() runs the handshake. */
	if (zsock_connect(sock, (struct sockaddr *)&server_addr, server_addr_len)) {
		err = -errno;
		LOG_WRN("DTLS handshake failed (%d)", err);
		fleet_session_close();
		server_addr_valid = false; /* the server may have moved */
		return err;
	}
	if (use_cid) {
		int status = ZSOCK_TLS_DTLS_CID_STATUS_DISABLED;
		socklen_t len = sizeof(status);

		(void)zsock_getsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_CID_STATUS, &status,
				       &len);
		kept = status != ZSOCK_TLS_DTLS_CID_STATUS_DISABLED;
	}
	LOG_DBG("DTLS session open%s", kept ? " (connection ID)" : "");
	return 0;
}

bool fleet_session_is_open(void)
{
	return sock >= 0;
}

bool fleet_session_reused(void)
{
	return reused;
}

void fleet_session_mark_working(void)
{
	reused = false;
}

void fleet_session_release(void)
{
	if (sock < 0) {
		return;
	}
	if (kept) {
		reused = true; /* the next request tests it */
	} else {
		fleet_session_close();
	}
}

void fleet_session_close(void)
{
	if (sock >= 0) {
		zsock_close(sock);
	}
	sock = -1;
	kept = false;
	reused = false;
}

int fleet_session_send(const uint8_t *data, size_t len)
{
	if (sock < 0) {
		return -ENOTCONN;
	}
	for (int i = 0; i < 3; i++) {
		if (zsock_send(sock, data, len, 0) >= 0) {
			return 0;
		}
		if (errno != EAGAIN && errno != ENOMEM) {
			return -errno;
		}
		k_sleep(K_MSEC(200));
	}
	return -EAGAIN;
}

int fleet_session_recv(uint8_t *buf, size_t size, int timeout_ms)
{
	struct zsock_pollfd fds = {.fd = sock, .events = ZSOCK_POLLIN};
	int n;

	if (sock < 0) {
		return -ENOTCONN;
	}
	n = zsock_poll(&fds, 1, timeout_ms);
	if (n < 0) {
		return -errno;
	}
	if (n == 0 || !(fds.revents & ZSOCK_POLLIN)) {
		if (fds.revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL)) {
			return -ECONNRESET;
		}
		return -EAGAIN;
	}
	n = zsock_recv(sock, buf, size, ZSOCK_MSG_DONTWAIT);
	if (n < 0) {
		return errno == EWOULDBLOCK ? -EAGAIN : -errno;
	}
	return n;
}
