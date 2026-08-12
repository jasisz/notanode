/* SPDX-License-Identifier: Apache-2.0 */
#include "storage.h"

#include <errno.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

LOG_MODULE_REGISTER(relay_storage, LOG_LEVEL_INF);

#define RELAY_CONFIG_VERSION 1U

struct persisted_config {
	uint8_t version;
	uint8_t target_valid;
	bt_addr_le_t target;
	char target_name[RELAY_TARGET_NAME_MAX];
	uint8_t upstream_pin_valid;
	uint32_t upstream_pin;
	uint8_t verbose;
};

static struct relay_config config = {
	.target_name = CONFIG_MESHTASTIC_RELAY_FACTORY_TARGET_NAME,
	.upstream_pin_valid = CONFIG_MESHTASTIC_RELAY_FACTORY_UPSTREAM_PIN <= 999999,
	.upstream_pin = CONFIG_MESHTASTIC_RELAY_FACTORY_UPSTREAM_PIN <= 999999 ?
		CONFIG_MESHTASTIC_RELAY_FACTORY_UPSTREAM_PIN : 0,
	.verbose = IS_ENABLED(CONFIG_MESHTASTIC_RELAY_VERBOSE_DEFAULT),
};

static int config_save(void)
{
	const struct persisted_config persisted = {
		.version = RELAY_CONFIG_VERSION,
		.target_valid = config.target_valid,
		.target = config.target,
		.upstream_pin_valid = config.upstream_pin_valid,
		.upstream_pin = config.upstream_pin,
		.verbose = config.verbose,
	};
	struct persisted_config copy = persisted;

	strncpy(copy.target_name, config.target_name, sizeof(copy.target_name) - 1);
	return settings_save_one("relay/config", &copy, sizeof(copy));
}

static int relay_settings_set(const char *name, size_t len, settings_read_cb read_cb,
			      void *cb_arg)
{
	struct persisted_config persisted;
	const char *next;
	int rc;

	if (!settings_name_steq(name, "config", &next) || (next != NULL && *next != '\0')) {
		return -ENOENT;
	}
	if (len != sizeof(persisted)) {
		LOG_WRN("ignoring stored config with unexpected size %u", (unsigned int)len);
		return -EINVAL;
	}

	rc = read_cb(cb_arg, &persisted, sizeof(persisted));
	if (rc < 0) {
		return rc;
	}
	if (rc != sizeof(persisted) || persisted.version != RELAY_CONFIG_VERSION) {
		LOG_WRN("ignoring unsupported stored config");
		return -EINVAL;
	}

	config.target_valid = persisted.target_valid != 0U;
	config.target = persisted.target;
	memcpy(config.target_name, persisted.target_name, sizeof(config.target_name));
	config.target_name[sizeof(config.target_name) - 1] = '\0';
	config.upstream_pin_valid = persisted.upstream_pin_valid != 0U;
	config.upstream_pin = persisted.upstream_pin;
	config.verbose = persisted.verbose != 0U;
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(relay, "relay", NULL, relay_settings_set, NULL, NULL);

int storage_init(void)
{
	return 0;
}

const struct relay_config *storage_config(void)
{
	return &config;
}

int storage_set_target(const bt_addr_le_t *target)
{
	if (target == NULL) {
		return -EINVAL;
	}
	config.target = *target;
	config.target_valid = true;
	return config_save();
}

int storage_set_target_name(const char *name)
{
	if (name == NULL || strlen(name) >= sizeof(config.target_name)) {
		return -EINVAL;
	}
	strcpy(config.target_name, name);
	return config_save();
}

int storage_set_upstream_pin(uint32_t pin, bool valid)
{
	if (valid && pin > 999999U) {
		return -ERANGE;
	}
	config.upstream_pin = pin;
	config.upstream_pin_valid = valid;
	return config_save();
}

int storage_set_verbose(bool enabled)
{
	config.verbose = enabled;
	return config_save();
}

int storage_clear_upstream_config(void)
{
	config.target_valid = false;
	memset(&config.target, 0, sizeof(config.target));
	memset(config.target_name, 0, sizeof(config.target_name));
	config.upstream_pin_valid = false;
	config.upstream_pin = 0U;
	return config_save();
}
