/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"
#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * What the bridge network may reach. Addresses in network byte order,
 * 0 = unknown.
 */
typedef struct {
    bool active;                /* false in setup mode: nothing is filtered */
    uint32_t dns_ip;            /* home router DNS offered to the bridge clients */
    bool has_target;
    uint8_t target_mac[6];
    uint32_t target_ip;
    bool pairing;               /* other devices may join the bridge network */
    uint16_t ports[BRIDGE_MAX_FORWARDS];
    uint8_t port_count;
} bridge_filter_state_t;

/*
 * Starts filtering the packets the bridge network sends to the bridge:
 *
 * - With a target and no pairing window, only frames from the target MAC
 *   are accepted.
 * - Packets to the bridge itself (192.168.44.1, broadcast, multicast) pass.
 * - Packets to private, link-local and other special ranges (the home
 *   network included) are dropped, except DNS queries to the home router DNS
 *   and the target's replies on the forwarded TCP ports.
 * - Everything else (the internet) passes and goes through the NAT.
 *
 * Call before the soft-AP starts.
 */
void bridge_filter_start(esp_netif_t *ap_netif);

/* Replaces the filter state (runs in the lwIP thread) */
void bridge_filter_update(const bridge_filter_state_t *state);

/* Packets dropped since boot */
void bridge_filter_get_counters(uint32_t *to_home, uint32_t *from_other);

#ifdef __cplusplus
}
#endif
