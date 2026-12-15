/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "wifi_bridge.h"

#include <stdio.h>
#include <string.h>

#include "bridge_filter.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/ip.h"
#include "lwip/lwip_napt.h"
#include "status_led.h"

static const char *TAG = "wifi_bridge";

#define DHCPS_OFFER_DNS 0x02

static bridge_config_t s_cfg;
static bool s_setup;
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static esp_timer_handle_t s_reconnect_timer;
static esp_timer_handle_t s_pairing_timer;
static uint32_t s_reconnect_ms = BRIDGE_RECONNECT_MIN_MS;
static SemaphoreHandle_t s_lock;

/* Guarded by s_lock */
static bool s_sta_connected;
static esp_ip4_addr_t s_sta_ip;
static bool s_napt_enabled;
static esp_ip4_addr_t s_target_ip;
static bool s_target_online;
static esp_ip4_addr_t s_dns_ip;
static int64_t s_pairing_until_us;  /* 0 = only the target may join */

static bool mac_equal(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, 6) == 0;
}

static void update_led(void)
{
    if (s_setup) {
        status_led_set_state(STATUS_LED_SETUP);
    } else if (!s_sta_connected) {
        status_led_set_state(STATUS_LED_CONNECTING);
    } else {
        status_led_set_state(s_target_online ? STATUS_LED_BRIDGING : STATUS_LED_ONLINE);
    }
}

typedef struct {
    uint16_t ports[BRIDGE_MAX_FORWARDS];
    uint8_t count;
    uint32_t sta_ip;            /* network byte order, 0 = remove only */
    uint32_t target_ip;
} forward_job_t;

/* Runs in the lwIP thread: the NAPT tables are not thread safe */
static esp_err_t apply_forwards_tcpip(void *ctx)
{
    const forward_job_t *job = ctx;

    for (uint8_t i = 0; i < job->count; i++) {
        /* ip_portmap_add updates an existing entry but may then add a
         * duplicate one, so always remove first */
        ip_portmap_remove(IP_PROTO_TCP, job->ports[i]);

        if (job->sta_ip != 0 && job->target_ip != 0) {
            ip_portmap_add(IP_PROTO_TCP, job->sta_ip, job->ports[i], job->target_ip, job->ports[i]);
        }
    }

    return ESP_OK;
}

/* Hands the current target, DNS server, ports and pairing state to the
 * bridge network filter */
static void sync_filter(void)
{
    bridge_filter_state_t st = { 0 };

    if (s_setup) {
        return;                 /* the filter stays inactive */
    }

    /* Hold the lock until the lwIP thread has the copy, so two updates from
     * different tasks cannot land in the wrong order */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    st.active = true;
    st.dns_ip = s_dns_ip.addr;
    st.has_target = s_cfg.has_target;
    memcpy(st.target_mac, s_cfg.target_mac, sizeof(st.target_mac));
    st.target_ip = s_cfg.has_target ? s_target_ip.addr : 0;
    st.pairing = s_pairing_until_us != 0;
    memcpy(st.ports, s_cfg.ports, sizeof(st.ports));
    st.port_count = s_cfg.port_count;
    bridge_filter_update(&st);
    xSemaphoreGive(s_lock);
}

/* Points the forwarded ports at the current station and target addresses */
static void apply_forwards(void)
{
    forward_job_t job = { 0 };
    bool napt;

    sync_filter();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    napt = s_napt_enabled;
    memcpy(job.ports, s_cfg.ports, sizeof(job.ports));
    job.count = s_cfg.port_count;
    job.sta_ip = s_sta_connected ? s_sta_ip.addr : 0;
    job.target_ip = s_cfg.has_target ? s_target_ip.addr : 0;
    xSemaphoreGive(s_lock);

    if (!napt || job.count == 0) {
        return;
    }

    esp_netif_tcpip_exec(apply_forwards_tcpip, &job);

    if (job.sta_ip != 0 && job.target_ip != 0) {
        esp_ip4_addr_t sta = { .addr = job.sta_ip };
        esp_ip4_addr_t target = { .addr = job.target_ip };
        char ports[64];

        bridge_config_format_ports(&s_cfg, ports, sizeof(ports));
        ESP_LOGI(TAG, "Forwarding TCP %s of " IPSTR " to " IPSTR,
                 ports, IP2STR(&sta), IP2STR(&target));
    }
}

/* The soft-AP clients use the DNS server of the home router */
static void offer_upstream_dns(void)
{
    esp_netif_dns_info_t dns;
    uint8_t offer = DHCPS_OFFER_DNS;

    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns) != ESP_OK ||
        dns.ip.u_addr.ip4.addr == 0) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_dns_ip = dns.ip.u_addr.ip4;
    xSemaphoreGive(s_lock);

    esp_netif_dhcps_stop(s_ap_netif);
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                           &offer, sizeof(offer));
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    esp_netif_dhcps_start(s_ap_netif);
}

/* Disconnects every bridge client except the target */
static void disconnect_others(const uint8_t *target_mac)
{
    wifi_sta_list_t list = { 0 };

    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return;
    }

    for (int i = 0; i < list.num; i++) {
        uint16_t aid = 0;

        if (mac_equal(list.sta[i].mac, target_mac) ||
            esp_wifi_ap_get_sta_aid(list.sta[i].mac, &aid) != ESP_OK) {
            continue;
        }

        ESP_LOGW(TAG, "Pairing window closed, disconnecting " MACSTR, MAC2STR(list.sta[i].mac));
        esp_wifi_deauth_sta(aid);
    }
}

static void pairing_closed_cb(void *arg)
{
    uint8_t target[6];
    bool has_target;

    (void)arg;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pairing_until_us = 0;
    has_target = s_cfg.has_target;
    memcpy(target, s_cfg.target_mac, sizeof(target));
    xSemaphoreGive(s_lock);

    ESP_LOGW(TAG, "Pairing window closed: only the target may use the bridge network");
    sync_filter();

    if (has_target) {
        disconnect_others(target);
    }
}

void wifi_bridge_open_pairing(void)
{
    const int64_t duration_us = (int64_t)BRIDGE_PAIRING_MINUTES * 60 * 1000 * 1000;

    if (s_setup) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pairing_until_us = esp_timer_get_time() + duration_us;
    xSemaphoreGive(s_lock);

    esp_timer_stop(s_pairing_timer);
    esp_timer_start_once(s_pairing_timer, duration_us);
    sync_filter();

    ESP_LOGW(TAG, "Bridge network open to other devices for %d minutes", BRIDGE_PAIRING_MINUTES);
}

static void reconnect_cb(void *arg)
{
    (void)arg;
    esp_wifi_connect();
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;

    switch (id) {
    case WIFI_EVENT_AP_START:
        if (!s_setup) {
            esp_err_t err = esp_netif_napt_enable(s_ap_netif);

            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to enable NAT: %s", esp_err_to_name(err));
            }

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_napt_enabled = err == ESP_OK;
            xSemaphoreGive(s_lock);
            apply_forwards();
        }
        break;

    case WIFI_EVENT_STA_START:
        esp_wifi_connect();
        break;

    case WIFI_EVENT_STA_CONNECTED:
        ESP_LOGI(TAG, "Connected to \"%s\", waiting for an address", s_cfg.up_ssid);
        break;

    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *ev = data;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool was_connected = s_sta_connected;
        s_sta_connected = false;
        xSemaphoreGive(s_lock);

        if (was_connected || s_reconnect_ms == BRIDGE_RECONNECT_MIN_MS) {
            ESP_LOGW(TAG, "Disconnected from \"%s\" (reason %d), retrying",
                     s_cfg.up_ssid, ev->reason);
        }

        update_led();
        esp_timer_start_once(s_reconnect_timer, (uint64_t)s_reconnect_ms * 1000);
        s_reconnect_ms = s_reconnect_ms * 2 > BRIDGE_RECONNECT_MAX_MS ?
                         BRIDGE_RECONNECT_MAX_MS : s_reconnect_ms * 2;
        break;
    }

    case WIFI_EVENT_AP_STACONNECTED: {
        const wifi_event_ap_staconnected_t *ev = data;

        bool allowed;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        allowed = s_setup || !s_cfg.has_target || s_pairing_until_us != 0 ||
                  mac_equal(ev->mac, s_cfg.target_mac);
        if (s_cfg.has_target && mac_equal(ev->mac, s_cfg.target_mac)) {
            s_target_online = true;
        }
        xSemaphoreGive(s_lock);

        if (!allowed) {
            /* The packet filter already ignores it; this also drops the
             * association */
            ESP_LOGW(TAG, "Client " MACSTR " refused: not the target and no pairing window",
                     MAC2STR(ev->mac));
            esp_wifi_deauth_sta(ev->aid);
            break;
        }

        ESP_LOGI(TAG, "Client " MACSTR " joined the bridge network", MAC2STR(ev->mac));

        update_led();
        break;
    }

    case WIFI_EVENT_AP_STADISCONNECTED: {
        const wifi_event_ap_stadisconnected_t *ev = data;

        ESP_LOGW(TAG, "Client " MACSTR " left the bridge network (reason %d)",
                 MAC2STR(ev->mac), ev->reason);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_cfg.has_target && mac_equal(ev->mac, s_cfg.target_mac)) {
            s_target_online = false;
        }
        xSemaphoreGive(s_lock);

        update_led();
        break;
    }

    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;

    switch (id) {
    case IP_EVENT_STA_GOT_IP: {
        const ip_event_got_ip_t *ev = data;

        ESP_LOGI(TAG, "Home network address " IPSTR, IP2STR(&ev->ip_info.ip));

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_sta_connected = true;
        s_sta_ip = ev->ip_info.ip;
        xSemaphoreGive(s_lock);

        s_reconnect_ms = BRIDGE_RECONNECT_MIN_MS;
        offer_upstream_dns();
        apply_forwards();
        update_led();
        break;
    }

    case IP_EVENT_STA_LOST_IP:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_sta_ip.addr = 0;
        xSemaphoreGive(s_lock);
        apply_forwards();
        break;

    case IP_EVENT_AP_STAIPASSIGNED: {
        const ip_event_ap_staipassigned_t *ev = data;
        bool learned = false;
        bool is_target;

        ESP_LOGI(TAG, "Client " MACSTR " got " IPSTR, MAC2STR(ev->mac), IP2STR(&ev->ip));

        if (s_setup) {
            break;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        /* Phones join with a random (locally administered) MAC: never learn
         * them, so the phone used for pairing does not become the target */
        if (!s_cfg.has_target && (ev->mac[0] & 0x02) == 0) {
            memcpy(s_cfg.target_mac, ev->mac, sizeof(s_cfg.target_mac));
            s_cfg.has_target = true;
            learned = true;
        }

        is_target = mac_equal(ev->mac, s_cfg.target_mac);
        if (is_target) {
            s_target_ip = ev->ip;
            s_target_online = true;
        }
        xSemaphoreGive(s_lock);

        if (learned) {
            ESP_LOGI(TAG, "Client " MACSTR " is now the forwarding target", MAC2STR(ev->mac));
            if (bridge_config_save_target(ev->mac) != ESP_OK) {
                ESP_LOGW(TAG, "Failed to save the forwarding target");
            }
            /* A phone may still be finishing the pairing on the bridge network */
            wifi_bridge_open_pairing();
        }

        if (is_target) {
            apply_forwards();
            update_led();
        }
        break;
    }

    default:
        break;
    }
}

static void configure_ap_netif(void)
{
    esp_netif_ip_info_t ip = { 0 };
    uint32_t lease = BRIDGE_AP_LEASE_MINUTES;

    esp_netif_str_to_ip4(BRIDGE_AP_IP, &ip.ip);
    esp_netif_str_to_ip4(BRIDGE_AP_IP, &ip.gw);
    esp_netif_str_to_ip4(BRIDGE_AP_NETMASK, &ip.netmask);

    ESP_ERROR_CHECK(esp_netif_dhcps_stop(s_ap_netif));
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_ap_netif, &ip));
    ESP_ERROR_CHECK(esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                                           ESP_NETIF_IP_ADDRESS_LEASE_TIME,
                                           &lease, sizeof(lease)));
    ESP_ERROR_CHECK(esp_netif_dhcps_start(s_ap_netif));
}

void wifi_bridge_start(const bridge_config_t *cfg, bool setup)
{
    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_cb,
        .name     = "sta_reconnect",
    };
    const esp_timer_create_args_t pairing_args = {
        .callback = pairing_closed_cb,
        .name     = "pairing",
    };
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    wifi_config_t ap = { 0 };

    s_cfg = *cfg;
    s_setup = setup;
    s_lock = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_ap_netif = esp_netif_create_default_wifi_ap();
    configure_ap_netif();

    if (!setup) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        esp_netif_set_hostname(s_sta_netif, "c6-wifi-bridge");
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));
        ESP_ERROR_CHECK(esp_timer_create(&pairing_args, &s_pairing_timer));
        bridge_filter_start(s_ap_netif);
    }

    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(setup ? WIFI_MODE_AP : WIFI_MODE_APSTA));

    ap.ap.channel = 1;          /* follows the home router channel once connected */
    ap.ap.max_connection = BRIDGE_AP_MAX_CLIENTS;

    if (setup) {
        uint8_t mac[6] = { 0 };

        esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s%02X%02X",
                 BRIDGE_SETUP_SSID_PREFIX, mac[4], mac[5]);
        ap.ap.authmode = WIFI_AUTH_OPEN;
    } else {
        wifi_config_t sta = { 0 };

        strlcpy((char *)ap.ap.ssid, cfg->ap_ssid, sizeof(ap.ap.ssid));
        strlcpy((char *)ap.ap.password, cfg->ap_pass, sizeof(ap.ap.password));
        /* Plain WPA2-PSK with AES and optional PMF: what an ESP8266 handles */
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        ap.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
        ap.ap.pmf_cfg.required = false;

        strlcpy((char *)sta.sta.ssid, cfg->up_ssid, sizeof(sta.sta.ssid));
        strlcpy((char *)sta.sta.password, cfg->up_pass, sizeof(sta.sta.password));
        sta.sta.threshold.authmode = cfg->up_pass[0] != '\0' ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        sta.sta.pmf_cfg.capable = true;
        sta.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        /* Pick the strongest node of a mesh network, not the first one found */
        sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    }

    ap.ap.ssid_len = strlen((const char *)ap.ap.ssid);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));

    /* No 802.11ax and no 40 MHz on the soft-AP: older chips fail to join them */
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_protocol(WIFI_IF_AP,
                                  WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20));

    ESP_ERROR_CHECK(esp_wifi_start());

    /* Forwarding latency matters more than power: keep the radio awake */
    esp_wifi_set_ps(WIFI_PS_NONE);

    ESP_LOGI(TAG, "%s network \"%s\" started (%s)",
             setup ? "Setup" : "Bridge", (const char *)ap.ap.ssid, BRIDGE_AP_IP);
    update_led();
}

void wifi_bridge_get_status(wifi_bridge_status_t *status)
{
    wifi_sta_list_t list = { 0 };
    esp_netif_pair_mac_ip_t pairs[BRIDGE_AP_MAX_CLIENTS] = { 0 };
    wifi_ap_record_t ap_info;
    uint8_t primary = 0;
    wifi_second_chan_t second;

    memset(status, 0, sizeof(*status));
    status->setup = s_setup;
    bridge_filter_get_counters(&status->blocked_to_home, &status->blocked_from_other);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    status->sta_connected = s_sta_connected;
    if (s_sta_connected) {
        snprintf(status->sta_ip, sizeof(status->sta_ip), IPSTR, IP2STR(&s_sta_ip));
    }
    status->has_target = s_cfg.has_target;
    memcpy(status->target_mac, s_cfg.target_mac, sizeof(status->target_mac));
    status->target_online = s_target_online;
    if (s_pairing_until_us != 0) {
        int64_t left = (s_pairing_until_us - esp_timer_get_time()) / 1000000;

        status->pairing_left_s = left > 0 ? (uint32_t)left : 1;
    }
    if (s_cfg.has_target && s_target_ip.addr != 0) {
        snprintf(status->target_ip, sizeof(status->target_ip), IPSTR, IP2STR(&s_target_ip));
    }
    xSemaphoreGive(s_lock);

    if (status->sta_connected && esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        status->rssi = ap_info.rssi;
    }

    if (esp_wifi_get_channel(&primary, &second) == ESP_OK) {
        status->channel = primary;
    }

    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return;
    }

    for (int i = 0; i < list.num && i < BRIDGE_AP_MAX_CLIENTS; i++) {
        memcpy(pairs[i].mac, list.sta[i].mac, sizeof(pairs[i].mac));
        status->client_count++;
    }

    esp_netif_dhcps_get_clients_by_mac(s_ap_netif, status->client_count, pairs);

    for (uint8_t i = 0; i < status->client_count; i++) {
        memcpy(status->clients[i].mac, pairs[i].mac, sizeof(status->clients[i].mac));
        status->clients[i].rssi = list.sta[i].rssi;
        if (pairs[i].ip.addr != 0) {
            snprintf(status->clients[i].ip, sizeof(status->clients[i].ip), IPSTR, IP2STR(&pairs[i].ip));
        }
    }
}

void wifi_bridge_forget_target(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg.has_target = false;
    s_target_ip.addr = 0;
    s_target_online = false;
    xSemaphoreGive(s_lock);

    if (bridge_config_save_target(NULL) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to forget the forwarding target");
    }

    ESP_LOGW(TAG, "Forwarding target forgotten, disconnecting the bridge clients");
    apply_forwards();
    update_led();

    /* AID 0 disconnects every client; the first to get an address again is learned */
    esp_wifi_deauth_sta(0);
}

void wifi_bridge_get_addresses(esp_ip4_addr_t *sta_ip, esp_ip4_addr_t *target_ip)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    sta_ip->addr = s_sta_connected ? s_sta_ip.addr : 0;
    target_ip->addr = s_cfg.has_target ? s_target_ip.addr : 0;
    xSemaphoreGive(s_lock);
}
