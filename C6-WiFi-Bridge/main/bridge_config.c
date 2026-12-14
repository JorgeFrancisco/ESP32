/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "bridge_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"

static const char *TAG = "bridge_config";

#define NVS_NAMESPACE "bridge"

static bool read_str(nvs_handle_t nvs, const char *key, char *out, size_t out_len)
{
    size_t len = out_len;

    if (nvs_get_str(nvs, key, out, &len) != ESP_OK) {
        out[0] = '\0';
        return false;
    }

    return true;
}

static void default_ap_ssid(char *out, size_t out_len)
{
    uint8_t mac[6] = { 0 };

    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(out, out_len, "%s%02X%02X", BRIDGE_AP_SSID_PREFIX, mac[4], mac[5]);
}

esp_err_t bridge_config_load(bridge_config_t *cfg)
{
    nvs_handle_t nvs;
    char ports[64] = "";
    bool has_ports = false;

    memset(cfg, 0, sizeof(*cfg));

    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);

    if (err == ESP_OK) {
        size_t mac_len = sizeof(cfg->target_mac);

        read_str(nvs, "up_ssid", cfg->up_ssid, sizeof(cfg->up_ssid));
        read_str(nvs, "up_pass", cfg->up_pass, sizeof(cfg->up_pass));
        read_str(nvs, "ap_ssid", cfg->ap_ssid, sizeof(cfg->ap_ssid));
        read_str(nvs, "ap_pass", cfg->ap_pass, sizeof(cfg->ap_pass));
        has_ports = read_str(nvs, "ports", ports, sizeof(ports));
        cfg->has_target = nvs_get_blob(nvs, "target", cfg->target_mac, &mac_len) == ESP_OK &&
                          mac_len == sizeof(cfg->target_mac);
        nvs_close(nvs);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to open the configuration: %s", esp_err_to_name(err));
    }

    if (cfg->ap_ssid[0] == '\0') {
        default_ap_ssid(cfg->ap_ssid, sizeof(cfg->ap_ssid));
    }

    /* An empty list is valid (nothing forwarded); a missing one gets the default */
    if (!bridge_config_parse_ports(has_ports ? ports : BRIDGE_DEFAULT_FORWARDS, cfg)) {
        bridge_config_parse_ports(BRIDGE_DEFAULT_FORWARDS, cfg);
    }

    return ESP_OK;
}

esp_err_t bridge_config_save(const bridge_config_t *cfg)
{
    nvs_handle_t nvs;
    char ports[64];

    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);

    if (err != ESP_OK) {
        return err;
    }

    bridge_config_format_ports(cfg, ports, sizeof(ports));

    if ((err = nvs_set_str(nvs, "up_ssid", cfg->up_ssid)) == ESP_OK &&
        (err = nvs_set_str(nvs, "up_pass", cfg->up_pass)) == ESP_OK &&
        (err = nvs_set_str(nvs, "ap_ssid", cfg->ap_ssid)) == ESP_OK &&
        (err = nvs_set_str(nvs, "ap_pass", cfg->ap_pass)) == ESP_OK &&
        (err = nvs_set_str(nvs, "ports", ports)) == ESP_OK) {
        err = nvs_commit(nvs);
    }

    nvs_close(nvs);
    return err;
}

esp_err_t bridge_config_save_target(const uint8_t *mac)
{
    nvs_handle_t nvs;

    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);

    if (err != ESP_OK) {
        return err;
    }

    if (mac != NULL) {
        err = nvs_set_blob(nvs, "target", mac, 6);
    } else {
        err = nvs_erase_key(nvs, "target");
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }

    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }

    nvs_close(nvs);
    return err;
}

esp_err_t bridge_config_erase(void)
{
    nvs_handle_t nvs;

    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);

    if (err != ESP_OK) {
        return err;
    }

    err = nvs_erase_all(nvs);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }

    nvs_close(nvs);
    return err;
}

bool bridge_config_parse_ports(const char *text, bridge_config_t *cfg)
{
    uint16_t ports[BRIDGE_MAX_FORWARDS];
    uint8_t count = 0;
    const char *p = text;

    for (;;) {
        while (*p == ' ' || *p == ',') {
            p++;
        }

        if (*p == '\0') {
            break;
        }

        if (!isdigit((unsigned char)*p)) {
            return false;
        }

        char *end;
        long port = strtol(p, &end, 10);

        if (port < 1 || port > 65535 || port == BRIDGE_WEB_PORT || count == BRIDGE_MAX_FORWARDS) {
            return false;
        }

        for (uint8_t i = 0; i < count; i++) {
            if (ports[i] == port) {
                return false;
            }
        }

        ports[count++] = (uint16_t)port;
        p = end;

        if (*p != '\0' && *p != ',' && *p != ' ') {
            return false;
        }
    }

    memcpy(cfg->ports, ports, count * sizeof(ports[0]));
    cfg->port_count = count;
    return true;
}

void bridge_config_format_ports(const bridge_config_t *cfg, char *out, size_t out_len)
{
    size_t used = 0;

    out[0] = '\0';

    for (uint8_t i = 0; i < cfg->port_count && used < out_len; i++) {
        used += snprintf(out + used, out_len - used, "%s%u", i > 0 ? ", " : "", cfg->ports[i]);
    }
}
