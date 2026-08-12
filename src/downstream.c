/* SPDX-License-Identifier: Apache-2.0 */
#include "downstream.h"

#include "diagnostics.h"
#include "meshtastic_ble.h"
#include "proxy.h"
#include "relay_state.h"
#include "storage.h"

#include <errno.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(relay_downstream, LOG_LEVEL_INF);

static struct bt_conn *downstream_conn;
static bool upstream_available;
static bool advertising;
static uint32_t current_fromnum;
static uint32_t pending_fromnum;
static bool fromnum_notify_pending;

static void advertising_work_handler(struct k_work *work);
static void fromnum_notify_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(advertising_work, advertising_work_handler);
K_WORK_DELAYABLE_DEFINE(fromnum_notify_work, fromnum_notify_work_handler);

static ssize_t read_fromnum(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			    void *buf, uint16_t len, uint16_t offset)
{
	uint32_t value = sys_cpu_to_le32(current_fromnum);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}

static ssize_t read_fromradio(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      void *buf, uint16_t len, uint16_t offset)
{
	return proxy_read_from_radio(conn, attr, buf, len, offset);
}

static ssize_t write_toradio(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	int err;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	if (flags & BT_GATT_WRITE_FLAG_PREPARE) {
		return (offset + len <= MESHTASTIC_MAX_FRAME_SIZE) ? 0 :
			BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (offset != 0U || len == 0U || len > MESHTASTIC_MAX_FRAME_SIZE) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	err = proxy_submit_to_radio(buf, len);
	if (err == -ENOSPC) {
		return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
	}
	if (err == -EMSGSIZE) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (err != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}
	return len;
}

static void fromnum_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	LOG_INF("FromNum notifications %s", value == BT_GATT_CCC_NOTIFY ? "enabled" : "disabled");
}

BT_GATT_SERVICE_DEFINE(mesh_service,
	BT_GATT_PRIMARY_SERVICE(MESHTASTIC_SERVICE_UUID),
	BT_GATT_CHARACTERISTIC(MESHTASTIC_FROMNUM_UUID,
		BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
		BT_GATT_PERM_READ_AUTHEN, read_fromnum, NULL, NULL),
	BT_GATT_CCC(fromnum_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_AUTHEN),
	BT_GATT_CHARACTERISTIC(MESHTASTIC_FROMRADIO_UUID, BT_GATT_CHRC_READ,
		BT_GATT_PERM_READ_AUTHEN, read_fromradio, NULL, NULL),
	BT_GATT_CHARACTERISTIC(MESHTASTIC_TORADIO_UUID, BT_GATT_CHRC_WRITE,
		BT_GATT_PERM_WRITE_AUTHEN | BT_GATT_PERM_PREPARE_WRITE,
		NULL, write_toradio, NULL)
);

/* Attribute 2 is the FromNum value: primary, declaration, value. */
#define FROMNUM_VALUE_ATTR (&mesh_service.attrs[2])

static const struct bt_data advertising_data[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, MESHTASTIC_SERVICE_UUID_ENCODED),
};

static const struct bt_data scan_response[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

#if defined(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)
/* 400-500 ms remains comfortably discoverable while reducing advertising
 * events by an order of magnitude versus the development policy.
 */
static const struct bt_le_adv_param adv_params = BT_LE_ADV_PARAM_INIT(
	BT_LE_ADV_OPT_CONN, 640, 800, NULL);
static const struct bt_le_conn_param downstream_conn_params =
	BT_LE_CONN_PARAM_INIT(80, 120, 4, 600);
#else
static const struct bt_le_adv_param adv_params = BT_LE_ADV_PARAM_INIT(
	BT_LE_ADV_OPT_CONN, 32, 320, NULL);
#endif

static uint32_t downstream_app_passkey(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	return CONFIG_MESHTASTIC_RELAY_DOWNSTREAM_PIN;
}

static void auth_cancel(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	LOG_WRN("downstream pairing cancelled");
}

static const struct bt_conn_auth_cb downstream_auth = {
	.cancel = auth_cancel,
	.app_passkey = downstream_app_passkey,
};

static void advertising_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);
	if (!upstream_available || downstream_conn != NULL || advertising) {
		return;
	}
	err = bt_le_adv_start(&adv_params, advertising_data, ARRAY_SIZE(advertising_data),
			      scan_response, ARRAY_SIZE(scan_response));
	if (err == 0) {
		advertising = true;
		relay_state_set(RELAY_STATE_DOWNSTREAM_ADVERTISING);
		LOG_INF("advertising start name=%s", CONFIG_BT_DEVICE_NAME);
	} else if (err == -ENOMEM || err == -EAGAIN) {
		k_work_reschedule(&advertising_work, K_MSEC(200));
	} else if (err != -EALREADY) {
		LOG_ERR("advertising failed err=%d", err);
	}
}

static void fromnum_notify_work_handler(struct k_work *work)
{
	uint32_t value;
	int err;

	ARG_UNUSED(work);
	if (downstream_conn == NULL || !fromnum_notify_pending) {
		return;
	}
	value = sys_cpu_to_le32(pending_fromnum);
	err = bt_gatt_notify(downstream_conn, FROMNUM_VALUE_ATTR, &value, sizeof(value));
	if (err == 0 || err == -ENOTCONN) {
		fromnum_notify_pending = false;
	} else if (err == -ENOMEM) {
		k_work_reschedule(&fromnum_notify_work, K_MSEC(20));
	} else {
		LOG_WRN("FromNum downstream notify failed err=%d", err);
		fromnum_notify_pending = false;
	}
}

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	struct bt_conn_info info;
	char addr[BT_ADDR_LE_STR_LEN];
	int err;

	if (bt_conn_get_info(conn, &info) != 0 || info.role != BT_CONN_ROLE_PERIPHERAL) {
		return;
	}
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	if (conn_err != 0U) {
		LOG_WRN("client connect failed %s err=0x%02x", addr, conn_err);
		advertising = false;
		k_work_reschedule(&advertising_work, K_MSEC(200));
		return;
	}
	if (downstream_conn != NULL) {
		diagnostics_counter_inc(RELAY_COUNTER_REJECTED_EXTRA_CLIENTS);
		LOG_WRN("rejecting second downstream client %s", addr);
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	downstream_conn = bt_conn_ref(conn);
	advertising = false;
	err = bt_conn_auth_cb_overlay(conn, &downstream_auth);
	if (err != 0) {
		LOG_WRN("could not install downstream auth policy err=%d", err);
	}
#if defined(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)
	err = bt_conn_le_param_update(conn, &downstream_conn_params);
	if (err != 0 && err != -EALREADY) {
		LOG_WRN("downstream eco connection parameter request failed err=%d", err);
	}
#endif
	diagnostics_counter_inc(RELAY_COUNTER_DOWNSTREAM_CONNECTS);
	diagnostics_set_downstream_connected(true);
	proxy_set_downstream_connected(true);
	relay_state_set(upstream_available ? RELAY_STATE_BRIDGING : RELAY_STATE_DOWNSTREAM_CONNECTED);
	LOG_INF("client connected %s mtu=%u", addr, bt_gatt_get_mtu(conn));
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (conn != downstream_conn) {
		return;
	}
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	LOG_INF("client disconnected %s reason=0x%02x", addr, reason);
	bt_conn_unref(downstream_conn);
	downstream_conn = NULL;
	fromnum_notify_pending = false;
	diagnostics_counter_inc(RELAY_COUNTER_DOWNSTREAM_DISCONNECTS);
	diagnostics_set_downstream_connected(false);
	proxy_set_downstream_connected(false);
	if (upstream_available) {
		k_work_reschedule(&advertising_work, K_MSEC(200));
	}
}

BT_CONN_CB_DEFINE(downstream_conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

int downstream_init(void)
{
	return 0;
}

void downstream_set_upstream_ready(bool ready)
{
	upstream_available = ready;
	if (ready) {
		k_work_reschedule(&advertising_work, K_NO_WAIT);
		return;
	}
	(void)k_work_cancel_delayable(&advertising_work);
	if (advertising) {
		(void)bt_le_adv_stop();
		advertising = false;
	}
	if (downstream_conn != NULL) {
		LOG_WRN("upstream lost; terminating downstream session");
		(void)bt_conn_disconnect(downstream_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

void downstream_notify_fromnum(uint32_t fromnum)
{
	current_fromnum = fromnum;
	pending_fromnum = fromnum;
	fromnum_notify_pending = true;
	k_work_reschedule(&fromnum_notify_work, K_NO_WAIT);
}

void downstream_wake_fromradio(void)
{
	/* Some released clients wait for FromNum even after want_config_id, while
	 * stock firmware does not always notify during its configuration states.
	 * FromNum is only a wake/generation value, so a local increment safely wakes
	 * the client without interpreting or altering the queued protobuf frame.
	 */
	downstream_notify_fromnum(current_fromnum + 1U);
}

struct bond_list {
	bt_addr_le_t addrs[CONFIG_BT_MAX_PAIRED];
	size_t count;
};

static void collect_downstream_bond(const struct bt_bond_info *info, void *user_data)
{
	struct bond_list *list = user_data;
	const struct relay_config *config = storage_config();

	if (config->target_valid && bt_addr_le_cmp(&config->target, &info->addr) == 0) {
		return;
	}
	if (list->count < ARRAY_SIZE(list->addrs)) {
		list->addrs[list->count++] = info->addr;
	}
}

void downstream_clear_bonds(void)
{
	struct bond_list list = {0};

	if (downstream_conn != NULL) {
		(void)bt_conn_disconnect(downstream_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	bt_foreach_bond(BT_ID_DEFAULT, collect_downstream_bond, &list);
	for (size_t i = 0; i < list.count; ++i) {
		(void)bt_unpair(BT_ID_DEFAULT, &list.addrs[i]);
	}
	LOG_INF("cleared %u downstream bond(s)", (unsigned int)list.count);
}

bool downstream_is_connected(void)
{
	return downstream_conn != NULL;
}

bool downstream_is_conn(const struct bt_conn *conn)
{
	return conn != NULL && conn == downstream_conn;
}

uint16_t downstream_mtu(void)
{
	return downstream_conn != NULL ? bt_gatt_get_mtu(downstream_conn) : 0U;
}
