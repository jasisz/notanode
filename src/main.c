/* SPDX-License-Identifier: Apache-2.0 */
#include "diagnostics.h"
#include "downstream.h"
#include "proxy.h"
#include "relay_state.h"
#include "storage.h"
#include "upstream.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif

LOG_MODULE_REGISTER(notanode, LOG_LEVEL_INF);

static void upstream_ready_changed(bool ready)
{
	proxy_set_upstream_ready(ready);
	downstream_set_upstream_ready(ready);
}

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	const char *side = upstream_is_conn(conn) ? "upstream" :
			   downstream_is_conn(conn) ? "downstream" : "unknown";

	LOG_INF("%s pairing complete bonded=%u", side, bonded);
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	const char *side = upstream_is_conn(conn) ? "upstream" :
			   downstream_is_conn(conn) ? "downstream" : "unknown";

	LOG_ERR("%s pairing failed reason=%d", side, reason);
}

static struct bt_conn_auth_info_cb auth_info_callbacks = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed,
};

static void mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	const char *side = upstream_is_conn(conn) ? "upstream" :
			   downstream_is_conn(conn) ? "downstream" : "unknown";

	LOG_INF("%s ATT MTU updated tx=%u rx=%u", side, tx, rx);
}

static struct bt_gatt_cb gatt_callbacks = {
	.att_mtu_updated = mtu_updated,
};

#if defined(CONFIG_SHELL)

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	const struct relay_config *config = storage_config();
	char address[BT_ADDR_LE_STR_LEN] = "unset";

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	if (config->target_valid) {
		bt_addr_le_to_str(&config->target, address, sizeof(address));
	}
	shell_print(sh, "state: %s", relay_state_name(relay_state_get()));
	shell_print(sh, "upstream: %s, MTU %u, RSSI %d dBm",
		upstream_is_ready() ? "ready" : "not ready", upstream_mtu(), upstream_last_rssi());
	shell_print(sh, "downstream: %s, MTU %u",
		downstream_is_connected() ? "connected" : "not connected", downstream_mtu());
	shell_print(sh, "target: %s, name: %s", address,
		config->target_name[0] != '\0' ? config->target_name : "unset");
	shell_print(sh, "upstream PIN: %s", config->upstream_pin_valid ? "configured" : "unset");
	shell_print(sh, "queues: ToRadio %u/%u, FromRadio %u/%u",
		proxy_to_radio_depth(), CONFIG_MESHTASTIC_RELAY_TO_RADIO_QUEUE_DEPTH,
		proxy_from_radio_depth(), CONFIG_MESHTASTIC_RELAY_FROM_RADIO_QUEUE_DEPTH);
	shell_print(sh, "verbose: %s", diagnostics_verbose() ? "on" : "off");
	return 0;
}

static int cmd_scan(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "restarting upstream scan");
	upstream_force_reconnect();
	return 0;
}

static int cmd_target(const struct shell *sh, size_t argc, char **argv)
{
	bt_addr_le_t address;
	const char *type = argc >= 3 ? argv[2] : "random";
	int err;

	err = bt_addr_le_from_str(argv[1], type, &address);
	if (err != 0) {
		shell_error(sh, "invalid identity; use: notanode target AA:BB:CC:DD:EE:FF [random|public]");
		return err;
	}
	err = storage_set_target(&address);
	if (err == 0) {
		shell_print(sh, "target stored; reconnecting");
		upstream_force_reconnect();
	}
	return err;
}

static int cmd_target_name(const struct shell *sh, size_t argc, char **argv)
{
	char name[RELAY_TARGET_NAME_MAX] = {0};
	size_t used = 0U;
	int err;

	for (size_t i = 1; i < argc; ++i) {
		size_t part_len = strlen(argv[i]);

		if (used + part_len + (i > 1 ? 1U : 0U) >= sizeof(name)) {
			shell_error(sh, "target name is too long");
			return -EINVAL;
		}
		if (i > 1) {
			name[used++] = ' ';
		}
		memcpy(name + used, argv[i], part_len);
		used += part_len;
	}
	err = storage_set_target_name(name);
	if (err == 0) {
		shell_print(sh, "target name stored; reconnecting");
		upstream_force_reconnect();
	}
	return err;
}

static int cmd_upstream_pin(const struct shell *sh, size_t argc, char **argv)
{
	char *end;
	unsigned long pin;
	int err;

	ARG_UNUSED(argc);
	if (strcmp(argv[1], "clear") == 0) {
		err = storage_set_upstream_pin(0U, false);
		if (err == 0) {
			shell_print(sh, "upstream PIN cleared");
		}
		return err;
	}
	pin = strtoul(argv[1], &end, 10);
	if (*end != '\0' || pin > 999999UL) {
		shell_error(sh, "PIN must contain up to six decimal digits, or 'clear'");
		return -EINVAL;
	}
	err = storage_set_upstream_pin((uint32_t)pin, true);
	if (err == 0) {
		shell_print(sh, "upstream PIN stored (value hidden); reconnecting");
		upstream_force_reconnect();
	}
	return err;
}

static int cmd_reconnect(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "forcing upstream reconnect");
	upstream_force_reconnect();
	return 0;
}

static int cmd_clear_upstream(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	upstream_clear_bond_and_config();
	shell_print(sh, "upstream bond and configuration cleared");
	return 0;
}

static int cmd_clear_downstream(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	downstream_clear_bonds();
	shell_print(sh, "downstream bonds cleared");
	return 0;
}

static int cmd_verbose(const struct shell *sh, size_t argc, char **argv)
{
	bool enable;

	ARG_UNUSED(argc);
	if (strcmp(argv[1], "on") == 0) {
		enable = true;
	} else if (strcmp(argv[1], "off") == 0) {
		enable = false;
	} else {
		shell_error(sh, "expected on or off");
		return -EINVAL;
	}
	diagnostics_set_verbose(enable);
	shell_print(sh, "verbose diagnostics %s", enable ? "on" : "off");
	return 0;
}

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const names[RELAY_COUNTER_COUNT] = {
		[RELAY_COUNTER_UPSTREAM_CONNECTS] = "upstream_connects",
		[RELAY_COUNTER_UPSTREAM_DISCONNECTS] = "upstream_disconnects",
		[RELAY_COUNTER_DOWNSTREAM_CONNECTS] = "downstream_connects",
		[RELAY_COUNTER_DOWNSTREAM_DISCONNECTS] = "downstream_disconnects",
		[RELAY_COUNTER_REJECTED_EXTRA_CLIENTS] = "rejected_extra_clients",
		[RELAY_COUNTER_TO_RADIO_FORWARDED] = "to_radio_forwarded",
		[RELAY_COUNTER_FROM_RADIO_FORWARDED] = "from_radio_forwarded",
		[RELAY_COUNTER_FROMNUM_NOTIFICATIONS] = "from_num_notifications",
		[RELAY_COUNTER_FORWARD_ERRORS] = "forward_errors",
		[RELAY_COUNTER_QUEUE_OVERFLOWS] = "queue_overflows",
		[RELAY_COUNTER_GATT_TIMEOUTS] = "gatt_timeouts",
	};

	if (argc == 2 && strcmp(argv[1], "reset") == 0) {
		diagnostics_stats_reset();
		shell_print(sh, "statistics reset");
		return 0;
	}
	for (size_t i = 0; i < ARRAY_SIZE(names); ++i) {
		shell_print(sh, "%s: %ld", names[i], (long)diagnostics_counter_get(i));
	}
	return 0;
}

struct stack_report_context {
	const struct shell *sh;
	size_t lowest_headroom;
	const char *lowest_name;
	bool found;
};

static void report_thread_stack(const struct k_thread *thread, void *user_data)
{
	struct stack_report_context *context = user_data;
	const char *name = k_thread_name_get((k_tid_t)thread);
	size_t size = thread->stack_info.size;
	size_t unused;
	int err;

	err = k_thread_stack_space_get(thread, &unused);
	if (err != 0) {
		shell_warn(context->sh, "%-20s unavailable (%d)",
			   name != NULL ? name : "unnamed", err);
		return;
	}
	shell_print(context->sh, "%-20s used %4zu / %4zu B (%2zu%%), headroom %4zu B",
		    name != NULL ? name : "unnamed", size - unused, size,
		    ((size - unused) * 100U) / size, unused);
	if (!context->found || unused < context->lowest_headroom) {
		context->found = true;
		context->lowest_headroom = unused;
		context->lowest_name = name != NULL ? name : "unnamed";
	}
}

static int cmd_stacks(const struct shell *sh, size_t argc, char **argv)
{
	struct stack_report_context context = {
		.sh = sh,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	k_thread_foreach_unlocked(report_thread_stack, &context);
	if (context.found) {
		shell_print(sh, "lowest headroom: %s (%zu B)", context.lowest_name,
			    context.lowest_headroom);
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(notanode_commands,
	SHELL_CMD(status, NULL, "Show relay status", cmd_status),
	SHELL_CMD(scan, NULL, "Restart upstream scanning", cmd_scan),
	SHELL_CMD_ARG(target, NULL, "<AA:BB:CC:DD:EE:FF> [random|public]", cmd_target, 2, 1),
	SHELL_CMD_ARG(target-name, NULL, "<advertised name>", cmd_target_name, 2, 8),
	SHELL_CMD_ARG(upstream-pin, NULL, "<PIN|clear>", cmd_upstream_pin, 2, 0),
	SHELL_CMD(reconnect, NULL, "Force upstream reconnect", cmd_reconnect),
	SHELL_CMD(clear-upstream-bond, NULL, "Clear upstream bond and target configuration", cmd_clear_upstream),
	SHELL_CMD(clear-downstream-bonds, NULL, "Clear all remembered downstream clients", cmd_clear_downstream),
	SHELL_CMD_ARG(verbose, NULL, "on|off", cmd_verbose, 2, 0),
	SHELL_CMD_ARG(stats, NULL, "[reset]", cmd_stats, 1, 1),
	SHELL_CMD(stacks, NULL, "Show thread stack high-water marks", cmd_stacks),
	SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(notanode, &notanode_commands, "NotANode commands", NULL);
SHELL_CMD_REGISTER(relay, &notanode_commands, "Legacy alias for NotANode commands", NULL);
#endif /* CONFIG_SHELL */

int main(void)
{
	int err;

	LOG_INF("NotANode starting on nRF52832");
	(void)storage_init();
	err = bt_conn_auth_info_cb_register(&auth_info_callbacks);
	if (err != 0) {
		LOG_ERR("auth info callback registration failed err=%d", err);
		return 0;
	}
	err = bt_enable(NULL);
	if (err != 0) {
		LOG_ERR("Bluetooth init failed err=%d", err);
		return 0;
	}
	bt_gatt_cb_register(&gatt_callbacks);
	err = settings_load();
	if (err != 0) {
		LOG_ERR("settings load failed err=%d", err);
		return 0;
	}
	err = diagnostics_init();
	if (err != 0) {
		LOG_ERR("diagnostics init failed err=%d", err);
		return 0;
	}
	relay_state_init();
	(void)proxy_init();
	(void)downstream_init();
	(void)upstream_init(upstream_ready_changed);
	(void)upstream_start();
	if (IS_ENABLED(CONFIG_SHELL)) {
		LOG_INF("ready; use 'notanode status' on this UART");
	} else {
		LOG_INF("ready; headless power-saving image");
	}
	return 0;
}
