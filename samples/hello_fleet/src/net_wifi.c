/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Wi-Fi through Zephyr's connection manager. The network to join comes from
 * the Wi-Fi credentials library: built in with CONFIG_WIFI_CREDENTIALS_STATIC
 * (see overlay-credentials.conf.example), or stored at run time from the shell:
 *
 *   uart:~$ wifi cred add -s <SSID> -k 1 -p <password>
 *   uart:~$ wifi cred auto_connect
 */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>

#include "net.h"

LOG_MODULE_DECLARE(hello_fleet);

static K_SEM_DEFINE(online, 0, 1);
static struct net_mgmt_event_callback l4_cb;

static void l4_event(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	if (event == NET_EVENT_L4_CONNECTED) {
		LOG_INF("Network up");
		k_sem_give(&online);
	} else if (event == NET_EVENT_L4_DISCONNECTED) {
		LOG_WRN("Network down");
	}
}

int net_init(void)
{
	net_mgmt_init_event_callback(&l4_cb, l4_event,
				     NET_EVENT_L4_CONNECTED | NET_EVENT_L4_DISCONNECTED);
	net_mgmt_add_event_callback(&l4_cb);
	return 0;
}

int net_connect(void)
{
	struct net_if *iface = net_if_get_default();
	int err;

	LOG_INF("Connecting to Wi-Fi as %s", fleet_device_uid());
	/* Reconnect by itself when the access point goes away and comes back. */
	if (iface) {
		(void)conn_mgr_if_set_flag(iface, CONN_MGR_IF_PERSISTENT, true);
	}
	err = conn_mgr_all_if_up(true);
	err = err ?: conn_mgr_all_if_connect(true);
	if (err) {
		LOG_ERR("Wi-Fi connect failed (%d)", err);
		return err;
	}
	/* The interface may already be up: ask for the state again. */
	conn_mgr_mon_resend_status();

	while (k_sem_take(&online, K_SECONDS(60)) != 0) {
		LOG_WRN("No network yet; stored networks: wifi cred list");
	}
	return 0;
}

void net_add_info(struct fleet_map *m)
{
	fleet_map_wifi(m);
}
