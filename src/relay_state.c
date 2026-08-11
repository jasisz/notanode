/* SPDX-License-Identifier: Apache-2.0 */
#include "relay_state.h"

#include "diagnostics.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(relay_state, LOG_LEVEL_INF);

static enum relay_state current_state = RELAY_STATE_BOOT;
K_MUTEX_DEFINE(state_lock);

const char *relay_state_name(enum relay_state state)
{
	static const char *const names[] = {
		[RELAY_STATE_BOOT] = "BOOT",
		[RELAY_STATE_UPSTREAM_SCANNING] = "UPSTREAM_SCANNING",
		[RELAY_STATE_UPSTREAM_CONNECTING] = "UPSTREAM_CONNECTING",
		[RELAY_STATE_UPSTREAM_SECURING] = "UPSTREAM_SECURING",
		[RELAY_STATE_UPSTREAM_DISCOVERING] = "UPSTREAM_DISCOVERING",
		[RELAY_STATE_UPSTREAM_SUBSCRIBING] = "UPSTREAM_SUBSCRIBING",
		[RELAY_STATE_UPSTREAM_READY] = "UPSTREAM_READY",
		[RELAY_STATE_DOWNSTREAM_ADVERTISING] = "DOWNSTREAM_ADVERTISING",
		[RELAY_STATE_DOWNSTREAM_CONNECTED] = "DOWNSTREAM_CONNECTED",
		[RELAY_STATE_BRIDGING] = "BRIDGING",
		[RELAY_STATE_UPSTREAM_RECONNECTING] = "UPSTREAM_RECONNECTING",
		[RELAY_STATE_ERROR] = "ERROR",
	};

	if (state < 0 || state >= ARRAY_SIZE(names) || names[state] == NULL) {
		return "UNKNOWN";
	}
	return names[state];
}

void relay_state_init(void)
{
	relay_state_set(RELAY_STATE_BOOT);
}

void relay_state_set(enum relay_state state)
{
	enum relay_state old;

	k_mutex_lock(&state_lock, K_FOREVER);
	old = current_state;
	current_state = state;
	k_mutex_unlock(&state_lock);

	if (old != state) {
		LOG_INF("state %s -> %s", relay_state_name(old), relay_state_name(state));
		diagnostics_state_changed(state);
	}
}

enum relay_state relay_state_get(void)
{
	enum relay_state state;

	k_mutex_lock(&state_lock, K_FOREVER);
	state = current_state;
	k_mutex_unlock(&state_lock);
	return state;
}
