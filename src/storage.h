/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELAY_STORAGE_H_
#define RELAY_STORAGE_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/addr.h>

#define RELAY_TARGET_NAME_MAX 32

struct relay_config {
	bool target_valid;
	bt_addr_le_t target;
	char target_name[RELAY_TARGET_NAME_MAX];
	bool upstream_pin_valid;
	uint32_t upstream_pin;
	bool verbose;
};

int storage_init(void);
const struct relay_config *storage_config(void);
int storage_set_target(const bt_addr_le_t *target);
int storage_set_target_name(const char *name);
int storage_set_upstream_pin(uint32_t pin, bool valid);
int storage_set_verbose(bool enabled);
int storage_clear_upstream_config(void);

#endif /* RELAY_STORAGE_H_ */
