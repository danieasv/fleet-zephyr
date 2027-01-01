/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Fleet client: lifecycle, telemetry and the work done at the first
 * connection after a start.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/reboot.h>
#if __has_include(<zephyr/app_version.h>)
#include <zephyr/app_version.h>
#endif

#include "fleet_internal.h"

LOG_MODULE_REGISTER(fleet, CONFIG_FLEET_LOG_LEVEL);

static const struct fleet_callbacks *callbacks;
static K_MUTEX_DEFINE(lock); /* recursive for the owning thread */
static bool started;
static bool boot_tasks_done;

const struct fleet_callbacks *fleet_cb(void)
{
	return callbacks;
}

void fleet_lock(void)
{
	k_mutex_lock(&lock, K_FOREVER);
}

void fleet_unlock(void)
{
	k_mutex_unlock(&lock);
}

const char *fleet_firmware_version(void)
{
	if (CONFIG_FLEET_FIRMWARE_VERSION[0]) {
		return CONFIG_FLEET_FIRMWARE_VERSION;
	}
#ifdef APP_VERSION_STRING
	return APP_VERSION_STRING;
#else
	return "0.0.0";
#endif
}

const char *fleet_device_uid(void)
{
	return fleet_session_uid();
}

int fleet_init(const struct fleet_callbacks *cb)
{
	int err;

	callbacks = cb;
	fleet_lock();
	if (started) {
		fleet_unlock();
		return 0;
	}
	err = settings_subsys_init();
	if (err) {
		LOG_ERR("Settings unavailable (%d)", err);
		fleet_unlock();
		return err;
	}
	fleet_log_init();
	fleet_session_init();
	fleet_coap_init();
	fleet_shadow_init();
	fleet_status_init();
	err = fleet_enrol_init();
	started = err == 0;
	fleet_unlock();
	return err;
}

/* After each start, once: who we are, what to run with, what went wrong. */
static void boot_tasks(void)
{
	int err = fleet_status_send();

	if (err) {
		LOG_WRN("Boot status not sent (%d)", err);
		return; /* tried again at the next connection */
	}
	boot_tasks_done = true;
	/* The server answered: an image on trial may stay. */
	fleet_ota_confirm();
	fleet_coredump_upload();
	err = fleet_shadow_sync_locked();
	if (err) {
		LOG_WRN("Shadow sync failed (%d)", err);
	}
	if (IS_ENABLED(CONFIG_FLEET_OTA_CHECK_AT_START)) {
		(void)fleet_ota_check(); /* restarts if it installs one */
	}
}

int fleet_connect(void)
{
	int err = 0;

	fleet_lock();
	if (!started) {
		err = -EPERM;
		goto out;
	}
	if (fleet_session_is_open()) {
		goto out;
	}
	if (!fleet_enrolled()) {
		err = fleet_enrol();
		if (err) {
			LOG_ERR("Enrolment failed (%d)", err);
			goto out;
		}
	}
	err = fleet_session_open(false);
	if (err) {
		goto out;
	}
	if (!boot_tasks_done) {
		boot_tasks();
	}
out:
	fleet_unlock();
	return err;
}

void fleet_disconnect(void)
{
	fleet_lock();
	if (fleet_session_is_open()) {
		(void)fleet_log_flush();
		fleet_session_release();
	}
	fleet_unlock();
}

int fleet_request(const char *path, enum fleet_method method, const uint8_t *payload,
		  size_t payload_len, uint8_t *resp, size_t *resp_len, uint8_t *code)
{
	int err;

	fleet_lock();
	err = fleet_connect();
	err = err ?: fleet_coap_request(path, (enum coap_method)method, payload, payload_len,
					resp, resp_len, code);
	fleet_unlock();
	return err;
}

int fleet_send(const char *topic, const struct fleet_map *m)
{
	static struct fleet_map front;
	static uint8_t buf[FLEET_MAX_PAYLOAD];
	static uint8_t resp[600];
	size_t resp_len = sizeof(resp);
	size_t len;
	uint8_t code = 0;
	int err;

	fleet_lock();
	fleet_map_init(&front);
	fleet_map_str(&front, "_topic", topic);
	fleet_map_str(&front, "_fw", fleet_firmware_version());
	fleet_map_int(&front, "_gen", fleet_shadow_generation());
	err = fleet_map_finish(m, &front, buf, sizeof(buf), &len);
	if (err) {
		LOG_ERR("Telemetry too large");
		goto out;
	}
	err = fleet_connect();
	err = err ?: fleet_coap_request("t", COAP_METHOD_POST, buf, len, resp, &resp_len, &code);
	if (err) {
		LOG_WRN("Telemetry not sent (%d)", err);
		goto out;
	}
	if (code != COAP_RESPONSE_CODE_CHANGED) {
		LOG_WRN("Telemetry refused: %d.%02d", code >> 5, code & 0x1f);
		err = -EIO;
		goto out;
	}
	fleet_shadow_handle_reply(resp, resp_len);
out:
	fleet_unlock();
	return err;
}

FUNC_NORETURN void fleet_reboot(const char *why)
{
	const struct fleet_callbacks *cb = fleet_cb();

	LOG_WRN("%s: restarting", why);
	(void)fleet_log_flush(); /* the logs are in RAM: send them first */
	fleet_session_release();
	if (cb && cb->before_reboot) {
		cb->before_reboot();
	}
	k_sleep(K_SECONDS(1));
	sys_reboot(SYS_REBOOT_COLD);
	CODE_UNREACHABLE;
}

#if !defined(CONFIG_FLEET_OTA)
/* Built without firmware updates (no MCUboot): the shadow's ota request and
 * the public call both end here. */
int fleet_ota_check(void)
{
	return -ENOTSUP;
}
#endif
