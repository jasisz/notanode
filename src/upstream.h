/* SPDX-License-Identifier: Apache-2.0 */
#ifndef UPSTREAM_H_
#define UPSTREAM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>

typedef void (*upstream_ready_cb_t)(bool ready);
typedef void (*upstream_write_done_cb_t)(int err);
typedef void (*upstream_read_done_cb_t)(int err, const uint8_t *data, size_t len);

int upstream_init(upstream_ready_cb_t ready_cb);
int upstream_start(void);
void upstream_force_reconnect(void);
void upstream_clear_bond_and_config(void);
bool upstream_is_ready(void);
bool upstream_is_conn(const struct bt_conn *conn);
uint16_t upstream_mtu(void);
int8_t upstream_last_rssi(void);
int upstream_write_to_radio(const uint8_t *data, size_t len, upstream_write_done_cb_t cb);
int upstream_read_from_radio(upstream_read_done_cb_t cb);
void upstream_cancel_pending_io(void);

#endif /* UPSTREAM_H_ */
