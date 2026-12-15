/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <string.h>

#include "bridge_config.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "reset_button.h"
#include "status_led.h"
#include "web_config.h"
#include "wifi_bridge.h"

static const char *TAG = "app_main";

static void on_reset_hold(void)
{
    ESP_LOGW(TAG, "Erasing the configuration, restarting in setup mode");
    status_led_flash_error();
    bridge_config_erase();
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

void app_main(void)
{
    static bridge_config_t cfg;

    esp_err_t err = nvs_flash_init();

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    status_led_init();
    reset_button_init(on_reset_hold);

    bridge_config_load(&cfg);

    /* Without a home network or a valid bridge password, open the setup network */
    size_t ap_pass_len = strlen(cfg.ap_pass);
    bool setup = cfg.up_ssid[0] == '\0' || ap_pass_len < 8 || ap_pass_len > 63;

    if (setup) {
        ESP_LOGW(TAG, "No configuration, starting in setup mode");
    }

    wifi_bridge_start(&cfg, setup);
    web_config_start(&cfg, setup);
}
