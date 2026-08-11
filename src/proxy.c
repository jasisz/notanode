/* SPDX-License-Identifier: Apache-2.0 */
#include "proxy.h"

#include "diagnostics.h"
#include "downstream.h"
#include "meshtastic_ble.h"
#include "upstream.h"

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(relay_proxy, LOG_LEVEL_INF);

#define IO_RETRY_LIMIT 3U
#define IO_RETRY_DELAY_MS 150

K_MSGQ_DEFINE(to_radio_queue, sizeof(struct meshtastic_frame),
	      CONFIG_MESHTASTIC_RELAY_TO_RADIO_QUEUE_DEPTH, 4);
K_MSGQ_DEFINE(from_radio_queue, sizeof(struct meshtastic_frame),
	      CONFIG_MESHTASTIC_RELAY_FROM_RADIO_QUEUE_DEPTH, 4);
K_MUTEX_DEFINE(read_lock);

static struct meshtastic_frame current_tx;
static struct meshtastic_frame active_read;
static bool active_read_valid;
static atomic_t upstream_ready;
static atomic_t downstream_connected;
static atomic_t io_busy;
static atomic_t drain_requested;
static atomic_t generation;
static atomic_t notify_fromnum_pending;
static atomic_t pending_upstream_fromnum;
static atomic_val_t io_generation;
static uint8_t write_retries;
static uint8_t read_retries;

static void proxy_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(proxy_work, proxy_work_handler);

static void schedule_proxy(k_timeout_t delay)
{
	k_work_reschedule(&proxy_work, delay);
}

static void reset_queues(void)
{
	k_msgq_purge(&to_radio_queue);
	k_msgq_purge(&from_radio_queue);
	k_mutex_lock(&read_lock, K_FOREVER);
	active_read_valid = false;
	memset(&active_read, 0, sizeof(active_read));
	k_mutex_unlock(&read_lock);
	atomic_clear(&drain_requested);
	atomic_clear(&notify_fromnum_pending);
	atomic_inc(&generation);
	write_retries = 0U;
	read_retries = 0U;
}

static void write_complete(int err)
{
	struct meshtastic_frame discarded;

	atomic_clear(&io_busy);
	if (io_generation != atomic_get(&generation)) {
		schedule_proxy(K_NO_WAIT);
		return;
	}

	if (err == 0) {
		(void)k_msgq_get(&to_radio_queue, &discarded, K_NO_WAIT);
		write_retries = 0U;
		diagnostics_counter_inc(RELAY_COUNTER_TO_RADIO_FORWARDED);
		diagnostics_pulse_to_upstream();
		atomic_set(&drain_requested, 1);
		LOG_INF("ToRadio forwarded size=%u pending=%u", current_tx.len,
			(unsigned int)k_msgq_num_used_get(&to_radio_queue));
		schedule_proxy(K_NO_WAIT);
		return;
	}

	diagnostics_counter_inc(RELAY_COUNTER_FORWARD_ERRORS);
	write_retries++;
	LOG_WRN("upstream ToRadio write failed err=%d retry=%u", err, write_retries);
	if (write_retries >= IO_RETRY_LIMIT) {
		write_retries = 0U;
		upstream_force_reconnect();
		return;
	}
	schedule_proxy(K_MSEC(IO_RETRY_DELAY_MS * write_retries));
}

static void read_complete(int err, const uint8_t *data, size_t len)
{
	struct meshtastic_frame frame;
	bool queue_was_empty;

	atomic_clear(&io_busy);
	if (io_generation != atomic_get(&generation)) {
		schedule_proxy(K_NO_WAIT);
		return;
	}

	if (err != 0) {
		diagnostics_counter_inc(RELAY_COUNTER_FORWARD_ERRORS);
		read_retries++;
		LOG_WRN("upstream FromRadio read failed err=%d retry=%u", err, read_retries);
		if (read_retries >= IO_RETRY_LIMIT) {
			read_retries = 0U;
			upstream_force_reconnect();
			return;
		}
		schedule_proxy(K_MSEC(IO_RETRY_DELAY_MS * read_retries));
		return;
	}

	read_retries = 0U;
	if (len == 0U) {
		atomic_clear(&drain_requested);
		LOG_DBG("upstream FromRadio drained");
		return;
	}
	if (data == NULL || len > sizeof(frame.data)) {
		diagnostics_counter_inc(RELAY_COUNTER_FORWARD_ERRORS);
		LOG_ERR("invalid upstream FromRadio size=%u", (unsigned int)len);
		upstream_force_reconnect();
		return;
	}

	frame.len = len;
	memcpy(frame.data, data, len);
	queue_was_empty = k_msgq_num_used_get(&from_radio_queue) == 0U;
	if (k_msgq_put(&from_radio_queue, &frame, K_NO_WAIT) != 0) {
		/* The worker checks capacity before consuming upstream; reaching this is
		 * an invariant failure and is made explicit rather than dropping quietly.
		 */
		diagnostics_counter_inc(RELAY_COUNTER_QUEUE_OVERFLOWS);
		LOG_ERR("FromRadio queue overflow after upstream read");
		return;
	}

	LOG_INF("FromRadio queued size=%u depth=%u", (unsigned int)len,
		(unsigned int)k_msgq_num_used_get(&from_radio_queue));
	/* FromNum is a wake/generation value, not a queue depth. Preserve an actual
	 * upstream value when one caused this read. For configuration traffic, also
	 * wake on an empty-to-nonempty transition: current clients proactively drain,
	 * but older official clients can otherwise wait forever after want_config_id.
	 */
	if (atomic_cas(&notify_fromnum_pending, 1, 0)) {
		downstream_notify_fromnum((uint32_t)atomic_get(&pending_upstream_fromnum));
	} else if (queue_was_empty) {
		downstream_wake_fromradio();
	}
	schedule_proxy(K_NO_WAIT);
}

static void proxy_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);
	if (atomic_get(&upstream_ready) == 0 || atomic_get(&downstream_connected) == 0 ||
	    !upstream_is_ready()) {
		return;
	}
	if (!atomic_cas(&io_busy, 0, 1)) {
		return;
	}

	io_generation = atomic_get(&generation);
	if (k_msgq_peek(&to_radio_queue, &current_tx) == 0) {
		if (diagnostics_verbose()) {
			LOG_HEXDUMP_INF(current_tx.data, current_tx.len, "ToRadio");
		}
		err = upstream_write_to_radio(current_tx.data, current_tx.len, write_complete);
		if (err != 0) {
			atomic_clear(&io_busy);
			write_complete(err);
		}
		return;
	}

	if (atomic_get(&drain_requested) != 0 &&
	    k_msgq_num_free_get(&from_radio_queue) > 0U) {
		err = upstream_read_from_radio(read_complete);
		if (err != 0) {
			atomic_clear(&io_busy);
			read_complete(err, NULL, 0U);
		}
		return;
	}

	atomic_clear(&io_busy);
	if (atomic_get(&drain_requested) != 0) {
		LOG_WRN("FromRadio backpressure depth=%u; upstream data left unconsumed",
			(unsigned int)k_msgq_num_used_get(&from_radio_queue));
	}
}

int proxy_init(void)
{
	reset_queues();
	return 0;
}

void proxy_set_upstream_ready(bool ready)
{
	atomic_set(&upstream_ready, ready);
	if (!ready) {
		/* Disconnect cleanup can discard the outstanding GATT callback. */
		atomic_clear(&io_busy);
		reset_queues();
	} else {
		schedule_proxy(K_NO_WAIT);
	}
}

void proxy_set_downstream_connected(bool connected)
{
	atomic_set(&downstream_connected, connected);
	/* Each downstream physical link owns a fresh PhoneAPI session. */
	reset_queues();
	if (connected) {
		schedule_proxy(K_NO_WAIT);
	}
}

int proxy_submit_to_radio(const void *data, size_t len)
{
	struct meshtastic_frame frame;

	if (data == NULL || len == 0U || len > sizeof(frame.data)) {
		return -EMSGSIZE;
	}
	if (atomic_get(&upstream_ready) == 0 || atomic_get(&downstream_connected) == 0) {
		return -ENOTCONN;
	}

	frame.len = len;
	memcpy(frame.data, data, len);
	if (k_msgq_put(&to_radio_queue, &frame, K_NO_WAIT) != 0) {
		diagnostics_counter_inc(RELAY_COUNTER_QUEUE_OVERFLOWS);
		LOG_ERR("ToRadio queue full size=%u depth=%u", (unsigned int)len,
			(unsigned int)k_msgq_num_used_get(&to_radio_queue));
		return -ENOSPC;
	}
	LOG_INF("ToRadio accepted size=%u depth=%u", (unsigned int)len,
		(unsigned int)k_msgq_num_used_get(&to_radio_queue));
	schedule_proxy(K_NO_WAIT);
	return 0;
}

ssize_t proxy_read_from_radio(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      void *buf, uint16_t len, uint16_t offset)
{
	ssize_t result;

	k_mutex_lock(&read_lock, K_FOREVER);
	if (offset == 0U) {
		active_read_valid = k_msgq_get(&from_radio_queue, &active_read, K_NO_WAIT) == 0;
		if (active_read_valid) {
			diagnostics_counter_inc(RELAY_COUNTER_FROM_RADIO_FORWARDED);
			diagnostics_pulse_to_downstream();
			if (diagnostics_verbose()) {
				LOG_HEXDUMP_INF(active_read.data, active_read.len, "FromRadio");
			}
			LOG_INF("FromRadio transaction size=%u remaining=%u", active_read.len,
				(unsigned int)k_msgq_num_used_get(&from_radio_queue));
		}
	}

	if (!active_read_valid) {
		result = 0;
	} else {
		result = bt_gatt_attr_read(conn, attr, buf, len, offset,
					   active_read.data, active_read.len);
	}
	k_mutex_unlock(&read_lock);

	if (offset == 0U) {
		schedule_proxy(K_NO_WAIT);
	}
	return result;
}

void proxy_upstream_fromnum(const uint8_t *data, uint16_t len)
{
	diagnostics_counter_inc(RELAY_COUNTER_FROMNUM_NOTIFICATIONS);
	if (len == MESHTASTIC_FROMNUM_SIZE) {
		atomic_set(&pending_upstream_fromnum, (atomic_val_t)sys_get_le32(data));
		atomic_set(&notify_fromnum_pending, 1);
		if (diagnostics_verbose()) {
			LOG_HEXDUMP_INF(data, len, "upstream FromNum");
		}
	} else {
		diagnostics_counter_inc(RELAY_COUNTER_FORWARD_ERRORS);
		LOG_WRN("unexpected upstream FromNum size=%u", len);
	}
	if (atomic_get(&downstream_connected) != 0) {
		atomic_set(&drain_requested, 1);
		schedule_proxy(K_NO_WAIT);
	}
}

unsigned int proxy_to_radio_depth(void)
{
	return k_msgq_num_used_get(&to_radio_queue);
}

unsigned int proxy_from_radio_depth(void)
{
	return k_msgq_num_used_get(&from_radio_queue);
}
