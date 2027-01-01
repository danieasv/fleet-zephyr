/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The network part of the sample: net_lte.c on nRF91 boards, net_wifi.c on
 * Wi-Fi boards (CMakeLists.txt picks one).
 */
#ifndef NET_H_
#define NET_H_

#include <fleet/fleet.h>

/* Before fleet_init(). */
int net_init(void);
/* After fleet_init(): brings the link up and waits for it. */
int net_connect(void);
/* Adds the link's signal and, where known, the battery voltage. */
void net_add_info(struct fleet_map *m);

#endif /* NET_H_ */
