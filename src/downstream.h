/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DOWNSTREAM_H_
#define DOWNSTREAM_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>

int downstream_init(void);
void downstream_set_upstream_ready(bool ready);
void downstream_notify_fromnum(uint32_t fromnum);
void downstream_wake_fromradio(void);
void downstream_clear_bonds(void);
bool downstream_is_connected(void);
bool downstream_is_conn(const struct bt_conn *conn);
uint16_t downstream_mtu(void);

#endif /* DOWNSTREAM_H_ */
