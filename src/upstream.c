/* SPDX-License-Identifier: Apache-2.0 */
#include "upstream.h"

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
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(relay_upstream, LOG_LEVEL_INF);

#define RECONNECT_DELAY_MS 2000
#define RSSI_INTERVAL_SECONDS 10
#define ECO_SCAN_BURST_MS 8000
#define ECO_SCAN_BACKOFF_INITIAL_MS 5000
#define ECO_SCAN_BACKOFF_MAX_MS 60000

enum discovery_stage {
	DISCOVERY_IDLE,
	DISCOVERY_MTU,
	DISCOVERY_SERVICE,
	DISCOVERY_CHARACTERISTICS,
	DISCOVERY_CCC,
	DISCOVERY_SUBSCRIBE,
};

struct discovered_handles {
	uint16_t service_start;
	uint16_t service_end;
	uint16_t to_radio;
	uint16_t from_radio;
	uint16_t from_num;
	uint16_t from_num_ccc;
	uint8_t to_radio_properties;
	uint8_t from_radio_properties;
	uint8_t from_num_properties;
};

struct advertisement_info {
	bool has_mesh_service;
	char name[RELAY_TARGET_NAME_MAX];
};

static struct bt_conn *upstream_conn;
static upstream_ready_cb_t application_ready_cb;
static struct discovered_handles handles;
static enum discovery_stage discovery_stage;
static struct bt_gatt_discover_params discover_params;
static struct bt_gatt_subscribe_params subscribe_params;
static struct bt_gatt_exchange_params exchange_params;
static struct bt_gatt_write_params write_params;
static struct bt_gatt_read_params read_params;
static upstream_write_done_cb_t write_done_cb;
static upstream_read_done_cb_t read_done_cb;
static uint8_t read_buffer[MESHTASTIC_MAX_FRAME_SIZE];
static size_t read_buffer_len;
static bt_addr_le_t pending_target;
static bool pending_target_valid;
static bt_addr_le_t scan_response_candidate;
static bool scan_response_candidate_valid;
static bool ready;
static bool scanning;
static bool auth_overlay_installed;
static bool live_rssi_available;
static int8_t last_rssi;
static uint32_t reconnect_attempts;
static uint32_t scan_backoff_ms = ECO_SCAN_BACKOFF_INITIAL_MS;

static void scan_work_handler(struct k_work *work);
static void scan_stop_work_handler(struct k_work *work);
static void connect_work_handler(struct k_work *work);
static void security_work_handler(struct k_work *work);
static void discovery_work_handler(struct k_work *work);
static void rssi_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(scan_work, scan_work_handler);
K_WORK_DELAYABLE_DEFINE(scan_stop_work, scan_stop_work_handler);
K_WORK_DEFINE(connect_work, connect_work_handler);
K_WORK_DELAYABLE_DEFINE(security_work, security_work_handler);
K_WORK_DELAYABLE_DEFINE(discovery_work, discovery_work_handler);
K_WORK_DELAYABLE_DEFINE(rssi_work, rssi_work_handler);

#if defined(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)
/* 100-150 ms.  The relay is the central on this link, so slave latency would
 * primarily save power at the stock node rather than at NotANode.
 */
static const struct bt_le_conn_param upstream_conn_params = BT_LE_CONN_PARAM_INIT(80, 120, 0, 600);
#else
static const struct bt_le_conn_param upstream_conn_params = BT_LE_CONN_PARAM_INIT(24, 40, 0, 600);
#endif

static void set_ready(bool value)
{
	if (ready == value) {
		return;
	}
	ready = value;
	diagnostics_set_upstream_ready(value);
	if (value) {
		relay_state_set(RELAY_STATE_UPSTREAM_READY);
	} else {
		(void)k_work_cancel_delayable(&rssi_work);
	}
	if (application_ready_cb != NULL) {
		application_ready_cb(value);
	}
}

static bool parse_advertisement(struct bt_data *data, void *user_data)
{
	struct advertisement_info *info = user_data;

	switch (data->type) {
	case BT_DATA_UUID128_SOME:
	case BT_DATA_UUID128_ALL:
		for (size_t offset = 0; offset + 16U <= data->data_len; offset += 16U) {
			struct bt_uuid_128 uuid = {.uuid.type = BT_UUID_TYPE_128};

			memcpy(uuid.val, data->data + offset, sizeof(uuid.val));
			if (bt_uuid_cmp(&uuid.uuid, MESHTASTIC_SERVICE_UUID) == 0) {
				info->has_mesh_service = true;
			}
		}
		break;
	case BT_DATA_NAME_SHORTENED:
	case BT_DATA_NAME_COMPLETE: {
		size_t copy_len = MIN(data->data_len, sizeof(info->name) - 1U);

		memcpy(info->name, data->data, copy_len);
		info->name[copy_len] = '\0';
		break;
	}
	default:
		break;
	}
	return true;
}

static bool target_matches(const bt_addr_le_t *addr, const struct advertisement_info *info)
{
	const struct relay_config *config = storage_config();

	if (config->target_valid && bt_addr_le_cmp(&config->target, addr) == 0) {
		return true;
	}
	return config->target_name[0] != '\0' && info->name[0] != '\0' &&
	       strcmp(config->target_name, info->name) == 0;
}

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	struct advertisement_info info = {0};
	char addr_string[BT_ADDR_LE_STR_LEN];

	if (type != BT_GAP_ADV_TYPE_ADV_IND && type != BT_GAP_ADV_TYPE_ADV_DIRECT_IND &&
	    type != BT_GAP_ADV_TYPE_SCAN_RSP) {
		return;
	}
	bt_data_parse(ad, parse_advertisement, &info);
	if (type == BT_GAP_ADV_TYPE_SCAN_RSP && !info.has_mesh_service &&
	    scan_response_candidate_valid &&
	    bt_addr_le_cmp(&scan_response_candidate, addr) == 0) {
		/* Legacy active scans deliver advertisement and scan response as
		 * separate callbacks.  The service is commonly in the advertisement
		 * while the complete name is in the scan response.
		 */
		info.has_mesh_service = true;
	}
	if (!info.has_mesh_service) {
		return;
	}
	if (type != BT_GAP_ADV_TYPE_SCAN_RSP) {
		scan_response_candidate = *addr;
		scan_response_candidate_valid = true;
	}
	bt_addr_le_to_str(addr, addr_string, sizeof(addr_string));
	LOG_INF("candidate %s name='%s' RSSI=%d", addr_string,
		info.name[0] != '\0' ? info.name : "(unknown)", rssi);
	if (!target_matches(addr, &info) || pending_target_valid || upstream_conn != NULL) {
		return;
	}

	pending_target = *addr;
	pending_target_valid = true;
	scan_backoff_ms = ECO_SCAN_BACKOFF_INITIAL_MS;
	last_rssi = rssi;
	(void)bt_le_scan_stop();
	scanning = false;
	(void)k_work_cancel_delayable(&scan_stop_work);
	LOG_INF("configured upstream target found RSSI=%d", rssi);
	k_work_submit(&connect_work);
}

static void scan_work_handler(struct k_work *work)
{
#if defined(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)
	/* Active scanning is retained for exact-name targeting, but the radio is
	 * in RX for only 20% of each scan interval instead of 50% continuously.
	 */
	static const struct bt_le_scan_param scan_params = {
		.type = BT_LE_SCAN_TYPE_ACTIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = 0x00a0, /* 100 ms */
		.window = 0x0020,   /*  20 ms */
	};
#else
	static const struct bt_le_scan_param scan_params = {
		.type = BT_LE_SCAN_TYPE_ACTIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = 0x0060,
		.window = 0x0030,
	};
#endif
	const struct relay_config *config = storage_config();
	int err;

	ARG_UNUSED(work);
	if (upstream_conn != NULL || scanning) {
		return;
	}
	pending_target_valid = false;
	scan_response_candidate_valid = false;
	relay_state_set(reconnect_attempts == 0U ? RELAY_STATE_UPSTREAM_SCANNING :
			RELAY_STATE_UPSTREAM_RECONNECTING);
	err = bt_le_scan_start(&scan_params, device_found);
	if (err != 0 && err != -EALREADY) {
		LOG_ERR("scan start failed err=%d", err);
		k_work_reschedule(&scan_work, K_MSEC(RECONNECT_DELAY_MS));
		return;
	}
	scanning = true;
	LOG_INF("scan start target-address=%s target-name=%s",
		config->target_valid ? "configured" : "unset",
		config->target_name[0] != '\0' ? config->target_name : "unset");
#if defined(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)
	k_work_reschedule(&scan_stop_work, K_MSEC(ECO_SCAN_BURST_MS));
#endif
}

static void scan_stop_work_handler(struct k_work *work)
{
	uint32_t delay_ms;

	ARG_UNUSED(work);
	if (!IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING) || !scanning ||
	    upstream_conn != NULL) {
		return;
	}

	(void)bt_le_scan_stop();
	scanning = false;
	reconnect_attempts++;
	delay_ms = scan_backoff_ms;
	scan_backoff_ms = MIN(scan_backoff_ms * 2U, ECO_SCAN_BACKOFF_MAX_MS);
	LOG_INF("scan burst ended; sleeping %u ms before retry", delay_ms);
	k_work_reschedule(&scan_work, K_MSEC(delay_ms));
}

static void connect_work_handler(struct k_work *work)
{
	char addr[BT_ADDR_LE_STR_LEN];
	int err;

	ARG_UNUSED(work);
	if (!pending_target_valid || upstream_conn != NULL) {
		return;
	}
	relay_state_set(RELAY_STATE_UPSTREAM_CONNECTING);
	bt_addr_le_to_str(&pending_target, addr, sizeof(addr));
	LOG_INF("connect attempt %s", addr);
	err = bt_conn_le_create(&pending_target, BT_CONN_LE_CREATE_CONN,
				&upstream_conn_params, &upstream_conn);
	if (err != 0) {
		LOG_ERR("connect create failed err=%d", err);
		upstream_conn = NULL;
		pending_target_valid = false;
		reconnect_attempts++;
		k_work_reschedule(&scan_work, K_MSEC(RECONNECT_DELAY_MS));
	}
}

static void upstream_passkey_entry(struct bt_conn *conn)
{
	const struct relay_config *config = storage_config();
	int err;

	if (!config->upstream_pin_valid) {
		LOG_ERR("upstream requests a PIN but no PIN is configured");
		(void)bt_conn_auth_cancel(conn);
		return;
	}
	err = bt_conn_auth_passkey_entry(conn, config->upstream_pin);
	if (err != 0) {
		LOG_ERR("could not submit configured upstream PIN err=%d", err);
	} else {
		LOG_INF("submitted configured upstream PIN");
	}
}

static void upstream_auth_cancel(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	LOG_WRN("upstream pairing cancelled");
}

static const struct bt_conn_auth_cb upstream_auth = {
	.passkey_entry = upstream_passkey_entry,
	.cancel = upstream_auth_cancel,
};

static void security_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);
	if (upstream_conn == NULL) {
		return;
	}
	if (!auth_overlay_installed) {
		err = bt_conn_auth_cb_overlay(upstream_conn, &upstream_auth);
		if (err == -EINVAL || err == -EAGAIN) {
			/* The LE connection callback may precede creation of the fixed
			 * SMP channel, especially on a marginal link. Never start pairing
			 * until the PIN callbacks are installed.
			 */
			k_work_reschedule(&security_work, K_MSEC(50));
			return;
		}
		if (err != 0 && err != -EALREADY) {
			LOG_ERR("could not install upstream auth policy err=%d", err);
			upstream_force_reconnect();
			return;
		}
		auth_overlay_installed = true;
	}

	/* Request encrypted transport and let the peer's AuthReq select PIN/MITM.
	 * Current Zephyr deliberately classifies LE Legacy Passkey keys as L2 and
	 * rejects that pairing if the initiator explicitly requires L3. Stock
	 * nRF52 Meshtastic uses Legacy Passkey, while ESP32 Secure Connections
	 * advertises MITM and naturally raises the completed link to L3/L4.
	 */
	err = bt_conn_set_security(upstream_conn, BT_SECURITY_L2);
	if (err == -EINVAL || err == -EAGAIN) {
		k_work_reschedule(&security_work, K_MSEC(50));
	} else if (err == -EALREADY) {
		if (bt_conn_get_security(upstream_conn) >= BT_SECURITY_L2) {
			discovery_stage = DISCOVERY_MTU;
			k_work_reschedule(&discovery_work, K_NO_WAIT);
		}
	} else if (err != 0) {
		LOG_ERR("security request failed err=%d", err);
		upstream_force_reconnect();
	}
}

static void mtu_exchanged(struct bt_conn *conn, uint8_t err,
			  struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return;
	}
	if (err != 0U) {
		LOG_WRN("upstream MTU exchange ATT err=0x%02x; using MTU=%u", err,
			bt_gatt_get_mtu(conn));
	} else {
		LOG_INF("upstream MTU=%u", bt_gatt_get_mtu(conn));
	}
	discovery_stage = DISCOVERY_SERVICE;
	k_work_reschedule(&discovery_work, K_NO_WAIT);
}

static uint8_t service_discovered(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				  struct bt_gatt_discover_params *params)
{
	const struct bt_gatt_service_val *service;

	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return BT_GATT_ITER_STOP;
	}
	if (attr == NULL) {
		LOG_ERR("Meshtastic service not found upstream");
		upstream_force_reconnect();
		return BT_GATT_ITER_STOP;
	}
	service = attr->user_data;
	handles.service_start = attr->handle + 1U;
	handles.service_end = service->end_handle;
	LOG_INF("service discovered handles 0x%04x-0x%04x", handles.service_start,
		handles.service_end);
	discovery_stage = DISCOVERY_CHARACTERISTICS;
	k_work_reschedule(&discovery_work, K_NO_WAIT);
	return BT_GATT_ITER_STOP;
}

static uint8_t characteristics_discovered(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					  struct bt_gatt_discover_params *params)
{
	const struct bt_gatt_chrc *chrc;

	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return BT_GATT_ITER_STOP;
	}
	if (attr == NULL) {
		if (handles.to_radio == 0U || handles.from_radio == 0U || handles.from_num == 0U) {
			LOG_ERR("missing required upstream characteristics to=%04x from=%04x num=%04x",
				handles.to_radio, handles.from_radio, handles.from_num);
			upstream_force_reconnect();
			return BT_GATT_ITER_STOP;
		}
		if ((handles.to_radio_properties & BT_GATT_CHRC_WRITE) == 0U ||
		    (handles.from_radio_properties & BT_GATT_CHRC_READ) == 0U ||
		    (handles.from_num_properties & (BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY)) !=
			(BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY)) {
			LOG_ERR("upstream characteristic properties are incompatible");
			upstream_force_reconnect();
			return BT_GATT_ITER_STOP;
		}
		LOG_INF("characteristics discovered ToRadio=0x%04x props=0x%02x "
			"FromRadio=0x%04x props=0x%02x FromNum=0x%04x props=0x%02x",
			handles.to_radio, handles.to_radio_properties,
			handles.from_radio, handles.from_radio_properties,
			handles.from_num, handles.from_num_properties);
		discovery_stage = DISCOVERY_CCC;
		k_work_reschedule(&discovery_work, K_NO_WAIT);
		return BT_GATT_ITER_STOP;
	}

	chrc = attr->user_data;
	if (bt_uuid_cmp(chrc->uuid, MESHTASTIC_TORADIO_UUID) == 0) {
		handles.to_radio = chrc->value_handle;
		handles.to_radio_properties = chrc->properties;
	} else if (bt_uuid_cmp(chrc->uuid, MESHTASTIC_FROMRADIO_UUID) == 0) {
		handles.from_radio = chrc->value_handle;
		handles.from_radio_properties = chrc->properties;
	} else if (bt_uuid_cmp(chrc->uuid, MESHTASTIC_FROMNUM_UUID) == 0) {
		handles.from_num = chrc->value_handle;
		handles.from_num_properties = chrc->properties;
	}
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t ccc_discovered(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      struct bt_gatt_discover_params *params)
{
	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return BT_GATT_ITER_STOP;
	}
	if (attr == NULL) {
		LOG_ERR("FromNum CCC not found upstream");
		upstream_force_reconnect();
		return BT_GATT_ITER_STOP;
	}
	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CCC) != 0) {
		LOG_ERR("unexpected descriptor at handle=0x%04x while locating FromNum CCC",
			attr->handle);
		upstream_force_reconnect();
		return BT_GATT_ITER_STOP;
	}
	handles.from_num_ccc = attr->handle;
	LOG_INF("FromNum CCC discovered handle=0x%04x", attr->handle);
	discovery_stage = DISCOVERY_SUBSCRIBE;
	k_work_reschedule(&discovery_work, K_NO_WAIT);
	return BT_GATT_ITER_STOP;
}

static uint8_t fromnum_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(params);
	if (conn != upstream_conn || data == NULL) {
		return BT_GATT_ITER_STOP;
	}
	LOG_INF("FromNum received size=%u", length);
	proxy_upstream_fromnum(data, length);
	return BT_GATT_ITER_CONTINUE;
}

static void subscribed(struct bt_conn *conn, uint8_t err,
		       struct bt_gatt_subscribe_params *params)
{
	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return;
	}
	if (err != 0U) {
		LOG_ERR("FromNum subscription failed ATT err=0x%02x", err);
		upstream_force_reconnect();
		return;
	}
	reconnect_attempts = 0U;
	scan_backoff_ms = ECO_SCAN_BACKOFF_INITIAL_MS;
	LOG_INF("notification subscription ready");
	set_ready(true);
	if (!IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)) {
		k_work_reschedule(&rssi_work, K_SECONDS(RSSI_INTERVAL_SECONDS));
	}
}

static void discovery_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);
	if (upstream_conn == NULL) {
		return;
	}

	memset(&discover_params, 0, sizeof(discover_params));
	switch (discovery_stage) {
	case DISCOVERY_MTU:
		exchange_params.func = mtu_exchanged;
		err = bt_gatt_exchange_mtu(upstream_conn, &exchange_params);
		if (err == -EALREADY) {
			LOG_INF("upstream MTU=%u", bt_gatt_get_mtu(upstream_conn));
			discovery_stage = DISCOVERY_SERVICE;
			k_work_reschedule(&discovery_work, K_NO_WAIT);
		} else if (err != 0) {
			LOG_WRN("MTU exchange start failed err=%d; retrying", err);
			k_work_reschedule(&discovery_work, K_MSEC(100));
		}
		break;
	case DISCOVERY_SERVICE:
		relay_state_set(RELAY_STATE_UPSTREAM_DISCOVERING);
		discover_params.uuid = MESHTASTIC_SERVICE_UUID;
		discover_params.func = service_discovered;
		discover_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
		discover_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
		discover_params.type = BT_GATT_DISCOVER_PRIMARY;
		err = bt_gatt_discover(upstream_conn, &discover_params);
		if (err != 0) {
			LOG_ERR("service discovery start failed err=%d", err);
			upstream_force_reconnect();
		}
		break;
	case DISCOVERY_CHARACTERISTICS:
		discover_params.func = characteristics_discovered;
		discover_params.start_handle = handles.service_start;
		discover_params.end_handle = handles.service_end;
		discover_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
		err = bt_gatt_discover(upstream_conn, &discover_params);
		if (err != 0) {
			LOG_ERR("characteristic discovery start failed err=%d", err);
			upstream_force_reconnect();
		}
		break;
	case DISCOVERY_CCC:
		/* Descriptor discovery is bounded by the following characteristic
		 * declaration. UUID-filtered primary service discovery may report
		 * end_handle=0xffff, so using the service range here can walk every
		 * later service and has proved unreliable on stock nRF52 firmware.
		 */
		discover_params.uuid = NULL;
		discover_params.func = ccc_discovered;
		discover_params.start_handle = handles.from_num + 1U;
		discover_params.end_handle = handles.from_radio - 2U;
		discover_params.type = BT_GATT_DISCOVER_DESCRIPTOR;
		err = bt_gatt_discover(upstream_conn, &discover_params);
		if (err != 0) {
			LOG_ERR("CCC discovery start failed err=%d", err);
			upstream_force_reconnect();
		}
		break;
	case DISCOVERY_SUBSCRIBE:
		relay_state_set(RELAY_STATE_UPSTREAM_SUBSCRIBING);
		memset(&subscribe_params, 0, sizeof(subscribe_params));
		subscribe_params.notify = fromnum_notify;
		subscribe_params.subscribe = subscribed;
		subscribe_params.value_handle = handles.from_num;
		subscribe_params.ccc_handle = handles.from_num_ccc;
		subscribe_params.value = BT_GATT_CCC_NOTIFY;
		subscribe_params.min_security = BT_SECURITY_L2;
		atomic_set_bit(subscribe_params.flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);
		err = bt_gatt_subscribe(upstream_conn, &subscribe_params);
		if (err != 0) {
			LOG_ERR("subscribe start failed err=%d", err);
			upstream_force_reconnect();
		}
		break;
	default:
		break;
	}
}

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	struct bt_conn_info info;
	char addr[BT_ADDR_LE_STR_LEN];

	if (bt_conn_get_info(conn, &info) != 0 || info.role != BT_CONN_ROLE_CENTRAL ||
	    conn != upstream_conn) {
		return;
	}
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	if (conn_err != 0U) {
		LOG_ERR("connect failed %s err=0x%02x", addr, conn_err);
		bt_conn_unref(upstream_conn);
		upstream_conn = NULL;
		reconnect_attempts++;
		k_work_reschedule(&scan_work, K_MSEC(RECONNECT_DELAY_MS));
		return;
	}
	(void)k_work_cancel_delayable(&scan_stop_work);

	diagnostics_counter_inc(RELAY_COUNTER_UPSTREAM_CONNECTS);
	LOG_INF("connected %s", addr);
	live_rssi_available = true;
	if (!storage_config()->target_valid) {
		(void)storage_set_target(bt_conn_get_dst(conn));
	}
	(void)bt_conn_le_param_update(conn, &upstream_conn_params);
	auth_overlay_installed = false;
	relay_state_set(RELAY_STATE_UPSTREAM_SECURING);
	k_work_reschedule(&security_work, K_MSEC(50));
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != upstream_conn) {
		return;
	}
	LOG_INF("disconnected reason=0x%02x", reason);
	set_ready(false);
	(void)k_work_cancel_delayable(&scan_stop_work);
	(void)k_work_cancel_delayable(&security_work);
	diagnostics_counter_inc(RELAY_COUNTER_UPSTREAM_DISCONNECTS);
	bt_conn_unref(upstream_conn);
	upstream_conn = NULL;
	memset(&handles, 0, sizeof(handles));
	memset(&subscribe_params, 0, sizeof(subscribe_params));
	discovery_stage = DISCOVERY_IDLE;
	write_done_cb = NULL;
	read_done_cb = NULL;
	auth_overlay_installed = false;
	live_rssi_available = false;
	reconnect_attempts++;
	scan_backoff_ms = ECO_SCAN_BACKOFF_INITIAL_MS;
	relay_state_set(RELAY_STATE_UPSTREAM_RECONNECTING);
	k_work_reschedule(&scan_work, K_MSEC(RECONNECT_DELAY_MS));
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	if (conn != upstream_conn) {
		return;
	}
	if (err != BT_SECURITY_ERR_SUCCESS) {
		LOG_WRN("security failed level=%u err=%d", level, err);
		upstream_force_reconnect();
		return;
	}
	LOG_INF("security ready level=%u bond restored-or-created", level);
	discovery_stage = DISCOVERY_MTU;
	k_work_reschedule(&discovery_work, K_NO_WAIT);
}

BT_CONN_CB_DEFINE(upstream_conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
};

static uint8_t read_callback(struct bt_conn *conn, uint8_t err,
			     struct bt_gatt_read_params *params,
			     const void *data, uint16_t length)
{
	upstream_read_done_cb_t callback;

	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return BT_GATT_ITER_STOP;
	}
	if (err != 0U) {
		callback = read_done_cb;
		read_done_cb = NULL;
		if (callback != NULL) {
			callback(-EIO, NULL, 0U);
		}
		return BT_GATT_ITER_STOP;
	}
	if (data != NULL) {
		if (read_buffer_len + length > sizeof(read_buffer)) {
			callback = read_done_cb;
			read_done_cb = NULL;
			if (callback != NULL) {
				callback(-EMSGSIZE, NULL, 0U);
			}
			return BT_GATT_ITER_STOP;
		}
		memcpy(read_buffer + read_buffer_len, data, length);
		read_buffer_len += length;
		return BT_GATT_ITER_CONTINUE;
	}

	callback = read_done_cb;
	read_done_cb = NULL;
	if (callback != NULL) {
		callback(0, read_buffer, read_buffer_len);
	}
	return BT_GATT_ITER_STOP;
}

static void write_callback(struct bt_conn *conn, uint8_t err,
			   struct bt_gatt_write_params *params)
{
	upstream_write_done_cb_t callback = write_done_cb;

	ARG_UNUSED(params);
	if (conn != upstream_conn) {
		return;
	}
	write_done_cb = NULL;
	if (callback != NULL) {
		callback(err == 0U ? 0 : -EIO);
	}
}

static bool read_connection_rssi(struct bt_conn *conn, int8_t *rssi)
{
	struct net_buf *buf;
	struct net_buf *rsp = NULL;
	struct bt_hci_cp_read_rssi *cp;
	struct bt_hci_rp_read_rssi *rp;
	uint16_t handle;
	int err;

	err = bt_hci_get_conn_handle(conn, &handle);
	if (err != 0) {
		return false;
	}
	buf = bt_hci_cmd_alloc(K_NO_WAIT);
	if (buf == NULL) {
		return false;
	}
	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(handle);
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, buf, &rsp);
	if (err == 0 && rsp != NULL) {
		rp = (void *)rsp->data;
		if (rp->status == BT_HCI_ERR_SUCCESS) {
			*rssi = rp->rssi;
			net_buf_unref(rsp);
			return true;
		}
	}
	if (rsp != NULL) {
		net_buf_unref(rsp);
	}
	return false;
}

static void rssi_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!ready || upstream_conn == NULL) {
		return;
	}
	if (live_rssi_available && !read_connection_rssi(upstream_conn, &last_rssi)) {
		live_rssi_available = false;
		LOG_WRN("live upstream RSSI unavailable; retaining connection-entry scan RSSI");
	}
	if (live_rssi_available) {
		LOG_INF("upstream RSSI=%d dBm MTU=%u", last_rssi,
			bt_gatt_get_mtu(upstream_conn));
	} else {
		LOG_INF("upstream RSSI(last-scan)=%d dBm MTU=%u", last_rssi,
			bt_gatt_get_mtu(upstream_conn));
	}
	if (!IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)) {
		k_work_reschedule(&rssi_work, K_SECONDS(RSSI_INTERVAL_SECONDS));
	}
}

int upstream_init(upstream_ready_cb_t ready_cb)
{
	application_ready_cb = ready_cb;
	return 0;
}

int upstream_start(void)
{
	scan_backoff_ms = ECO_SCAN_BACKOFF_INITIAL_MS;
	k_work_reschedule(&scan_work, K_NO_WAIT);
	return 0;
}

void upstream_force_reconnect(void)
{
	set_ready(false);
	if (scanning) {
		(void)bt_le_scan_stop();
		scanning = false;
	}
	(void)k_work_cancel_delayable(&scan_stop_work);
	scan_backoff_ms = ECO_SCAN_BACKOFF_INITIAL_MS;
	if (upstream_conn != NULL) {
		(void)bt_conn_disconnect(upstream_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	} else {
		reconnect_attempts++;
		k_work_reschedule(&scan_work, K_MSEC(RECONNECT_DELAY_MS));
	}
}

void upstream_clear_bond_and_config(void)
{
	bt_addr_le_t old_target;
	bool had_target = storage_config()->target_valid;

	old_target = storage_config()->target;
	upstream_force_reconnect();
	if (had_target) {
		(void)bt_unpair(BT_ID_DEFAULT, &old_target);
	}
	(void)storage_clear_upstream_config();
	LOG_INF("upstream bond/config cleared; configure a target before reconnecting");
}

bool upstream_is_ready(void)
{
	return ready && upstream_conn != NULL;
}

bool upstream_is_conn(const struct bt_conn *conn)
{
	return conn != NULL && conn == upstream_conn;
}

uint16_t upstream_mtu(void)
{
	return upstream_conn != NULL ? bt_gatt_get_mtu(upstream_conn) : 0U;
}

int8_t upstream_last_rssi(void)
{
	return last_rssi;
}

int upstream_write_to_radio(const uint8_t *data, size_t len, upstream_write_done_cb_t cb)
{
	if (!ready || upstream_conn == NULL || handles.to_radio == 0U || cb == NULL) {
		return -ENOTCONN;
	}
	if (len == 0U || len > MESHTASTIC_MAX_FRAME_SIZE || write_done_cb != NULL) {
		return -EINVAL;
	}
	write_done_cb = cb;
	memset(&write_params, 0, sizeof(write_params));
	write_params.func = write_callback;
	write_params.handle = handles.to_radio;
	write_params.offset = 0U;
	write_params.data = data;
	write_params.length = len;
	int err = bt_gatt_write(upstream_conn, &write_params);

	if (err != 0) {
		write_done_cb = NULL;
	}
	return err;
}

int upstream_read_from_radio(upstream_read_done_cb_t cb)
{
	int err;

	if (!ready || upstream_conn == NULL || handles.from_radio == 0U || cb == NULL) {
		return -ENOTCONN;
	}
	if (read_done_cb != NULL) {
		return -EBUSY;
	}
	read_done_cb = cb;
	read_buffer_len = 0U;
	memset(&read_params, 0, sizeof(read_params));
	read_params.func = read_callback;
	read_params.handle_count = 1U;
	read_params.single.handle = handles.from_radio;
	read_params.single.offset = 0U;
	err = bt_gatt_read(upstream_conn, &read_params);
	if (err != 0) {
		read_done_cb = NULL;
	}
	return err;
}

void upstream_cancel_pending_io(void)
{
	/* Cancellation preserves Zephyr's normal callback contract. The proxy has
	 * already claimed a timeout before calling this, so the simulated ATT error
	 * callback only releases the upstream-side callback pointer and cannot
	 * complete or dequeue the proxy transaction a second time.
	 */
	if (upstream_conn == NULL) {
		return;
	}
	if (write_done_cb != NULL) {
		bt_gatt_cancel(upstream_conn, &write_params);
	}
	if (read_done_cb != NULL) {
		bt_gatt_cancel(upstream_conn, &read_params);
	}
}
