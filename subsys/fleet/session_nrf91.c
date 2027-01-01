/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The DTLS session, on the nRF91 modem: the handshake runs in the modem and
 * the keys are stored there (security tags), so no secret sits in
 * application flash.
 *
 * Only TLS_PSK_WITH_AES_128_CCM_8 is offered: the AEAD PSK suite the modem
 * and fleet-server have in common. With a DTLS connection ID the session is
 * kept between requests; a sleeping modem usually comes back from PSM behind
 * a new NAT port, and the connection ID lets the server follow it.
 *
 * session_native.c is the same thing for Zephyr's own IP stack (Wi-Fi,
 * Ethernet); both implement the session functions in fleet_internal.h.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socket_ncs.h>
#include <zephyr/net/tls_credentials.h>
#include <modem/lte_lc.h>
#include <modem/modem_key_mgmt.h>
#include <nrf_modem_at.h>

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

#define TLS_PSK_WITH_AES_128_CCM_8 0xC0A8
#define DNS_CACHE_MS               (CONFIG_FLEET_DNS_CACHE_S * 1000LL)

static int sock = -1;
static bool kept;   /* the session has a connection ID: kept between requests */
static bool reused; /* the open session is a kept one, not yet answered */
static char uid[48];

static struct sockaddr_storage server_addr;
static socklen_t server_addr_len;
static int64_t server_addr_time;
static bool server_addr_valid;

void fleet_session_init(void)
{
	char imei[20] = "";

	if (nrf_modem_at_scanf("AT+CGSN", "%15[0-9]", imei) != 1) {
		strcpy(imei, "unknown");
	}
	snprintf(uid, sizeof(uid), "%s%s", CONFIG_FLEET_DEVICE_UID_PREFIX, imei);
}

const char *fleet_session_uid(void)
{
	return uid;
}

/* ---- keys ---------------------------------------------------------------------- */

int fleet_session_write_key(int sec_tag, const char *identity, const char *psk_hex)
{
	enum lte_lc_func_mode mode = LTE_LC_FUNC_MODE_POWER_OFF;
	bool was_online;
	int err;

	(void)lte_lc_func_mode_get(&mode);
	was_online = mode != LTE_LC_FUNC_MODE_POWER_OFF && mode != LTE_LC_FUNC_MODE_OFFLINE;
	if (was_online) {
		fleet_session_close();
		err = lte_lc_offline();
		if (err) {
			return err;
		}
	}

	(void)modem_key_mgmt_delete(sec_tag, MODEM_KEY_MGMT_CRED_TYPE_PSK);
	(void)modem_key_mgmt_delete(sec_tag, MODEM_KEY_MGMT_CRED_TYPE_IDENTITY);
	err = modem_key_mgmt_write(sec_tag, MODEM_KEY_MGMT_CRED_TYPE_IDENTITY, identity,
				   strlen(identity));
	if (!err) {
		err = modem_key_mgmt_write(sec_tag, MODEM_KEY_MGMT_CRED_TYPE_PSK, psk_hex,
					   strlen(psk_hex));
	}

	if (was_online) {
		int e = lte_lc_connect();

		err = err ?: e;
	}
	return err;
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
	int verify = TLS_PEER_VERIFY_NONE; /* the PSK authenticates both ends */
	int hs_timeout = TLS_DTLS_HANDSHAKE_TIMEO_31S;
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
	if (zsock_setsockopt(sock, SOL_TLS, TLS_SEC_TAG_LIST, tags, sizeof(tags)) ||
	    zsock_setsockopt(sock, SOL_TLS, TLS_CIPHERSUITE_LIST, suites, sizeof(suites)) ||
	    zsock_setsockopt(sock, SOL_TLS, TLS_PEER_VERIFY, &verify, sizeof(verify)) ||
	    zsock_setsockopt(sock, SOL_TLS, TLS_DTLS_HANDSHAKE_TIMEO, &hs_timeout,
			     sizeof(hs_timeout))) {
		err = -errno;
		LOG_ERR("Socket options failed (%d)", err);
		fleet_session_close();
		return err;
	}
	if (use_cid) {
		/* Accept the server's connection ID; ask for none of our own. */
		int cid = ZSOCK_TLS_DTLS_CID_SUPPORTED;

		if (zsock_setsockopt(sock, SOL_TLS, ZSOCK_TLS_DTLS_CID, &cid, sizeof(cid))) {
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

		(void)zsock_getsockopt(sock, SOL_TLS, ZSOCK_TLS_DTLS_CID_STATUS, &status, &len);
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
	int rai = RAI_NO_DATA;

	if (sock < 0) {
		return;
	}
	/* Tell the network we are done, so it releases the radio link now
	 * instead of after the 10-20 s inactivity timer. */
	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_RAI, &rai, sizeof(rai));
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
	/* Right after a wake-up the modem may refuse a send for a moment. */
	for (int i = 0; i < 3; i++) {
		if (zsock_send(sock, data, len, 0) >= 0) {
			return 0;
		}
		if (errno != EAGAIN) {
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
