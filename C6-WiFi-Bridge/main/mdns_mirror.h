/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include <stddef.h>

#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mDNS on the home network only: the bridge answers as c6-wifi-bridge.local,
 * and the services the forwarding target announces on the bridge network
 * (hostname, instance, port and TXT) are announced again on the home
 * network with the bridge address, so apps that discover the device by mDNS
 * find it there.
 *
 * mDNS runs on the bridge network only for a few seconds while the target's
 * announcements are queried, so its hostname never conflicts with the copy.
 */
void mdns_mirror_start(esp_netif_t *sta_netif, esp_netif_t *ap_netif);

/* The forwarding target got a new address (or was forgotten): query it again */
void mdns_mirror_target_changed(void);

/* The bridge got a new address on the home network */
void mdns_mirror_sta_changed(void);

/* One line describing what is mirrored, for the status page */
void mdns_mirror_describe(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
