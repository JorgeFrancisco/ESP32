/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

/* Status LED: addressable RGB LED (WS2812) of the ESP32-C6-DevKitC-1 */
#define STATUS_LED_GPIO                         8
#define STATUS_LED_BRIGHTNESS                   32      /* 0-255 */
#define STATUS_LED_BLINK_MS                     300
#define STATUS_LED_ERROR_MS                     3000    /* solid red after an error */

/* BOOT button of the DevKitC-1 (GPIO9, active low) */
#define RESET_BUTTON_GPIO                       9
#define RESET_BUTTON_HOLD_MS                    10000   /* hold to erase the configuration */

/*
 * Soft-AP subnet for the heater module. Kept away from the usual home router
 * ranges (192.168.0.x, 192.168.1.x, 192.168.68.x of the Deco) to avoid
 * overlapping with the station network.
 */
#define BRIDGE_AP_IP                            "192.168.44.1"
#define BRIDGE_AP_NETMASK                       "255.255.255.0"
#define BRIDGE_AP_MAX_CLIENTS                   4
/* Short DHCP leases, so the module picks up the DNS server soon after the
 * station connects (the DNS offered comes from the home router) */
#define BRIDGE_AP_LEASE_MINUTES                 10

/* Name of the open setup network, followed by the last 2 bytes of the MAC */
#define BRIDGE_SETUP_SSID_PREFIX                "C6-Bridge-Setup-"
/* Default name of the bridge network, followed by the last 2 bytes of the MAC */
#define BRIDGE_AP_SSID_PREFIX                   "C6-Bridge-"

/* Configuration page, on the soft-AP and on the home network */
#define BRIDGE_WEB_PORT                         8080

/* TCP ports of the bridge (station address) forwarded to the heater module */
#define BRIDGE_MAX_FORWARDS                     4
#define BRIDGE_DEFAULT_FORWARDS                 "80"

/* Minutes other devices (a phone, to pair the heater module with its app)
 * may join the bridge network once a target is known */
#define BRIDGE_PAIRING_MINUTES                  5

/* Station reconnect backoff */
#define BRIDGE_RECONNECT_MIN_MS                 1000
#define BRIDGE_RECONNECT_MAX_MS                 30000
