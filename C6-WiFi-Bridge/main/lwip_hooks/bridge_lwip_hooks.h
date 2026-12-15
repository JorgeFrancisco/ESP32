/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/*
 * lwIP hooks of the bridge, included by every lwIP source file through
 * ESP_IDF_LWIP_HOOK_FILENAME (see the project CMakeLists.txt). Keep this
 * header free of application includes.
 */

#pragma once

struct pbuf;
struct netif;

/* Filters the packets received on the bridge network (bridge_filter.c).
 * Returns non-zero when the packet was dropped (and freed). */
int bridge_filter_ip4_input(struct pbuf *p, struct netif *inp);

#define LWIP_HOOK_IP4_INPUT bridge_filter_ip4_input
