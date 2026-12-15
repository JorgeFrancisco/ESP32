/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"
#include "bridge_config.h"
#include "esp_netif_ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t mac[6];
    char ip[16];                /* empty while the client has no DHCP lease */
    int8_t rssi;                /* average signal the bridge receives from it */
} wifi_bridge_client_t;

typedef struct {
    bool setup;                 /* open setup network, no home router configured */
    bool sta_connected;
    char sta_ip[16];
    int8_t rssi;
    uint8_t channel;
    bool has_target;
    uint8_t target_mac[6];
    bool target_online;
    char target_ip[16];
    uint32_t pairing_left_s;    /* 0 = only the target may use the bridge network */
    uint32_t blocked_to_home;   /* packets the filter dropped since boot */
    uint32_t blocked_from_other;
    uint8_t client_count;
    wifi_bridge_client_t clients[BRIDGE_AP_MAX_CLIENTS];
} wifi_bridge_status_t;

/*
 * Setup mode: open soft-AP only, for the configuration page.
 * Bridge mode: station on the home router plus a WPA2 soft-AP (802.11b/g/n,
 * 20 MHz) for the heater module, with NAT and the configured TCP ports of the
 * station address forwarded to the target device. The first device that gets
 * an address on the soft-AP becomes the target, unless one is saved.
 * The bridge network reaches only the internet and the home router DNS (see
 * bridge_filter.h); once a target is known, only it may join, except during
 * a pairing window.
 */
void wifi_bridge_start(const bridge_config_t *cfg, bool setup);

void wifi_bridge_get_status(wifi_bridge_status_t *status);

/* Forgets the target and disconnects the soft-AP clients, so the next device
 * that reconnects becomes the target */
void wifi_bridge_forget_target(void);

/* Lets other devices join the bridge network for BRIDGE_PAIRING_MINUTES;
 * when the window closes they are disconnected */
void wifi_bridge_open_pairing(void);

/* Bridge address on the home network and target address on the bridge
 * network, 0 when unknown */
void wifi_bridge_get_addresses(esp_ip4_addr_t *sta_ip, esp_ip4_addr_t *target_ip);

#ifdef __cplusplus
}
#endif
