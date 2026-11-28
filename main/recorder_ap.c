#include "recorder_ap.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include <stdio.h>
#include <stdatomic.h>

static httpd_handle_t server;
static esp_netif_t *netif;
static bool radio_initialized;
static bool radio_started;
static atomic_bool accepting_requests;

bool recorder_ap_running(void)
{
    return atomic_load(&accepting_requests);
}

void recorder_ap_stop(void)
{
    atomic_store(&accepting_requests, false);
    if (server) {
        httpd_stop(server);
        server = NULL;
    }
    if (radio_started) {
        esp_wifi_stop();
        radio_started = false;
    }
    if (netif) {
        esp_netif_destroy_default_wifi(netif);
        netif = NULL;
    }
    if (radio_initialized) {
        esp_wifi_deinit();
        radio_initialized = false;
    }
}

esp_err_t recorder_ap_start(void)
{
    if (server) return ESP_OK;
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK) return err;
    radio_initialized = true;
    esp_netif_config_t ap_config = ESP_NETIF_DEFAULT_WIFI_AP();
    netif = esp_netif_new(&ap_config);
    if (!netif) { err = ESP_ERR_NO_MEM; goto fail; }

    if ((err = esp_netif_attach_wifi_ap(netif)) != ESP_OK ||
        (err = esp_wifi_set_default_wifi_ap_handlers()) != ESP_OK) goto fail;

    uint8_t mac[6];
    wifi_config_t wifi = { .ap = { .channel = 1, .max_connection = 1, .authmode = WIFI_AUTH_OPEN } };
    if ((err = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP)) != ESP_OK) goto fail;
    snprintf((char *)wifi.ap.ssid, sizeof(wifi.ap.ssid), "OpenMic-%02X%02X", mac[4], mac[5]);
    if ((err = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK ||
        (err = esp_wifi_set_mode(WIFI_MODE_AP)) != ESP_OK ||
        (err = esp_wifi_set_config(WIFI_IF_AP, &wifi)) != ESP_OK ||
        (err = esp_wifi_start()) != ESP_OK) goto fail;
    radio_started = true;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.send_wait_timeout = 2;
    httpd_uri_t list = { .uri = "/files", .method = HTTP_GET, .handler = recorder_http_list };
    httpd_uri_t download = { .uri = "/files/download", .method = HTTP_GET, .handler = recorder_http_download };
    if ((err = httpd_start(&server, &config)) != ESP_OK ||
        (err = httpd_register_uri_handler(server, &list)) != ESP_OK ||
        (err = httpd_register_uri_handler(server, &download)) != ESP_OK) goto fail;
    atomic_store(&accepting_requests, true);
    ESP_LOGI("OpenMic", "AP ready: %s, http://192.168.4.1/files", (char *)wifi.ap.ssid);
    return ESP_OK;
fail:
    recorder_ap_stop();
    return err;
}
