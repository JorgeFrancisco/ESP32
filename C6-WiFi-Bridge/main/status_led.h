/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Status LED (WS2812 on the ESP32-C6-DevKitC-1).
 *
 *   SETUP        blue, blinking     no configuration: open setup network active
 *   CONNECTING   yellow, blinking   joining the home router
 *   ONLINE       green, blinking    connected to the home router, heater module
 *                                   not connected to the bridge network
 *   BRIDGING     green, solid       connected, heater module connected
 *
 * Errors override the state: solid red for a few seconds after an invalid
 * setup form or a configuration erase.
 */
typedef enum {
    STATUS_LED_SETUP = 0,
    STATUS_LED_CONNECTING,
    STATUS_LED_ONLINE,
    STATUS_LED_BRIDGING,
} status_led_state_t;

void status_led_init(void);

void status_led_set_state(status_led_state_t state);

/* Shows solid red for STATUS_LED_ERROR_MS, then goes back to the current state */
void status_led_flash_error(void);

#ifdef __cplusplus
}
#endif
