/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include "bridge_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Configuration page on port BRIDGE_WEB_PORT, reachable from the soft-AP
 * (http://192.168.44.1:8080) and from the home network (station address).
 * Saving the form stores the configuration and restarts the bridge.
 */
void web_config_start(const bridge_config_t *cfg);

#ifdef __cplusplus
}
#endif
