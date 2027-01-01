/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hello fleet: connects to fleet-server over LTE (nRF91) or Wi-Fi, sends a
 * counter and the link's signal every interval_s seconds, and follows two
 * desired-state keys:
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
#include <fleet/fleet.h>

#include "net.h"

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

int main(void)
{
	uint32_t counter = 0;
	int err;

	LOG_INF("Hello fleet %s", fleet_firmware_version());
	if (led.port && gpio_is_ready_dt(&led)) {
		gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	}

	if (net_init()) {
		return 0;
	}
	/* Before the network is up: on nRF91 a new device writes its bootstrap
	 * key to the modem, which only takes keys while offline. */
	err = fleet_init(&callbacks);
	if (err) {
		LOG_ERR("Fleet init failed (%d)", err);
		return 0;
	}
	if (net_connect()) {
		return 0;
	}

	for (;;) {
		struct fleet_map m;

		fleet_map_init(&m);
		fleet_map_int(&m, "counter", counter++);
		fleet_map_int(&m, "uptime_s", k_uptime_get() / 1000);
		net_add_info(&m);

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
