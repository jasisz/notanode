/* SPDX-License-Identifier: Apache-2.0 */
#include "diagnostics.h"

#include "downstream.h"
#include "storage.h"
#include "upstream.h"

#include <errno.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(relay_diag, LOG_LEVEL_INF);

#if defined(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)
#define TRAFFIC_PULSE_MS 10
#else
#define TRAFFIC_PULSE_MS 60
#endif
#define STATUS_PULSE_MS 20
#define SEARCH_BLINK_MS 500

#define LED_SPEC(alias) GPIO_DT_SPEC_GET(DT_ALIAS(alias), gpios)
#define BUTTON_SPEC(alias) GPIO_DT_SPEC_GET(DT_ALIAS(alias), gpios)

static const struct gpio_dt_spec leds[] = {
	LED_SPEC(led0), LED_SPEC(led1), LED_SPEC(led2), LED_SPEC(led3),
};
static const struct gpio_dt_spec buttons[] = {
	BUTTON_SPEC(sw0), BUTTON_SPEC(sw1), BUTTON_SPEC(sw2), BUTTON_SPEC(sw3),
};
static struct gpio_callback button_callbacks[ARRAY_SIZE(buttons)];
static atomic_t counters[RELAY_COUNTER_COUNT];
static atomic_t button_pending;
static atomic_t verbose_enabled;
static bool upstream_ready;
static bool search_led_phase;

static void pulse_off_handler(struct k_work *work);
static void search_blink_handler(struct k_work *work);
static void button_work_handler(struct k_work *work);

K_WORK_DELAYABLE_DEFINE(to_upstream_pulse_work, pulse_off_handler);
K_WORK_DELAYABLE_DEFINE(to_downstream_pulse_work, pulse_off_handler);
K_WORK_DELAYABLE_DEFINE(upstream_status_pulse_work, pulse_off_handler);
K_WORK_DELAYABLE_DEFINE(downstream_status_pulse_work, pulse_off_handler);
K_WORK_DELAYABLE_DEFINE(search_blink_work, search_blink_handler);
K_WORK_DEFINE(button_work, button_work_handler);

static void led_set(size_t index, bool on)
{
	if (index < ARRAY_SIZE(leds) && gpio_is_ready_dt(&leds[index])) {
		(void)gpio_pin_set_dt(&leds[index], on ? 1 : 0);
	}
}

static void pulse_off_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);

	if (dwork == &to_upstream_pulse_work) {
		led_set(2, false);
	} else if (dwork == &to_downstream_pulse_work) {
		led_set(3, false);
	} else if (dwork == &upstream_status_pulse_work) {
		led_set(0, false);
	} else {
		led_set(1, false);
	}
}

static void search_blink_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (upstream_ready) {
		return;
	}
	search_led_phase = !search_led_phase;
	led_set(0, search_led_phase);
	k_work_reschedule(&search_blink_work, K_MSEC(SEARCH_BLINK_MS));
}

static void button_pressed(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);

	for (size_t i = 0; i < ARRAY_SIZE(buttons); ++i) {
		if ((pins & BIT(buttons[i].pin)) != 0U) {
			atomic_set_bit(&button_pending, i);
		}
	}
	k_work_submit(&button_work);
}

static void button_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (atomic_test_and_clear_bit(&button_pending, 0)) {
		LOG_INF("BTN1: force upstream reconnect");
		upstream_force_reconnect();
	}
	if (atomic_test_and_clear_bit(&button_pending, 1)) {
		LOG_INF("BTN2: clear upstream bond and configuration");
		upstream_clear_bond_and_config();
	}
	if (atomic_test_and_clear_bit(&button_pending, 2)) {
		LOG_INF("BTN3: clear downstream bonds");
		downstream_clear_bonds();
	}
	if (atomic_test_and_clear_bit(&button_pending, 3)) {
		diagnostics_set_verbose(!diagnostics_verbose());
		LOG_INF("BTN4: verbose diagnostics %s", diagnostics_verbose() ? "on" : "off");
	}
}

int diagnostics_init(void)
{
	int err;

	atomic_set(&verbose_enabled, storage_config()->verbose);
	for (size_t i = 0; i < ARRAY_SIZE(leds); ++i) {
		if (!gpio_is_ready_dt(&leds[i])) {
			LOG_ERR("LED%u GPIO is not ready", (unsigned int)(i + 1));
			return -ENODEV;
		}
		err = gpio_pin_configure_dt(&leds[i], GPIO_OUTPUT_INACTIVE);
		if (err != 0) {
			return err;
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(buttons); ++i) {
		if (!gpio_is_ready_dt(&buttons[i])) {
			return -ENODEV;
		}
		err = gpio_pin_configure_dt(&buttons[i], GPIO_INPUT);
		if (err != 0) {
			return err;
		}
		err = gpio_pin_interrupt_configure_dt(&buttons[i], GPIO_INT_EDGE_TO_ACTIVE);
		if (err != 0) {
			return err;
		}
		gpio_init_callback(&button_callbacks[i], button_pressed, BIT(buttons[i].pin));
		err = gpio_add_callback(buttons[i].port, &button_callbacks[i]);
		if (err != 0) {
			return err;
		}
	}
	return 0;
}

void diagnostics_state_changed(enum relay_state state)
{
	if (state == RELAY_STATE_UPSTREAM_SCANNING || state == RELAY_STATE_UPSTREAM_RECONNECTING ||
	    state == RELAY_STATE_UPSTREAM_CONNECTING || state == RELAY_STATE_UPSTREAM_SECURING ||
	    state == RELAY_STATE_UPSTREAM_DISCOVERING || state == RELAY_STATE_UPSTREAM_SUBSCRIBING) {
		if (!upstream_ready && !IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)) {
			k_work_reschedule(&search_blink_work, K_NO_WAIT);
		}
		if (!upstream_ready && IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING) &&
		    (state == RELAY_STATE_UPSTREAM_SCANNING ||
		     state == RELAY_STATE_UPSTREAM_RECONNECTING)) {
			led_set(0, true);
			k_work_reschedule(&upstream_status_pulse_work, K_MSEC(STATUS_PULSE_MS));
		}
	}
}

void diagnostics_set_upstream_ready(bool ready)
{
	upstream_ready = ready;
	if (ready) {
		(void)k_work_cancel_delayable(&search_blink_work);
		led_set(0, true);
		if (IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)) {
			k_work_reschedule(&upstream_status_pulse_work, K_MSEC(STATUS_PULSE_MS));
		}
	} else {
		led_set(0, false);
		if (!IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)) {
			k_work_reschedule(&search_blink_work, K_NO_WAIT);
		}
	}
}

void diagnostics_set_downstream_connected(bool connected)
{
	led_set(1, connected);
	if (connected && IS_ENABLED(CONFIG_MESHTASTIC_RELAY_POWER_SAVING)) {
		k_work_reschedule(&downstream_status_pulse_work, K_MSEC(STATUS_PULSE_MS));
	}
}

void diagnostics_pulse_to_upstream(void)
{
	led_set(2, true);
	k_work_reschedule(&to_upstream_pulse_work, K_MSEC(TRAFFIC_PULSE_MS));
}

void diagnostics_pulse_to_downstream(void)
{
	led_set(3, true);
	k_work_reschedule(&to_downstream_pulse_work, K_MSEC(TRAFFIC_PULSE_MS));
}

void diagnostics_counter_inc(enum relay_counter counter)
{
	if (counter >= 0 && counter < RELAY_COUNTER_COUNT) {
		atomic_inc(&counters[counter]);
	}
}

atomic_val_t diagnostics_counter_get(enum relay_counter counter)
{
	return (counter >= 0 && counter < RELAY_COUNTER_COUNT) ? atomic_get(&counters[counter]) : 0;
}

void diagnostics_stats_reset(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(counters); ++i) {
		atomic_set(&counters[i], 0);
	}
}

void diagnostics_set_verbose(bool enabled)
{
	atomic_set(&verbose_enabled, enabled);
	(void)storage_set_verbose(enabled);
}

bool diagnostics_verbose(void)
{
	return atomic_get(&verbose_enabled) != 0;
}
