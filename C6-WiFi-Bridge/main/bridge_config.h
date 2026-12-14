/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bridge configuration, stored in the NVS namespace "bridge" */
typedef struct {
    char up_ssid[33];           /* home router network; empty = setup mode */
    char up_pass[65];
    char ap_ssid[33];           /* bridge network for the heater module */
    char ap_pass[65];           /* WPA2, 8 to 63 characters */
    uint16_t ports[BRIDGE_MAX_FORWARDS];
    uint8_t port_count;
    bool has_target;            /* MAC of the device that receives the forwarded ports */
    uint8_t target_mac[6];
} bridge_config_t;

/* Loads the configuration; missing values get their defaults */
esp_err_t bridge_config_load(bridge_config_t *cfg);

/* Saves the network settings and the forwarded ports (not the target MAC) */
esp_err_t bridge_config_save(const bridge_config_t *cfg);

/* Saves (mac != NULL) or forgets (mac == NULL) the forwarding target */
esp_err_t bridge_config_save_target(const uint8_t *mac);

/* Erases the whole configuration (back to setup mode) */
esp_err_t bridge_config_erase(void);

/*
 * Parses a list of TCP ports such as "80, 8081" into cfg->ports.
 * Returns false (cfg unchanged) for an invalid or too long list, or one that
 * contains the configuration page port.
 */
bool bridge_config_parse_ports(const char *text, bridge_config_t *cfg);

/* Writes the ports as "80, 8081" */
void bridge_config_format_ports(const bridge_config_t *cfg, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
