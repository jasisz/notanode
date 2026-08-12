/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DIAGNOSTICS_H_
#define DIAGNOSTICS_H_

#include "relay_state.h"

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/atomic.h>

enum relay_counter {
	RELAY_COUNTER_UPSTREAM_CONNECTS,
	RELAY_COUNTER_UPSTREAM_DISCONNECTS,
	RELAY_COUNTER_DOWNSTREAM_CONNECTS,
	RELAY_COUNTER_DOWNSTREAM_DISCONNECTS,
	RELAY_COUNTER_REJECTED_EXTRA_CLIENTS,
	RELAY_COUNTER_TO_RADIO_FORWARDED,
	RELAY_COUNTER_FROM_RADIO_FORWARDED,
	RELAY_COUNTER_FROMNUM_NOTIFICATIONS,
	RELAY_COUNTER_FORWARD_ERRORS,
	RELAY_COUNTER_QUEUE_OVERFLOWS,
	RELAY_COUNTER_GATT_TIMEOUTS,
	RELAY_COUNTER_COUNT,
};

int diagnostics_init(void);
void diagnostics_state_changed(enum relay_state state);
void diagnostics_set_upstream_ready(bool ready);
void diagnostics_set_downstream_connected(bool connected);
void diagnostics_pulse_to_upstream(void);
void diagnostics_pulse_to_downstream(void);
void diagnostics_counter_inc(enum relay_counter counter);
atomic_val_t diagnostics_counter_get(enum relay_counter counter);
void diagnostics_stats_reset(void);
void diagnostics_set_verbose(bool enabled);
bool diagnostics_verbose(void);

#endif /* DIAGNOSTICS_H_ */
