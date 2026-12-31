/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hello fleet: connects to fleet-server, sends a counter and the battery
 * voltage every interval_s seconds, and follows two desired-state keys:
 *
 *   interval_s  int   seconds between reports (default 300, at least 30)
 *   led         bool  the board's first LED
 *
 * Firmware updates, server-requested reboots, logs and crash dumps are
 * handled by the library.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <modem/lte_lc.h>
#include <modem/nrf_modem_lib.h>
#include <nrf_modem_at.h>
#include <fleet/fleet.h>

LOG_MODULE_REGISTER(hello_fleet, LOG_LEVEL_INF);

#define MIN_INTERVAL_S 30

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led0), gpios, {0});

static int32_t interval_s = 300;
static bool led_on;

/* The server's desired state: take what we use, report what we run with. */
static void on_desired(const struct fleet_desired *desired, struct fleet_map *reported)
{
	int64_t v;
	bool b;

	if (fleet_desired_int(desired, "interval_s", &v)) {
		interval_s = MAX((int32_t)v, MIN_INTERVAL_S);
	}
	if (fleet_desired_bool(desired, "led", &b)) {
		led_on = b;
		if (led.port) {
			gpio_pin_set_dt(&led, led_on);
		}
	}
	fleet_map_int(reported, "interval_s", interval_s);
	fleet_map_bool(reported, "led", led_on);
}

static const struct fleet_callbacks callbacks = {
	.desired = on_desired,
};

static int battery_mv(void)
{
	int mv = 0;

	return nrf_modem_at_scanf("AT%XVBAT", "%%XVBAT: %d", &mv) == 1 ? mv : -1;
}

int main(void)
{
	uint32_t counter = 0;
	int err;

	LOG_INF("Hello fleet %s", fleet_firmware_version());
	if (led.port && gpio_is_ready_dt(&led)) {
		gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	}

	err = nrf_modem_lib_init();
	if (err) {
		LOG_ERR("Modem library init failed (%d)", err);
		return 0;
	}
	/* Before the modem goes online: a new device writes its bootstrap key. */
	err = fleet_init(&callbacks);
	if (err) {
		LOG_ERR("Fleet init failed (%d)", err);
		return 0;
	}
	/* Power saving: the network keeps the device registered while it sleeps. */
	(void)lte_lc_psm_req(true);

	LOG_INF("Connecting to LTE as %s", fleet_device_uid());
	err = lte_lc_connect();
	if (err) {
		LOG_ERR("LTE connection failed (%d)", err);
		return 0;
	}

	for (;;) {
		struct fleet_map m;
		int mv = battery_mv();

		fleet_map_init(&m);
		fleet_map_int(&m, "counter", counter++);
		if (mv > 0) {
			fleet_map_int(&m, "bat_mv", mv);
		}
		fleet_map_int(&m, "uptime_s", k_uptime_get() / 1000);
		fleet_map_lte(&m);

		/* Opens the session if needed (enrols on the very first run). */
		err = fleet_send("hello", &m);
		if (err) {
			LOG_WRN("Send failed (%d)", err);
		} else {
			LOG_INF("Sent counter %u", counter - 1);
		}
		/* Sends buffered logs and lets the radio sleep. */
		fleet_disconnect();

		k_sleep(K_SECONDS(interval_s));
	}
}
