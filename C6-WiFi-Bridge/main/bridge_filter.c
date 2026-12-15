/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "bridge_filter.h"

#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "lwip/def.h"
#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ethernet.h"
#include "lwip/prot/ip4.h"
#include "lwip_hooks/bridge_lwip_hooks.h"

static const char *TAG = "bridge_filter";

#define DNS_PORT        53
#define TCP_FLAG_ACK    0x10
#define LOG_INTERVAL_US (30 * 1000 * 1000LL)

/* Set before the soft-AP starts, read in the lwIP thread */
static struct netif *s_ap;
static uint32_t s_ap_ip;        /* host byte order */
static uint32_t s_ap_mask;

/* Written and read only in the lwIP thread */
static bridge_filter_state_t s_state;
static int64_t s_last_log_us;

/* Written in the lwIP thread, read anywhere (aligned 32-bit words) */
static volatile uint32_t s_blocked_to_home;
static volatile uint32_t s_blocked_from_other;

/* Destinations the bridge network must not reach: private networks (the
 * home network included), loopback, link-local, CGNAT and reserved ranges */
static bool is_internal(uint32_t a)
{
    return (a >> 24) == 0 ||
           (a >> 24) == 10 ||
           (a >> 24) == 127 ||
           (a & 0xFFC00000) == 0x64400000 ||    /* 100.64.0.0/10 */
           (a & 0xFFFF0000) == 0xA9FE0000 ||    /* 169.254.0.0/16 */
           (a & 0xFFF00000) == 0xAC100000 ||    /* 172.16.0.0/12 */
           (a & 0xFFFF0000) == 0xC0A80000 ||    /* 192.168.0.0/16 */
           a >= 0xF0000000;                     /* 240.0.0.0/4 */
}

/*
 * The Wi-Fi driver hands lwIP Ethernet frames, and ethernet_input only moves
 * the payload past the 14-byte header of the same pbuf: the header is still
 * right before the IP header here.
 */
static const uint8_t *src_mac(const struct pbuf *p)
{
    return (const uint8_t *)p->payload - SIZEOF_ETH_HDR + 6;
}

static bool is_forwarded_port(uint16_t port)
{
    for (uint8_t i = 0; i < s_state.port_count; i++) {
        if (s_state.ports[i] == port) {
            return true;
        }
    }

    return false;
}

static void log_drop(const char *why, const struct pbuf *p, uint32_t dest)
{
    int64_t now = esp_timer_get_time();

    if (s_last_log_us != 0 && now - s_last_log_us < LOG_INTERVAL_US) {
        return;
    }

    s_last_log_us = now;
    ESP_LOGW(TAG, "Dropped a packet from " MACSTR " to %lu.%lu.%lu.%lu (%s); "
             "%lu to the home network, %lu from other devices so far",
             MAC2STR(src_mac(p)),
             (unsigned long)(dest >> 24), (unsigned long)((dest >> 16) & 0xFF),
             (unsigned long)((dest >> 8) & 0xFF), (unsigned long)(dest & 0xFF), why,
             (unsigned long)s_blocked_to_home, (unsigned long)s_blocked_from_other);
}

int bridge_filter_ip4_input(struct pbuf *p, struct netif *inp)
{
    if (s_ap == NULL || inp != s_ap || !s_state.active || p->len < IP_HLEN) {
        /* Not from the bridge network, or too short: lwIP decides */
        return 0;
    }

    const struct ip_hdr *iph = (const struct ip_hdr *)p->payload;
    uint32_t dest = lwip_ntohl(iph->dest.addr);
    uint16_t hlen = IPH_HL_BYTES(iph);
    uint8_t proto = IPH_PROTO(iph);
    bool first_fragment = (lwip_ntohs(IPH_OFFSET(iph)) & IP_OFFMASK) == 0;
    const uint8_t *l4 = (const uint8_t *)p->payload + hlen;

    if (s_state.has_target && !s_state.pairing &&
        memcmp(src_mac(p), s_state.target_mac, 6) != 0) {
        s_blocked_from_other++;
        log_drop("not the target device", p, dest);
        goto drop;
    }

    /* The bridge itself: DHCP, mDNS, the bridge address */
    if (dest == s_ap_ip || dest == 0xFFFFFFFF ||
        dest == ((s_ap_ip & s_ap_mask) | ~s_ap_mask) ||
        (dest & 0xF0000000) == 0xE0000000) {
        return 0;
    }

    if (!is_internal(dest)) {
        return 0;               /* the internet, through the NAT */
    }

    if (first_fragment && hlen >= IP_HLEN) {
        /* DNS queries to the home router DNS */
        if (s_state.dns_ip != 0 && iph->dest.addr == s_state.dns_ip &&
            (proto == IP_PROTO_UDP || proto == IP_PROTO_TCP) && p->len >= hlen + 4 &&
            ((l4[2] << 8) | l4[3]) == DNS_PORT) {
            return 0;
        }

        /* Replies of the target on the forwarded ports: only segments with
         * ACK set, so it can answer the home network but never open a
         * connection to it */
        if (proto == IP_PROTO_TCP && s_state.target_ip != 0 &&
            iph->src.addr == s_state.target_ip && p->len >= hlen + 14 &&
            is_forwarded_port((l4[0] << 8) | l4[1]) && (l4[13] & TCP_FLAG_ACK) != 0) {
            return 0;
        }
    }

    s_blocked_to_home++;
    log_drop("home network", p, dest);

drop:
    pbuf_free(p);
    return 1;
}

void bridge_filter_start(esp_netif_t *ap_netif)
{
    esp_ip4_addr_t ip;
    esp_ip4_addr_t mask;

    esp_netif_str_to_ip4(BRIDGE_AP_IP, &ip);
    esp_netif_str_to_ip4(BRIDGE_AP_NETMASK, &mask);
    s_ap_ip = lwip_ntohl(ip.addr);
    s_ap_mask = lwip_ntohl(mask.addr);
    s_ap = esp_netif_get_netif_impl(ap_netif);
}

static esp_err_t update_tcpip(void *ctx)
{
    s_state = *(const bridge_filter_state_t *)ctx;
    return ESP_OK;
}

void bridge_filter_update(const bridge_filter_state_t *state)
{
    esp_netif_tcpip_exec(update_tcpip, (void *)state);
}

void bridge_filter_get_counters(uint32_t *to_home, uint32_t *from_other)
{
    *to_home = s_blocked_to_home;
    *from_other = s_blocked_from_other;
}
