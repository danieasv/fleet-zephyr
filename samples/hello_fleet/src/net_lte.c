/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * LTE-M / NB-IoT on the nRF91 modem.
 */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <modem/lte_lc.h>
#include <modem/nrf_modem_lib.h>
#include <nrf_modem_at.h>

#include "net.h"

LOG_MODULE_DECLARE(hello_fleet);

int net_init(void)
{
	/* fleet_init() reads the IMEI and, the first time, writes the
	 * bootstrap key, so the modem library must be up before it. */
	int err = nrf_modem_lib_init();

	if (err) {
		LOG_ERR("Modem library init failed (%d)", err);
	}
	return err;
}

int net_connect(void)
{
	int err;

	/* Power saving: the network keeps the device registered while it sleeps. */
	(void)lte_lc_psm_req(true);

	LOG_INF("Connecting to LTE as %s", fleet_device_uid());
	err = lte_lc_connect();
	if (err) {
		LOG_ERR("LTE connection failed (%d)", err);
	}
	return err;
}

void net_add_info(struct fleet_map *m)
{
	int mv = 0;

	if (nrf_modem_at_scanf("AT%XVBAT", "%%XVBAT: %d", &mv) == 1 && mv > 0) {
		fleet_map_int(m, "bat_mv", mv);
	}
	fleet_map_lte(m);
}
