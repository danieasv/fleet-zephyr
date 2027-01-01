/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Boot status (topic "status"), once per start: firmware version and build,
 * reset cause and boot count, and on nRF91 the modem firmware, ICCID and the
 * PSM timers the network granted. Also the link helpers fleet_map_lte() and
 * fleet_map_wifi().
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/drivers/hwinfo.h>
#if defined(CONFIG_FLEET_TRANSPORT_NRF91)
#include <modem/lte_lc.h>
#include <nrf_modem_at.h>
#endif
#if defined(CONFIG_WIFI)
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#endif

#include "fleet_internal.h"

LOG_MODULE_DECLARE(fleet, CONFIG_FLEET_LOG_LEVEL);

/* ---- link helpers (used with or without the boot status) ------------------ */

#if defined(CONFIG_FLEET_TRANSPORT_NRF91)

int fleet_map_lte(struct fleet_map *m)
{
	struct lte_lc_conn_eval_params p = {0};
	enum lte_lc_lte_mode mode = LTE_LC_LTE_MODE_NONE;
	unsigned int tac = 0;

	(void)lte_lc_lte_mode_get(&mode);
	if (mode != LTE_LC_LTE_MODE_NONE) {
		fleet_map_str(m, "rat", mode == LTE_LC_LTE_MODE_NBIOT ? "nbiot" : "ltem");
	}
	/* +CEREG: <n>,<stat>,"<tac>","<ci>",... (lte_lc subscribes with n = 5) */
	if (nrf_modem_at_scanf("AT+CEREG?", "+CEREG: %*u,%*u,\"%x\"", &tac) == 1) {
		fleet_map_int(m, "tac", tac);
	}
	if (lte_lc_conn_eval_params_get(&p) != 0) {
		return m->err;
	}
	if (p.rsrp != LTE_LC_CELL_RSRP_INVALID) {
		/* The modem reports an index: dBm = index - 140 (3GPP 36.133). */
		fleet_map_int(m, "rsrp", p.rsrp - 140);
	}
	fleet_map_int(m, "cell", p.cell_id);
	fleet_map_int(m, "mcc", p.mcc);
	fleet_map_int(m, "mnc", p.mnc);
	fleet_map_int(m, "pci", p.phy_cid);
	fleet_map_int(m, "earfcn", p.earfcn);
	return m->err;
}

#endif /* CONFIG_FLEET_TRANSPORT_NRF91 */

#if defined(CONFIG_WIFI)

int fleet_map_wifi(struct fleet_map *m)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_iface_status st = {0};

	if (!iface || net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) ||
	    st.state < WIFI_STATE_ASSOCIATED) {
		return m->err;
	}
	fleet_map_int(m, "rssi", st.rssi);
	fleet_map_int(m, "ch", st.channel);
	fleet_map_str(m, "band", wifi_band_txt(st.band));
	return m->err;
}

#endif /* CONFIG_WIFI */

#if defined(CONFIG_FLEET_STATUS)

static uint32_t boots;
static uint32_t reset_cause;

static int status_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (!strcmp(name, "boots") && len == sizeof(boots)) {
		read_cb(cb_arg, &boots, sizeof(boots));
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(fleet_status, "fleet/status", NULL, status_set, NULL, NULL);

static const char *reset_name(uint32_t cause)
{
	static const struct {
		uint32_t flag;
		const char *name;
	} names[] = {
		{RESET_WATCHDOG, "watchdog"},   {RESET_CPU_LOCKUP, "CPU lockup"},
		{RESET_SOFTWARE, "software"},   {RESET_PIN, "reset pin"},
		{RESET_BROWNOUT, "brownout"},   {RESET_DEBUG, "debugger"},
		{RESET_POR, "power on"},        {RESET_LOW_POWER_WAKE, "wake from off"},
	};

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		if (cause & names[i].flag) {
			return names[i].name;
		}
	}
	/* The nRF91 sets no reset-reason flag at all after power-on. */
	return cause == 0 ? "power on" : "unknown";
}

void fleet_status_init(void)
{
	settings_load_subtree("fleet/status");
	boots++;
	(void)settings_save_one("fleet/status/boots", &boots, sizeof(boots));

	if (IS_ENABLED(CONFIG_HWINFO) && hwinfo_get_reset_cause(&reset_cause) == 0) {
		(void)hwinfo_clear_reset_cause();
	}
	LOG_WRN("Start %s, reset: %s (0x%x), boot %u", fleet_firmware_version(),
		reset_name(reset_cause), reset_cause, boots);
}

#if defined(CONFIG_FLEET_TRANSPORT_NRF91)

/* The text after `prefix` in an AT response, up to the end of the line. */
static bool at_value(const char *cmd, const char *prefix, char *out, size_t out_len)
{
	char resp[80];
	const char *p;
	size_t n = 0;

	if (nrf_modem_at_cmd(resp, sizeof(resp), "%s", cmd) != 0) {
		return false;
	}
	p = prefix ? strstr(resp, prefix) : resp;
	if (!p) {
		return false;
	}
	p += prefix ? strlen(prefix) : 0;
	while (*p == ' ') {
		p++;
	}
	while (p[n] && p[n] != '\r' && p[n] != '\n' && n + 1 < out_len) {
		out[n] = p[n];
		n++;
	}
	out[n] = '\0';
	return n > 0;
}

/* Modem firmware, ICCID and the PSM timers the network granted. */
static void add_modem_status(struct fleet_map *m)
{
	char mfw[40];
	char iccid[24];
	int tau = -1, active = -1;

	if (at_value("AT+CGMR", NULL, mfw, sizeof(mfw))) {
		fleet_map_str(m, "mfw", mfw);
	}
	if (at_value("AT%XICCID", "%XICCID:", iccid, sizeof(iccid))) {
		fleet_map_str(m, "iccid", iccid);
	}
	/* Active time -1 means PSM was not granted. */
	if (lte_lc_psm_get(&tau, &active) == 0) {
		fleet_map_int(m, "psm_tau", tau);
		fleet_map_int(m, "psm_act", active);
	}
	/* The modem applied (or refused) a delta at this start. */
	if (fleet_ota_modem_result()) {
		fleet_map_int(m, "mdfu", fleet_ota_modem_result());
	}
}

#else
static void add_modem_status(struct fleet_map *m)
{
	ARG_UNUSED(m);
}
#endif /* CONFIG_FLEET_TRANSPORT_NRF91 */

int fleet_status_send(void)
{
	static struct fleet_map m;
	static struct fleet_map front;
	static uint8_t buf[CONFIG_FLEET_MAP_SIZE_BYTES + 64];
	size_t len;
	uint8_t code = 0;
	int err;

	fleet_map_init(&front);
	fleet_map_str(&front, "_topic", "status");
	fleet_map_str(&front, "_fw", fleet_firmware_version());
	fleet_map_init(&m);
	fleet_map_str(&m, "build", FLEET_BUILD_ID);
	fleet_map_str(&m, "board", CONFIG_BOARD);
	fleet_map_str(&m, "reset", reset_name(reset_cause));
	fleet_map_int(&m, "resetreas", reset_cause);
	fleet_map_int(&m, "boots", boots);
	add_modem_status(&m);

	err = fleet_map_finish(&m, &front, buf, sizeof(buf), &len);
	err = err ?: fleet_coap_request("t", COAP_METHOD_POST, buf, len, NULL, NULL, &code);
	if (!err && code != COAP_RESPONSE_CODE_CHANGED) {
		err = -EIO;
	}
	return err;
}

#endif /* CONFIG_FLEET_STATUS */
