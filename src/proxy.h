/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELAY_PROXY_H_
#define RELAY_PROXY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>

int proxy_init(void);
void proxy_set_upstream_ready(bool ready);
void proxy_set_downstream_connected(bool connected);
int proxy_submit_to_radio(const void *data, size_t len);
ssize_t proxy_read_from_radio(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      void *buf, uint16_t len, uint16_t offset);
void proxy_upstream_fromnum(const uint8_t *data, uint16_t len);
unsigned int proxy_to_radio_depth(void);
unsigned int proxy_from_radio_depth(void);

#endif /* RELAY_PROXY_H_ */
