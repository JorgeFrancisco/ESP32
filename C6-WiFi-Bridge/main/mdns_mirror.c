/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "mdns_mirror.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "wifi_bridge.h"

static const char *TAG = "mdns_mirror";

#define BRIDGE_HOSTNAME      "c6-wifi-bridge"
#define MAX_SERVICES         4
#define MAX_TXT              8
#define QUERY_TIMEOUT_MS     3000
#define RETRY_MS             60000

#define EV_TARGET_CHANGED    BIT0
#define EV_STA_CHANGED       BIT1

/* Service types the heater module may announce; mDNS has no "list all" query */
static const struct {
    const char *type;
    const char *proto;
} QUERY_TYPES[] = {
    { "_arduino", "_tcp" },
    { "_http",    "_tcp" },
    { "_rinnai",  "_tcp" },
};

typedef struct {
    char instance[64];
    char type[24];
    char proto[8];
    uint16_t port;
    uint8_t txt_count;
    char txt_key[MAX_TXT][24];
    char txt_value[MAX_TXT][48];
} mirrored_service_t;

typedef struct {
    char hostname[64];              /* empty: nothing mirrored */
    uint8_t count;
    mirrored_service_t services[MAX_SERVICES];
} mirror_t;

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_lock;
static mirror_t s_mirror;           /* what is announced now, guarded by s_lock */
static uint32_t s_published_ip;     /* home network address it is announced with */

static void ip_list(mdns_ip_addr_t *addr, uint32_t ip)
{
    memset(addr, 0, sizeof(*addr));
    addr->addr.type = ESP_IPADDR_TYPE_V4;
    addr->addr.u_addr.ip4.addr = ip;
}

static void unpublish(void)
{
    if (s_mirror.hostname[0] == '\0') {
        return;
    }

    for (uint8_t i = 0; i < s_mirror.count; i++) {
        const mirrored_service_t *svc = &s_mirror.services[i];

        mdns_service_remove_for_host(svc->instance, svc->type, svc->proto, s_mirror.hostname);
    }

    mdns_delegate_hostname_remove(s_mirror.hostname);
    ESP_LOGI(TAG, "Stopped announcing %s.local", s_mirror.hostname);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_mirror, 0, sizeof(s_mirror));
    xSemaphoreGive(s_lock);
}

static void publish(const mirror_t *mirror, uint32_t sta_ip)
{
    mdns_ip_addr_t addr;

    ip_list(&addr, sta_ip);

    if (mdns_delegate_hostname_add(mirror->hostname, &addr) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to announce %s.local", mirror->hostname);
        return;
    }

    for (uint8_t i = 0; i < mirror->count; i++) {
        const mirrored_service_t *svc = &mirror->services[i];
        mdns_txt_item_t txt[MAX_TXT];

        for (uint8_t t = 0; t < svc->txt_count; t++) {
            txt[t].key = svc->txt_key[t];
            txt[t].value = svc->txt_value[t];
        }

        if (mdns_service_add_for_host(svc->instance, svc->type, svc->proto, mirror->hostname,
                                      svc->port, txt, svc->txt_count) != ESP_OK) {
            ESP_LOGW(TAG, "Failed to announce %s.%s.%s", svc->instance, svc->type, svc->proto);
        }
    }

    esp_ip4_addr_t ip = { .addr = sta_ip };
    ESP_LOGI(TAG, "Announcing %s.local (%u service%s) at " IPSTR " on the home network",
             mirror->hostname, mirror->count, mirror->count == 1 ? "" : "s", IP2STR(&ip));

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mirror = *mirror;
    xSemaphoreGive(s_lock);
    s_published_ip = sta_ip;
}

static bool result_is_target(const mdns_result_t *r, uint32_t target_ip)
{
    if (r->addr == NULL) {
        return true;    /* address not in the answer: the bridge network has one device */
    }

    for (const mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
        if (a->addr.type == ESP_IPADDR_TYPE_V4 && a->addr.u_addr.ip4.addr == target_ip) {
            return true;
        }
    }

    return false;
}

/* Asks the bridge network what the target announces; true when something was found */
static bool query_target(uint32_t target_ip, mirror_t *found)
{
    memset(found, 0, sizeof(*found));

    /* Disabling a registered netif makes mDNS forget it: register it again
     * (ESP_ERR_INVALID_STATE means it is still registered) */
    esp_err_t err = mdns_register_netif(s_ap_netif);

    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Failed to register the bridge network for mDNS: %s", esp_err_to_name(err));
        return false;
    }

    if (mdns_netif_action(s_ap_netif, MDNS_EVENT_ENABLE_IP4) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to enable mDNS on the bridge network");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2000));

    for (size_t q = 0; q < sizeof(QUERY_TYPES) / sizeof(QUERY_TYPES[0]); q++) {
        mdns_result_t *results = NULL;

        if (mdns_query_ptr(QUERY_TYPES[q].type, QUERY_TYPES[q].proto, QUERY_TIMEOUT_MS, 8, &results) != ESP_OK) {
            continue;
        }

        for (mdns_result_t *r = results; r != NULL && found->count < MAX_SERVICES; r = r->next) {
            ESP_LOGI(TAG, "%s.%s answer from %s: %s on %s port %u (%s)",
                     QUERY_TYPES[q].type, QUERY_TYPES[q].proto,
                     r->esp_netif == s_ap_netif ? "bridge network" : "home network",
                     r->instance_name ? r->instance_name : "?", r->hostname ? r->hostname : "?",
                     r->port, r->addr ? "with address" : "no address");

            if (r->esp_netif != s_ap_netif || r->instance_name == NULL || r->hostname == NULL ||
                !result_is_target(r, target_ip)) {
                continue;
            }

            if (found->hostname[0] == '\0') {
                strlcpy(found->hostname, r->hostname, sizeof(found->hostname));
            } else if (strcmp(found->hostname, r->hostname) != 0) {
                continue;   /* one host only */
            }

            mirrored_service_t *svc = &found->services[found->count++];

            strlcpy(svc->instance, r->instance_name, sizeof(svc->instance));
            strlcpy(svc->type, QUERY_TYPES[q].type, sizeof(svc->type));
            strlcpy(svc->proto, QUERY_TYPES[q].proto, sizeof(svc->proto));
            svc->port = r->port;

            for (size_t t = 0; t < r->txt_count && svc->txt_count < MAX_TXT; t++) {
                if (r->txt[t].key == NULL) {
                    continue;
                }
                strlcpy(svc->txt_key[svc->txt_count], r->txt[t].key, sizeof(svc->txt_key[0]));
                strlcpy(svc->txt_value[svc->txt_count], r->txt[t].value ? r->txt[t].value : "",
                        sizeof(svc->txt_value[0]));
                svc->txt_count++;
            }

            ESP_LOGI(TAG, "Target announces %s.%s.%s on %s.local port %u",
                     svc->instance, svc->type, svc->proto, found->hostname, svc->port);
        }

        mdns_query_results_free(results);
    }

    mdns_netif_action(s_ap_netif, MDNS_EVENT_DISABLE_IP4);
    return found->count > 0;
}

static void mirror_task(void *arg)
{
    (void)arg;

    bool need_query = true;
    static mirror_t found;

    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(s_events, EV_TARGET_CHANGED | EV_STA_CHANGED, pdTRUE, pdFALSE,
                                               need_query ? pdMS_TO_TICKS(RETRY_MS) : portMAX_DELAY);
        esp_ip4_addr_t sta_ip;
        esp_ip4_addr_t target_ip;

        wifi_bridge_get_addresses(&sta_ip, &target_ip);

        if (bits & EV_TARGET_CHANGED) {
            need_query = true;
        }

        if (sta_ip.addr == 0) {
            continue;   /* not on the home network: wait for it */
        }

        if (need_query) {
            if (target_ip.addr == 0) {
                unpublish();
                need_query = false;
                continue;
            }

            /* Withdraw the copy first: the target's own name must not be
             * announced on the bridge network while it is queried */
            unpublish();

            if (query_target(target_ip.addr, &found)) {
                publish(&found, sta_ip.addr);
                need_query = false;
            } else {
                ESP_LOGW(TAG, "No mDNS announcement from the target yet, retrying in %d s",
                         RETRY_MS / 1000);
            }
        } else if ((bits & EV_STA_CHANGED) && s_mirror.hostname[0] != '\0' &&
                   s_published_ip != sta_ip.addr) {
            mdns_ip_addr_t addr;

            ip_list(&addr, sta_ip.addr);
            mdns_delegate_hostname_set_address(s_mirror.hostname, &addr);
            s_published_ip = sta_ip.addr;
            ESP_LOGI(TAG, "%s.local now at " IPSTR, s_mirror.hostname, IP2STR(&sta_ip));
        }
    }
}

void mdns_mirror_start(esp_netif_t *sta_netif, esp_netif_t *ap_netif)
{
    s_sta_netif = sta_netif;
    s_ap_netif = ap_netif;
    s_events = xEventGroupCreate();
    s_lock = xSemaphoreCreateMutex();

    if (mdns_init() != ESP_OK) {
        ESP_LOGE(TAG, "mDNS unavailable");
        return;
    }

    mdns_hostname_set(BRIDGE_HOSTNAME);
    mdns_instance_name_set("C6 Wi-Fi Bridge");
    mdns_service_add("C6 Wi-Fi Bridge", "_http", "_tcp", BRIDGE_WEB_PORT, NULL, 0);

    xTaskCreate(mirror_task, "mdns_mirror", 4096, NULL, 4, NULL);
}

void mdns_mirror_target_changed(void)
{
    if (s_events != NULL) {
        xEventGroupSetBits(s_events, EV_TARGET_CHANGED);
    }
}

void mdns_mirror_sta_changed(void)
{
    if (s_events != NULL) {
        xEventGroupSetBits(s_events, EV_STA_CHANGED);
    }
}

void mdns_mirror_describe(char *out, size_t out_len)
{
    if (s_lock == NULL) {
        snprintf(out, out_len, "off");
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_mirror.hostname[0] == '\0') {
        snprintf(out, out_len, BRIDGE_HOSTNAME ".local; no announcement from the target yet");
    } else {
        size_t used = snprintf(out, out_len, BRIDGE_HOSTNAME ".local; %s.local", s_mirror.hostname);

        for (uint8_t i = 0; i < s_mirror.count && used < out_len; i++) {
            const mirrored_service_t *svc = &s_mirror.services[i];

            used += snprintf(out + used, out_len - used, "%s %s.%s port %u",
                             i == 0 ? " (" : ", ", svc->type, svc->proto, svc->port);
        }

        if (s_mirror.count > 0 && used < out_len) {
            snprintf(out + used, out_len - used, ")");
        }
    }

    xSemaphoreGive(s_lock);
}
