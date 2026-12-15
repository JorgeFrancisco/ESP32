/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "web_config.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "status_led.h"
#include "wifi_bridge.h"

static const char *TAG = "web_config";

#define FORM_MAX_LEN 1024

static bridge_config_t s_cfg;
static bool s_setup;
static uint32_t s_ap_net;       /* bridge network, network byte order */
static uint32_t s_ap_mask;

/* ---- Output helpers ---------------------------------------------------- */

static void send_fmt(httpd_req_t *req, const char *fmt, ...)
{
    char buf[256];
    va_list args;

    va_start(args, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (len > 0) {
        httpd_resp_send_chunk(req, buf, len < (int)sizeof(buf) ? len : (int)sizeof(buf) - 1);
    }
}

/* Sends text with the HTML special characters escaped */
static void send_escaped(httpd_req_t *req, const char *text)
{
    for (const char *p = text; *p != '\0'; p++) {
        switch (*p) {
        case '&':  httpd_resp_sendstr_chunk(req, "&amp;");  break;
        case '<':  httpd_resp_sendstr_chunk(req, "&lt;");   break;
        case '>':  httpd_resp_sendstr_chunk(req, "&gt;");   break;
        case '"':  httpd_resp_sendstr_chunk(req, "&quot;"); break;
        case '\'': httpd_resp_sendstr_chunk(req, "&#39;");  break;
        default:   httpd_resp_send_chunk(req, p, 1);        break;
        }
    }
}

static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>C6 Wi-Fi Bridge</title><style>"
    "body{font-family:sans-serif;max-width:32em;margin:1em auto;padding:0 1em}"
    "h1{font-size:1.4em}h2{font-size:1.1em;margin-top:1.5em}"
    "table{border-collapse:collapse}td{padding:.2em .8em .2em 0}"
    "label{display:block;margin-top:.8em}"
    "input{width:100%;box-sizing:border-box;padding:.4em;font-size:1em}"
    "button{margin-top:1em;padding:.5em 1.2em;font-size:1em}"
    ".hint{color:#666;font-size:.85em}"
    "</style></head><body><h1>C6 Wi-Fi Bridge</h1>";

static const char PAGE_TAIL[] = "</body></html>";

static void send_page_start(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
}

static void send_page_end(httpd_req_t *req)
{
    httpd_resp_sendstr_chunk(req, PAGE_TAIL);
    httpd_resp_sendstr_chunk(req, NULL);
}

static void send_message(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    send_page_start(req);
    httpd_resp_sendstr_chunk(req, "<p>");
    send_escaped(req, message);
    httpd_resp_sendstr_chunk(req, "</p><p><a href=\"/\">Back</a></p>");
    send_page_end(req);
}

/* ---- Form parsing ------------------------------------------------------- */

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/*
 * Copies the URL-decoded value of key from an application/x-www-form-urlencoded
 * body. Returns false when the key is missing or the value does not fit.
 */
static bool form_get(const char *body, const char *key, char *out, size_t out_len)
{
    size_t key_len = strlen(key);
    const char *p = body;

    while (p != NULL && *p != '\0') {
        if (strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            const char *v = p + key_len + 1;
            size_t n = 0;

            while (*v != '\0' && *v != '&') {
                char c = *v++;

                if (c == '+') {
                    c = ' ';
                } else if (c == '%' && hex_value(v[0]) >= 0 && hex_value(v[1]) >= 0) {
                    c = (char)(hex_value(v[0]) * 16 + hex_value(v[1]));
                    v += 2;
                }

                if (n + 1 >= out_len) {
                    return false;
                }
                out[n++] = c;
            }

            out[n] = '\0';
            return true;
        }

        p = strchr(p, '&');
        if (p != NULL) {
            p++;
        }
    }

    return false;
}

static bool read_body(httpd_req_t *req, char *body, size_t body_len)
{
    size_t received = 0;

    if (req->content_len >= body_len) {
        return false;
    }

    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);

        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        received += r;
    }

    body[received] = '\0';
    return true;
}

static bool valid_wpa_pass(const char *pass)
{
    size_t len = strlen(pass);

    return len >= 8 && len <= 63;
}

/* ---- Handlers ------------------------------------------------------------ */

static esp_err_t root_get(httpd_req_t *req)
{
    wifi_bridge_status_t st;
    char ports[64];

    wifi_bridge_get_status(&st);
    bridge_config_format_ports(&s_cfg, ports, sizeof(ports));

    send_page_start(req);

    if (st.setup) {
        httpd_resp_sendstr_chunk(req,
            "<p>Setup mode: enter the home network the bridge should join and the "
            "network it should create for the heater module.</p>");
    } else {
        httpd_resp_sendstr_chunk(req, "<h2>Status</h2><table><tr><td>Home network</td><td>");
        send_escaped(req, s_cfg.up_ssid);
        if (st.sta_connected) {
            send_fmt(req, " (connected, %s, %d dBm, channel %u)", st.sta_ip, st.rssi, st.channel);
        } else {
            httpd_resp_sendstr_chunk(req, " (not connected)");
        }
        httpd_resp_sendstr_chunk(req, "</td></tr><tr><td>Bridge network</td><td>");
        send_escaped(req, s_cfg.ap_ssid);
        send_fmt(req, " (%u client%s)</td></tr>", st.client_count, st.client_count == 1 ? "" : "s");

        for (uint8_t i = 0; i < st.client_count; i++) {
            send_fmt(req, "<tr><td></td><td>" MACSTR " %s, %d dBm%s</td></tr>",
                     MAC2STR(st.clients[i].mac),
                     st.clients[i].ip[0] != '\0' ? st.clients[i].ip : "(no address)",
                     st.clients[i].rssi,
                     st.has_target && memcmp(st.clients[i].mac, st.target_mac, 6) == 0 ?
                     " (target)" : "");
        }

        httpd_resp_sendstr_chunk(req, "<tr><td>Forwarding</td><td>");
        if (s_cfg.port_count == 0) {
            httpd_resp_sendstr_chunk(req, "off");
        } else if (!st.has_target) {
            send_fmt(req, "TCP %s, waiting for a device on the bridge network", ports);
        } else {
            send_fmt(req, "TCP %s to " MACSTR " %s", ports, MAC2STR(st.target_mac),
                     st.target_online ? st.target_ip : "(offline)");
        }
        httpd_resp_sendstr_chunk(req, "</td></tr><tr><td>Access</td><td>");
        if (!st.has_target) {
            httpd_resp_sendstr_chunk(req, "any device (no target yet)");
        } else if (st.pairing_left_s > 0) {
            send_fmt(req, "any device for %lu more min, then only the target",
                     (unsigned long)(st.pairing_left_s + 59) / 60);
        } else {
            httpd_resp_sendstr_chunk(req, "only the target");
        }
        send_fmt(req, "; internet and DNS only</td></tr><tr><td>Blocked</td><td>"
                 "%lu packets to the home network, %lu from other devices",
                 (unsigned long)st.blocked_to_home, (unsigned long)st.blocked_from_other);
        httpd_resp_sendstr_chunk(req, "</td></tr></table>");

        if (st.has_target && st.pairing_left_s == 0) {
            send_fmt(req,
                "<form method=\"post\" action=\"/pair\">"
                "<button>Allow other devices for %d minutes</button>"
                "<div class=\"hint\">For the phone, to pair the device or update it with "
                "its app. They are disconnected when the time is up.</div></form>",
                BRIDGE_PAIRING_MINUTES);
        }

        if (st.has_target) {
            httpd_resp_sendstr_chunk(req,
                "<form method=\"post\" action=\"/forget\">"
                "<button>Forget the forwarding target</button>"
                "<div class=\"hint\">Disconnects the bridge clients; the first device "
                "that gets an address again becomes the target.</div></form>");
        }

        httpd_resp_sendstr_chunk(req, "<h2>Configuration</h2>");
    }

    httpd_resp_sendstr_chunk(req,
        "<form method=\"post\" action=\"/save\">"
        "<label>Home network name (SSID)<input name=\"up_ssid\" maxlength=\"32\" required value=\"");
    send_escaped(req, s_cfg.up_ssid);
    httpd_resp_sendstr_chunk(req,
        "\"></label><label>Home network password<input name=\"up_pass\" type=\"password\" "
        "maxlength=\"63\" autocomplete=\"off\"></label>");
    if (!st.setup) {
        httpd_resp_sendstr_chunk(req, "<div class=\"hint\">Leave blank to keep the current one.</div>");
    }

    httpd_resp_sendstr_chunk(req,
        "<label>Bridge network name (SSID)<input name=\"ap_ssid\" maxlength=\"32\" required value=\"");
    send_escaped(req, s_cfg.ap_ssid);
    httpd_resp_sendstr_chunk(req,
        "\"></label><label>Bridge network password (WPA2, 8 to 63 characters)"
        "<input name=\"ap_pass\" type=\"password\" maxlength=\"63\" autocomplete=\"off\"");
    httpd_resp_sendstr_chunk(req, st.setup ? " minlength=\"8\" required></label>" :
                             " minlength=\"8\"></label><div class=\"hint\">Leave blank to keep the current one.</div>");

    httpd_resp_sendstr_chunk(req, "<label>Forwarded TCP ports<input name=\"ports\" maxlength=\"40\" value=\"");
    send_escaped(req, ports);
    send_fmt(req,
        "\"></label><div class=\"hint\">Up to %d ports, separated by commas, reachable at the "
        "bridge address on the home network. Leave blank to forward nothing.</div>"
        "<button>Save and restart</button></form>", BRIDGE_MAX_FORWARDS);

    send_page_end(req);
    return ESP_OK;
}

static void restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_restart(void)
{
    const esp_timer_create_args_t args = { .callback = restart_cb, .name = "restart" };
    esp_timer_handle_t timer;

    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 1500 * 1000);
    }
}

static esp_err_t save_post(httpd_req_t *req)
{
    char *body = malloc(FORM_MAX_LEN);
    bridge_config_t cfg = s_cfg;
    char value[66];
    const char *error = NULL;

    if (body == NULL || !read_body(req, body, FORM_MAX_LEN)) {
        free(body);
        send_message(req, "400 Bad Request", "The form could not be read.");
        return ESP_OK;
    }

    if (!form_get(body, "up_ssid", cfg.up_ssid, sizeof(cfg.up_ssid)) || cfg.up_ssid[0] == '\0') {
        error = "The home network name must have 1 to 32 characters.";
    } else if (!form_get(body, "ap_ssid", cfg.ap_ssid, sizeof(cfg.ap_ssid)) || cfg.ap_ssid[0] == '\0') {
        error = "The bridge network name must have 1 to 32 characters.";
    } else if (strcmp(cfg.up_ssid, cfg.ap_ssid) == 0) {
        error = "The bridge network must have a different name from the home network.";
    } else if (!form_get(body, "up_pass", value, sizeof(value))) {
        error = "The home network password is too long.";
    } else {
        if (value[0] != '\0') {
            strlcpy(cfg.up_pass, value, sizeof(cfg.up_pass));
        }
        if (cfg.up_pass[0] != '\0' && !valid_wpa_pass(cfg.up_pass)) {
            error = "The home network password must have 8 to 63 characters.";
        }
    }

    if (error == NULL) {
        if (!form_get(body, "ap_pass", value, sizeof(value))) {
            error = "The bridge network password is too long.";
        } else {
            if (value[0] != '\0') {
                strlcpy(cfg.ap_pass, value, sizeof(cfg.ap_pass));
            }
            if (!valid_wpa_pass(cfg.ap_pass)) {
                error = "The bridge network password must have 8 to 63 characters.";
            }
        }
    }

    if (error == NULL &&
        (!form_get(body, "ports", value, sizeof(value)) || !bridge_config_parse_ports(value, &cfg))) {
        static char port_error[96];

        snprintf(port_error, sizeof(port_error),
                 "Invalid ports: up to %d TCP ports from 1 to 65535, except %d.",
                 BRIDGE_MAX_FORWARDS, BRIDGE_WEB_PORT);
        error = port_error;
    }

    free(body);

    if (error != NULL) {
        ESP_LOGW(TAG, "Configuration rejected: %s", error);
        status_led_flash_error();
        send_message(req, "400 Bad Request", error);
        return ESP_OK;
    }

    esp_err_t err = bridge_config_save(&cfg);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save the configuration: %s", esp_err_to_name(err));
        status_led_flash_error();
        send_message(req, "500 Internal Server Error", "The configuration could not be saved.");
        return ESP_OK;
    }

    ESP_LOGW(TAG, "Configuration saved, restarting");
    send_message(req, "200 OK",
                 "Saved. The bridge restarts and joins the home network; "
                 "this page is then available at the bridge address on the home network.");
    schedule_restart();
    return ESP_OK;
}

static esp_err_t pair_post(httpd_req_t *req)
{
    wifi_bridge_open_pairing();

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/*
 * In bridge mode the page is only for the home network: a device on the
 * bridge network (a cracked bridge password) must not change the
 * configuration. Its connections are closed before any request is read.
 */
static esp_err_t on_open(httpd_handle_t hd, int sockfd)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    uint32_t ip;

    (void)hd;

    if (s_setup) {
        return ESP_OK;
    }

    if (getpeername(sockfd, (struct sockaddr *)&addr, &len) != 0) {
        return ESP_FAIL;
    }

    if (addr.ss_family == AF_INET) {
        ip = ((const struct sockaddr_in *)&addr)->sin_addr.s_addr;
    } else if (addr.ss_family == AF_INET6) {
        static const uint8_t v4_mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };
        const uint8_t *a = (const uint8_t *)&((const struct sockaddr_in6 *)&addr)->sin6_addr;

        if (memcmp(a, v4_mapped, sizeof(v4_mapped)) != 0) {
            return ESP_FAIL;    /* the home network reaches the bridge over IPv4 */
        }
        memcpy(&ip, a + 12, sizeof(ip));
    } else {
        return ESP_FAIL;
    }

    if ((ip & s_ap_mask) == s_ap_net) {
        ESP_LOGW(TAG, "Refused the configuration page to the bridge network");
        return ESP_FAIL;
    }

    return ESP_OK;
}

static esp_err_t forget_post(httpd_req_t *req)
{
    wifi_bridge_forget_target();

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

void web_config_start(const bridge_config_t *cfg, bool setup)
{
    esp_ip4_addr_t ap_ip;
    esp_ip4_addr_t ap_mask;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;

    static const httpd_uri_t uris[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = root_get },
        { .uri = "/save",   .method = HTTP_POST, .handler = save_post },
        { .uri = "/forget", .method = HTTP_POST, .handler = forget_post },
        { .uri = "/pair",   .method = HTTP_POST, .handler = pair_post },
    };

    s_cfg = *cfg;
    s_setup = setup;
    esp_netif_str_to_ip4(BRIDGE_AP_IP, &ap_ip);
    esp_netif_str_to_ip4(BRIDGE_AP_NETMASK, &ap_mask);
    s_ap_mask = ap_mask.addr;
    s_ap_net = ap_ip.addr & ap_mask.addr;
    config.server_port = BRIDGE_WEB_PORT;
    config.ctrl_port = BRIDGE_WEB_PORT + 1;
    config.lru_purge_enable = true;
    config.open_fn = on_open;

    esp_err_t err = httpd_start(&server, &config);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start the configuration page: %s", esp_err_to_name(err));
        return;
    }

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }

    ESP_LOGI(TAG, "Configuration page on port %d", BRIDGE_WEB_PORT);
}
