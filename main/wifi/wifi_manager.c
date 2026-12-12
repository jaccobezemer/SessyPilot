#include "wifi_manager.h"
#include "settings.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "sdkconfig.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "wifi_mgr";

static wifi_mgr_callback_t s_callback = NULL;
static bool s_connected = false;
static char s_sessy_url[128] = {0};
static char s_p1_url[128] = {0};
static char s_ip_str[16] = {0};
static EventGroupHandle_t s_wifi_event_group;
static int s_retry_count = 0;

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define MAX_RETRY          INT32_MAX  // never give up reconnecting

static bool s_mdns_started = false;

/* Start the mDNS responder once: advertises <CONFIG_SESSY_HOSTNAME>.local
 * (sessypilot.local by default; mDNS names are case-insensitive) and the
 * web interface as an _http._tcp service on port 80. The same mDNS instance
 * is used by wifi_manager_discover_sessy() for querying. */
static esp_err_t mdns_responder_start(void)
{
    if (s_mdns_started) {
        return ESP_OK;
    }

    esp_err_t ret = mdns_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "mDNS init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    s_mdns_started = true;

    ret = mdns_hostname_set(CONFIG_SESSY_HOSTNAME);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "mDNS hostname set failed: %s", esp_err_to_name(ret));
    }
    mdns_instance_name_set(CONFIG_SESSY_HOSTNAME);

    ret = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "mDNS service add failed: %s", esp_err_to_name(ret));
    }

    ESP_LOGI(TAG, "mDNS responder started: %s.local", CONFIG_SESSY_HOSTNAME);
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        s_retry_count++;

        if (s_callback) {
            s_callback(WIFI_MGR_EVENT_DISCONNECTED, NULL);
        }

        if (s_retry_count >= MAX_RETRY) {
            ESP_LOGW(TAG, "Max retries (%d) reached, giving up", MAX_RETRY);
            if (s_callback) s_callback(WIFI_MGR_EVENT_CONNECT_FAILED, NULL);
            return;
        }

        int delay_s = s_retry_count < 5 ? s_retry_count : 5;
        ESP_LOGW(TAG, "Disconnected, retry %d/%d in %ds...", s_retry_count, MAX_RETRY, delay_s);
        vTaskDelay(pdMS_TO_TICKS(delay_s * 1000));
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s", s_ip_str);
        s_connected = true;
        s_retry_count = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        mdns_responder_start();

        if (s_callback) {
            s_callback(WIFI_MGR_EVENT_CONNECTED, NULL);
        }
    }
}

esp_err_t wifi_manager_init(wifi_mgr_callback_t callback)
{
    s_callback = callback;
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_netif_set_hostname(netif, CONFIG_SESSY_HOSTNAME));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    return ESP_OK;
}

esp_err_t wifi_manager_start(void)
{
    const settings_t *cfg = settings_get();

    if (cfg->wifi_ssid[0] == '\0') {
        ESP_LOGW(TAG, "No WiFi credentials configured");
        if (s_callback) s_callback(WIFI_MGR_EVENT_NO_CREDENTIALS, NULL);
        return ESP_OK;
    }

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, cfg->wifi_ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, cfg->wifi_password, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = strlen(cfg->wifi_password) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to %s...", cfg->wifi_ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_start_ap(void)
{
    ESP_LOGI(TAG, "Starting AP 'Sessy-Setup'...");
    esp_wifi_stop();
    esp_netif_create_default_wifi_ap();  /* create AP netif only when needed */

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid       = "Sessy-Setup",
            .ssid_len   = 11,
            .max_connection = 4,
            .authmode   = WIFI_AUTH_OPEN,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "AP started — connect to 'Sessy-Setup' and open http://192.168.4.1");
    return ESP_OK;
}

esp_err_t wifi_manager_set_credentials(const char *ssid, const char *password)
{
    esp_wifi_disconnect();

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = strlen(password) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    s_retry_count = 0;
    esp_wifi_connect();

    ESP_LOGI(TAG, "Reconnecting to %s...", ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_discover_sessy(void)
{
    const settings_t *cfg = settings_get();

    // If hostnames are manually configured, use them directly
    bool manual_dongle = (strlen(cfg->dongle_hostname) > 0);
    bool manual_p1 = (strlen(cfg->p1_hostname) > 0);

    if (manual_dongle) {
        snprintf(s_sessy_url, sizeof(s_sessy_url), "http://%s", cfg->dongle_hostname);
        ESP_LOGI(TAG, "Using configured Dongle URL: %s", s_sessy_url);
        if (s_callback) s_callback(WIFI_MGR_EVENT_SESSY_FOUND, NULL);
    }
    if (manual_p1) {
        snprintf(s_p1_url, sizeof(s_p1_url), "http://%s", cfg->p1_hostname);
        ESP_LOGI(TAG, "Using configured P1 URL: %s", s_p1_url);
        if (s_callback) s_callback(WIFI_MGR_EVENT_P1_FOUND, NULL);
    }
    if (manual_dongle && manual_p1) {
        return ESP_OK;
    }

    // mDNS discovery
    ESP_LOGI(TAG, "Starting mDNS discovery for Sessy...");
    esp_err_t ret = mdns_responder_start();
    if (ret != ESP_OK) {
        return ret;
    }

    mdns_result_t *results = NULL;
    ret = mdns_query_ptr("_http", "_tcp", 5000, 20, &results);
    if (ret != ESP_OK || results == NULL) {
        ESP_LOGW(TAG, "mDNS query returned no results");
        mdns_query_results_free(results);
        if (s_callback) {
            s_callback(WIFI_MGR_EVENT_SESSY_NOT_FOUND, NULL);
        }
        return ESP_ERR_NOT_FOUND;
    }

    // Look for services with hostname starting with "sessy"
    mdns_result_t *r = results;
    bool found_dongle = (strlen(s_sessy_url) > 0);
    bool found_p1 = (strlen(s_p1_url) > 0);

    while (r) {
        if (r->hostname && strncasecmp(r->hostname, "sessy", 5) == 0
            && r->addr && r->addr->addr.type == ESP_IPADDR_TYPE_V4) {
            // Check TXT records for device type
            const char *device_type = NULL;
            for (size_t i = 0; i < r->txt_count; i++) {
                mdns_txt_item_t *txt = &r->txt[i];
                if (txt->key && strcmp(txt->key, "device") == 0 && txt->value) {
                    device_type = txt->value;
                    break;
                }
            }

            if (device_type && strcmp(device_type, "Sessy Dongle") == 0 && !found_dongle) {
                snprintf(s_sessy_url, sizeof(s_sessy_url), "http://" IPSTR,
                         IP2STR(&r->addr->addr.u_addr.ip4));
                ESP_LOGI(TAG, "Found Sessy Dongle via mDNS: %s (%s)", r->hostname, s_sessy_url);
                found_dongle = true;
            } else if (device_type && strcmp(device_type, "Sessy P1 Meter") == 0 && !found_p1) {
                snprintf(s_p1_url, sizeof(s_p1_url), "http://" IPSTR,
                         IP2STR(&r->addr->addr.u_addr.ip4));
                ESP_LOGI(TAG, "Found P1 Meter via mDNS: %s (%s)", r->hostname, s_p1_url);
                found_p1 = true;
            }

            if (found_dongle && found_p1) break;
        }
        r = r->next;
    }

    mdns_query_results_free(results);

    if (s_callback) {
        if (found_dongle) {
            s_callback(WIFI_MGR_EVENT_SESSY_FOUND, NULL);
        } else {
            s_callback(WIFI_MGR_EVENT_SESSY_NOT_FOUND, NULL);
        }
        if (found_p1) {
            s_callback(WIFI_MGR_EVENT_P1_FOUND, NULL);
        } else {
            s_callback(WIFI_MGR_EVENT_P1_NOT_FOUND, NULL);
        }
    }

    return (found_dongle || found_p1) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

const char *wifi_manager_get_sessy_url(void)
{
    return strlen(s_sessy_url) > 0 ? s_sessy_url : NULL;
}

const char *wifi_manager_get_p1_url(void)
{
    return strlen(s_p1_url) > 0 ? s_p1_url : NULL;
}

bool wifi_manager_is_connected(void)
{
    return s_connected;
}

const char *wifi_manager_get_ip_str(void)
{
    return strlen(s_ip_str) > 0 ? s_ip_str : NULL;
}
